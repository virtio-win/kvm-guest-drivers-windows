#include "precomp.h"
#include "vioser.h"

#if defined(EVENT_TRACING)
#include "Buffer.tmh"
#endif

static BOOLEAN DmaWriteCallback(PVIRTIO_DMA_TRANSACTION_PARAMS params);

static ULONG VIOSerialFreeTxDescriptorsLocked(PVIOSERIAL_PORT Port, ULONG QueueSize)
{
    PSINGLE_LIST_ENTRY link;
    ULONG available = QueueSize;

    for (link = Port->WriteBuffersList.Next; link != NULL; link = link->Next)
    {
        PWRITE_BUFFER_ENTRY entry = CONTAINING_RECORD(link, WRITE_BUFFER_ENTRY, ListEntry);
        available -= entry->InFlightElements;
    }
    return available;
}

static BOOLEAN VIOSerialHasSplitWriteLocked(PVIOSERIAL_PORT Port)
{
    PSINGLE_LIST_ENTRY link;

    // A stopped request can leave a batch in the ring after SplitWrite is cleared.
    for (link = Port->WriteBuffersList.Next; link != NULL; link = link->Next)
    {
        PWRITE_BUFFER_ENTRY entry = CONTAINING_RECORD(link, WRITE_BUFFER_ENTRY, ListEntry);
        if (entry->Sg)
        {
            return TRUE;
        }
    }
    return FALSE;
}

/* OutVqLock protects the write's position and its single in-flight batch. */
static BOOLEAN VIOSerialQueueNextWriteChunkLocked(PVIOSERIAL_PORT Port,
                                                  PWRITE_BUFFER_ENTRY Entry,
                                                  struct VirtIOBufferDescriptor *Sg,
                                                  BOOLEAN *Notify)
{
    struct virtqueue *vq = GetOutQueue(Port);
    ULONG queueSize = virtio_get_queue_size(vq);
    ULONG count = Entry->NumElements - Entry->NextElement;
    SIZE_T bytes = 0;
    ULONG i;
    int ret;

    *Notify = FALSE;
    if (Entry->Sg)
    {
        ULONG available = VIOSerialFreeTxDescriptorsLocked(Port, queueSize);
        ULONG reserve = max(1u, queueSize / 4);

        // Leave room for small writes if the host holds a split batch.
        if (available <= reserve)
        {
            return FALSE;
        }
        count = min(count, min(VIOSERIAL_LEGACY_TX_DESCRIPTORS, min(queueSize / 2, available - reserve)));
    }

    // A previous port instance may still occupy ring slots. Both ring
    // formats return -ENOSPC before publishing any descriptors.
    for (;;)
    {
        ret = virtqueue_add_buf(vq, Sg + Entry->NextElement, count, 0, Entry, NULL, 0);
        if (ret != -ENOSPC || !Entry->Sg || count == 1)
        {
            break;
        }
        count /= 2;
    }
    if (ret < 0)
    {
        // A failed multi-descriptor submission can still leave room for smaller writes.
        if (ret == -ENOSPC && (count == 1 || VIOSerialFreeTxDescriptorsLocked(Port, queueSize) == 0))
        {
            Port->OutVqFull = TRUE;
        }
        TraceEvents(TRACE_LEVEL_ERROR, DBG_WRITE, "Error adding buffer to queue (ret = %d)\n", ret);
        return FALSE;
    }

    for (i = 0; i < count; ++i)
    {
        bytes += Sg[Entry->NextElement + i].length;
    }
    Entry->NextElement += count;
    Entry->InFlightBytes = bytes;
    Entry->InFlightElements = count;
    *Notify = virtqueue_kick_prepare(vq);
    return TRUE;
}

