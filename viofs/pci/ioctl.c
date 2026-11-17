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
#include "ioctl.tmh"

#define DIV_ROUND_UP(n, d) (((n) + (d)-1) / (d))

EVT_WDF_REQUEST_CANCEL VirtFsEvtRequestCancel;

static inline int GetVirtQueueIndex(IN PDEVICE_CONTEXT Context, IN BOOLEAN HighPrio)
{
    int index = HighPrio ? VQ_TYPE_HIPRIO : VQ_TYPE_REQUEST;

    UNREFERENCED_PARAMETER(Context);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "VirtQueueIndex: %d", index);

    return index;
}

#if !VIRT_FS_DMAR
static SIZE_T GetRequiredScatterGatherSize(IN PVIRTIO_FS_REQUEST Request)
{
    SIZE_T n;

    n = DIV_ROUND_UP(Request->InputBufferLength, PAGE_SIZE) + DIV_ROUND_UP(Request->OutputBufferLength, PAGE_SIZE);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Required SG Size: %Iu", n);

    return n;
}

static PMDL VirtFsAllocatePages(IN SIZE_T TotalBytes)
{
    PHYSICAL_ADDRESS low_addr;
    PHYSICAL_ADDRESS high_addr;
    PHYSICAL_ADDRESS skip_bytes;

    low_addr.QuadPart = 0;
    high_addr.QuadPart = -1;
    skip_bytes.QuadPart = 0;

    return MmAllocatePagesForMdlEx(low_addr,
                                   high_addr,
                                   skip_bytes,
                                   TotalBytes,
                                   MmNonCached,
                                   MM_DONT_ZERO_ALLOCATION | MM_ALLOCATE_FULLY_REQUIRED);
}

static int FillScatterGatherFromMdl(OUT struct scatterlist sg[], IN PMDL Mdl, IN size_t Length)
{
    PPFN_NUMBER pfn;
    ULONG total_pages;
    ULONG len;
    ULONG j;
    int i = 0;

    while (Mdl != NULL)
    {
        total_pages = MmGetMdlByteCount(Mdl) / PAGE_SIZE;
        pfn = MmGetMdlPfnArray(Mdl);
        for (j = 0; j < total_pages; j++)
        {
            len = (ULONG)(min(Length, PAGE_SIZE));
            Length -= len;
            sg[i].physAddr.QuadPart = (ULONGLONG)pfn[j] << PAGE_SHIFT;
            sg[i].length = len;
            i += 1;
        }
        Mdl = Mdl->Next;
    }

    return i;
}

static NTSTATUS VirtFsEnqueueRequest(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request, IN BOOLEAN HighPrio)
{
    WDFSPINLOCK vq_lock;
    struct virtqueue *vq;
    struct scatterlist *sg;
    size_t sg_size;
    int vq_index;
    int ret;
    int out_num, in_num;
    void *indirect_va = NULL;
    ULONGLONG indirect_pa = 0;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "--> %!FUNC!");

    vq_index = GetVirtQueueIndex(Context, HighPrio);
    vq = Context->VirtQueues[vq_index];
    vq_lock = Context->VirtQueueLocks[vq_index];

    sg_size = GetRequiredScatterGatherSize(Request);
    sg = ExAllocatePoolUninitialized(NonPagedPool, sg_size * sizeof(struct scatterlist), VIRT_FS_MEMORY_TAG);

    if (sg == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Failed to allocate a %Iu items scatter-gatter list", sg_size);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    out_num = FillScatterGatherFromMdl(sg, Request->InputBuffer, Request->InputBufferLength);
    in_num = FillScatterGatherFromMdl(sg + out_num, Request->OutputBuffer, Request->OutputBufferLength);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Push %p Request: %p", Request, Request->Request);

    WdfSpinLockAcquire(Context->RequestsLock);
    PushEntryList(&Context->RequestsList, &Request->ListEntry);
    WdfSpinLockRelease(Context->RequestsLock);

    if (2 < sg_size && sg_size <= VIRT_FS_INDIRECT_AREA_CAPACITY && Context->UseIndirect && !HighPrio)
    {
        indirect_va = Context->IndirectVA;
        indirect_pa = (ULONGLONG)Context->IndirectPA.QuadPart;
    }

    WdfSpinLockAcquire(vq_lock);
    ret = virtqueue_add_buf(vq, sg, out_num, in_num, Request, indirect_va, indirect_pa);
    if (ret < 0)
    {
        WdfSpinLockRelease(vq_lock);

        VirtFsDequeueRequest(Context, Request);

        ExFreePoolWithTag(sg, VIRT_FS_MEMORY_TAG);

        return STATUS_UNSUCCESSFUL;
    }

    WdfSpinLockRelease(vq_lock);
    ExFreePoolWithTag(sg, VIRT_FS_MEMORY_TAG);

    virtqueue_kick(vq);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "<-- %!FUNC!");

    return STATUS_SUCCESS;
}
#else

