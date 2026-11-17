/*
 * This file contains various virtio queue related routines.
 *
 * Copyright (c) 2008-2017 Red Hat, Inc.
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
#include "virtio_stor_hw_helper.h"
#include "virtio_stor_utils.h"
#include "VirtIODmb.h"
#include <limits.h>

#if defined(EVENT_TRACING)
#include "virtio_stor_hw_helper.tmh"
#endif

#define SET_VA_PA()                                                                                                    \
    {                                                                                                                  \
        ULONG len;                                                                                                     \
        va = adaptExt->indirect ? srbExt->desc : NULL;                                                                 \
        pa = va ? StorPortGetPhysicalAddress(DeviceExtension, NULL, va, &len).QuadPart : 0;                            \
    }

virtio_dmb_map_result VioStorDmbMapRequest(IN PVOID DeviceExtension,
                                           IN PSRB_EXTENSION srbExt,
                                           IN PVOID payloadVa,
                                           IN ULONG payloadLen,
                                           IN BOOLEAN payloadToDevice)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    /* A device that completes the request without writing the status
     * reports an error, not whatever the slot held before. */
    static const UCHAR statusPreset = VIRTIO_BLK_S_IOERR;
    VirtIODmbSeg segs[3] = {0};
    virtio_dmb_map_result map;
    unsigned out, in;

    if (payloadLen > 0 && payloadVa == NULL)
    {
        return VIRTIO_DMB_TOO_BIG;
    }
    segs[0].va = &srbExt->vbr.out_hdr;
    segs[0].len = sizeof(srbExt->vbr.out_hdr);
    segs[0].to_device = TRUE;
    segs[1].va = payloadVa;
    segs[1].len = payloadLen;
    segs[1].to_device = payloadToDevice;
    segs[2].va = &srbExt->vbr.status;
    segs[2].len = sizeof(srbExt->vbr.status);
    segs[2].preset = &statusPreset;
    segs[2].preset_len = sizeof(statusPreset);

    map = virtio_dmb_req_map(&adaptExt->vdev,
                             &srbExt->dmb,
                             segs,
                             ARRAYSIZE(segs),
                             adaptExt->dmb_seg_size,
                             srbExt->sg,
                             adaptExt->dmb_max_descs,
                             &out,
                             &in);
    srbExt->out = out;
    srbExt->in = in;
    return map;
}

VOID VioStorDmbRelease(IN PVOID DeviceExtension, IN PSRB_EXTENSION srbExt)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    virtio_dmb_req_release(&adaptExt->vdev, &srbExt->dmb);
}

VOID VioStorDmbCompleteRequest(IN PVOID DeviceExtension, IN PSRB_EXTENSION srbExt, IN BOOLEAN keepRun)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    /* Read the status byte once; the completion path uses this copy. No run
     * means no data reached the guest buffer. */
    if (virtio_dmb_req_copy_out(&adaptExt->vdev, &srbExt->dmb, 2, sizeof(srbExt->vbr.status)) == 0)
    {
        srbExt->vbr.status = VIRTIO_BLK_S_IOERR;
    }

    /* Copy a device-written payload (read data, serial number) back into the
     * driver buffer. The length is the driver's own request size, never a
     * device-supplied value, so a hostile used.len cannot drive the copy. */
    virtio_dmb_req_copy_out(&adaptExt->vdev, &srbExt->dmb, 1, MAXULONG);

    if (!keepRun)
    {
        virtio_dmb_req_release(&adaptExt->vdev, &srbExt->dmb);
    }
}

/* Turn the run a completed request still holds into a flush: the header and
 * status segments of VioStorDmbMapRequest() stay where they are, the payload
 * gets no descriptor. The flush then needs no new run and cannot find the
 * DMB full halfway through a FUA write. */
static BOOLEAN VioStorDmbRemapFlush(IN PVOID DeviceExtension, IN PSRB_EXTENSION srbExt)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    VirtIODmbReq *req = &srbExt->dmb;
    static const UCHAR statusPreset = VIRTIO_BLK_S_IOERR;
    u64 offset;

    if (req->nseg != 3 || req->seg[0].len != sizeof(srbExt->vbr.out_hdr) ||
        req->seg[2].len != sizeof(srbExt->vbr.status) ||
        !virtio_dmb_va_to_offset(&adaptExt->vdev, req->run, req->total, &offset) ||
        !virtio_dmb_req_write(&adaptExt->vdev, req, 0, 0, &srbExt->vbr.out_hdr, sizeof(srbExt->vbr.out_hdr)) ||
        !virtio_dmb_req_write(&adaptExt->vdev, req, 2, 0, &statusPreset, sizeof(statusPreset)))
    {
        return FALSE;
    }
    srbExt->sg[0].physAddr.QuadPart = (LONGLONG)(offset + req->seg[0].off);
    srbExt->sg[0].length = sizeof(srbExt->vbr.out_hdr);
    srbExt->sg[1].physAddr.QuadPart = (LONGLONG)(offset + req->seg[2].off);
    srbExt->sg[1].length = sizeof(srbExt->vbr.status);
    srbExt->out = 1;
    srbExt->in = 1;
    return TRUE;
}

