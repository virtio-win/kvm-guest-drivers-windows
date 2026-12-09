/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026 Alibaba Cloud Computing Ltd. */
#include "driver.h"
#include "public.h"
#include "trace.h"
#include "queue.tmh"

/* Layouts shared with user mode through public.h: a name header, a transfer
 * request and an entry description. */
C_ASSERT(FWCFG_NAME_LENGTH == FW_CFG_MAX_FILE_PATH);
C_ASSERT(sizeof(FWCFG_NAME_REQUEST) == 56);
C_ASSERT(sizeof(FWCFG_IO_REQUEST) == 64);
C_ASSERT(sizeof(FWCFG_ENTRY_INFO) == 60);

static BOOLEAN FwCfgValidName(const FWCFG_NAME_REQUEST *request)
{
    return request->Name[0] != 0 && memchr(request->Name, 0, sizeof(request->Name)) != NULL;
}

static NTSTATUS FwCfgTransfer(PDEVICE_CONTEXT ctx, USHORT selector, ULONG offset, ULONG length, BOOLEAN write)
{
    NTSTATUS status;
    /* The selector occupies the upper 16 bits of the control word. */
    UINT32 control = ((UINT32)selector << 16) | FW_CFG_DMA_CTL_SELECT;
    /* The common buffer holds the transfer data, followed by the DMA descriptor of this buffer. */
    PVOID buffer = WdfCommonBufferGetAlignedVirtualAddress(ctx->userBuffer);
    LONGLONG address = WdfCommonBufferGetAlignedLogicalAddress(ctx->userBuffer).QuadPart;
    FWCfgDmaAccess *access = (FWCfgDmaAccess *)((PUCHAR)buffer + FWCFG_MAX_TRANSFER);
    LONGLONG descriptor = address + FWCFG_MAX_TRANSFER;

    if (length == 0)
    {
        return STATUS_SUCCESS;
    }
    if (offset != 0)
    {
        status = FWCfgDmaSend(ctx->ioBase, 0, control | FW_CFG_DMA_CTL_SKIP, offset, access, descriptor);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        control = 0;
    }
    return FWCfgDmaSend(ctx->ioBase,
                        address,
                        control | (write ? FW_CFG_DMA_CTL_WRITE : FW_CFG_DMA_CTL_READ),
                        length,
                        access,
                        descriptor);
}