// DMB holders. A request counts in DmbHolders from just before its Tx mapping
// starts until both its transfers are released, so the count covers every
// request that may hold DMB space, whether the device has it yet or not. A
// request that finds the DMB full waits on DmbWaitList while the count is
// nonzero, because a holder's release frees space, and fails only when it is
// zero, because then nothing will. Every release that may let a waiter fit
// resubmits the waiters.
static VOID VirtFsAddHolder(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request)
{
    WdfSpinLockAcquire(Context->RequestsLock);
    if (!Request->DmbHolder)
    {
        Request->DmbHolder = TRUE;
        Context->DmbHolders++;
    }
    WdfSpinLockRelease(Context->RequestsLock);
}

// Returns TRUE when the caller must resubmit the waiters. A Transient release
// gives back space the request took in its current attempt, which it then
// retries or waits for itself; that space was taken after the waiters last
// failed to fit, so it wakes them only when it leaves no holder, and a waiter
// may fail. Waking them for each such release would hand the space back and
// forth between a woken waiter and itself.
static BOOLEAN VirtFsDropHolder(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request, IN BOOLEAN Transient)
{
    BOOLEAN wake = FALSE;

    WdfSpinLockAcquire(Context->RequestsLock);
    if (Request->DmbHolder)
    {
        Request->DmbHolder = FALSE;
        Context->DmbHolders--;
        wake = !Transient || Context->DmbHolders == 0;
    }
    WdfSpinLockRelease(Context->RequestsLock);
    return wake;
}

// Releases the transfers Request still holds. Returns TRUE when the caller
// must resubmit the waiters.
BOOLEAN VirtFsReleaseTransfers(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request)
{
    if (Request->H2D_Params.transaction)
    {
        VirtIOWdfDeviceDmaTxComplete(&Context->VDevice.VIODevice, Request->H2D_Params.transaction);
        Request->H2D_Params.transaction = NULL;
    }
    if (Request->D2H_Params.transaction)
    {
        VirtIOWdfDeviceDmaRxComplete(&Context->VDevice.VIODevice, Request->D2H_Params.transaction, 0);
        Request->D2H_Params.transaction = NULL;
    }
    return VirtFsDropHolder(Context, Request, FALSE);
}

// Cancellation during submission. A request is submitting from the moment it
// goes on RequestsList or VirtFsResubmitDmbWaiters takes it off DmbWaitList,
// until it is posted to the ring, waits on DmbWaitList again or fails; only
// in that window does the submission read the buffers of its WDF request.
// While Submitting is set, EvtRequestCancel and a queue purge only set
// CancelDeferred and leave Request alone, and the submitting path ends the
// window by failing the request instead of posting or parking it, which
// completes the WDF request with STATUS_CANCELLED. Outside the window they
// clear Request and complete the WDF request themselves, and the path that
// frees the request (the resubmit for a waiter, the DPC for a posted request)
// never touches the WDF request again. Submitting and CancelDeferred are
// protected by RequestsLock; nothing but the submitting path frees a request
// while Submitting is set.
//
// Ends the window of Request and returns TRUE, or returns FALSE when a cancel
// arrived in it; then the caller fails the request. Call with RequestsLock
// held.
static BOOLEAN VirtFsEndSubmit(IN PVIRTIO_FS_REQUEST Request)
{
    if (Request->CancelDeferred)
    {
        return FALSE;
    }
    Request->Submitting = FALSE;
    return TRUE;
}

void FailFsRequest(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request)
{
    // failing FS request that already was queued but not sent
    WDFREQUEST wdfReq;
    WDFREQUEST cancelled = NULL;
    BOOLEAN wake;
    TraceEvents(TRACE_LEVEL_ERROR,
                DBG_IOCTL,
                "%s: in %d, out %d",
                __FUNCTION__,
                Request->H2D_Params.size,
                Request->D2H_Params.size);
    wake = VirtFsReleaseTransfers(Context, Request);

    WdfSpinLockAcquire(Context->RequestsLock);
    if (!VirtFsEndSubmit(Request))
    {
        cancelled = Request->Request;
        Request->Request = NULL;
        Request->CancelDeferred = FALSE;
        Request->Submitting = FALSE;
    }
    WdfSpinLockRelease(Context->RequestsLock);

    VirtFsDequeueRequest(Context, Request);
    wdfReq = Request->Request;

    if (cancelled)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "%s: completing cancelled %p", __FUNCTION__, cancelled);
        WdfRequestComplete(cancelled, STATUS_CANCELLED);
    }
    else if (wdfReq)
    {
        NTSTATUS status = STATUS_UNSUCCESSFUL;
        if (Request->Cancellable)
        {
            status = WdfRequestUnmarkCancelable(wdfReq);
            if (status != STATUS_CANCELLED)
            {
                status = STATUS_UNSUCCESSFUL;
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "%s: completing %p with %X", __FUNCTION__, wdfReq, status);
                WdfRequestComplete(wdfReq, status);
            }
            else
            {
                // cancellation flow already started and will complete the WDF request
            }
        }
        else
        {
            if (WdfRequestIsCanceled(wdfReq))
            {
                status = STATUS_CANCELLED;
            }
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "%s: completing %p with %X", __FUNCTION__, wdfReq, status);
            WdfRequestComplete(wdfReq, status);
        }
    }
    FreeVirtFsRequest(Request);

    if (wake)
    {
        VirtFsResubmitDmbWaiters(Context);
    }
}

static BOOLEAN VirtioFsTxTransactionCallback(PVIRTIO_DMA_TRANSACTION_PARAMS Params);