/* Turns a failed DMB mapping into the request's final status: retry later
 * when the DMB is momentarily full, fail when the request can never fit. */
static VOID VioStorDmbCompleteUnmapped(IN PVOID DeviceExtension, IN PSRB_TYPE Srb, IN virtio_dmb_map_result result)
{
    if (result == VIRTIO_DMB_FULL)
    {
        RhelDbgPrint(TRACE_LEVEL_WARNING, " DMB full, busy.\n");
        StorPortBusy(DeviceExtension, 2);
        CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_BUSY);
    }
    else
    {
        RhelDbgPrint(TRACE_LEVEL_ERROR, " Request does not fit the DMB.\n");
        CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
    }
}

static ULONG GetSrbQueueNumber(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    STARTIO_PERFORMANCE_PARAMETERS param;
    ULONG status;
    ULONG QueueNumber;

    if (adaptExt->num_queues <= 1)
    {
        return 0;
    }

    param.Size = sizeof(STARTIO_PERFORMANCE_PARAMETERS);
    status = StorPortGetStartIoPerfParams(DeviceExtension, (PSCSI_REQUEST_BLOCK)Srb, &param);
    if (status != STOR_STATUS_SUCCESS)
    {
        RhelDbgPrint(TRACE_LEVEL_ERROR, " StorPortGetStartIoPerfParams failed. srb %p status 0x%x.\n", Srb, status);
        return (ULONG)InterlockedIncrement(&adaptExt->rr_queue_index) % adaptExt->num_queues;
    }

    if (param.MessageNumber == 0)
    {
        QueueNumber = (ULONG)InterlockedIncrement(&adaptExt->rr_queue_index) % adaptExt->num_queues;
    }
    else
    {
        QueueNumber = (param.MessageNumber - 1) % adaptExt->num_queues;
    }

    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                 " srb %p, MessageNumber %lu, ChannelNumber %lu -> QueueNumber %lu\n",
                 Srb,
                 param.MessageNumber,
                 param.ChannelNumber,
                 QueueNumber);

    return QueueNumber;
}

