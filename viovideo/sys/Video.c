/*
 * This file implements the virtio-video command and event virtqueue handling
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
#include "Video.tmh"
#endif

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, VioVideoInitialize)
#pragma alloc_text(PAGE, VioVideoTerminate)
#endif

#define VIOVIDEO_QUEUE_COUNT 2

static __inline PVOID VioVideoEntryRespVa(IN PVIOVIDEO_CMD_ENTRY Entry)
{
    return (PUCHAR)Entry->Va + VIOVIDEO_BLOCK_HEADER_SIZE;
}

static __inline PHYSICAL_ADDRESS VioVideoEntryRespPa(IN PVIOVIDEO_CMD_ENTRY Entry)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = Entry->Pa.QuadPart + VIOVIDEO_BLOCK_HEADER_SIZE;
    return pa;
}

NTSTATUS VioVideoCommandMapResponse(IN ULONG ExpectedType, IN ULONG ResponseType)
{
    NTSTATUS status;

    if (ResponseType == ExpectedType)
    {
        return STATUS_SUCCESS;
    }

    switch (ResponseType)
    {
        case VIRTIO_VIDEO_RESP_ERR_INVALID_OPERATION:
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        case VIRTIO_VIDEO_RESP_ERR_OUT_OF_MEMORY:
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        case VIRTIO_VIDEO_RESP_ERR_INVALID_STREAM_ID:
        case VIRTIO_VIDEO_RESP_ERR_INVALID_RESOURCE_ID:
            status = STATUS_INVALID_HANDLE;
            break;
        case VIRTIO_VIDEO_RESP_ERR_INVALID_PARAMETER:
            status = STATUS_INVALID_PARAMETER;
            break;
        case VIRTIO_VIDEO_RESP_ERR_UNSUPPORTED_CONTROL:
            status = STATUS_NOT_SUPPORTED;
            break;
        default:
            status = STATUS_IO_DEVICE_ERROR;
            break;
    }
    return status;
}

/* A timeout leaves the state of a command (including DMA registration)
 * unknown. Stop accepting work until the framework resets the device. */
VOID VioVideoFailDevice(PDEVICE_CONTEXT DevExt)
{
    if (!DevExt->Failed)
    {
        DevExt->Failed = TRUE;
        WdfDeviceSetFailed(DevExt->Device, WdfDeviceFailedAttemptRestart);
    }
}

static ULONG VioVideoMinimumResponse(ULONG Type)
{
    switch (Type)
    {
        case VIRTIO_VIDEO_RESP_OK_GET_PARAMS:
            return sizeof(struct virtio_video_get_params_resp);
        case VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY:
            return sizeof(struct virtio_video_query_capability_resp);
        default:
            return sizeof(struct virtio_video_cmd_hdr);
    }
}

/* Fills the completion fields of a synchronous command and wakes the waiter up.
 * Called with CmdQueueLock held. The waiter releases the descriptor. */
static VOID VioVideoCompleteSyncLocked(IN PVIOVIDEO_CMD_ENTRY Entry)
{
    struct virtio_video_cmd_hdr *hdr = (struct virtio_video_cmd_hdr *)VioVideoEntryRespVa(Entry);
    const struct virtio_video_cmd_hdr *cmd = Entry->Va;
    PKEVENT event = Entry->SyncEvent;

    if (Entry->UsedLen > Entry->RespSize || Entry->UsedLen < sizeof(*hdr) ||
        Entry->UsedLen < VioVideoMinimumResponse(hdr->type) ||
        (hdr->stream_id != 0 && hdr->stream_id != cmd->stream_id))
    {
        Entry->Status = STATUS_DEVICE_PROTOCOL_ERROR;
        Entry->UsedLen = 0;
    }
    else
    {
        Entry->Status = VioVideoCommandMapResponse(Entry->ExpectedType, hdr->type);
        if (Entry->Status == STATUS_IO_DEVICE_ERROR)
        {
            Entry->Status = STATUS_DEVICE_PROTOCOL_ERROR;
        }
    }
    Entry->SyncEvent = NULL;
    KeSetEvent(event, IO_NO_INCREMENT, FALSE);
}

