/*
 * Virtio block device include module.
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
#ifndef ___VIOSTOR_HW_HELPER_H___
#define ___VIOSTOR_HW_HELPER_H___

#include <ntddk.h>

#include <storport.h>

#include "osdep.h"
#include "virtio_pci.h"
#include "virtio.h"
#include "virtio_stor.h"

#include <srbhelper.h>

FORCEINLINE ULONG SrbGetCdbLenght(_In_ PVOID Srb)
{
    ULONG CdbLen32 = 0;
    UCHAR CdbLen8 = 0;
    SrbGetScsiData(Srb, &CdbLen8, &CdbLen32, NULL, NULL, NULL);
    return (CdbLen8 != 0) ? CdbLen8 : CdbLen32;
}

FORCEINLINE VOID SrbGetPnpInfo(_In_ PVOID Srb, ULONG *PnPFlags, ULONG *PnPAction)
{
    PSCSI_PNP_REQUEST_BLOCK pPnpSrb = NULL;
    PSRBEX_DATA_PNP pSrbExPnp = NULL;
    pSrbExPnp = (PSRBEX_DATA_PNP)SrbGetSrbExDataByType((PSTORAGE_REQUEST_BLOCK)Srb, SrbExDataTypePnP);
    if (pSrbExPnp != NULL)
    {
        *PnPFlags = pSrbExPnp->SrbPnPFlags;
        *PnPAction = pSrbExPnp->PnPAction;
    }
    else
    {
        pPnpSrb = (PSCSI_PNP_REQUEST_BLOCK)Srb;
        *PnPFlags = pPnpSrb->SrbPnPFlags;
        *PnPAction = pPnpSrb->PnPAction;
    }
}

static inline ULONG QueueToMessageId(PVOID DeviceExtension, ULONG QueueNumber)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (adaptExt->msix_has_config_vector)
    {
        QueueNumber++;
    }
    else
    {
        NT_ASSERT(QueueNumber == 0);
    }

    /* TODO Limit to msix_vectors to allow multiple queues per vector */
    return QueueNumber;
}

static inline ULONG MessageToDpcIdx(PVOID DeviceExtension, ULONG MessageId)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (adaptExt->msix_has_config_vector)
    {
        /* The config vector doesn't have a slot in adaptExt->dpc */
        MessageId--;
    }

    NT_ASSERT(MessageId >= 0);
    NT_ASSERT(MessageId < adaptExt->num_queues);

    return MessageId;
}

#define PSRB_TYPE                      PSTORAGE_REQUEST_BLOCK
#define PSRB_WMI_DATA                  PSRBEX_DATA_WMI
#define PSTOR_DEVICE_CAPABILITIES_TYPE PSTOR_DEVICE_CAPABILITIES_EX
#define SRB_EXTENSION(Srb)             SrbGetMiniportContext(Srb)
#define SRB_FUNCTION(Srb)              SrbGetSrbFunction(Srb)
#define SRB_CDB(Srb)                   SrbGetCdb(Srb)
#define SRB_CDB_LENGTH(Srb)            SrbGetCdbLenght(Srb)
#define SRB_FLAGS(Srb)                 SrbGetSrbFlags(Srb)
#define SRB_PATH_ID(Srb)               SrbGetPathId(Srb)
#define SRB_TARGET_ID(Srb)             SrbGetTargetId(Srb)
#define SRB_LUN(Srb)                   SrbGetLun(Srb)
#define SRB_DATA_BUFFER(Srb)           SrbGetDataBuffer(Srb)
#define SRB_DATA_TRANSFER_LENGTH(Srb)  SrbGetDataTransferLength(Srb)
#define SRB_LENGTH(Srb)                SrbGetSrbLength(Srb)
#define SRB_WMI_DATA(Srb)              (PSRBEX_DATA_WMI) SrbGetSrbExDataByType((PSTORAGE_REQUEST_BLOCK)Srb, SrbExDataTypeWmi)
#define SRB_PNP_DATA(Srb)              (PSRBEX_DATA_PNP) SrbGetSrbExDataByType((PSTORAGE_REQUEST_BLOCK)Srb, SrbExDataTypePnP)
#define SRB_GET_SENSE_INFO(Srb, senseInfoBuffer, senseInfoBufferLen)                                                   \
    SrbGetScsiData(Srb, NULL, NULL, NULL, &senseInfoBuffer, &senseInfoBufferLen)