// Starts the Tx mapping of Request, counted as a DMB holder. When this fails
// the callback did not run, nothing is mapped and the request holds no space.
// On success the request may already be complete and freed.
static NTSTATUS VirtFsStartTx(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request)
{
    NTSTATUS status;

    VirtFsAddHolder(Context, Request);
    status = VirtIOWdfDeviceDmaTxAsyncEx(&Context->VDevice.VIODevice,
                                         &Request->H2D_Params,
                                         VirtioFsTxTransactionCallback);
    if (!NT_SUCCESS(status) && VirtFsDropHolder(Context, Request, TRUE))
    {
        VirtFsResubmitDmbWaiters(Context);
    }
    return status;
}

// Called when a request that holds no space found the DMB full: wait while
// there is a holder, otherwise try once more and fail the request if it still
// does not fit.
static VOID VirtFsDmbFull(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request)
{
    for (;;)
    {
        BOOLEAN parked = FALSE;
        BOOLEAN cancelled;
        NTSTATUS status;

        WdfSpinLockAcquire(Context->RequestsLock);
        cancelled = Request->CancelDeferred;
        if (Context->DmbHolders > 0 && VirtFsEndSubmit(Request))
        {
            Request->DmbRetried = FALSE;
            if (Request->DmbWoken)
            {
                InsertHeadList(&Context->DmbWaitList, &Request->DmbWaitEntry);
            }
            else
            {
                InsertTailList(&Context->DmbWaitList, &Request->DmbWaitEntry);
            }
            Request->DmbWoken = FALSE;
            Context->DmbParks++;
            parked = TRUE;
        }
        WdfSpinLockRelease(Context->RequestsLock);

        if (parked)
        {
            return;
        }
        if (cancelled || Request->DmbRetried)
        {
            FailFsRequest(Context, Request);
            return;
        }
        Request->DmbRetried = TRUE;
        status = VirtFsStartTx(Context, Request);
        if (status != STATUS_DEVICE_BUSY)
        {
            if (!NT_SUCCESS(status))
            {
                FailFsRequest(Context, Request);
            }
            return;
        }
    }
}

// Called after DMB space was freed: submit the waiters again, oldest first,
// until one has to wait again. A call while the waiters are being submitted
// only asks for another round, so the submissions never nest.
VOID VirtFsResubmitDmbWaiters(IN PDEVICE_CONTEXT Context)
{
    WdfSpinLockAcquire(Context->RequestsLock);
    if (Context->DmbDraining)
    {
        Context->DmbWakePending = TRUE;
        WdfSpinLockRelease(Context->RequestsLock);
        return;
    }
    Context->DmbDraining = TRUE;
    while (!IsListEmpty(&Context->DmbWaitList))
    {
        PVIRTIO_FS_REQUEST fs_req = CONTAINING_RECORD(RemoveHeadList(&Context->DmbWaitList),
                                                      VIRTIO_FS_REQUEST,
                                                      DmbWaitEntry);
        BOOLEAN cancelled = (fs_req->Request == NULL);
        ULONG parks = Context->DmbParks;
        NTSTATUS status;

        Context->DmbWakePending = FALSE;
        fs_req->DmbWoken = TRUE;
        fs_req->Submitting = !cancelled;
        WdfSpinLockRelease(Context->RequestsLock);

        if (cancelled)
        {
            FailFsRequest(Context, fs_req);
        }
        else
        {
            status = VirtFsStartTx(Context, fs_req);
            if (status == STATUS_DEVICE_BUSY)
            {
                VirtFsDmbFull(Context, fs_req);
            }
            else if (!NT_SUCCESS(status))
            {
                FailFsRequest(Context, fs_req);
            }
        }

        WdfSpinLockAcquire(Context->RequestsLock);
        // A request went back on the list, so the DMB is full again. Space
        // freed since then has asked for another round.
        if (Context->DmbParks != parks && !Context->DmbWakePending)
        {
            break;
        }
    }
    Context->DmbDraining = FALSE;
    WdfSpinLockRelease(Context->RequestsLock);
}

// Called from D0Exit once the device is reset, so it reaches none of the
// transfers any more. EvtIoStop has requeued every WDF request the driver
// still owned, and a cancelled or purged one is complete, so the requests on
// RequestsList, posted or waiting, belong to nothing but the driver: release
// their transfers and free them without touching their WDF requests. A
// requeued WDF request comes back as a new request after D0Entry.
VOID VirtFsDropRequests(IN PDEVICE_CONTEXT Context)
{
    SINGLE_LIST_ENTRY list;
    PSINGLE_LIST_ENTRY entry;

    WdfSpinLockAcquire(Context->RequestsLock);
    list = Context->RequestsList;
    Context->RequestsList.Next = NULL;
    InitializeListHead(&Context->DmbWaitList);
    WdfSpinLockRelease(Context->RequestsLock);

    while ((entry = PopEntryList(&list)) != NULL)
    {
        PVIRTIO_FS_REQUEST fs_req = CONTAINING_RECORD(entry, VIRTIO_FS_REQUEST, ListEntry);

        // Nothing is left to resubmit.
        (VOID) VirtFsReleaseTransfers(Context, fs_req);
        FreeVirtFsRequest(fs_req);
    }
    NT_ASSERT(Context->DmbHolders == 0);
}