/* Return only the completion record. Payload pages stay mapped. */
static VOID VioVideoCompleteEntry(PDEVICE_CONTEXT DevExt, PVIOVIDEO_CMD_ENTRY Entry)
{
    struct virtio_video_resource_queue_resp resp = {0};
    WDFREQUEST request = Entry->Request;
    NTSTATUS status = STATUS_DEVICE_PROTOCOL_ERROR;
    ULONG bytes = 0;

    if (request != NULL && Entry->UsedLen >= sizeof(resp.hdr) && Entry->UsedLen <= Entry->RespSize)
    {
        const struct virtio_video_cmd_hdr *cmd = Entry->Va;

        RtlCopyMemory(&resp, VioVideoEntryRespVa(Entry), min(sizeof(resp), Entry->UsedLen));
        /* The v3 queue text names OK_NODATA while the response table
         * defines OK_RESOURCE_QUEUE. Both must carry the full payload.
         * The descriptor identifies the request even without an echoed ID. */
        if (resp.hdr.type == VIRTIO_VIDEO_RESP_OK_NODATA)
        {
            resp.hdr.type = VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE;
        }
        status = VioVideoCommandMapResponse(Entry->ExpectedType, resp.hdr.type);
        if (NT_SUCCESS(status) &&
            (Entry->UsedLen != sizeof(resp) || (resp.hdr.stream_id != 0 && resp.hdr.stream_id != cmd->stream_id)))
        {
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (NT_SUCCESS(status) && Entry->OutputQueue && DevExt->Encoder && resp.size > Entry->Resource->Size)
        {
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (NT_SUCCESS(status))
        {
            resp.hdr.stream_id = cmd->stream_id;
            RtlCopyMemory(Entry->OutputBuffer, &resp, sizeof(resp));
            bytes = sizeof(resp);
        }
    }
    VioVideoResourceComplete(DevExt, Entry->Resource);
    if (request != NULL)
    {
        WdfRequestCompleteWithInformation(request, status, bytes);
    }
}

/* Called with CmdQueueLock held */
static VOID VioVideoEntryReleaseLocked(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_CMD_ENTRY Entry)
{
    Entry->Request = NULL;
    Entry->SyncEvent = NULL;
    Entry->Resource = NULL;
    Entry->OutputBuffer = NULL;
    Entry->OutputQueue = FALSE;
    InsertTailList(&DevExt->CmdFreeList, &Entry->ListEntry);
}

/* Called with CmdQueueLock held, may return NULL when the pool is exhausted */
static PVIOVIDEO_CMD_ENTRY VioVideoEntryAcquireLocked(IN PDEVICE_CONTEXT DevExt)
{
    if (IsListEmpty(&DevExt->CmdFreeList))
    {
        return NULL;
    }
    return CONTAINING_RECORD(RemoveHeadList(&DevExt->CmdFreeList), VIOVIDEO_CMD_ENTRY, ListEntry);
}

static NTSTATUS VioVideoSubmitCommand(IN PDEVICE_CONTEXT DevExt,
                                      IN PVIOVIDEO_CMD_ENTRY Entry,
                                      IN ULONG CommandSize,
                                      IN ULONG EntriesSize)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG n = 0;
    PHYSICAL_ADDRESS pa;
    /* The device reads the command and the entries, and writes the response */
    Entry->Sg[n].physAddr = Entry->Pa;
    Entry->Sg[n].length = CommandSize;
    n++;
    if (EntriesSize > 0)
    {
        pa.QuadPart = Entry->Pa.QuadPart + VIOVIDEO_CMD_AREA_SIZE;
        Entry->Sg[n].physAddr = pa;
        Entry->Sg[n].length = EntriesSize;
        n++;
    }
    Entry->Sg[n].physAddr = VioVideoEntryRespPa(Entry);
    Entry->Sg[n].length = Entry->RespSize;
    n++;

    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_QUEUEING,
                "%s entry %p cmd 0x%x size %u entries %u\n",
                __FUNCTION__,
                Entry,
                ((struct virtio_video_cmd_hdr *)Entry->Va)->type,
                CommandSize,
                EntriesSize);

    WdfSpinLockAcquire(DevExt->CmdQueueLock);
    if (Entry->Request != NULL)
    {
        status = WdfRequestMarkCancelableEx(Entry->Request, VioVideoEvtRequestCancel);
    }
    if (NT_SUCCESS(status))
    {
        if (virtqueue_add_buf(DevExt->CmdVirtQueue, Entry->Sg, n - 1, 1, Entry, NULL, 0) < 0)
        {
            status = STATUS_DEVICE_BUSY;
            if (Entry->Request != NULL && WdfRequestUnmarkCancelable(Entry->Request) == STATUS_CANCELLED)
            {
                /* The caller rolls back the descriptor, cancellation owns the IRP. */
                Entry->Request = NULL;
            }
        }
        else
        {
            InsertTailList(&DevExt->CmdPendingList, &Entry->ListEntry);
            virtqueue_kick(DevExt->CmdVirtQueue);
        }
    }
    WdfSpinLockRelease(DevExt->CmdQueueLock);
    return status;
}