VOID FwCfgEvtIoDeviceControl(WDFQUEUE queue, WDFREQUEST request, size_t outputLength, size_t inputLength, ULONG code)
{
    PDEVICE_CONTEXT ctx = GetDeviceContext(WdfIoQueueGetDevice(queue));
    PVOID input = NULL, output = NULL;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR returned = 0;
    FWCfgFile file;
    FWCFG_IO_REQUEST io;
    size_t required;
    BOOLEAN write = (code == IOCTL_FWCFG_WRITE_ENTRY);

    PAGED_CODE();
    switch (code)
    {
        case IOCTL_FWCFG_ENUM_ENTRY:
            required = sizeof(ULONG);
            break;
        case IOCTL_FWCFG_QUERY_ENTRY:
            required = sizeof(FWCFG_NAME_REQUEST);
            break;
        case IOCTL_FWCFG_READ_ENTRY:
        case IOCTL_FWCFG_WRITE_ENTRY:
            required = sizeof(FWCFG_IO_REQUEST);
            break;
        default:
            goto complete;
    }
    if (inputLength < required)
    {
        status = STATUS_BUFFER_TOO_SMALL;
        goto complete;
    }
    status = WdfRequestRetrieveInputBuffer(request, required, &input, NULL);
    if (!NT_SUCCESS(status))
    {
        goto complete;
    }
    if (code == IOCTL_FWCFG_ENUM_ENTRY || code == IOCTL_FWCFG_QUERY_ENTRY)
    {
        FWCFG_ENTRY_INFO info = {0};
        if (inputLength != required)
        {
            status = STATUS_INVALID_PARAMETER;
            goto complete;
        }
        if (outputLength < sizeof(info))
        {
            status = STATUS_BUFFER_TOO_SMALL;
            goto complete;
        }
        if (code == IOCTL_FWCFG_ENUM_ENTRY)
        {
            status = FWCfgFindEntry(ctx->ioBase, *(ULONG *)input, NULL, &file);
        }
        else
        {
            FWCFG_NAME_REQUEST name = *(FWCFG_NAME_REQUEST *)input;
            if (!FwCfgValidName(&name))
            {
                status = STATUS_INVALID_PARAMETER;
                goto complete;
            }
            status = FWCfgFindEntry(ctx->ioBase, 0, name.Name, &file);
        }
        if (!NT_SUCCESS(status))
        {
            goto complete;
        }
        status = WdfRequestRetrieveOutputBuffer(request, sizeof(info), &output, NULL);
        if (NT_SUCCESS(status))
        {
            info.Size = file.size;
            memcpy(info.Name, file.name, strlen(file.name) + 1);
            memcpy(output, &info, sizeof(info));
            returned = sizeof(info);
        }
        goto complete;
    }

    /* Preserve the header before writing the shared METHOD_BUFFERED output buffer. */
    io = *(FWCFG_IO_REQUEST *)input;
    if (!FwCfgValidName(&io.Entry) || io.Length > FWCFG_MAX_TRANSFER ||
        inputLength != sizeof(io) + (write ? io.Length : 0))
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_ALL,
                    "Invalid transfer request: input size %Iu, length 0x%lx",
                    inputLength,
                    io.Length);
        status = STATUS_INVALID_PARAMETER;
        goto complete;
    }
    /* The fw_cfg specification reserves opt/ for user entries; the host's own entries are
     * maintained by the kernel or the firmware, not by user mode. */
    if (write && strncmp(io.Entry.Name, "opt/", sizeof("opt/") - 1) != 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_ALL, "Write to %s rejected: only opt/ entries are writable", io.Entry.Name);
        status = STATUS_ACCESS_DENIED;
        goto complete;
    }
    status = FWCfgFindEntry(ctx->ioBase, 0, io.Entry.Name, &file);
    if (!NT_SUCCESS(status))
    {
        goto complete;
    }
    if (io.Offset > file.size || (write && io.Length > file.size - io.Offset))
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_ALL,
                    "Range rejected for %s: offset 0x%lx, length 0x%lx, entry size 0x%lx",
                    io.Entry.Name,
                    io.Offset,
                    io.Length,
                    file.size);
        status = STATUS_INVALID_PARAMETER;
        goto complete;
    }
    if (!write)
    {
        io.Length = min(io.Length, file.size - io.Offset);
        if (outputLength < io.Length)
        {
            status = STATUS_BUFFER_TOO_SMALL;
            goto complete;
        }
        if (io.Length != 0)
        {
            status = WdfRequestRetrieveOutputBuffer(request, io.Length, &output, NULL);
            if (!NT_SUCCESS(status))
            {
                goto complete;
            }
        }
    }
    if (write && io.Length != 0)
    {
        memcpy(WdfCommonBufferGetAlignedVirtualAddress(ctx->userBuffer), (PUCHAR)input + sizeof(io), io.Length);
    }
    status = FwCfgTransfer(ctx, file.select, io.Offset, io.Length, write);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_ALL, "Transfer of %s failed: %!STATUS!", io.Entry.Name, status);
    }
    if (NT_SUCCESS(status) && !write && io.Length != 0)
    {
        memcpy(output, WdfCommonBufferGetAlignedVirtualAddress(ctx->userBuffer), io.Length);
        returned = io.Length;
    }
complete:
    WdfRequestCompleteWithInformation(request, status, returned);
}

NTSTATUS FwCfgQueueInitialize(WDFDEVICE device)
{
    WDF_IO_QUEUE_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    PAGED_CODE();
    /* Complete synchronous I/O before power-down callbacks access the shared selector. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&config, WdfIoQueueDispatchSequential);
    config.PowerManaged = WdfTrue;
    config.EvtIoDeviceControl = FwCfgEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfIoQueueCreate(device, &config, &attributes, WDF_NO_HANDLE);
}
