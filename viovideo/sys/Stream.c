/*
 * This file keeps track of the streams and resources created by user-mode clients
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
#include "Stream.tmh"
#endif

/* All stream and resource transitions run at PASSIVE_LEVEL under StreamLock.
 * Busy buffers stay charged until the device returns them, even on cancellation. */
#define VIOVIDEO_DMA_BUDGET     (256u * 1024u * 1024u)
#define VIOVIDEO_RESOURCE_LIMIT 64

/* Only the owning process can map a payload. A file object may be duplicated,
 * so file cleanup alone cannot guarantee that the mapping process is alive.
 * Serialize process exit against explicit revocation and device teardown.
 * Never acquire StreamLock or wait for device I/O in this callback.
 * The device owns the work item and the worker rechecks the current stream. */
static LIST_ENTRY ActiveStreams;
static LIST_ENTRY MappedResources;
static FAST_MUTEX MappingLock;
static BOOLEAN NotifyRegistered;

static VOID VioVideoUnmapLocked(PVIOVIDEO_RESOURCE Resource)
{
    KAPC_STATE apc;
    BOOLEAN attach = Resource->Owner != PsGetCurrentProcess();
    if (attach)
    {
        KeStackAttachProcess(Resource->Owner, &apc);
    }
    MmUnmapLockedPages(Resource->UserVa, Resource->Mdl);
    if (attach)
    {
        KeUnstackDetachProcess(&apc);
    }
    RemoveEntryList(&Resource->MappingLink);
    Resource->UserVa = NULL;
}

VOID VioVideoTrackOwner(PVIOVIDEO_STREAM Stream, WDFWORKITEM WorkItem)
{
    Stream->ExitWork = WorkItem;
    ObReferenceObject(Stream->Owner);
    ExAcquireFastMutex(&MappingLock);
    InsertTailList(&ActiveStreams, &Stream->OwnerLink);
    ExReleaseFastMutex(&MappingLock);
}

static VOID VioVideoProcessNotify(PEPROCESS Process, HANDLE ProcessId, PPS_CREATE_NOTIFY_INFO CreateInfo)
{
    PLIST_ENTRY item, next;
    UNREFERENCED_PARAMETER(ProcessId);
    if (CreateInfo != NULL)
    {
        return;
    }
    ExAcquireFastMutex(&MappingLock);
    for (item = MappedResources.Flink; item != &MappedResources; item = next)
    {
        PVIOVIDEO_RESOURCE res = CONTAINING_RECORD(item, VIOVIDEO_RESOURCE, MappingLink);
        next = item->Flink;
        if (res->Owner == Process)
        {
            VioVideoUnmapLocked(res);
        }
    }
    for (item = ActiveStreams.Flink; item != &ActiveStreams; item = item->Flink)
    {
        PVIOVIDEO_STREAM stream = CONTAINING_RECORD(item, VIOVIDEO_STREAM, OwnerLink);
        if (stream->Owner == Process)
        {
            InterlockedExchange(&stream->OwnerExited, TRUE);
            WdfWorkItemEnqueue(stream->ExitWork);
        }
    }
    ExReleaseFastMutex(&MappingLock);
}

NTSTATUS VioVideoMappingsInit(VOID)
{
    NTSTATUS status;
    InitializeListHead(&ActiveStreams);
    InitializeListHead(&MappedResources);
    ExInitializeFastMutex(&MappingLock);
    status = PsSetCreateProcessNotifyRoutineEx(VioVideoProcessNotify, FALSE);
    NotifyRegistered = NT_SUCCESS(status);
    return status;
}

VOID VioVideoMappingsCleanup(VOID)
{
    if (NotifyRegistered)
    {
        PsSetCreateProcessNotifyRoutineEx(VioVideoProcessNotify, TRUE);
        NT_ASSERT(IsListEmpty(&ActiveStreams));
        NT_ASSERT(IsListEmpty(&MappedResources));
        NotifyRegistered = FALSE;
    }
}

static VOID VioVideoRevokeMapping(PVIOVIDEO_RESOURCE Resource)
{
    if (Resource->Mdl == NULL)
    {
        return;
    }
    ExAcquireFastMutex(&MappingLock);
    if (Resource->UserVa != NULL)
    {
        VioVideoUnmapLocked(Resource);
    }
    ExReleaseFastMutex(&MappingLock);
    IoFreeMdl(Resource->Mdl);
    Resource->Mdl = NULL;
    ObDereferenceObject(Resource->Owner);
    Resource->Owner = NULL;
}

