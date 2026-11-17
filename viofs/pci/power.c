/*
 * Copyright (C) 2019 Red Hat, Inc.
 *
 * Written By: Gal Hammer <ghammer@redhat.com>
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

#include "viofs.h"
#include "power.tmh"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, VirtFsEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, VirtFsEvtDeviceReleaseHardware)
#pragma alloc_text(PAGE, VirtFsEvtDeviceD0Entry)
#pragma alloc_text(PAGE, VirtFsEvtDeviceD0Exit)
#endif

static BOOLEAN VirtFsAllocIndirectArea(PDEVICE_CONTEXT context)
{
    VirtIODevice *dev = &context->VDevice.VIODevice;

    context->IndirectVA = VirtIOWdfDeviceAllocDmaMemory(dev, VIRT_FS_INDIRECT_AREA_PAGES * PAGE_SIZE, 0);
    if (context->IndirectVA == NULL)
    {
        return FALSE;
    }

    context->IndirectPA = VirtIOWdfDeviceGetPhysicalAddress(dev, context->IndirectVA);

    return TRUE;
}

NTSTATUS VirtFsEvtDevicePrepareHardware(IN WDFDEVICE Device,
                                        IN WDFCMRESLIST Resources,
                                        IN WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT context = GetDeviceContext(Device);
    NTSTATUS status = STATUS_SUCCESS;
    u64 HostFeatures, GuestFeatures = 0;
    UINT32 RequestQueues;

    UNREFERENCED_PARAMETER(Resources);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "--> %!FUNC! Device: %p", Device);

    PAGED_CODE();

    status = VirtIOWdfInitialize(&context->VDevice, Device, ResourcesTranslated, NULL, VIRT_FS_MEMORY_TAG);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_POWER, "VirtIOWdfInitialize failed with %!STATUS!", status);
        return status;
    }

#if VIRT_FS_DMAR
    // Opt into the Device Memory Buffer so viofs works with a device that
    // requires it: every transfer goes through the shared layer's DMA
    // bounce. The raw page path of !VIRT_FS_DMAR hands out guest pages and
    // must not opt in.
    VirtIOWdfDeviceDmbOptIn(&context->VDevice);
#endif

    HostFeatures = VirtIOWdfGetDeviceFeatures(&context->VDevice);

    // A device that offers the DMB gets driven through it, which rules out
    // indirect descriptors.
    if (virtio_is_feature_enabled(HostFeatures, VIRTIO_RING_F_INDIRECT_DESC) && VIRT_FS_ENABLE_INDIRECT &&
        !virtio_is_feature_enabled(HostFeatures, VIRTIO_F_DMB))
    {
        virtio_feature_enable(GuestFeatures, VIRTIO_RING_F_INDIRECT_DESC);
        context->UseIndirect = TRUE;
    }
    else
    {
        context->UseIndirect = FALSE;
    }

    if (virtio_is_feature_enabled(HostFeatures, VIRTIO_F_ACCESS_PLATFORM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_POWER, "VIRTIO_F_ACCESS_PLATFORM present on the host!");
    }

    VirtIOWdfSetDriverFeatures(&context->VDevice, GuestFeatures, 0);

    // There is an information from the first (2024) integration with WDF API that
    // the transaction with the virtiofsd fails on large fragment (1M)
    // I never saw such failures with latest interactions with modern (rust) virtiofsd
    // TODO: recheck with old and new virtiofsd and decide whether we can disable the split
    context->SplitToPages = TRUE;

    VirtIOWdfDeviceGet(&context->VDevice,
                       FIELD_OFFSET(VIRTIO_FS_CONFIG, RequestQueues),
                       &RequestQueues,
                       sizeof(RequestQueues));

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_POWER, "Request queues: %d", RequestQueues);

    // #0 - high priority queue
    // #1 - request queue
    context->NumQueues = 2;
    context->QueueSize = VIRT_FS_MAX_QUEUE_SIZE;

    context->VirtQueues = ExAllocatePoolZero(NonPagedPool,
                                             context->NumQueues * sizeof(struct virtqueue *),
                                             VIRT_FS_MEMORY_TAG);

    if (context->VirtQueues == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_POWER, "Failed to allocate queues");

        status = STATUS_INSUFFICIENT_RESOURCES;
    }

    if (NT_SUCCESS(status))
    {
        context->VirtQueueLocks = ExAllocatePoolUninitialized(NonPagedPool,
                                                              context->NumQueues * sizeof(WDFSPINLOCK),
                                                              VIRT_FS_MEMORY_TAG);
    }

    if (context->VirtQueueLocks != NULL)
    {
        WDF_OBJECT_ATTRIBUTES attributes;
        WDFSPINLOCK *lock;
        ULONG i;

        for (i = 0; i < context->NumQueues; i++)
        {
            lock = &context->VirtQueueLocks[i];

            WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
            attributes.ParentObject = Device;

            status = WdfSpinLockCreate(&attributes, lock);
            if (!NT_SUCCESS(status))
            {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_POWER, "WdfSpinLockCreate failed");
                break;
            }
        }
    }
    else
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_POWER, "Failed to allocate queue locks");

        status = STATUS_INSUFFICIENT_RESOURCES;
    }

    if (context->UseIndirect && NT_SUCCESS(status))
    {
        if (VirtFsAllocIndirectArea(context) == FALSE)
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_POWER, "Failed to allocate indirect area");
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "<-- %!FUNC! Status: %!STATUS!", status);

    return status;
}

NTSTATUS VirtFsEvtDeviceReleaseHardware(IN WDFDEVICE Device, IN WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT context = GetDeviceContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "--> %!FUNC!");

    PAGED_CODE();

    VirtIOWdfShutdown(&context->VDevice);

    if (context->UseIndirect && context->IndirectVA != NULL)
    {
        VirtIOWdfDeviceFreeDmaMemory(&context->VDevice.VIODevice, context->IndirectVA);
        context->IndirectVA = NULL;
    }

    if (context->VirtQueues != NULL)
    {
        ExFreePoolWithTag(context->VirtQueues, VIRT_FS_MEMORY_TAG);
        context->VirtQueues = NULL;
    }

    if (context->VirtQueueLocks != NULL)
    {
        ExFreePoolWithTag(context->VirtQueueLocks, VIRT_FS_MEMORY_TAG);
        context->VirtQueueLocks = NULL;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "<-- %!FUNC!");

    return STATUS_SUCCESS;
}

NTSTATUS VirtFsEvtDeviceD0Entry(IN WDFDEVICE Device, IN WDF_POWER_DEVICE_STATE PreviousState)
{
    NTSTATUS status = STATUS_SUCCESS;
    PDEVICE_CONTEXT context = GetDeviceContext(Device);
    VIRTIO_WDF_QUEUE_PARAM params[VQ_TYPE_MAX];

    UNREFERENCED_PARAMETER(PreviousState);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "--> %!FUNC! Device: %p", Device);

    PAGED_CODE();

    params[VQ_TYPE_HIPRIO].Interrupt = context->WdfInterrupt[VQ_TYPE_HIPRIO];
    params[VQ_TYPE_REQUEST].Interrupt = context->WdfInterrupt[VQ_TYPE_REQUEST];

    status = VirtIOWdfInitQueues(&context->VDevice, context->NumQueues, context->VirtQueues, params);

    if (NT_SUCCESS(status) && VirtIOWdfDeviceDmbActive(&context->VDevice))
    {
        // Each transfer is a single contiguous bounce in the DMB, so post it
        // as one descriptor rather than one per page: without indirect
        // descriptors a large request would not fit the ring otherwise.
        context->SplitToPages = FALSE;
    }

    if (NT_SUCCESS(status))
    {
        // set limit number of SG elements to exact queue size
        ULONG queue_size = virtio_get_queue_size(context->VirtQueues[0]);
        queue_size = min(queue_size, VIRT_FS_MAX_QUEUE_SIZE);
        context->QueueSize = virtio_get_queue_size(context->VirtQueues[0]);
        TraceEvents(TRACE_LEVEL_INFORMATION,
                    DBG_POWER,
                    "%s: queue size %d, max usable size %d",
                    __FUNCTION__,
                    queue_size,
                    context->QueueSize);
        VirtIOWdfSetDriverOK(&context->VDevice);
    }
    else
    {
        VirtIOWdfSetDriverFailed(&context->VDevice);
        TraceEvents(TRACE_LEVEL_ERROR, DBG_POWER, "VirtIOWdfInitQueues failed with %x", status);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "<-- %!FUNC!");

    return status;
}

NTSTATUS VirtFsEvtDeviceD0Exit(IN WDFDEVICE Device, IN WDF_POWER_DEVICE_STATE TargetState)
{
    PDEVICE_CONTEXT context = GetDeviceContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "--> %!FUNC! Device: %p", Device);

    PAGED_CODE();

    VirtIOWdfDestroyQueues(&context->VDevice);
#if VIRT_FS_DMAR
    // The DMB outlives D0Exit, so the transfers of the requests in flight
    // must be released here or their runs stay allocated.
    VirtFsDropRequests(context);
#endif

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "<-- %!FUNC!");

    return STATUS_SUCCESS;
}
