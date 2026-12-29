/*
 * This file contains balloon driver routines
 *
 * Copyright (c) 2009-2017  Red Hat, Inc.
 *
 * Author(s):
 *  Vadim Rozenfeld <vrozenfe@redhat.com>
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
#include "balloon.tmh"
#endif

NTSTATUS
BalloonInit(IN WDFOBJECT WdfDevice)
{
    NTSTATUS status = STATUS_SUCCESS;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    u64 u64HostFeatures;
    u64 u64GuestFeatures = 0;
    bool notify_stat_queue = false;
    VIRTIO_WDF_QUEUE_PARAM params[3];
    PVIOQUEUE vqs[3];
    ULONG nvqs;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> BalloonInit\n");

    WdfObjectAcquireLock(WdfDevice);

#ifdef USE_BALLOON_SERVICE
    NT_ASSERT(devCtx->PendingWriteRequest == NULL);
    devCtx->HandleWriteRequest = FALSE;
    if (devCtx->StatsInvalidateOnReturn)
    {
        // The queue is rebuilt with the same MemStats: honour a pending
        // "stats unavailable" instead of re-sending stale values.
        RtlFillMemory(devCtx->MemStats, sizeof(BALLOON_STAT) * VIRTIO_BALLOON_S_NR, -1);
        devCtx->StatsInvalidateOnReturn = FALSE;
    }
#endif

    // inflate
    params[0].Interrupt = devCtx->WdfInterrupt;

    // deflate
    params[1].Interrupt = devCtx->WdfInterrupt;

    // stats
    params[2].Interrupt = devCtx->WdfInterrupt;

    u64HostFeatures = VirtIOWdfGetDeviceFeatures(&devCtx->VDevice);

    if (virtio_is_feature_enabled(u64HostFeatures, VIRTIO_BALLOON_F_STATS_VQ))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "Enable stats feature.\n");

        virtio_feature_enable(u64GuestFeatures, VIRTIO_BALLOON_F_STATS_VQ);
        nvqs = 3;
    }
    else
    {
        nvqs = 2;
    }

    status = VirtIOWdfSetDriverFeatures(&devCtx->VDevice, u64GuestFeatures, 0);
    if (NT_SUCCESS(status))
    {
        // initialize 2 or 3 queues
        status = VirtIOWdfInitQueues(&devCtx->VDevice, nvqs, vqs, params);
        if (NT_SUCCESS(status))
        {
            devCtx->InfVirtQueue = vqs[0];
            devCtx->DefVirtQueue = vqs[1];

            if (nvqs == 3)
            {
                VIO_SG sg;

                devCtx->StatVirtQueue = vqs[2];

                sg.physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->MemStats);
                sg.length = sizeof(BALLOON_STAT) * VIRTIO_BALLOON_S_NR;

                if (virtqueue_add_buf(devCtx->StatVirtQueue, &sg, 1, 0, devCtx, NULL, 0) >= 0)
                {
                    notify_stat_queue = true;
                }
                else
                {
                    TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "Failed to add buffer to stats queue.\n");
                }
            }
            VirtIOWdfSetDriverOK(&devCtx->VDevice);
        }
        else
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VirtIOWdfInitQueues failed with %x\n", status);
            VirtIOWdfSetDriverFailed(&devCtx->VDevice);
        }
    }
    else
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VirtIOWdfSetDriverFeatures failed with %x\n", status);
        VirtIOWdfSetDriverFailed(&devCtx->VDevice);
    }

    // notify the stat queue only after the virtual device has been fully initialized
    if (notify_stat_queue)
    {
        virtqueue_kick(devCtx->StatVirtQueue);
    }

    WdfObjectReleaseLock(WdfDevice);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- BalloonInit\n");
    return status;
}

/*
 * The virtio spec (5.5.6) defines the inflate and deflate buffers as arrays
 * of 32-bit PFNs (guest physical address >> 12), while PFN_NUMBER is 64 bits
 * wide on 64-bit Windows. Convert the MDL's PFN array into the device format.
 */
C_ASSERT(PAGE_SIZE == (1 << VIRTIO_BALLOON_PFN_SHIFT));

static VOID BalloonCopyPfns(IN PDEVICE_CONTEXT ctx, IN PMDL pPageMdl)
{
    PPFN_NUMBER pfns = MmGetMdlPfnArray(pPageMdl);
    ULONG i;

    for (i = 0; i < ctx->num_pfns; i++)
    {
        ASSERT(pfns[i] <= MAXULONG);
        ctx->pfns_table[i] = (ULONG)pfns[i];
    }
}

/*
 * Takes the pending inflate or deflate request from its queue if the host has completed it.
 */