NTSTATUS VioVideoMapResource(PVIOVIDEO_RESOURCE Resource, UINT64 *Address)
{
    ULONG priority = NormalPagePriority | MdlMappingNoExecute;
    PMDL mdl;
    PVOID userAddress = NULL;

    if (Resource->Busy || Resource->Mapped)
    {
        return STATUS_DEVICE_BUSY;
    }
    /* Expose only dedicated, fully initialized payload pages. Never round
     * the mapping down into a neighbouring allocation or map a command. */
    if (BYTE_OFFSET(Resource->Va) != 0)
    {
        return STATUS_NOT_SUPPORTED;
    }
    mdl = IoAllocateMdl(Resource->Va, (ULONG)ROUND_TO_PAGES(Resource->Size), FALSE, FALSE, NULL);
    if (mdl == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MmBuildMdlForNonPagedPool(mdl);
    if (Resource->QueueType == VIRTIO_VIDEO_QUEUE_TYPE_OUTPUT)
    {
        priority |= MdlMappingNoWrite;
    }
    __try
    {
        userAddress = MmMapLockedPagesSpecifyCache(mdl, UserMode, MmCached, NULL, FALSE, priority);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        userAddress = NULL;
    }
    if (userAddress == NULL)
    {
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Resource->Mdl = mdl;
    Resource->Owner = PsGetCurrentProcess();
    ObReferenceObject(Resource->Owner);
    Resource->UserVa = userAddress;
    Resource->Mapped = TRUE;
    ExAcquireFastMutex(&MappingLock);
    InsertTailList(&MappedResources, &Resource->MappingLink);
    ExReleaseFastMutex(&MappingLock);
    *Address = (UINT64)(ULONG_PTR)userAddress;
    return STATUS_SUCCESS;
}

static VOID VioVideoResourceFree(PDEVICE_CONTEXT DevExt, PVIOVIDEO_RESOURCE Resource)
{
    VioVideoRevokeMapping(Resource);
    DevExt->AllocatedBytes -= ROUND_TO_PAGES(Resource->Size);
    DevExt->AllocatedResources--;
    WdfObjectDelete(Resource->Buffer);
    ExFreePoolWithTag(Resource, VIOVIDEO_POOL_TAG);
}

VOID VioVideoResourceComplete(PDEVICE_CONTEXT DevExt, PVIOVIDEO_RESOURCE Resource)
{
    DevExt->Outstanding--;
    Resource->Busy = FALSE;
    if (Resource->Retired)
    {
        VioVideoResourceFree(DevExt, Resource);
    }
}

VOID VioVideoResourceRetire(PDEVICE_CONTEXT DevExt, PVIOVIDEO_RESOURCE Resource)
{
    RemoveEntryList(&Resource->ListEntry);
    Resource->Retired = TRUE;
    if (!Resource->Busy)
    {
        VioVideoResourceFree(DevExt, Resource);
    }
}

VOID VioVideoResourceDestroyAll(PDEVICE_CONTEXT DevExt, PVIOVIDEO_STREAM Stream, ULONG QueueType)
{
    PLIST_ENTRY entry, next;

    for (entry = Stream->ResourceList.Flink; entry != &Stream->ResourceList; entry = next)
    {
        PVIOVIDEO_RESOURCE resource = CONTAINING_RECORD(entry, VIOVIDEO_RESOURCE, ListEntry);
        next = entry->Flink;
        if (QueueType == 0 || resource->QueueType == QueueType)
        {
            VioVideoResourceRetire(DevExt, resource);
        }
    }
}

PVIOVIDEO_RESOURCE VioVideoResourceFind(PVIOVIDEO_STREAM Stream, ULONG ResourceId, ULONG QueueType)
{
    PLIST_ENTRY entry;

    for (entry = Stream->ResourceList.Flink; entry != &Stream->ResourceList; entry = entry->Flink)
    {
        PVIOVIDEO_RESOURCE resource = CONTAINING_RECORD(entry, VIOVIDEO_RESOURCE, ListEntry);
        if (resource->ResourceId == ResourceId && resource->QueueType == QueueType)
        {
            return resource;
        }
    }
    return NULL;
}

PVIOVIDEO_RESOURCE VioVideoResourceCreate(PDEVICE_CONTEXT DevExt, PVIOVIDEO_STREAM Stream, ULONG QueueType, SIZE_T Size)
{
    PVIOVIDEO_RESOURCE resource;

    if (DevExt->NextResourceId == 0 || DevExt->AllocatedResources >= VIOVIDEO_RESOURCE_LIMIT ||
        ROUND_TO_PAGES(Size) > VIOVIDEO_DMA_BUDGET - DevExt->AllocatedBytes)
    {
        return NULL;
    }
    resource = (PVIOVIDEO_RESOURCE)ExAllocatePoolZero(NonPagedPoolNx, sizeof(*resource), VIOVIDEO_POOL_TAG);
    if (resource == NULL)
    {
        return NULL;
    }
    /* One DMA range per resource. Keep its handle independent of the
     * current virtqueues so an open file can outlive a hardware reset. */
    if (!NT_SUCCESS(WdfCommonBufferCreate(DevExt->VDevice.DmaEnabler,
                                          ROUND_TO_PAGES(Size),
                                          WDF_NO_OBJECT_ATTRIBUTES,
                                          &resource->Buffer)))
    {
        ExFreePoolWithTag(resource, VIOVIDEO_POOL_TAG);
        return NULL;
    }
    resource->Va = WdfCommonBufferGetAlignedVirtualAddress(resource->Buffer);
    RtlZeroMemory(resource->Va, ROUND_TO_PAGES(Size));
    resource->QueueType = QueueType;
    resource->Size = Size;
    DevExt->AllocatedBytes += ROUND_TO_PAGES(Size);
    DevExt->AllocatedResources++;
    resource->ResourceId = DevExt->NextResourceId++;
    InsertTailList(&Stream->ResourceList, &resource->ListEntry);
    return resource;
}

VOID VioVideoStreamDestroy(PDEVICE_CONTEXT DevExt, PVIOVIDEO_STREAM Stream)
{
    VioVideoResourceDestroyAll(DevExt, Stream, 0);
    WdfSpinLockAcquire(DevExt->EventQueueLock);
    DevExt->EventStreamId = 0;
    DevExt->EventRingCount = 0;
    WdfSpinLockRelease(DevExt->EventQueueLock);
    VioVideoCancelEvent(DevExt);
    DevExt->Stream = NULL;
    if (Stream->Owner)
    {
        ExAcquireFastMutex(&MappingLock);
        RemoveEntryList(&Stream->OwnerLink);
        ExReleaseFastMutex(&MappingLock);
        ObDereferenceObject(Stream->Owner);
    }
    ExFreePoolWithTag(Stream, VIOVIDEO_POOL_TAG);
}

/* A failed destroy does not revoke the device's access to guest memory. */
NTSTATUS VioVideoCloseStream(PDEVICE_CONTEXT DevExt, PVIOVIDEO_STREAM Stream)
{
    struct virtio_video_stream_destroy cmd = {0};
    NTSTATUS status;

    VioVideoStreamClearQueues(DevExt, Stream);
    cmd.hdr.type = VIRTIO_VIDEO_CMD_STREAM_DESTROY;
    cmd.hdr.stream_id = Stream->StreamId;
    status = VioVideoCommandSync(DevExt, VIRTIO_VIDEO_RESP_OK_NODATA, &cmd, sizeof(cmd), NULL, 0, NULL, 0, NULL);
    if (NT_SUCCESS(status))
    {
        VioVideoStreamDestroy(DevExt, Stream);
    }
    return status;
}

PVIOVIDEO_STREAM VioVideoStreamCreate(PDEVICE_CONTEXT DevExt, WDFFILEOBJECT FileObject)
{
    PVIOVIDEO_STREAM stream;

    stream = (PVIOVIDEO_STREAM)ExAllocatePoolZero(NonPagedPoolNx, sizeof(*stream), VIOVIDEO_POOL_TAG);
    if (stream != NULL)
    {
        /* An idle event read must never consume the next stream's events. */
        VioVideoCancelEvent(DevExt);
        stream->FileObject = FileObject;
        InitializeListHead(&stream->ResourceList);
        /* The exclusive session has one stream slot. Reuse it only after
         * the device has acknowledged destruction of the previous stream. */
        stream->StreamId = 1;
        DevExt->Stream = stream;
        /* Drain completions left on the event queue with delivery disabled
         * before sending STREAM_CREATE for the next occupant of the slot. */
        VioVideoProcessEvents(DevExt);
        WdfSpinLockAcquire(DevExt->EventQueueLock);
        DevExt->EventStreamId = stream->StreamId;
        WdfSpinLockRelease(DevExt->EventQueueLock);
    }
    return stream;
}