BOOLEAN
RhelDoFlush(PVOID DeviceExtension, PSRB_TYPE Srb, BOOLEAN resend, BOOLEAN bIsr)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    PSRB_EXTENSION srbExt = SRB_EXTENSION(Srb);
    ULONG fragLen = 0UL;
    PVOID va = NULL;
    ULONGLONG pa = 0ULL;

    ULONG QueueNumber = 0;
    ULONG MessageId = 1;
    ULONG OldIrql = 0;
    BOOLEAN result = FALSE;
    bool notify = FALSE;
    STOR_LOCK_HANDLE LockHandle = {0};
    struct virtqueue *vq = NULL;
    PREQUEST_LIST element;

    SET_VA_PA();

    QueueNumber = resend ? srbExt->queue_number : GetSrbQueueNumber(DeviceExtension, Srb);
    MessageId = QueueToMessageId(DeviceExtension, QueueNumber);

    srbExt->queue_number = QueueNumber;
    vq = adaptExt->vq[QueueNumber];

    srbExt->vbr.out_hdr.sector = 0;
    srbExt->vbr.out_hdr.ioprio = 0;
    srbExt->vbr.req = (struct request *)Srb;
    srbExt->vbr.out_hdr.type = VIRTIO_BLK_T_FLUSH;
    srbExt->out = 1;
    srbExt->in = 1;

    if (adaptExt->dmb_mode.active)
    {
        virtio_dmb_map_result map = VIRTIO_DMB_MAPPED;

        /* A FUA write resends its own run, which VioStorCompleteRequest()
         * kept for this flush. */
        if (!resend || !virtio_dmb_req_mapped(&srbExt->dmb) || !VioStorDmbRemapFlush(DeviceExtension, srbExt))
        {
            if (resend)
            {
                VioStorDmbRelease(DeviceExtension, srbExt);
            }
            map = VioStorDmbMapRequest(DeviceExtension, srbExt, NULL, 0, TRUE);
        }
        if (map != VIRTIO_DMB_MAPPED)
        {
            VioStorDmbCompleteUnmapped(DeviceExtension, Srb, map);
            return TRUE;
        }
    }
    else
    {
        srbExt->sg[0].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &srbExt->vbr.out_hdr, &fragLen);
        srbExt->sg[0].length = sizeof(srbExt->vbr.out_hdr);
        srbExt->sg[1].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &srbExt->vbr.status, &fragLen);
        srbExt->sg[1].length = sizeof(srbExt->vbr.status);
    }

    if (!resend)
    {
        VioStorVQLock(DeviceExtension, MessageId, &LockHandle, FALSE);

        if (adaptExt->reset_in_progress_count)
        {
            VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);

            VioStorDmbRelease(DeviceExtension, srbExt);
            SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
            CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_BUS_RESET);
            return TRUE;
        }

        element = &adaptExt->processing_srbs[QueueNumber];

        ULONG_PTR id = element->next_id;

        if (id == 0)
        {
            id++;
        }

        srbExt->id = id;
        element->next_id = ++id;
    }
    else
    {
        if (adaptExt->reset_in_progress_count)
        {
            VioStorDmbRelease(DeviceExtension, srbExt);
            SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
            CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_BUS_RESET);
            return TRUE;
        }

        element = &adaptExt->processing_srbs[QueueNumber];
    }

    if (virtqueue_add_buf(vq, &srbExt->sg[0], srbExt->out, srbExt->in, (void *)srbExt->id, va, pa) ==
        VQ_ADD_BUFFER_SUCCESS)
    {
        notify = virtqueue_kick_prepare(vq);
        InsertTailList(&element->srb_list, &srbExt->vbr.list_entry);
        element->srb_cnt++;
        if (!resend)
        {
            VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
        }
        result = TRUE;
#ifdef DBG
        InterlockedIncrement((LONG volatile *)&adaptExt->inqueue_cnt);
#endif
    }
    else
    {
        if (!resend)
        {
            VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
        }
        VioStorDmbRelease(DeviceExtension, srbExt);
        RhelDbgPrint(TRACE_LEVEL_ERROR, " Can not add packet to queue %d.\n", QueueNumber);
        StorPortBusy(DeviceExtension, 2);
    }
    if (notify)
    {
        virtqueue_notify(vq);
    }

    return result;
}

BOOLEAN
RhelDoReadWrite(PVOID DeviceExtension, PSRB_TYPE Srb)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    PSRB_EXTENSION srbExt = SRB_EXTENSION(Srb);
    PVOID va = NULL;
    ULONGLONG pa = 0ULL;

    ULONG QueueNumber = 0;
    ULONG MessageId = 1;
    ULONG OldIrql = 0;
    BOOLEAN result = FALSE;
    bool notify = FALSE;
    STOR_LOCK_HANDLE LockHandle = {0};
    struct virtqueue *vq = NULL;
    PREQUEST_LIST element;

    SET_VA_PA();

    QueueNumber = GetSrbQueueNumber(DeviceExtension, Srb);

    if (adaptExt->dmb_mode.active)
    {
        /* Bounce the whole transfer through one DMB run: [out_hdr][data][status].
         * STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE gives us the data VA. */
        PVOID dataVa = SRB_DATA_BUFFER(Srb);
        ULONG dataLen = SRB_DATA_TRANSFER_LENGTH(Srb);
        BOOLEAN toDevice = (SRB_FLAGS(Srb) & SRB_FLAGS_DATA_OUT) != 0;

        virtio_dmb_map_result map = VioStorDmbMapRequest(DeviceExtension, srbExt, dataVa, dataLen, toDevice);
        if (map != VIRTIO_DMB_MAPPED)
        {
            VioStorDmbCompleteUnmapped(DeviceExtension, Srb, map);
            return TRUE;
        }
    }

    for (ULONG i = 0; i < adaptExt->num_queues; ++i)
    {
        MessageId = QueueToMessageId(DeviceExtension, QueueNumber);
        vq = adaptExt->vq[QueueNumber];
        RhelDbgPrint(TRACE_LEVEL_VERBOSE, " QueueNumber 0x%x vq = %p\n", QueueNumber, vq);

        VioStorVQLock(DeviceExtension, MessageId, &LockHandle, FALSE);

        if (adaptExt->reset_in_progress_count)
        {
            VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);

            VioStorDmbRelease(DeviceExtension, srbExt);
            SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
            CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_BUS_RESET);
            return TRUE;
        }

        element = &adaptExt->processing_srbs[QueueNumber];

        ULONG_PTR id = element->next_id;

        if (id == 0)
        {
            id++;
        }

        srbExt->id = id;
        element->next_id = ++id;

        if (virtqueue_add_buf(vq, &srbExt->sg[0], srbExt->out, srbExt->in, (void *)srbExt->id, va, pa) ==
            VQ_ADD_BUFFER_SUCCESS)
        {
            notify = virtqueue_kick_prepare(vq);
            InsertTailList(&element->srb_list, &srbExt->vbr.list_entry);
            element->srb_cnt++;
            srbExt->queue_number = QueueNumber;
            VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
#ifdef DBG
            InterlockedIncrement((LONG volatile *)&adaptExt->inqueue_cnt);
#endif
            result = TRUE;
            break;
        }

        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
        RhelDbgPrint(TRACE_LEVEL_VERBOSE, " Can not add packet to queue %d.\n", QueueNumber);
        QueueNumber = (QueueNumber + 1) % adaptExt->num_queues;
    }

    if (!result)
    {
        /* The request never reached a queue; release its DMB run. */
        VioStorDmbRelease(DeviceExtension, srbExt);
        RhelDbgPrint(TRACE_LEVEL_ERROR, " All queues full, calling StorPortBusy.\n");
        StorPortBusy(DeviceExtension, 2);
    }

    if (notify)
    {
        virtqueue_notify(vq);
    }

    if (adaptExt->num_queues > 1)
    {
        if (CHECKFLAG(adaptExt->perfFlags, STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO))
        {
            VioStorCompleteRequest(DeviceExtension, MessageId, FALSE);
        }
    }
    return result;
}