NTSTATUS VioVideoCommandSync(IN PDEVICE_CONTEXT DevExt,
                             IN ULONG ExpectedType,
                             IN PVOID Command,
                             IN ULONG CommandSize,
                             IN PVOID Entries,
                             IN ULONG EntriesSize,
                             OUT PVOID Response,
                             IN ULONG ResponseBufferLength,
                             OUT PULONG ResponseLength)
{
    KEVENT event;
    LARGE_INTEGER timeout;
    NTSTATUS status;
    PVIOVIDEO_CMD_ENTRY entry;
    ULONG len;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    if (!DevExt->Ready || DevExt->Stopping || DevExt->Failed)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (CommandSize == 0 || CommandSize > VIOVIDEO_CMD_AREA_SIZE || EntriesSize > VIOVIDEO_ENTRIES_AREA_SIZE)
    {
        return STATUS_INVALID_PARAMETER;
    }

    WdfSpinLockAcquire(DevExt->CmdQueueLock);
    entry = VioVideoEntryAcquireLocked(DevExt);
    WdfSpinLockRelease(DevExt->CmdQueueLock);
    if (entry == NULL)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_QUEUEING, "%s command pool exhausted\n", __FUNCTION__);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Some devices report the full writable descriptor as used. Advertise
     * the wire size for fixed replies, independent of the pool block size. */
    if (ExpectedType == VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY)
    {
        entry->RespSize = DevExt->CapsSize;
    }
    else
    {
        entry->RespSize = VioVideoMinimumResponse(ExpectedType);
    }
    RtlZeroMemory(entry->Va, VIOVIDEO_BLOCK_HEADER_SIZE + entry->RespSize);
    RtlCopyMemory(entry->Va, Command, CommandSize);
    if (EntriesSize > 0)
    {
        RtlCopyMemory((PUCHAR)entry->Va + VIOVIDEO_CMD_AREA_SIZE, Entries, EntriesSize);
    }

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    entry->Request = NULL;
    entry->SyncEvent = &event;
    entry->ExpectedType = ExpectedType;
    entry->Resource = NULL;

    status = VioVideoSubmitCommand(DevExt, entry, CommandSize, EntriesSize);
    if (!NT_SUCCESS(status))
    {
        WdfSpinLockAcquire(DevExt->CmdQueueLock);
        VioVideoEntryReleaseLocked(DevExt, entry);
        WdfSpinLockRelease(DevExt->CmdQueueLock);
        return status;
    }

    timeout.QuadPart = -(LONGLONG)VIOVIDEO_COMMAND_TIMEOUT * 10000;
    status = KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, &timeout);

    /* The descriptor is released under the lock once the response has been copied */
    WdfSpinLockAcquire(DevExt->CmdQueueLock);
    /* STATUS_TIMEOUT passes NT_SUCCESS(), only STATUS_WAIT_0 means the device answered */
    if (status != STATUS_WAIT_0 && entry->SyncEvent != NULL)
    {
        /* The device did not answer in time, the DPC will release the descriptor */
        entry->SyncEvent = NULL;
        WdfSpinLockRelease(DevExt->CmdQueueLock);
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_QUEUEING,
                    "%s timed out waiting for response 0x%x\n",
                    __FUNCTION__,
                    ExpectedType);
        VioVideoFailDevice(DevExt);
        return STATUS_IO_TIMEOUT;
    }
    status = entry->Status;
    if (NT_SUCCESS(status) && Response != NULL && entry->UsedLen > ResponseBufferLength)
    {
        status = STATUS_BUFFER_TOO_SMALL;
    }
    len = NT_SUCCESS(status) ? min(entry->UsedLen, ResponseBufferLength) : 0;
    if (Response != NULL && len > 0)
    {
        RtlCopyMemory(Response, VioVideoEntryRespVa(entry), len);
    }
    VioVideoEntryReleaseLocked(DevExt, entry);
    WdfSpinLockRelease(DevExt->CmdQueueLock);

    if (status == STATUS_DEVICE_PROTOCOL_ERROR)
    {
        VioVideoFailDevice(DevExt);
    }
    if (ResponseLength != NULL)
    {
        *ResponseLength = len;
    }
    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_QUEUEING,
                "%s cmd 0x%x status 0x%08x resp %u bytes\n",
                __FUNCTION__,
                ExpectedType,
                status,
                len);
    return status;
}