PPORT_BUFFER
VIOSerialAllocateSinglePageBuffer(IN VirtIODevice *vdev, IN ULONG id)
{
    PPORT_BUFFER buf;
    ULONG buf_size = PAGE_SIZE;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "--> %s\n", __FUNCTION__);

    buf = ExAllocatePoolUninitialized(NonPagedPool, sizeof(PORT_BUFFER), VIOSERIAL_DRIVER_MEMORY_TAG);
    if (buf == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_QUEUEING,
                    "ExAllocatePoolUninitialized failed, %s::%d\n",
                    __FUNCTION__,
                    __LINE__);
        return NULL;
    }
    buf->va_buf = VirtIOWdfDeviceAllocDmaMemory(vdev, buf_size, id);
    if (buf->va_buf == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_QUEUEING,
                    "VirtIOWdfDeviceAllocDmaMemory failed, %s::%d\n",
                    __FUNCTION__,
                    __LINE__);
        ExFreePoolWithTag(buf, VIOSERIAL_DRIVER_MEMORY_TAG);
        return NULL;
    }
    buf->pa_buf = VirtIOWdfDeviceGetPhysicalAddress(vdev, buf->va_buf);
    if (!buf->pa_buf.QuadPart)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_QUEUEING,
                    "VirtIOWdfDeviceGetPhysicalAddress failed, %s::%d\n",
                    __FUNCTION__,
                    __LINE__);
        VirtIOWdfDeviceFreeDmaMemory(vdev, buf->va_buf);
        ExFreePoolWithTag(buf, VIOSERIAL_DRIVER_MEMORY_TAG);
        return NULL;
    }

    buf->len = 0;
    buf->offset = 0;
    buf->size = buf_size;
    buf->vdev = vdev;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s\n", __FUNCTION__);
    return buf;
}

BOOLEAN VIOSerialSendBuffers(IN PVIOSERIAL_PORT Port, IN PWRITE_BUFFER_ENTRY Entry)
{
    struct virtqueue *vq = GetOutQueue(Port);
    VIRTIO_DMA_TRANSACTION_PARAMS params;
    RtlZeroMemory(&params, sizeof(params));
    params.allocationTag = VIOSERIAL_DRIVER_MEMORY_TAG;
    params.param1 = Port;
    params.param2 = Entry;
    params.buffer = Entry->OriginalWriteBuffer;
    params.size = (ULONG)Entry->OriginalWriteBufferSize;
    return VirtIOWdfDeviceDmaTxAsync(vq->vdev, &params, DmaWriteCallback);
}