BOOLEAN
RhelDoUnMap(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    PSRB_EXTENSION srbExt = SRB_EXTENSION(Srb);

    PUNMAP_LIST_HEADER unmapList = NULL;
    USHORT blockDescrDataLength = 0;

    PVOID srbDataBuffer = SRB_DATA_BUFFER(Srb);
    ULONG srbDataBufferLength = SRB_DATA_TRANSFER_LENGTH(Srb);

    ULONG i = 0;
    PUNMAP_BLOCK_DESCRIPTOR BlockDescriptors = NULL;
    USHORT BlockDescrCount = 0;
    ULONG fragLen = 0UL;
    PREQUEST_LIST element;

    PVOID va = NULL;
    ULONGLONG pa = 0ULL;

    ULONG QueueNumber = 0;
    ULONG OldIrql = 0;
    ULONG MessageId = 1;
    BOOLEAN result = FALSE;
    BOOLEAN notify = FALSE;
    STOR_LOCK_HANDLE LockHandle = {0};
    struct virtqueue *vq = NULL;

    SET_VA_PA();

    unmapList = (PUNMAP_LIST_HEADER)srbDataBuffer;
    if (!(CHECKBIT(adaptExt->features, VIRTIO_BLK_F_DISCARD)) || (unmapList == NULL) ||
        (srbDataBufferLength < sizeof(*unmapList)))
    {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return FALSE;
    }

    REVERSE_BYTES_SHORT(&blockDescrDataLength, unmapList->BlockDescrDataLength);

    if (srbDataBufferLength < sizeof(*unmapList) + (ULONG)blockDescrDataLength)
    {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return FALSE;
    }

    BlockDescriptors = unmapList->Descriptors;
    BlockDescrCount = blockDescrDataLength / sizeof(UNMAP_BLOCK_DESCRIPTOR);

    /*
     * RhelGetDiskGeometry() never advertises more than MAX_DISCARD_SEGMENTS, so
     * the caller tried to exceed the advertised limit and we should just fail
     * the request. Doing something more sophisticated like splitting into
     * multiple requests is not needed.
     */
    if (BlockDescrCount > ARRAYSIZE(srbExt->blk_discard))
    {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return FALSE;
    }

    for (i = 0; i < BlockDescrCount; i++)
    {
        ULONGLONG blockDescrStartingLba;
        ULONG blockDescrLbaCount;
        REVERSE_BYTES_QUAD(&blockDescrStartingLba, BlockDescriptors[i].StartingLba);
        REVERSE_BYTES(&blockDescrLbaCount, BlockDescriptors[i].LbaCount);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                     "Count %d BlockDescrCount = %d blockDescrStartingLba = %llu blockDescrLbaCount = %lu\n",
                     i,
                     BlockDescrCount,
                     blockDescrStartingLba,
                     blockDescrLbaCount);
        srbExt->blk_discard[i].sector = blockDescrStartingLba * (adaptExt->info.blk_size / SECTOR_SIZE);
        srbExt->blk_discard[i].num_sectors = blockDescrLbaCount * (adaptExt->info.blk_size / SECTOR_SIZE);
        srbExt->blk_discard[i].flags = 0;
    }

    srbExt->vbr.out_hdr.sector = 0;
    srbExt->vbr.out_hdr.ioprio = 0;
    srbExt->vbr.req = (struct request *)Srb;
    srbExt->vbr.out_hdr.type = VIRTIO_BLK_T_DISCARD | VIRTIO_BLK_T_OUT;
    srbExt->out = 2;
    srbExt->in = 1;

    if (adaptExt->dmb_mode.active)
    {
        virtio_dmb_map_result map = VioStorDmbMapRequest(DeviceExtension,
                                                         srbExt,
                                                         &srbExt->blk_discard[0],
                                                         sizeof(blk_discard_write_zeroes) * BlockDescrCount,
                                                         TRUE);
        if (map != VIRTIO_DMB_MAPPED)
        {
            VioStorDmbCompleteUnmapped(DeviceExtension, Srb, map);
            return TRUE;
        }
    }
    else
    {
        srbExt->sg[0].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &srbExt->vbr.out_hdr, &fragLen);
        srbExt->sg[0].length = sizeof(srbExt->vbr.out_hdr);
        srbExt->sg[1].physAddr = MmGetPhysicalAddress(&srbExt->blk_discard[0]);
        srbExt->sg[1].length = sizeof(blk_discard_write_zeroes) * BlockDescrCount;
        srbExt->sg[2].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &srbExt->vbr.status, &fragLen);
        srbExt->sg[2].length = sizeof(srbExt->vbr.status);
    }

    QueueNumber = GetSrbQueueNumber(DeviceExtension, Srb);
    MessageId = QueueToMessageId(DeviceExtension, QueueNumber);

    srbExt->queue_number = QueueNumber;
    vq = adaptExt->vq[QueueNumber];
    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                 " QueueNumber 0x%x vq = %p type = %d\n",
                 QueueNumber,
                 vq,
                 srbExt->vbr.out_hdr.type);

    VioStorVQLock(DeviceExtension, MessageId, &LockHandle, FALSE);

    if (adaptExt->reset_in_progress_count)
    {
        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);

        VioStorDmbRelease(DeviceExtension, srbExt);
        SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
        CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_BUS_RESET);
        return TRUE;
    }

    element = &adaptExt->processing_srbs[QueueNumber];

    ULONG_PTR id = element->next_id;

    if (id == 0)
    {
        id++;
    }

    srbExt->id = id;
    element->next_id = ++id;

    if (virtqueue_add_buf(vq, &srbExt->sg[0], srbExt->out, srbExt->in, (void *)srbExt->id, va, pa) ==
        VQ_ADD_BUFFER_SUCCESS)
    {
        notify = virtqueue_kick_prepare(vq);
        InsertTailList(&element->srb_list, &srbExt->vbr.list_entry);
        element->srb_cnt++;
        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
#ifdef DBG
        InterlockedIncrement((LONG volatile *)&adaptExt->inqueue_cnt);
#endif
        result = TRUE;
    }
    else
    {
        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
        VioStorDmbRelease(DeviceExtension, srbExt);
        RhelDbgPrint(TRACE_LEVEL_ERROR, " Can not add packet to queue %d.\n", QueueNumber);
        StorPortBusy(DeviceExtension, 2);
    }
    if (notify)
    {
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " %s virtqueue_notify %d.\n", __FUNCTION__, QueueNumber);
        virtqueue_notify(vq);
    }
    return result;
}