static FORCEINLINE ULONG FragmentSize(PHYSICAL_ADDRESS Addr, ULONG Length, BOOLEAN DoSplit)
{
    if (!DoSplit)
    {
        return Length;
    }
    ULONG offset = Addr.LowPart & (PAGE_SIZE - 1);
    return min(PAGE_SIZE - offset, Length);
}

// optionally split SG elements to fragments <= PAGE_SIZE and inside the same page
// see SplitToPages in device context
// DestSG = NULL for dry run (just calculate)
static ULONG PopulateSG(struct VirtIOBufferDescriptor *DestSG, PSCATTER_GATHER_LIST SrcSG, BOOLEAN DoSplit)
{
    ULONG i, n = 0;
    for (i = 0; i < SrcSG->NumberOfElements; ++i)
    {
        PHYSICAL_ADDRESS pa = SrcSG->Elements[i].Address;
        ULONG len = SrcSG->Elements[i].Length;
        while (len)
        {
            ULONG current;
            current = FragmentSize(pa, len, DoSplit);
            if (DestSG)
            {
                DestSG[n].physAddr = pa;
                DestSG[n].length = current;
            }
            n++;
            if (current < len)
            {
                len -= current;
                pa.QuadPart += current;
            }
            else
            {
                len = 0;
            }
        }
    }
    return n;
}

static ULONG CalculateFragments(PSCATTER_GATHER_LIST SGList, BOOLEAN DoSplit)
{
    return PopulateSG(NULL, SGList, DoSplit);
}

static BOOLEAN VirtioFsRxTransactionCallback(PVIRTIO_DMA_TRANSACTION_PARAMS Params)
{
    PDEVICE_CONTEXT context = Params->param1;
    PVIRTIO_FS_REQUEST fs_req = Params->param2;
    void *indirect_va = NULL;
    ULONGLONG indirect_pa = 0;
    ULONG sgNum, sgNumIn, sgNumOut;

    // save actual RX DMA data
    fs_req->D2H_Params.sgList = Params->sgList;
    fs_req->D2H_Params.transaction = Params->transaction;

    sgNumIn = CalculateFragments(fs_req->H2D_Params.sgList, context->SplitToPages);
    sgNumOut = CalculateFragments(fs_req->D2H_Params.sgList, context->SplitToPages);
    sgNum = sgNumIn + sgNumOut;
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "--> %s: %d + %d fragments", __FUNCTION__, sgNumIn, sgNumOut);
    if (sgNum > VIRT_FS_MAX_QUEUE_SIZE)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "--> %s: SG SIZE %d is too large", __FUNCTION__, sgNum);
        FailFsRequest(context, fs_req);
        return TRUE;
    }
#if 0
    if (sgNum > context->QueueSize) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "--> %s: SG SIZE %d is too large", __FUNCTION__, sgNum);
        FailFsRequest(context, fs_req);
        return TRUE;
    }
#endif
    fs_req->Use_Indirect = fs_req->Use_Indirect && 2 < sgNum && sgNum <= VIRT_FS_INDIRECT_AREA_CAPACITY;
    if (fs_req->Use_Indirect)
    {
        indirect_va = context->IndirectVA;
        indirect_pa = (ULONGLONG)context->IndirectPA.QuadPart;
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "%s: using indirect transfer", __FUNCTION__);
    }
    // populate fs_req->SGTable with SG elements
    sgNumIn = PopulateSG(fs_req->SGTable, fs_req->H2D_Params.sgList, context->SplitToPages);
    sgNumOut = PopulateSG(fs_req->SGTable + sgNumIn, fs_req->D2H_Params.sgList, context->SplitToPages);
    // The submission reads no buffer of the WDF request from here on, so a
    // cancel may find the request posted.
    WdfSpinLockAcquire(context->RequestsLock);
    BOOLEAN posting = VirtFsEndSubmit(fs_req);
    WdfSpinLockRelease(context->RequestsLock);
    if (!posting)
    {
        FailFsRequest(context, fs_req);
        return TRUE;
    }
    // push buffers to virtqueue. Once it is added, the DPC may complete and
    // free fs_req.
    struct virtqueue *vq = fs_req->VQ;
    WDFSPINLOCK vq_lock = fs_req->VQ_Lock;
    WdfSpinLockAcquire(vq_lock);
    int ret = virtqueue_add_buf(vq, fs_req->SGTable, sgNumIn, sgNumOut, fs_req, indirect_va, indirect_pa);
    WdfSpinLockRelease(vq_lock);
    if (ret < 0)
    {
        FailFsRequest(context, fs_req);
    }
    else
    {
        virtqueue_kick(vq);
    }
    return TRUE;
}