BOOLEAN
DmaWriteCallback(PVIRTIO_DMA_TRANSACTION_PARAMS params)
{
    PVIOSERIAL_PORT Port = params->param1;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    PWRITE_BUFFER_ENTRY Entry = params->param2;
    WDFREQUEST request = Entry->Request;
    struct virtqueue *vq = GetOutQueue(Port);
    struct VirtIOBufferDescriptor stackSg[VIOSERIAL_LEGACY_TX_DESCRIPTORS];
    struct VirtIOBufferDescriptor *sg = stackSg;
    ULONG i = 0;
    SIZE_T allocationSize;
    BOOLEAN notify = FALSE;

    if (!params->sgList || !params->sgList->NumberOfElements)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_WRITE, "%s sgList problem\n", __FUNCTION__);
        goto error;
    }

    // One KMDF transfer can require several virtqueue batches. Reject a
    // fragmented KMDF transaction before publishing any of its bytes.
    if (WdfDmaTransactionGetCurrentDmaTransferLength(params->transaction) != Entry->OriginalWriteBufferSize)
    {
        status = STATUS_INVALID_BUFFER_SIZE;
        goto error;
    }

    Entry->NumElements = params->sgList->NumberOfElements;
    if (Entry->NumElements > min(VIOSERIAL_LEGACY_TX_DESCRIPTORS, virtio_get_queue_size(vq)))
    {
        if (!NT_SUCCESS(RtlSizeTMult(Entry->NumElements, sizeof(*Entry->Sg), &allocationSize)))
        {
            goto error;
        }
        Entry->Sg = ExAllocatePoolUninitialized(NonPagedPool, allocationSize, VIOSERIAL_DRIVER_MEMORY_TAG);
        if (!Entry->Sg)
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_WRITE, "%s failed to allocate sg array\n", __FUNCTION__);
            goto error;
        }
        sg = Entry->Sg;
    }
    for (i = 0; i < Entry->NumElements; ++i)
    {
        sg[i].physAddr = params->sgList->Elements[i].Address;
        sg[i].length = params->sgList->Elements[i].Length;
    }

    WdfSpinLockAcquire(Port->OutVqLock);
    RemoveEntryList(&Entry->MappingLink);
    if (Entry->MappingStopFlags & WdfRequestStopActionPurge)
    {
        status = STATUS_OBJECT_NO_LONGER_EXISTS;
    }
    else if ((Entry->MappingStopFlags & WdfRequestStopActionSuspend) &&
             (Entry->Sg || VIOSerialHasSplitWriteLocked(Port)))
    {
        // Do not make suspend wait for a new split write or a small write behind one.
        status = STATUS_CANCELLED;
    }
    else if (Port->Removed)
    {
        status = STATUS_INVALID_DEVICE_STATE;
    }
    else if (!Port->HostConnected || Entry->HostEpoch != Port->HostEpoch)
    {
        status = STATUS_DEVICE_NOT_CONNECTED;
    }
    else if (Port->SplitWrite != NULL && (Entry->Sg || (Port->SplitWrite->Request != NULL &&
                                                        Port->SplitWrite->NextElement < Port->SplitWrite->NumElements)))
    {
        // Keep split writes ordered and bound the number of pinned DMA buffers.
        status = STATUS_CANT_WAIT;
    }
    else
    {
        // Split writes can detach from the request because DMA uses a private copy.
        status = Entry->Sg ? WdfRequestMarkCancelableEx(request, VIOSerialPortSplitWriteCancel) : STATUS_SUCCESS;
        if (!NT_SUCCESS(status))
        {
            status = STATUS_CANCELLED;
        }
        else if (!VIOSerialQueueNextWriteChunkLocked(Port, Entry, sg, &notify))
        {
            request = VIOSerialTakeWriteRequestLocked(Port, Entry);
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (!NT_SUCCESS(status))
    {
        WdfSpinLockRelease(Port->OutVqLock);
        goto cleanup;
    }

    if (Entry->Sg)
    {
        Port->SplitWrite = Entry;
    }
    Entry->dmaTransaction = params->transaction;
    PushEntryList(&Port->WriteBuffersList, &Entry->ListEntry);
    WdfSpinLockRelease(Port->OutVqLock);

    if (notify)
    {
        // notify can run without the lock held
        virtqueue_notify(vq);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_WRITE, "<-- %s ok\n", __FUNCTION__);
    return TRUE;

error:
    WdfSpinLockAcquire(Port->OutVqLock);
    RemoveEntryList(&Entry->MappingLink);
    WdfSpinLockRelease(Port->OutVqLock);
cleanup:
    // The entry was never published, so the write path still owns it.
    if (Entry->Sg)
    {
        ExFreePoolWithTag(Entry->Sg, VIOSERIAL_DRIVER_MEMORY_TAG);
    }
    VirtIOWdfDeviceDmaTxComplete(vq->vdev, params->transaction);
    if (request != NULL)
    {
        WdfRequestCompleteWithInformation(request, status, 0);
    }
    WdfObjectDelete(Entry->EntryHandle);
    TraceEvents(TRACE_LEVEL_ERROR, DBG_WRITE, "<-- %s error\n", __FUNCTION__);
    return FALSE;
}

VOID VIOSerialFreeBuffer(IN PPORT_BUFFER buf)
{
    ASSERT(buf);
    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_QUEUEING,
                "--> %s  buf = %p, buf->va_buf = %p\n",
                __FUNCTION__,
                buf,
                buf->va_buf);
    if (buf->va_buf)
    {
        VirtIOWdfDeviceFreeDmaMemory(buf->vdev, buf->va_buf);
        buf->va_buf = NULL;
    }
    ExFreePoolWithTag(buf, VIOSERIAL_DRIVER_MEMORY_TAG);
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s\n", __FUNCTION__);
}