BOOLEAN
RhelGetSerialNumber(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    ULONG QueueNumber = 0;
    ULONG OldIrql = 0;
    ULONG MessageId = 1;
    STOR_LOCK_HANDLE LockHandle = {0};
    struct virtqueue *vq = NULL;
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    PSRB_EXTENSION srbExt = SRB_EXTENSION(Srb);
    PVOID va = NULL;
    ULONGLONG pa = 0ULL;
    BOOLEAN result = FALSE;
    BOOLEAN notify = FALSE;
    ULONG fragLen = 0UL;
    PREQUEST_LIST element;

    SET_VA_PA();

    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " srbExt %p.\n", srbExt);

    QueueNumber = GetSrbQueueNumber(DeviceExtension, Srb);
    MessageId = QueueToMessageId(DeviceExtension, QueueNumber);

    srbExt->queue_number = QueueNumber;
    vq = adaptExt->vq[QueueNumber];

    srbExt->vbr.out_hdr.sector = 0;
    srbExt->vbr.out_hdr.ioprio = 0;
    srbExt->vbr.req = (struct request *)Srb;
    srbExt->vbr.out_hdr.type = VIRTIO_BLK_T_GET_ID | VIRTIO_BLK_T_IN;
    srbExt->out = 1;
    srbExt->in = 2;

    if (adaptExt->dmb_mode.active)
    {
        virtio_dmb_map_result map = VioStorDmbMapRequest(DeviceExtension,
                                                         srbExt,
                                                         &adaptExt->sn[0],
                                                         sizeof(adaptExt->sn),
                                                         FALSE);
        if (map != VIRTIO_DMB_MAPPED)
        {
            VioStorDmbCompleteUnmapped(DeviceExtension, Srb, map);
            return TRUE;
        }
    }
    else
    {
        srbExt->sg[0].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &srbExt->vbr.out_hdr, &fragLen);
        srbExt->sg[0].length = sizeof(srbExt->vbr.out_hdr);
        srbExt->sg[1].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &adaptExt->sn[0], &fragLen);
        srbExt->sg[1].length = sizeof(adaptExt->sn);
        srbExt->sg[2].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &srbExt->vbr.status, &fragLen);
        srbExt->sg[2].length = sizeof(srbExt->vbr.status);
    }

    VioStorVQLock(DeviceExtension, MessageId, &LockHandle, FALSE);

    if (adaptExt->reset_in_progress_count)
    {
        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);

        VioStorDmbRelease(DeviceExtension, srbExt);
        SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
        CompleteRequestWithStatus(DeviceExtension, Srb, SRB_STATUS_BUS_RESET);
        return TRUE;
    }

    element = &adaptExt->processing_srbs[QueueNumber];

    ULONG_PTR id = element->next_id;

    if (id == 0)
    {
        id++;
    }

    srbExt->id = id;
    element->next_id = ++id;

    if (virtqueue_add_buf(vq, &srbExt->sg[0], srbExt->out, srbExt->in, (void *)srbExt->id, va, pa) ==
        VQ_ADD_BUFFER_SUCCESS)
    {
        notify = virtqueue_kick_prepare(vq);
        InsertTailList(&element->srb_list, &srbExt->vbr.list_entry);
        element->srb_cnt++;
        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
        result = TRUE;
#ifdef DBG
        InterlockedIncrement((LONG volatile *)&adaptExt->inqueue_cnt);
#endif
    }
    else
    {
        VioStorVQUnlock(DeviceExtension, MessageId, &LockHandle, FALSE);
        VioStorDmbRelease(DeviceExtension, srbExt);
        RhelDbgPrint(TRACE_LEVEL_ERROR, " Can not add packet to queue %d.\n", QueueNumber);
        StorPortBusy(DeviceExtension, 2);
    }
    if (notify)
    {
        virtqueue_notify(vq);
    }

    return result;
}