static BOOLEAN VirtioFsTxTransactionCallback(PVIRTIO_DMA_TRANSACTION_PARAMS Params)
{
    PDEVICE_CONTEXT context = Params->param1;
    PVIRTIO_FS_REQUEST fs_req = Params->param2;

    // save actual TX DMA data
    fs_req->H2D_Params.sgList = Params->sgList;
    fs_req->H2D_Params.transaction = Params->transaction;

    NTSTATUS status = VirtIOWdfDeviceDmaRxAsyncEx(&context->VDevice.VIODevice,
                                                  &fs_req->D2H_Params,
                                                  VirtioFsRxTransactionCallback);
    if (!NT_SUCCESS(status))
    {
        if (status == STATUS_DEVICE_BUSY)
        {
            // Give back the Tx bounce while the request waits for space.
            VirtIOWdfDeviceDmaTxComplete(&context->VDevice.VIODevice, fs_req->H2D_Params.transaction);
            fs_req->H2D_Params.transaction = NULL;
            if (VirtFsDropHolder(context, fs_req, TRUE))
            {
                VirtFsResubmitDmbWaiters(context);
            }
            VirtFsDmbFull(context, fs_req);
        }
        else
        {
            FailFsRequest(context, fs_req);
        }
    }
    return TRUE;
}

static NTSTATUS VirtFsEnqueueRequest(IN PDEVICE_CONTEXT Context, IN PVIRTIO_FS_REQUEST Request, IN BOOLEAN HighPrio)
{
    int vq_index;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    NTSTATUS txStatus;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "--> %!FUNC!");

    vq_index = GetVirtQueueIndex(Context, HighPrio);
    Request->VQ = Context->VirtQueues[vq_index];
    Request->VQ_Lock = Context->VirtQueueLocks[vq_index];
    Request->Use_Indirect = Context->UseIndirect && !HighPrio;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Push %p Request: %p", Request, Request->Request);

    // save the request structure in request queue
    Request->DmbHolder = FALSE;
    Request->DmbRetried = FALSE;
    Request->DmbWoken = FALSE;
    Request->CancelDeferred = FALSE;
    WdfSpinLockAcquire(Context->RequestsLock);
    Request->Submitting = TRUE;
    PushEntryList(&Context->RequestsList, &Request->ListEntry);
    WdfSpinLockRelease(Context->RequestsLock);

    if (VirtIOWdfDeviceDmbActive(&Context->VDevice))
    {
        // Each direction is bounced in one piece. The FUSE_INIT reply limits
        // requests to this size, so a larger one never fits.
        size_t limit = VirtIOWdfDeviceDmbMaxMapping(&Context->VDevice);

        if (Request->H2D_Params.size > limit || Request->D2H_Params.size > limit)
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_IOCTL,
                        "Request of %u/%u bytes exceeds the DMB mapping limit",
                        Request->H2D_Params.size,
                        Request->D2H_Params.size);
            return STATUS_INVALID_PARAMETER;
        }
    }

    // initiate TX part of the DMA mapping
    txStatus = VirtFsStartTx(Context, Request);
    if (NT_SUCCESS(txStatus))
    {
        status = STATUS_PENDING;
    }
    else if (txStatus == STATUS_DEVICE_BUSY)
    {
        // VirtFsDmbFull() defers, resubmits or fails the request itself.
        VirtFsDmbFull(Context, Request);
        status = STATUS_PENDING;
    }
    return status;
}
#endif

static VOID HandleGetVolumeName(IN PDEVICE_CONTEXT Context, IN WDFREQUEST Request, IN size_t OutputBufferLength)
{
    NTSTATUS status;
    WCHAR WideTag[MAX_FILE_SYSTEM_NAME + 1];
    ULONG WideTagActualSize;
    BYTE *out_buf;
    char tag[MAX_FILE_SYSTEM_NAME];
    size_t size;

    RtlZeroMemory(WideTag, sizeof(WideTag));

    VirtIOWdfDeviceGet(&Context->VDevice, FIELD_OFFSET(VIRTIO_FS_CONFIG, Tag), &tag, sizeof(tag));

    status = RtlUTF8ToUnicodeN(WideTag, sizeof(WideTag), &WideTagActualSize, tag, sizeof(tag));

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_POWER, "Failed to convert config tag: %!STATUS!", status);
    }
    else
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_POWER, "Config tag: %s Tag: %S", tag, WideTag);
    }

    size = (wcslen(WideTag) + 1) * sizeof(WCHAR);

    if (OutputBufferLength < size)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Insufficient out buffer");
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, size, &out_buf, NULL);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveOutputBuffer failed");
        WdfRequestComplete(Request, status);
        return;
    }

    RtlCopyMemory(out_buf, WideTag, size);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, size);
}