NTSTATUS VioVideoResourceQueueAsync(IN PDEVICE_CONTEXT DevExt,
                                    IN PVIOVIDEO_RESOURCE Resource,
                                    IN struct virtio_video_resource_queue *Command,
                                    IN WDFREQUEST Request,
                                    IN PVOID OutputBuffer)
{
    NTSTATUS status;
    PVIOVIDEO_CMD_ENTRY entry;
    ULONG capacity = min(VIOVIDEO_CMD_POOL_SIZE, DevExt->VDevice.VIODevice.info[0].num / 2);

    /* Reserve one command chain for QUEUE_CLEAR or STREAM_DESTROY. */
    if (capacity < 2 || DevExt->Outstanding >= capacity - 1)
    {
        return STATUS_DEVICE_BUSY;
    }
    if (!DevExt->Ready || DevExt->Stopping || DevExt->Failed)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    WdfSpinLockAcquire(DevExt->CmdQueueLock);
    entry = VioVideoEntryAcquireLocked(DevExt);
    WdfSpinLockRelease(DevExt->CmdQueueLock);
    if (entry == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    entry->RespSize = sizeof(struct virtio_video_resource_queue_resp);
    RtlZeroMemory(entry->Va, VIOVIDEO_BLOCK_HEADER_SIZE + entry->RespSize);
    RtlCopyMemory(entry->Va, Command, sizeof(*Command));

    Resource->Busy = TRUE;
    DevExt->Outstanding++;
    entry->Request = Request;
    entry->SyncEvent = NULL;
    entry->ExpectedType = VIRTIO_VIDEO_RESP_OK_RESOURCE_QUEUE;
    entry->Resource = Resource;
    entry->OutputQueue = (Command->queue_type == VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT);
    entry->OutputBuffer = OutputBuffer;

    status = VioVideoSubmitCommand(DevExt, entry, sizeof(*Command), 0);
    if (!NT_SUCCESS(status))
    {
        Resource->Busy = FALSE;
        DevExt->Outstanding--;
        if (entry->Request == NULL)
        {
            status = STATUS_SUCCESS;
        }
        WdfSpinLockAcquire(DevExt->CmdQueueLock);
        VioVideoEntryReleaseLocked(DevExt, entry);
        WdfSpinLockRelease(DevExt->CmdQueueLock);
    }
    return status;
}

NTSTATUS VioVideoStreamClearQueues(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_STREAM Stream)
{
    struct virtio_video_queue_command cmd;
    ULONG i;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    if (!DevExt->Ready || DevExt->Stopping || DevExt->Failed)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Ask for posted buffers back before STREAM_DESTROY. The worker still
     * owns any returned descriptors until it can acquire StreamLock. */
    for (i = 0; i < 2; i++)
    {
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.hdr.type = VIRTIO_VIDEO_CMD_QUEUE_CLEAR;
        cmd.hdr.stream_id = Stream->StreamId;
        cmd.queue_type = (i == 0) ? VIRTIO_VIDEO_QUEUE_TYPE_INPUT : VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT;
        VioVideoCommandSync(DevExt, VIRTIO_VIDEO_RESP_OK_NODATA, &cmd, sizeof(cmd), NULL, 0, NULL, 0, NULL);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS VioVideoCommandPoolsInit(IN PDEVICE_CONTEXT DevExt)
{
    NTSTATUS status = STATUS_SUCCESS;
    SIZE_T blockSize;
    ULONG i;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    blockSize = VIOVIDEO_BLOCK_HEADER_SIZE + DevExt->RespSize;
    for (i = 0; i < VIOVIDEO_CMD_POOL_SIZE; i++)
    {
        PVIOVIDEO_CMD_ENTRY entry = (PVIOVIDEO_CMD_ENTRY)ExAllocatePoolZero(NonPagedPoolNx,
                                                                            sizeof(VIOVIDEO_CMD_ENTRY),
                                                                            VIOVIDEO_POOL_TAG);
        if (entry == NULL)
        {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlZeroMemory(entry, sizeof(*entry));
        entry->Va = VirtIOWdfDeviceAllocDmaMemory(&DevExt->VDevice.VIODevice, blockSize, VIOVIDEO_DMA_TAG_CMD);
        if (entry->Va == NULL)
        {
            ExFreePoolWithTag(entry, VIOVIDEO_POOL_TAG);
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        entry->Pa = VirtIOWdfDeviceGetPhysicalAddress(&DevExt->VDevice.VIODevice, entry->Va);
        InsertTailList(&DevExt->CmdFreeList, &entry->ListEntry);
    }

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "%s failed 0x%08x after %u descriptors\n", __FUNCTION__, status, i);
    }
    return status;
}

/* Frees the descriptors and their device accessible memory, called at PASSIVE_LEVEL */
static VOID VioVideoCommandPoolsFree(IN PDEVICE_CONTEXT DevExt)
{
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    NT_ASSERT(IsListEmpty(&DevExt->CmdPendingList));
    NT_ASSERT(IsListEmpty(&DevExt->CmdDoneList));
    while (!IsListEmpty(&DevExt->CmdFreeList))
    {
        PVIOVIDEO_CMD_ENTRY entry = CONTAINING_RECORD(RemoveHeadList(&DevExt->CmdFreeList),
                                                      VIOVIDEO_CMD_ENTRY,
                                                      ListEntry);
        ExFreePoolWithTag(entry, VIOVIDEO_POOL_TAG);
    }

    VirtIOWdfDeviceFreeDmaMemoryByTag(&DevExt->VDevice.VIODevice, VIOVIDEO_DMA_TAG_CMD);
}

static NTSTATUS VioVideoEventBuffersInit(IN PDEVICE_CONTEXT DevExt)
{
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    /* Give the device one writable event for each queue entry. */
    DevExt->EventBufferCount = DevExt->VDevice.VIODevice.info[1].num;
    if (!DevExt->EventBufferCount)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    DevExt->EventBuffers = VirtIOWdfDeviceAllocDmaMemory(&DevExt->VDevice.VIODevice,
                                                         DevExt->EventBufferCount * sizeof(*DevExt->EventBuffers),
                                                         VIOVIDEO_DMA_TAG_EVT);
    if (DevExt->EventBuffers == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    DevExt->EventBufferPa = VirtIOWdfDeviceGetPhysicalAddress(&DevExt->VDevice.VIODevice, DevExt->EventBuffers);
    return STATUS_SUCCESS;
}

static BOOLEAN VioVideoPostEventLocked(IN PDEVICE_CONTEXT DevExt, IN struct virtio_video_event *Buffer)
{
    VIO_SG sg;
    sg.physAddr = DevExt->EventBufferPa;
    sg.physAddr.QuadPart += (PUCHAR)Buffer - (PUCHAR)DevExt->EventBuffers;
    sg.length = sizeof(*Buffer);
    RtlZeroMemory(Buffer, sizeof(*Buffer));
    return virtqueue_add_buf(DevExt->EventVirtQueue, &sg, 0, 1, Buffer, NULL, 0) >= 0;
}

static NTSTATUS VioVideoEventBuffersPost(IN PDEVICE_CONTEXT DevExt)
{
    ULONG i;
    NTSTATUS status = STATUS_SUCCESS;

    WdfSpinLockAcquire(DevExt->EventQueueLock);
    for (i = 0; i < DevExt->EventBufferCount; i++)
    {
        if (!VioVideoPostEventLocked(DevExt, &DevExt->EventBuffers[i]))
        {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
    }
    if (NT_SUCCESS(status))
    {
        virtqueue_kick(DevExt->EventVirtQueue);
    }
    WdfSpinLockRelease(DevExt->EventQueueLock);
    return status;
}

/* Runs at DISPATCH_LEVEL: collects the completed commands and the pending events */
VOID VioVideoProcessVirtQueues(IN PDEVICE_CONTEXT DevExt)
{
    BOOLEAN schedule = FALSE;
    PVIOVIDEO_CMD_ENTRY entry;
    PVOID buffer;
    unsigned int len;
    BOOLEAN more;

    if (!DevExt->Ready)
    {
        return;
    }

    do
    {
        more = FALSE;
        WdfSpinLockAcquire(DevExt->CmdQueueLock);
        virtqueue_disable_cb(DevExt->CmdVirtQueue);
        while ((buffer = virtqueue_get_buf(DevExt->CmdVirtQueue, &len)) != NULL)
        {
            entry = (PVIOVIDEO_CMD_ENTRY)buffer;
            RemoveEntryList(&entry->ListEntry);
            entry->UsedLen = len;
            if (entry->SyncEvent != NULL)
            {
                VioVideoCompleteSyncLocked(entry);
            }
            else if (entry->Resource != NULL)
            {
                InsertTailList(&DevExt->CmdDoneList, &entry->ListEntry);
                schedule = TRUE;
            }
            else
            {
                /* The synchronous waiter timed out and left the descriptor. */
                VioVideoEntryReleaseLocked(DevExt, entry);
            }
        }
        if (!virtqueue_enable_cb(DevExt->CmdVirtQueue))
        {
            more = TRUE;
        }
        WdfSpinLockRelease(DevExt->CmdQueueLock);
    } while (more);

    if (schedule)
    {
        WdfWorkItemEnqueue(DevExt->CompletionWork);
    }

    VioVideoProcessEvents(DevExt);
}

VOID VioVideoProcessEvents(IN PDEVICE_CONTEXT DevExt)
{
    struct virtio_video_event *buffer;
    unsigned int len;
    BOOLEAN more;

    do
    {
        BOOLEAN kick = FALSE;
        more = FALSE;
        WdfSpinLockAcquire(DevExt->EventQueueLock);
        virtqueue_disable_cb(DevExt->EventVirtQueue);
        while ((buffer = virtqueue_get_buf(DevExt->EventVirtQueue, &len)) != NULL)
        {
            if (len == sizeof(*buffer) && DevExt->EventStreamId != 0 && buffer->stream_id == DevExt->EventStreamId &&
                DevExt->EventRingCount < VIOVIDEO_EVENT_RING_SIZE)
            {
                ULONG slot = (DevExt->EventRingHead + DevExt->EventRingCount) % VIOVIDEO_EVENT_RING_SIZE;
                DevExt->EventRing[slot] = *buffer;
                DevExt->EventRingCount++;
            }
            /* Recycle only descriptors returned on the used ring. */
            if (VioVideoPostEventLocked(DevExt, buffer))
            {
                kick = TRUE;
            }
            else
            {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_QUEUEING, "%s failed to repost event\n", __FUNCTION__);
            }
        }
        if (kick)
        {
            virtqueue_kick(DevExt->EventVirtQueue);
        }
        if (!virtqueue_enable_cb(DevExt->EventVirtQueue))
        {
            more = TRUE;
        }
        WdfSpinLockRelease(DevExt->EventQueueLock);
    } while (more);

    VioVideoDeliverEvents(DevExt);
}

VOID VioVideoCompleteWork(WDFWORKITEM WorkItem)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem));

    WdfWaitLockAcquire(devCtx->StreamLock, NULL);
    WdfSpinLockAcquire(devCtx->CmdQueueLock);
    while (!IsListEmpty(&devCtx->CmdDoneList))
    {
        PVIOVIDEO_CMD_ENTRY entry = CONTAINING_RECORD(RemoveHeadList(&devCtx->CmdDoneList),
                                                      VIOVIDEO_CMD_ENTRY,
                                                      ListEntry);
        if (entry->Request != NULL && WdfRequestUnmarkCancelable(entry->Request) == STATUS_CANCELLED)
        {
            entry->Request = NULL;
        }
        WdfSpinLockRelease(devCtx->CmdQueueLock);
        VioVideoCompleteEntry(devCtx, entry);
        WdfSpinLockAcquire(devCtx->CmdQueueLock);
        VioVideoEntryReleaseLocked(devCtx, entry);
    }
    WdfSpinLockRelease(devCtx->CmdQueueLock);
    WdfWaitLockRelease(devCtx->StreamLock);
}

NTSTATUS VioVideoInitialize(IN WDFDEVICE Device)
{
    NTSTATUS status = STATUS_SUCCESS;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    ULONGLONG hostFeatures, guestFeatures = 0;
    VIRTIO_WDF_QUEUE_PARAM params[VIOVIDEO_QUEUE_COUNT];
    PVIOQUEUE vqs[VIOVIDEO_QUEUE_COUNT] = {0};

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);

    ExInitializeRundownProtection(&devCtx->DpcRundown);
    WdfObjectAcquireLock(Device);

    hostFeatures = VirtIOWdfGetDeviceFeatures(&devCtx->VDevice);
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s host features 0x%llx\n", __FUNCTION__, hostFeatures);
    /* The driver registers its own contiguous memory as guest pages for the device */
    if (!virtio_is_feature_enabled(hostFeatures, VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES))
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_PNP,
                    "%s device does not offer VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES\n",
                    __FUNCTION__);
        status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }
    virtio_feature_enable(guestFeatures, VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES);

    status = VirtIOWdfSetDriverFeatures(&devCtx->VDevice, guestFeatures, 0);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VirtIOWdfSetDriverFeatures failed with %x\n", status);
        goto Exit;
    }

    /* Queue 0 carries commands, queue 1 carries events; both share the interrupt */
    params[0].Interrupt = devCtx->Interrupt;
    params[1].Interrupt = devCtx->Interrupt;
    status = VirtIOWdfInitQueues(&devCtx->VDevice, VIOVIDEO_QUEUE_COUNT, vqs, params);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VirtIOWdfInitQueues failed with %x\n", status);
        VirtIOWdfSetDriverFailed(&devCtx->VDevice);
        goto Exit;
    }
    devCtx->CmdVirtQueue = vqs[0];
    devCtx->EventVirtQueue = vqs[1];
    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "%s queues %p %p ready, features 0x%llx\n",
                __FUNCTION__,
                vqs[0],
                vqs[1],
                devCtx->VDevice.uFeatures);

    /* The response sizes determine the size of the command pool blocks */
    VirtIOWdfDeviceGet(&devCtx->VDevice, 0, &devCtx->Config, sizeof(devCtx->Config));
    if (devCtx->Config.version != 0 || devCtx->VDevice.VIODevice.info[0].num < 6)
    {
        /* At least one input, one output and one control chain are needed. */
        status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "%s version %u max_caps_length %u max_resp_length %u device '%.32s'\n",
                __FUNCTION__,
                devCtx->Config.version,
                devCtx->Config.max_caps_length,
                devCtx->Config.max_resp_length,
                devCtx->Config.device_name);
    devCtx->CapsSize = min(max(devCtx->Config.max_caps_length, VIOVIDEO_MIN_RESP_SIZE), VIOVIDEO_MAX_RESP_SIZE);
    devCtx->RespSize = min(max(devCtx->Config.max_resp_length, devCtx->CapsSize), VIOVIDEO_MAX_RESP_SIZE);

    status = VioVideoCommandPoolsInit(devCtx);
    if (!NT_SUCCESS(status))
    {
        goto Exit;
    }
    status = VioVideoEventBuffersInit(devCtx);
    if (!NT_SUCCESS(status))
    {
        goto Exit;
    }

    /* Notifies the device, must run after VirtIOWdfSetDriverOK */
    VirtIOWdfSetDriverOK(&devCtx->VDevice);
    devCtx->Failed = FALSE;
    devCtx->Stopping = FALSE;
    devCtx->Ready = TRUE;
    status = VioVideoEventBuffersPost(devCtx);
    if (!NT_SUCCESS(status))
    {
        devCtx->Ready = FALSE;
        goto Exit;
    }