VOID RhelShutDown(IN PVOID DeviceExtension)
{
    ULONG index;
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    virtio_device_reset(&adaptExt->vdev);
    virtio_delete_queues(&adaptExt->vdev);
    for (index = 0; index < adaptExt->num_queues; ++index)
    {
        adaptExt->vq[index] = NULL;
    }
    virtio_device_shutdown(&adaptExt->vdev);
}

ULONGLONG
RhelGetLba(IN PVOID DeviceExtension, IN PCDB Cdb)
{

    EIGHT_BYTE lba;
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    lba.AsULongLong = 0;

    switch (Cdb->CDB6GENERIC.OperationCode)
    {

        case SCSIOP_READ:
        case SCSIOP_WRITE:
        case SCSIOP_READ_CAPACITY:
        case SCSIOP_WRITE_VERIFY:
        case SCSIOP_VERIFY:
        case SCSIOP_UNMAP:
            {
                lba.Byte0 = Cdb->CDB10.LogicalBlockByte3;
                lba.Byte1 = Cdb->CDB10.LogicalBlockByte2;
                lba.Byte2 = Cdb->CDB10.LogicalBlockByte1;
                lba.Byte3 = Cdb->CDB10.LogicalBlockByte0;
            }
            break;
        case SCSIOP_READ6:
        case SCSIOP_WRITE6:
            {
                lba.Byte0 = Cdb->CDB6READWRITE.LogicalBlockMsb1;
                lba.Byte1 = Cdb->CDB6READWRITE.LogicalBlockMsb0;
                lba.Byte2 = Cdb->CDB6READWRITE.LogicalBlockLsb;
            }
            break;
        case SCSIOP_READ12:
        case SCSIOP_WRITE12:
        case SCSIOP_WRITE_VERIFY12:
            {
                REVERSE_BYTES(&lba, &Cdb->CDB12.LogicalBlock[0]);
            }
            break;
        case SCSIOP_READ16:
        case SCSIOP_WRITE16:
        case SCSIOP_READ_CAPACITY16:
        case SCSIOP_WRITE_VERIFY16:
        case SCSIOP_VERIFY16:
            {
                REVERSE_BYTES_QUAD(&lba, &Cdb->CDB16.LogicalBlock[0]);
            }
            break;
        default:
            {
                ASSERT(FALSE);
                return (ULONGLONG)-1;
            }
    }
    return (lba.AsULongLong * (adaptExt->info.blk_size / SECTOR_SIZE));
}