static VOID HandleFuseRead(IN PDEVICE_CONTEXT Context,
                           IN WDFREQUEST Request,
                           IN size_t OutputBufferLength,
                           IN size_t InputBufferLength)
{
    NTSTATUS status;
    PVIRTIO_FS_REQUEST fs_req;
    PVOID in_buf, out_buf;
    BOOLEAN hiprio;

    if (InputBufferLength < sizeof(struct fuse_in_header))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Insufficient in buffer");
        status = STATUS_BUFFER_TOO_SMALL;
        goto complete_wdf_req_no_fs_req;
    }

    if (OutputBufferLength < sizeof(struct fuse_out_for_read))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Insufficient out buffer");
        status = STATUS_BUFFER_TOO_SMALL;
        goto complete_wdf_req_no_fs_req;
    }

    status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, &in_buf, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveInputBuffer failed");
        goto complete_wdf_req_no_fs_req;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, OutputBufferLength, &out_buf, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveOutputBuffer failed");
        goto complete_wdf_req_no_fs_req;
    }

    status = AllocateVirtFSRequest(Context, &fs_req, in_buf);

    if (!NT_SUCCESS(status))
    {
        goto complete_wdf_req_no_fs_req;
    }

    ULONG outHeaderLength = sizeof(((struct fuse_out_for_read *)out_buf)->hdr);

    // The caller's read buffer was probed and locked by VirtFsEvtIoInCallerContext in
    // the requestor's context. Take the buffer and its length from the locked memory
    // object rather than reading hdr.len again from the caller-writable output buffer.
    WDFMEMORY userMem = GetReadRequestContext(Request)->LockedReadBuffer;
    size_t lockedLen = 0;
    if (userMem == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Read buffer was not locked in the caller's context");
        status = STATUS_INVALID_DEVICE_STATE;
        goto complete_wdf_req;
    }
    WdfMemoryGetBuffer(userMem, &lockedLen);
    ULONG originalBufferLen = (ULONG)lockedLen;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "read length %d", originalBufferLen);

    fs_req->Request = Request;
    fs_req->Cancellable = FALSE;

    PMDL firstMdl = IoAllocateMdl(out_buf, outHeaderLength, FALSE, FALSE, NULL);
    if (!firstMdl)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Can't create MDL1");
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto complete_wdf_req;
    }
    PMDL secondMdl = IoAllocateMdl(WdfMemoryGetBuffer(userMem, NULL), originalBufferLen, FALSE, FALSE, NULL);
    if (!secondMdl)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Can't create MDL2");
        IoFreeMdl(firstMdl);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto complete_wdf_req;
    }
    MmBuildMdlForNonPagedPool(firstMdl);
    MmBuildMdlForNonPagedPool(secondMdl);
    firstMdl->Next = secondMdl;
    fs_req->Mdl = firstMdl;

    RtlZeroMemory(&fs_req->H2D_Params, sizeof(fs_req->H2D_Params));
    RtlZeroMemory(&fs_req->D2H_Params, sizeof(fs_req->D2H_Params));

    fs_req->H2D_Params.allocationTag = VIRT_FS_MEMORY_TAG;
    fs_req->H2D_Params.buffer = in_buf;
    fs_req->H2D_Params.size = (ULONG)InputBufferLength;
    fs_req->H2D_Params.param1 = Context;
    fs_req->H2D_Params.param2 = fs_req;

    fs_req->D2H_Params.allocationTag = VIRT_FS_MEMORY_TAG;
    fs_req->D2H_Params.buffer = firstMdl;
    fs_req->D2H_Params.req = (WDFREQUEST)WDF_INVALID_HANDLE;
    fs_req->D2H_Params.size = outHeaderLength + originalBufferLen;
    fs_req->D2H_Params.param1 = Context;
    fs_req->D2H_Params.param2 = fs_req;

    hiprio = FALSE;

    status = VirtFsEnqueueRequest(Context, fs_req, hiprio);
    if (!NT_SUCCESS(status))
    {
        // the request is already on RequestsList; this dequeues, completes and frees it
        FailFsRequest(Context, fs_req);
    }
    return;

complete_wdf_req:
    FreeVirtFsRequest(fs_req);

complete_wdf_req_no_fs_req:
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Complete Request: %p Status: %!STATUS!", Request, status);
    WdfRequestComplete(Request, status);
}

// Runs at PASSIVE_LEVEL in the requestor's thread and process context, before the
// request is placed in a queue. IOCTL_VIRTFS_FUSE_REQUEST_READ carries a raw
// user-mode buffer pointer in fuse_out_for_read.original_pointer, which is only
// valid here; the sequential queue dispatches from the completion DPC in an
// arbitrary context. Probe and lock the buffer here and pass the locked memory
// object to HandleFuseRead through the request context, then queue the request as
// before. All other requests are forwarded to the queue unchanged.
VOID VirtFsEvtIoInCallerContext(IN WDFDEVICE Device, IN WDFREQUEST Request)
{
    NTSTATUS status;
    WDF_REQUEST_PARAMETERS params;
    struct fuse_out_for_read *out_buf;
    PVOID originalBuffer;
    ULONG originalBufferLen;
    WDFMEMORY userMem;
    PVOID in_buf;
    size_t inLen;
    SIZE_T inPages;
    SIZE_T hdrPages;
    SIZE_T readPages;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);

    if (params.Type == WdfRequestTypeDeviceControl &&
        params.Parameters.DeviceIoControl.IoControlCode == IOCTL_VIRTFS_FUSE_REQUEST_READ)
    {
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out_buf), &out_buf, NULL);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveOutputBuffer failed: %!STATUS!", status);
            WdfRequestComplete(Request, status);
            return;
        }

        originalBuffer = (PVOID)(ULONG_PTR)out_buf->original_pointer;
        originalBufferLen = out_buf->hdr.len;

        // hdr.len and original_pointer are supplied by the caller. Reject a NULL or empty
        // buffer, and a request whose pages (input buffer, reply header and read buffer)
        // exceed VIRT_FS_MAX_QUEUE_SIZE, which the Rx DMA transaction callback otherwise
        // rejects only after the buffer has been locked.
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(struct fuse_in_header), &in_buf, &inLen);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveInputBuffer failed: %!STATUS!", status);
            WdfRequestComplete(Request, status);
            return;
        }
        inPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(in_buf, inLen);
        hdrPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(out_buf, sizeof(out_buf->hdr));
        readPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(originalBuffer, originalBufferLen);
        if (originalBuffer == NULL || originalBufferLen == 0 || inPages + hdrPages + readPages > VIRT_FS_MAX_QUEUE_SIZE)
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Invalid zero-copy read buffer");
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }

        status = WdfRequestProbeAndLockUserBufferForWrite(Request, originalBuffer, originalBufferLen, &userMem);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_IOCTL,
                        "WdfRequestProbeAndLockUserBufferForWrite failed: %!STATUS!",
                        status);
            WdfRequestComplete(Request, status);
            return;
        }

        // The memory object is a child of the request; the framework releases it when the
        // request completes, including on cancellation or queue purge.
        GetReadRequestContext(Request)->LockedReadBuffer = userMem;
    }

    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfDeviceEnqueueRequest failed: %!STATUS!", status);
        WdfRequestComplete(Request, status);
    }
}