VOID VIOSerialProcessInputBuffers(IN PVIOSERIAL_PORT Port)
{
    NTSTATUS status;
    ULONG Read = 0;
    WDFREQUEST Request = NULL;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "--> %s\n", __FUNCTION__);

    WdfSpinLockAcquire(Port->InBufLock);
    if (!Port->InBuf)
    {
        Port->InBuf = (PPORT_BUFFER)VIOSerialGetInBuf(Port);
    }

    if (!Port->GuestConnected)
    {
        VIOSerialDiscardPortDataLocked(Port);
    }

    if (Port->InBuf && Port->PendingReadRequest)
    {
        status = WdfRequestUnmarkCancelable(Port->PendingReadRequest);
        if (status != STATUS_CANCELLED)
        {
            PVOID Buffer;
            size_t Length;

            status = WdfRequestRetrieveOutputBuffer(Port->PendingReadRequest, 0, &Buffer, &Length);
            if (NT_SUCCESS(status))
            {
                Request = Port->PendingReadRequest;
                Port->PendingReadRequest = NULL;
                Read = (ULONG)VIOSerialFillReadBufLocked(Port, Buffer, Length);
            }
            else
            {
                TraceEvents(TRACE_LEVEL_ERROR,
                            DBG_QUEUEING,
                            "Failed to retrieve output buffer (Status: %x Request: %p).\n",
                            status,
                            Request);
            }
        }
        else
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_QUEUEING, "Request %p was cancelled.\n", Request);
        }
    }
    WdfSpinLockRelease(Port->InBufLock);

    if (Request != NULL)
    {
        // no need to have the lock when completing the request
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, Read);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s\n", __FUNCTION__);
}

BOOLEAN VIOSerialReclaimConsumedBuffers(IN PVIOSERIAL_PORT Port)
{
    SINGLE_LIST_ENTRY ReclaimedList = {NULL};
    PSINGLE_LIST_ENTRY iter, last = &ReclaimedList;
    PVOID buffer;
    UINT len;
    struct virtqueue *vq = GetOutQueue(Port);
    BOOLEAN ret;
    BOOLEAN notify = FALSE;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "--> %s\n", __FUNCTION__);

    WdfSpinLockAcquire(Port->OutVqLock);

    if (vq)
    {
        while ((buffer = virtqueue_get_buf(vq, &len)) != NULL)
        {
            Port->OutVqFull = FALSE;
            iter = &Port->WriteBuffersList;
            while (iter->Next != NULL)
            {
                PWRITE_BUFFER_ENTRY entry = CONTAINING_RECORD(iter->Next, WRITE_BUFFER_ENTRY, ListEntry);

                if (buffer == entry)
                {
                    BOOLEAN kick = FALSE;
                    BOOLEAN disconnected = !Port->HostConnected || entry->HostEpoch != Port->HostEpoch;
                    BOOLEAN continueWrite;

                    // A host can return a discarded TX buffer on close. Do
                    // not count this batch after observing that close.
                    if (!entry->Sg || !disconnected)
                    {
                        entry->CompletedBytes += entry->InFlightBytes;
                    }
                    entry->InFlightBytes = 0;
                    entry->InFlightElements = 0;

                    continueWrite = Port->SplitWrite == entry && entry->Request != NULL && !Port->Removed &&
                                    !disconnected && entry->NextElement < entry->NumElements;
                    if (continueWrite && VIOSerialQueueNextWriteChunkLocked(Port, entry, entry->Sg, &kick))
                    {
                        notify |= kick;
                    }
                    else
                    {
                        if (entry->Sg && disconnected)
                        {
                            entry->CompletionStatus = STATUS_DEVICE_NOT_CONNECTED;
                        }
                        else if (entry->NextElement == entry->NumElements)
                        {
                            entry->CompletionStatus = STATUS_SUCCESS;
                        }
                        else if (Port->Removed)
                        {
                            entry->CompletionStatus = STATUS_INVALID_DEVICE_STATE;
                        }
                        else
                        {
                            entry->CompletionStatus = STATUS_INSUFFICIENT_RESOURCES;
                        }
                        iter->Next = entry->ListEntry.Next;
                        entry->Request = VIOSerialTakeWriteRequestLocked(Port, entry);
                        last->Next = &entry->ListEntry;
                        last = last->Next;
                        last->Next = NULL;
                    }
                    break;
                }
                else
                {
                    iter = iter->Next;
                }
            };
        }
    }
    ret = Port->OutVqFull || (Port->SplitWrite != NULL && Port->SplitWrite->Request != NULL &&
                              Port->SplitWrite->NextElement < Port->SplitWrite->NumElements);

    WdfSpinLockRelease(Port->OutVqLock);

    if (notify)
    {
        virtqueue_notify(vq);
    }

    // no need to hold the lock to complete requests and free buffers
    while ((iter = PopEntryList(&ReclaimedList)) != NULL)
    {
        PWRITE_BUFFER_ENTRY entry = CONTAINING_RECORD(iter, WRITE_BUFFER_ENTRY, ListEntry);
        WDFREQUEST request = entry->Request;

        if (vq != NULL && entry->dmaTransaction)
        {
            VirtIOWdfDeviceDmaTxComplete(vq->vdev, entry->dmaTransaction);
        }
        if (entry->Sg)
        {
            ExFreePoolWithTag(entry->Sg, VIOSERIAL_DRIVER_MEMORY_TAG);
        }
        if (request != NULL)
        {
            WdfRequestCompleteWithInformation(request, entry->CompletionStatus, entry->CompletedBytes);
        }
        WdfObjectDelete(entry->EntryHandle);
    };

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s Full: %d\n", __FUNCTION__, ret);

    return ret;
}