Exit:
    WdfObjectReleaseLock(Device);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "<-- %s failed 0x%08x\n", __FUNCTION__, status);
    }
    return status;
}

VOID VioVideoTerminate(IN WDFDEVICE Device)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);

    /* KMDF has stopped the power-managed queue and disabled interrupts. */
    ExWaitForRundownProtectionRelease(&devCtx->DpcRundown);
    WdfWorkItemFlush(devCtx->CompletionWork);
    WdfWaitLockAcquire(devCtx->StreamLock, NULL);
    devCtx->Ready = FALSE;
    VioVideoCancelEvent(devCtx);

    WdfObjectAcquireLock(Device);
    VirtIOWdfDestroyQueues(&devCtx->VDevice);
    WdfObjectReleaseLock(Device);
    devCtx->CmdVirtQueue = NULL;
    devCtx->EventVirtQueue = NULL;

    /* Only after device reset can still-posted buffers be reclaimed. */
    while (!IsListEmpty(&devCtx->CmdPendingList))
    {
        PVIOVIDEO_CMD_ENTRY entry = CONTAINING_RECORD(RemoveHeadList(&devCtx->CmdPendingList),
                                                      VIOVIDEO_CMD_ENTRY,
                                                      ListEntry);
        NT_ASSERT(entry->Request == NULL && entry->SyncEvent == NULL);
        if (entry->Resource != NULL)
        {
            VioVideoResourceComplete(devCtx, entry->Resource);
        }
        VioVideoEntryReleaseLocked(devCtx, entry);
    }
    if (devCtx->Stream != NULL)
    {
        /* An application can be using a mapped pointer outside an IOCTL.
         * Retain the allocation until the open file is closed. Require
         * a fresh handle for the new device session. */
        if (devCtx->Stream->FileObject)
        {
            GetVideoFile(devCtx->Stream->FileObject)->Disconnected = TRUE;
        }
        else
        {
            VioVideoStreamDestroy(devCtx, devCtx->Stream);
        }
    }
    NT_ASSERT(devCtx->Stream || devCtx->AllocatedBytes == 0);

    devCtx->EventBuffers = NULL;
    devCtx->EventBufferCount = 0;
    VirtIOWdfDeviceFreeDmaMemoryByTag(&devCtx->VDevice.VIODevice, VIOVIDEO_DMA_TAG_EVT);

    VioVideoCommandPoolsFree(devCtx);
    WdfWaitLockRelease(devCtx->StreamLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- %s\n", __FUNCTION__);
}