void CopyBuffer(void *_Dst, void const *_Src, size_t _Size)
{
    RtlCopyMemory(_Dst, _Src, _Size);
}

static inline BOOLEAN VirtFsOpcodeIsHighPrio(IN UINT32 Opcode)
{
    return (Opcode == FUSE_FORGET) || (Opcode == FUSE_INTERRUPT) || (Opcode == FUSE_BATCH_FORGET);
}

static VOID HandleSubmitFuseRequest(IN PDEVICE_CONTEXT Context,
                                    IN WDFREQUEST Request,
                                    IN size_t OutputBufferLength,
                                    IN size_t InputBufferLength)
{
    NTSTATUS status;
    PVIRTIO_FS_REQUEST fs_req;
    PVOID in_buf_va;
    PVOID in_buf, out_buf;
    BOOLEAN hiprio;

    UNREFERENCED_PARAMETER(in_buf_va);

    if (InputBufferLength < sizeof(struct fuse_in_header))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Insufficient in buffer");
        status = STATUS_BUFFER_TOO_SMALL;
        goto complete_wdf_req_no_fs_req;
    }

    if (OutputBufferLength < sizeof(struct fuse_out_header))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Insufficient out buffer");
        status = STATUS_BUFFER_TOO_SMALL;
        goto complete_wdf_req_no_fs_req;
    }

    status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, &in_buf, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveInputBuffer failed");
        goto complete_wdf_req_no_fs_req;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, OutputBufferLength, &out_buf, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestRetrieveOutputBuffer failed");
        goto complete_wdf_req_no_fs_req;
    }

    status = AllocateVirtFSRequest(Context, &fs_req, in_buf);

    if (!NT_SUCCESS(status))
    {
        goto complete_wdf_req_no_fs_req;
    }

    fs_req->Request = Request;
    fs_req->Cancellable = TRUE;

#if !VIRT_FS_DMAR
    fs_req->InputBuffer = VirtFsAllocatePages(InputBufferLength);
    fs_req->InputBufferLength = InputBufferLength;
    fs_req->OutputBuffer = VirtFsAllocatePages(OutputBufferLength);
    fs_req->OutputBufferLength = OutputBufferLength;

    if ((fs_req->InputBuffer == NULL) || (fs_req->OutputBuffer == NULL))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "Data allocation failed");
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto complete_wdf_req;
    }

    in_buf_va = MmMapLockedPagesSpecifyCache(fs_req->InputBuffer,
                                             KernelMode,
                                             MmNonCached,
                                             NULL,
                                             FALSE,
                                             NormalPagePriority);

    if (in_buf_va == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "MmMapLockedPages failed");
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto complete_wdf_req;
    }

    CopyBuffer(in_buf_va, in_buf, InputBufferLength);
    MmUnmapLockedPages(in_buf_va, fs_req->InputBuffer);
#else
    RtlZeroMemory(&fs_req->H2D_Params, sizeof(fs_req->H2D_Params));
    RtlZeroMemory(&fs_req->D2H_Params, sizeof(fs_req->D2H_Params));

    fs_req->H2D_Params.allocationTag = VIRT_FS_MEMORY_TAG;
    fs_req->H2D_Params.buffer = in_buf;
    fs_req->H2D_Params.size = (ULONG)InputBufferLength;
    fs_req->H2D_Params.param1 = Context;
    fs_req->H2D_Params.param2 = fs_req;

    fs_req->D2H_Params.allocationTag = VIRT_FS_MEMORY_TAG;
    fs_req->D2H_Params.buffer = out_buf;
    fs_req->D2H_Params.size = (ULONG)OutputBufferLength;
    fs_req->D2H_Params.param1 = Context;
    fs_req->D2H_Params.param2 = fs_req;
#endif
    if (fs_req->Cancellable)
    {
        status = WdfRequestMarkCancelableEx(Request, VirtFsEvtRequestCancel);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfRequestMarkCancelableEx failed: %!STATUS!", status);
            goto complete_wdf_req;
        }
    }

    hiprio = VirtFsOpcodeIsHighPrio(((struct fuse_in_header *)in_buf)->opcode);

    status = VirtFsEnqueueRequest(Context, fs_req, hiprio);

    if (!NT_SUCCESS(status))
    {
        // this will take care also on cancellation flow
        FailFsRequest(Context, fs_req);
    }
    return;