// this procedure must be called with port InBuf spinlock held
SSIZE_T
VIOSerialFillReadBufLocked(IN PVIOSERIAL_PORT port, IN PVOID outbuf, IN SIZE_T count)
{
    PPORT_BUFFER buf;
    NTSTATUS status = STATUS_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "--> %s\n", __FUNCTION__);

    if (!count || !VIOSerialPortHasDataLocked(port))
    {
        return 0;
    }

    buf = port->InBuf;
    count = min(count, buf->len - buf->offset);

    RtlCopyMemory(outbuf, (PVOID)((LONG_PTR)buf->va_buf + buf->offset), count);

    buf->offset += count;

    if (buf->offset == buf->len)
    {
        port->InBuf = NULL;

        status = VIOSerialAddInBuf(GetInQueue(port), buf);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_QUEUEING, "%s::%d  VIOSerialAddInBuf failed\n", __FUNCTION__, __LINE__);
        }
    }
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s\n", __FUNCTION__);
    return count;
}

NTSTATUS
VIOSerialAddInBuf(IN struct virtqueue *vq, IN PPORT_BUFFER buf)
{
    NTSTATUS status = STATUS_SUCCESS;
    struct VirtIOBufferDescriptor sg;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "--> %s  buf = %p\n", __FUNCTION__, buf);
    if (buf == NULL)
    {
        ASSERT(0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (vq == NULL)
    {
        ASSERT(0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    sg.physAddr = buf->pa_buf;
    sg.length = buf->size;

    if (0 > virtqueue_add_buf(vq, &sg, 0, 1, buf, NULL, 0))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_QUEUEING, "<-- %s cannot add_buf\n", __FUNCTION__);
        status = STATUS_INSUFFICIENT_RESOURCES;
    }

    virtqueue_kick(vq);
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s\n", __FUNCTION__);
    return status;
}

PVOID
VIOSerialGetInBuf(IN PVIOSERIAL_PORT port)
{
    PPORT_BUFFER buf = NULL;
    struct virtqueue *vq = GetInQueue(port);
    UINT len;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "--> %s\n", __FUNCTION__);

    if (vq)
    {
        buf = virtqueue_get_buf(vq, &len);
        if (buf)
        {
            buf->len = len;
            buf->offset = 0;
        }
    }
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_QUEUEING, "<-- %s\n", __FUNCTION__);
    return buf;
}
