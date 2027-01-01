/*
 * This file dispatches the device control requests of the virtio video driver
 *
 * Copyright (c) 2026 Alibaba Cloud Computing Ltd.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
#include "precomp.h"

#if defined(EVENT_TRACING)
#include "Queue.tmh"
#endif

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, VioVideoQueueInitialize)
#pragma alloc_text(PAGE, VioVideoEvtFileCleanup)
#endif

static __inline BOOLEAN VioVideoQueueTypeValid(IN ULONG QueueType)
{
    return QueueType == VIRTIO_VIDEO_QUEUE_TYPE_INPUT || QueueType == VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT;
}

static VOID VioVideoIoGetInfo(IN WDFREQUEST Request, IN PDEVICE_CONTEXT DevExt)
{
    NTSTATUS status;
    PVIOVIDEO_DEVICE_INFO info;
    SIZE_T length;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*info), (PVOID *)&info, &length);
    if (!NT_SUCCESS(status))
    {
        WdfRequestComplete(Request, status);
        return;
    }
    if (length < sizeof(*info))
    {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    RtlZeroMemory(info, sizeof(*info));
    info->version = DevExt->Config.version;
    info->max_caps_length = DevExt->CapsSize;
    info->max_resp_length = DevExt->RespSize;
    info->command_queue_size = DevExt->VDevice.VIODevice.info[0].num;
    RtlCopyMemory(info->device_name, DevExt->Config.device_name, sizeof(info->device_name));
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*info));
}

static VOID VioVideoIoQueryCapability(IN WDFREQUEST Request, IN PDEVICE_CONTEXT DevExt)
{
    NTSTATUS status;
    PVIOVIDEO_QUEUE_TYPE_INPUT input;
    PVOID output;
    SIZE_T outputLength;
    struct virtio_video_query_capability cmd;
    ULONG len = 0;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*input), (PVOID *)&input, NULL);
    if (!NT_SUCCESS(status))
    {
        goto Complete;
    }
    if (!VioVideoQueueTypeValid(input->queue_type))
    {
        status = STATUS_INVALID_PARAMETER;
        goto Complete;
    }
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(cmd.hdr), &output, &outputLength);
    if (!NT_SUCCESS(status))
    {
        goto Complete;
    }

    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.hdr.type = VIRTIO_VIDEO_CMD_QUERY_CAPABILITY;
    cmd.queue_type = input->queue_type;
    status = VioVideoCommandSync(DevExt,
                                 VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY,
                                 &cmd,
                                 sizeof(cmd),
                                 NULL,
                                 0,
                                 output,
                                 (ULONG)outputLength,
                                 &len);
    WdfRequestCompleteWithInformation(Request, status, len);
    return;

Complete:
    WdfRequestComplete(Request, status);
}

VOID VioVideoEvtIoDeviceControl(IN WDFQUEUE Queue,
                                IN WDFREQUEST Request,
                                IN size_t OutputBufferLength,
                                IN size_t InputBufferLength,
                                IN ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT devCtx = GetDeviceContext(device);
    WDFFILEOBJECT file = WdfRequestGetFileObject(Request);

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTLS, "%s code 0x%08x\n", __FUNCTION__, IoControlCode);

    WdfWaitLockAcquire(devCtx->StreamLock, NULL);
    if (!devCtx->Ready || devCtx->Failed || file == NULL || GetVideoFile(file)->Closing)
    {
        WdfWaitLockRelease(devCtx->StreamLock);
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    switch (IoControlCode)
    {
        case IOCTL_VIOVIDEO_GET_INFO:
            VioVideoIoGetInfo(Request, devCtx);
            break;
        case IOCTL_VIOVIDEO_QUERY_CAPABILITY:
            VioVideoIoQueryCapability(Request, devCtx);
            break;
        default:
            TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTLS, "%s unknown code 0x%08x\n", __FUNCTION__, IoControlCode);
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            break;
    }
    WdfWaitLockRelease(devCtx->StreamLock);
}

VOID VioVideoEvtFileCleanup(WDFFILEOBJECT FileObject)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfFileObjectGetDevice(FileObject));

    PAGED_CODE();
    WdfWaitLockAcquire(devCtx->StreamLock, NULL);
    GetVideoFile(FileObject)->Closing = TRUE;
    WdfWaitLockRelease(devCtx->StreamLock);
}

NTSTATUS VioVideoQueueInitialize(IN WDFDEVICE Device)
{
    NTSTATUS status;
    WDF_IO_QUEUE_CONFIG queueConfig;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = VioVideoEvtIoDeviceControl;

    status = WdfIoQueueCreate(Device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfIoQueueCreate failed 0x%08x\n", status);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- %s\n", __FUNCTION__);
    return status;
}