complete_wdf_req:
    FreeVirtFsRequest(fs_req);

complete_wdf_req_no_fs_req:
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Complete Request: %p Status: %!STATUS!", Request, status);
    WdfRequestComplete(Request, status);
}

VOID VirtFsEvtIoDeviceControl(IN WDFQUEUE Queue,
                              IN WDFREQUEST Request,
                              IN size_t OutputBufferLength,
                              IN size_t InputBufferLength,
                              IN ULONG IoControlCode)
{
    PDEVICE_CONTEXT context = GetDeviceContext(WdfIoQueueGetDevice(Queue));

    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_IOCTL,
                "--> %!FUNC! Queue: %p Request: %p IoCtrl: %x InLen: %Iu OutLen: %Iu",
                Queue,
                Request,
                IoControlCode,
                InputBufferLength,
                OutputBufferLength);

    switch (IoControlCode)
    {
        case IOCTL_VIRTFS_GET_VOLUME_NAME:
            HandleGetVolumeName(context, Request, OutputBufferLength);
            break;

        case IOCTL_VIRTFS_FUSE_REQUEST:
            HandleSubmitFuseRequest(context, Request, OutputBufferLength, InputBufferLength);
            break;

        case IOCTL_VIRTFS_FUSE_REQUEST_READ:
            // OutputBuffer - fuse_out_for_read
            // InputBuffer  - usual
            HandleFuseRead(context, Request, OutputBufferLength, InputBufferLength);
            break;

        default:
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            break;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "<-- %!FUNC!");
}

VOID VirtFsEvtIoStop(IN WDFQUEUE Queue, IN WDFREQUEST Request, IN ULONG ActionFlags)
{
    PDEVICE_CONTEXT context = GetDeviceContext(WdfIoQueueGetDevice(Queue));

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "--> %!FUNC! Request: %p ActionFlags: 0x%08x", Request, ActionFlags);

    if (ActionFlags & WdfRequestStopRequestCancelable)
    {
        NTSTATUS status = WdfRequestUnmarkCancelable(Request);
        __analysis_assume(status != STATUS_NOT_SUPPORTED);
        if (status == STATUS_CANCELLED)
        {
            WdfRequestStopAcknowledge(Request, FALSE);
            goto end_io_stop;
        }
    }

    if (ActionFlags & WdfRequestStopActionSuspend)
    {
        WdfRequestStopAcknowledge(Request, TRUE);
    }
    else if (ActionFlags & WdfRequestStopActionPurge)
    {
        if (VirtFsDequeueWdfRequest(context, Request) != VirtFsWdfRequestDeferred)
        {
            WdfRequestComplete(Request, STATUS_CANCELLED);
        }
    }
    else
    {
        WdfRequestComplete(Request, STATUS_UNSUCCESSFUL);
    }

end_io_stop:
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "<-- %!FUNC!");
}

VOID VirtFsEvtRequestCancel(IN WDFREQUEST Request)
{
    PDEVICE_CONTEXT context = GetDeviceContext(WdfIoQueueGetDevice(WdfRequestGetIoQueue(Request)));

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "--> %!FUNC! Cancelled Request: %p", Request);

    VIRT_FS_DEQUEUE_WDF_RESULT result = VirtFsDequeueWdfRequest(context, Request);

    if (result == VirtFsWdfRequestNotFound)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTL, "--> %!FUNC! the request %p is not found", Request);
    }
    // A request that is being submitted is completed by the submitting path.
    if (result != VirtFsWdfRequestDeferred)
    {
        WdfRequestComplete(Request, STATUS_CANCELLED);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "<-- %!FUNC!");
}

// find respective queue entry and clear WDF request in it
// the PVIRTIO_FS_REQUEST structure stays in the list
VIRT_FS_DEQUEUE_WDF_RESULT VirtFsDequeueWdfRequest(PDEVICE_CONTEXT Context, WDFREQUEST WdfRequest)
{
    PSINGLE_LIST_ENTRY iter;
    VIRT_FS_DEQUEUE_WDF_RESULT result = VirtFsWdfRequestNotFound;
    WdfSpinLockAcquire(Context->RequestsLock);
    iter = &Context->RequestsList;
    while (iter->Next != NULL)
    {
        PVIRTIO_FS_REQUEST entry = CONTAINING_RECORD(iter->Next, VIRTIO_FS_REQUEST, ListEntry);

        if (WdfRequest == entry->Request)
        {
#if VIRT_FS_DMAR
            if (entry->Submitting)
            {
                TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Defer cancel of virtio fs request %p", entry);
                entry->CancelDeferred = TRUE;
                result = VirtFsWdfRequestDeferred;
                break;
            }
#endif
            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "Clear virtio fs request %p", entry);
            entry->Request = NULL;
            result = VirtFsWdfRequestCleared;
            break;
        }

        iter = iter->Next;
    };
    WdfSpinLockRelease(Context->RequestsLock);
    return result;
}