ULONG
RhelGetSectors(IN PVOID DeviceExtension, IN PCDB Cdb)
{
    FOUR_BYTE sector;
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    sector.AsULong = 0UL;

    switch (Cdb->CDB6GENERIC.OperationCode)
    {

        case SCSIOP_READ:
        case SCSIOP_WRITE:
        case SCSIOP_READ_CAPACITY:
        case SCSIOP_WRITE_VERIFY:
        case SCSIOP_VERIFY:
            {
                sector.Byte0 = Cdb->CDB10.TransferBlocksLsb;
                sector.Byte1 = Cdb->CDB10.TransferBlocksMsb;
            }
            break;
        case SCSIOP_READ16:
        case SCSIOP_WRITE16:
        case SCSIOP_READ_CAPACITY16:
        case SCSIOP_WRITE_VERIFY16:
        case SCSIOP_VERIFY16:
            {
                REVERSE_BYTES(&sector, &Cdb->CDB16.TransferLength[0]);
            }
            break;
        default:
            {
                ASSERT(FALSE);
                return (ULONGLONG)-1;
            }
    }
    return (sector.AsULong * (adaptExt->info.blk_size / SECTOR_SIZE));
}

VOID RhelGetDiskGeometry(IN PVOID DeviceExtension)
{
    u64 cap;
    u32 v;
    struct virtio_blk_geometry vgeo;

    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    adaptExt->features = virtio_get_features(&adaptExt->vdev);

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_BARRIER))
    {
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_BLK_F_BARRIER\n");
    }

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_RO))
    {
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_BLK_F_RO\n");
    }

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_SIZE_MAX))
    {
        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, size_max), &v, sizeof(v));
        adaptExt->info.size_max = v;
    }
    else
    {
        adaptExt->info.size_max = PAGE_SIZE;
    }

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_SEG_MAX))
    {
        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, seg_max), &v, sizeof(v));
        /* VirtIoBuildIo() uses info.seg_max as the upper bound for sgElement while
         * splitting SGL entries into srbExt->sg[VIRTIO_MAX_SG]. sg[0] holds the
         * request header and sg[sgElement] (one past the last data entry) holds
         * the status footer, so the highest data index (seg_max) must leave room
         * for that trailing footer slot: seg_max <= VIRTIO_MAX_SG - 2. A
         * misbehaving device could otherwise report a seg_max large enough to
         * make VirtIoBuildIo() write past the end of srbExt->sg[].
         */
        adaptExt->info.seg_max = min(v, VIRTIO_MAX_SG - 2);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_BLK_F_SEG_MAX = %d\n", adaptExt->info.seg_max);
    }

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_BLK_SIZE))
    {
        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, blk_size), &v, sizeof(v));
        adaptExt->info.blk_size = v;
    }
    else
    {
        adaptExt->info.blk_size = SECTOR_SIZE;
    }
    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_BLK_F_BLK_SIZE = %d\n", adaptExt->info.blk_size);

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_GEOMETRY))
    {
        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, geometry), &vgeo, sizeof(vgeo));
        adaptExt->info.geometry.cylinders = vgeo.cylinders;
        adaptExt->info.geometry.heads = vgeo.heads;
        adaptExt->info.geometry.sectors = vgeo.sectors;
        RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                     " VIRTIO_BLK_F_GEOMETRY. cylinders = %d  heads = %d  sectors = %d\n",
                     adaptExt->info.geometry.cylinders,
                     adaptExt->info.geometry.heads,
                     adaptExt->info.geometry.sectors);
    }

    virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, capacity), &cap, sizeof(cap));
    adaptExt->info.capacity = cap;
    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " device capacity = %08I64X\n", adaptExt->info.capacity);

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_TOPOLOGY))
    {
        virtio_get_config(&adaptExt->vdev,
                          FIELD_OFFSET(blk_config, physical_block_exp),
                          &adaptExt->info.physical_block_exp,
                          sizeof(adaptExt->info.physical_block_exp));
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " physical_block_exp = %d\n", adaptExt->info.physical_block_exp);

        virtio_get_config(&adaptExt->vdev,
                          FIELD_OFFSET(blk_config, alignment_offset),
                          &adaptExt->info.alignment_offset,
                          sizeof(adaptExt->info.alignment_offset));
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " alignment_offset = %d\n", adaptExt->info.alignment_offset);

        virtio_get_config(&adaptExt->vdev,
                          FIELD_OFFSET(blk_config, min_io_size),
                          &adaptExt->info.min_io_size,
                          sizeof(adaptExt->info.min_io_size));
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " min_io_size = %d\n", adaptExt->info.min_io_size);

        virtio_get_config(&adaptExt->vdev,
                          FIELD_OFFSET(blk_config, opt_io_size),
                          &adaptExt->info.opt_io_size,
                          sizeof(adaptExt->info.opt_io_size));
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " opt_io_size = %d\n", adaptExt->info.opt_io_size);
    }

    if (CHECKBIT(adaptExt->features, VIRTIO_BLK_F_DISCARD))
    {
        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, discard_sector_alignment), &v, sizeof(v));
        if (v > 0)
        {
            v = max(v, MIN_DISCARD_SECTOR_ALIGNMENT);
        }
        adaptExt->info.discard_sector_alignment = v << SECTOR_SHIFT;

        RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                     " discard_sector_alignment = %d\n",
                     adaptExt->info.discard_sector_alignment);

        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, max_discard_sectors), &v, sizeof(v));
        adaptExt->info.max_discard_sectors = v ? v : UINT_MAX;
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " max_discard_sectors = %d\n", adaptExt->info.max_discard_sectors);

        virtio_get_config(&adaptExt->vdev, FIELD_OFFSET(blk_config, max_discard_seg), &v, sizeof(v));
        adaptExt->info.max_discard_seg = min(v, MAX_DISCARD_SEGMENTS);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " max_discard_seg = %d\n", adaptExt->info.max_discard_seg);
    }
}