VOID BalloonReapRequest(IN PDEVICE_CONTEXT devCtx)
{
    unsigned int len;

    WdfSpinLockAcquire(devCtx->InfDefQueueLock);
    if (devCtx->PendingQueue && virtqueue_get_buf(devCtx->PendingQueue, &len))
    {
        devCtx->PendingQueue = NULL;
        KeSetEvent(&devCtx->HostAckEvent, EVENT_INCREMENT, FALSE);
    }
    WdfSpinLockRelease(devCtx->InfDefQueueLock);
}

/*
 * Waits up to one second until the host has completed the pending request.
 *
 * The host may read pfns_table and discard the pages listed there until the
 * request is completed. Before that, the table can't be used for another
 * request and the pages of the balloon can't be returned to the system.
 */
NTSTATUS
BalloonWaitForHost(IN PDEVICE_CONTEXT devCtx)
{
    LARGE_INTEGER timeout = {0};
    NTSTATUS status;

    if (!devCtx->PendingQueue)
    {
        return STATUS_SUCCESS;
    }

    timeout.QuadPart = Int32x32To64(1000, -10000);
    status = KeWaitForSingleObject(&devCtx->HostAckEvent, Executive, KernelMode, FALSE, &timeout);

    /* Check the queue as well, in case the interrupt was not delivered. */
    BalloonReapRequest(devCtx);

    if (devCtx->PendingQueue)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_HW_ACCESS, "<--> TimeOut\n");
        return STATUS_TIMEOUT;
    }

    if (status == STATUS_TIMEOUT)
    {
        /* There was no interrupt to wake up the thread for the rest of the operation. */
        KeSetEvent(&devCtx->WakeUpThread, IO_NO_INCREMENT, FALSE);
    }

    return STATUS_SUCCESS;
}

/*
 * Returns the pages of one list entry to the system and frees the entry.
 */
static VOID BalloonReleaseEntry(IN PDEVICE_CONTEXT ctx, IN PPAGE_LIST_ENTRY pPageListEntry)
{
    ctx->num_pages -= MmGetMdlByteCount(pPageListEntry->PageMdl) / PAGE_SIZE;
    MmFreePagesFromMdl(pPageListEntry->PageMdl);
    ExFreePool(pPageListEntry->PageMdl);
    ExFreeToNPagedLookasideList(&ctx->LookAsideList, pPageListEntry);
}

NTSTATUS
BalloonFill(IN WDFOBJECT WdfDevice, IN size_t num)
{
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    PDEVICE_CONTEXT ctx = GetDeviceContext(WdfDevice);
    PHYSICAL_ADDRESS LowAddress;
    PHYSICAL_ADDRESS HighAddress;
    PHYSICAL_ADDRESS SkipBytes;
    PPAGE_LIST_ENTRY pNewPageListEntry;
    PMDL pPageMdl;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_HW_ACCESS, "--> %s\n", __FUNCTION__);

    ctx->num_pfns = 0;

#ifndef BALLOON_INFLATE_IGNORE_LOWMEM
    if (IsLowMemory(WdfDevice))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_HW_ACCESS, "Low memory. Allocated pages: %d\n", ctx->num_pages);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
#endif // !BALLOON_INFLATE_IGNORE_LOWMEM

    num = min(num, PAGE_SIZE / sizeof(ctx->pfns_table[0]));
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_HW_ACCESS, "Inflate balloon with %d pages.\n", num);

    LowAddress.QuadPart = 0;
    // Only pages whose PFN fits in 32 bits can be reported to the device.
    HighAddress.QuadPart = ((ULONGLONG)MAXULONG << VIRTIO_BALLOON_PFN_SHIFT) | (PAGE_SIZE - 1);
    SkipBytes.QuadPart = 0;

    pPageMdl = MmAllocatePagesForMdlEx(LowAddress,
                                       HighAddress,
                                       SkipBytes,
                                       num * PAGE_SIZE,
                                       MmNonCached,
                                       MM_DONT_ZERO_ALLOCATION);

    if (pPageMdl == NULL)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_HW_ACCESS, "Failed to allocate pages.\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (MmGetMdlByteCount(pPageMdl) != (num * PAGE_SIZE))
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_HW_ACCESS,
                    "Not all requested memory was allocated (%d/%d).\n",
                    MmGetMdlByteCount(pPageMdl),
                    num * PAGE_SIZE);
        MmFreePagesFromMdl(pPageMdl);
        ExFreePool(pPageMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pNewPageListEntry = (PPAGE_LIST_ENTRY)ExAllocateFromNPagedLookasideList(&ctx->LookAsideList);

    if (pNewPageListEntry == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "Failed to allocate list entry.\n");
        MmFreePagesFromMdl(pPageMdl);
        ExFreePool(pPageMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pNewPageListEntry->PageMdl = pPageMdl;
    PushEntryList(&ctx->PageListHead, &(pNewPageListEntry->SingleListEntry));

    ctx->num_pfns = (ULONG)num;
    ctx->num_pages += ctx->num_pfns;

    BalloonCopyPfns(ctx, pPageMdl);

    status = BalloonTellHost(WdfDevice, ctx->InfVirtQueue);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_HW_ACCESS, "<-- %s\n", __FUNCTION__);
    return status;
}