#define SRB_GET_SENSE_INFO_BUFFER(Srb, senseInfoBuffer) senseInfoBuffer = SrbGetSenseInfoBuffer(Srb)
#define SRB_GET_SENSE_INFO_BUFFER_LENGTH(Srb, senseInfoBufferLength)                                                   \
    senseInfoBufferLength = SrbGetSenseInfoBufferLength(Srb)
#define SRB_GET_PNP_INFO(Srb, PnPFlags, PnPAction) SrbGetPnpInfo(Srb, &PnPFlags, &PnPAction)
#define SRB_SET_SCSI_STATUS(Srb, status)           SrbSetScsiData(Srb, NULL, NULL, &status, NULL, NULL)
#define SRB_SET_SRB_STATUS(Srb, status)            SrbSetSrbStatus(Srb, status)
#define SRB_SET_DATA_TRANSFER_LENGTH(Srb, Len)     SrbSetDataTransferLength(Srb, Len)

BOOLEAN
RhelDoReadWrite(IN PVOID DeviceExtension, IN PSRB_TYPE Srb);

BOOLEAN
RhelDoFlush(IN PVOID DeviceExtension, IN PSRB_TYPE Srb, IN BOOLEAN resend, BOOLEAN bIsr);

BOOLEAN
RhelDoUnMap(IN PVOID DeviceExtension, IN PSRB_TYPE Srb);

VOID RhelShutDown(IN PVOID DeviceExtension);

ULONGLONG
RhelGetLba(IN PVOID DeviceExtension, IN PCDB Cdb);

ULONG
RhelGetSectors(IN PVOID DeviceExtension, IN PCDB Cdb);

BOOLEAN
RhelGetSerialNumber(IN PVOID DeviceExtension, IN PSRB_TYPE Srb);

/* Device Memory Buffer request bouncing. */

/* Bounce this request through one DMB run as [out_hdr][payload][status],
 * build srbExt->sg[] with DMB offsets (one payload descriptor per size_max
 * bytes) and set srbExt->out / ->in. A device-read payload (payloadToDevice)
 * is copied in now; a device-written payload is copied out to @payloadVa at
 * completion. @payloadVa may be NULL / @payloadLen 0 for a request with no
 * data (flush). VIRTIO_DMB_FULL: retry later; VIRTIO_DMB_TOO_BIG: fail. */
virtio_dmb_map_result VioStorDmbMapRequest(IN PVOID DeviceExtension,
                                           IN PSRB_EXTENSION srbExt,
                                           IN PVOID payloadVa,
                                           IN ULONG payloadLen,
                                           IN BOOLEAN payloadToDevice);

/* Free the DMB run of a request that will not be completed by the device.
 * A no-op if the request holds no run. */
VOID VioStorDmbRelease(IN PVOID DeviceExtension, IN PSRB_EXTENSION srbExt);

/* Finish a bounced request: copy the status byte back, copy out a
 * device-written payload, and free the DMB run unless @keepRun is set, as
 * for a request that RhelDoFlush() resends in the same run. A request
 * without a run completes with VIRTIO_BLK_S_IOERR. */
VOID VioStorDmbCompleteRequest(IN PVOID DeviceExtension, IN PSRB_EXTENSION srbExt, IN BOOLEAN keepRun);

VOID RhelGetDiskGeometry(IN PVOID DeviceExtension);

VOID VioStorCompleteRequest(IN PVOID DeviceExtension, IN ULONG MessageID, IN BOOLEAN bIsr);

PVOID
VioStorPoolAlloc(IN PVOID DeviceExtension, IN SIZE_T size);

VOID VioStorVQLock(IN PVOID DeviceExtension, IN ULONG MessageID, IN OUT PSTOR_LOCK_HANDLE LockHandle, IN BOOLEAN isr);

VOID VioStorVQUnlock(IN PVOID DeviceExtension, IN ULONG MessageID, IN PSTOR_LOCK_HANDLE LockHandle, IN BOOLEAN isr);

VOID CompleteRequestWithStatus(IN PVOID DeviceExtension, IN PSRB_TYPE Srb, IN UCHAR status);

extern VirtIOSystemOps VioStorSystemOps;

#endif ___VIOSTOR_HW_HELPER_H___