VOID VioStorVQLock(IN PVOID DeviceExtension, IN ULONG MessageID, IN OUT PSTOR_LOCK_HANDLE LockHandle, IN BOOLEAN isr)
{
    PADAPTER_EXTENSION adaptExt;
    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " ---> MessageID = %d isr = %d\n", MessageID, isr);

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    if (!isr)
    {
        if (adaptExt->msix_enabled)
        {
            if (adaptExt->num_queues > 1)
            {
                ULONG dpc_idx = MessageToDpcIdx(DeviceExtension, MessageID);
                StorPortAcquireSpinLock(DeviceExtension, DpcLock, &adaptExt->dpc[dpc_idx], LockHandle);
            }
            else
            {
                ULONG oldIrql = 0;
                StorPortAcquireMSISpinLock(DeviceExtension, MessageID, &oldIrql);
                LockHandle->Context.OldIrql = (KIRQL)oldIrql;
            }
        }
        else
        {
            StorPortAcquireSpinLock(DeviceExtension, InterruptLock, NULL, LockHandle);
        }
    }
    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " <--- MessageID = %d\n", MessageID);
}

VOID VioStorVQUnlock(IN PVOID DeviceExtension, IN ULONG MessageID, IN PSTOR_LOCK_HANDLE LockHandle, IN BOOLEAN isr)
{
    PADAPTER_EXTENSION adaptExt;
    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " ---> MessageID = %d isr = %d\n", MessageID, isr);
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (!isr)
    {
        if (adaptExt->msix_enabled)
        {
            if (adaptExt->num_queues > 1)
            {
                StorPortReleaseSpinLock(DeviceExtension, LockHandle);
            }
            else
            {
                StorPortReleaseMSISpinLock(DeviceExtension, MessageID, LockHandle->Context.OldIrql);
            }
        }
        else
        {
            StorPortReleaseSpinLock(DeviceExtension, LockHandle);
        }
    }
    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " <--- MessageID = %d\n", MessageID);
}