NTSTATUS
BalloonLeak(IN WDFOBJECT WdfDevice, IN size_t num)
{
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    PDEVICE_CONTEXT ctx = GetDeviceContext(WdfDevice);
    PPAGE_LIST_ENTRY pPageListEntry;
    PMDL pPageMdl;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_HW_ACCESS, "--> %s\n", __FUNCTION__);

    pPageListEntry = (PPAGE_LIST_ENTRY)PopEntryList(&ctx->PageListHead);
    if (pPageListEntry == NULL)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_HW_ACCESS, "No list entries.\n");
        return STATUS_NOT_FOUND;
    }

    pPageMdl = pPageListEntry->PageMdl;

    num = MmGetMdlByteCount(pPageMdl) / PAGE_SIZE;
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_HW_ACCESS, "Deflate balloon with %d pages.\n", num);

    ctx->num_pfns = (ULONG)num;

    BalloonCopyPfns(ctx, pPageMdl);

    BalloonReleaseEntry(ctx, pPageListEntry);

    status = BalloonTellHost(WdfDevice, ctx->DefVirtQueue);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_HW_ACCESS, "<-- %s\n", __FUNCTION__);

    return status;
}

NTSTATUS
BalloonTellHost(IN WDFOBJECT WdfDevice, IN PVIOQUEUE vq)
{
    VIO_SG sg;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    bool do_notify;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_HW_ACCESS, "--> %s\n", __FUNCTION__);
    if (devCtx->SurpriseRemoval)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_HW_ACCESS, "<-- %s Skipped\n", __FUNCTION__);
        return STATUS_NO_SUCH_DEVICE;
    }

    sg.physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->pfns_table);
    sg.length = sizeof(devCtx->pfns_table[0]) * devCtx->num_pfns;

    WdfSpinLockAcquire(devCtx->InfDefQueueLock);
    if (virtqueue_add_buf(vq, &sg, 1, 0, devCtx, NULL, 0) < 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "<-> %s :: Cannot add buffer\n", __FUNCTION__);
        WdfSpinLockRelease(devCtx->InfDefQueueLock);
        return STATUS_NO_MORE_ENTRIES;
    }
    devCtx->PendingQueue = vq;
    KeClearEvent(&devCtx->HostAckEvent);
    do_notify = virtqueue_kick_prepare(vq);
    WdfSpinLockRelease(devCtx->InfDefQueueLock);

    if (do_notify)
    {
        virtqueue_notify(vq);
    }

    return BalloonWaitForHost(devCtx);
}

/*
 * Returns the remaining pages of the balloon to the system without telling the
 * host. The device must be reset or gone, so that the host does not own a request.
 */
VOID BalloonFreePages(IN PDEVICE_CONTEXT ctx)
{
    PPAGE_LIST_ENTRY pPageListEntry;

    while ((pPageListEntry = (PPAGE_LIST_ENTRY)PopEntryList(&ctx->PageListHead)) != NULL)
    {
        BalloonReleaseEntry(ctx, pPageListEntry);
    }
}

VOID BalloonTerm(IN WDFOBJECT WdfDevice)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> BalloonTerm\n");

    WdfObjectAcquireLock(WdfDevice);

    VirtIOWdfDestroyQueues(&devCtx->VDevice);
    devCtx->StatVirtQueue = NULL;
    /*
     * The device was reset, so the host does not own the last request any more. If this was an inflate request that
     * the host has not processed, its pages stay in the balloon, but the host has not reclaimed them.
     */
    devCtx->PendingQueue = NULL;

    WdfObjectReleaseLock(WdfDevice);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- BalloonTerm\n");
}

VOID BalloonMemStats(IN WDFOBJECT WdfDevice)
{
    VIO_SG sg;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    bool do_notify;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_HW_ACCESS, "--> %s\n", __FUNCTION__);

    sg.physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->MemStats);
    sg.length = sizeof(BALLOON_STAT) * VIRTIO_BALLOON_S_NR;

    WdfSpinLockAcquire(devCtx->StatQueueLock);
    if (virtqueue_add_buf(devCtx->StatVirtQueue, &sg, 1, 0, devCtx, NULL, 0) < 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "<-> %s :: Cannot add buffer\n", __FUNCTION__);
    }
    do_notify = virtqueue_kick_prepare(devCtx->StatVirtQueue);
    WdfSpinLockRelease(devCtx->StatQueueLock);

    if (do_notify)
    {
        virtqueue_notify(devCtx->StatVirtQueue);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_HW_ACCESS, "<-- %s\n", __FUNCTION__);
}
