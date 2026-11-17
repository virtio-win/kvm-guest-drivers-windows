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

#pragma once

#define INITGUID

#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h> // required for GUID_BUS_INTERFACE_STANDARD

#include "trace.h"
#include "osdep.h"
#include "virtiofs.h"
#include "virtio_pci.h"
#include "virtio.h"
#include "VirtIOWdf.h"
#include "fuse.h"

#define VIRT_FS_DMAR                   1

#define VIRT_FS_MEMORY_TAG             ((ULONG)'sf_V')

#define VIRT_FS_ENABLE_INDIRECT        1
#define VIRT_FS_INDIRECT_AREA_PAGES    4
#define VIRT_FS_INDIRECT_PAGE_CAPACITY 256
#define VIRT_FS_INDIRECT_AREA_CAPACITY (VIRT_FS_INDIRECT_AREA_PAGES * VIRT_FS_INDIRECT_PAGE_CAPACITY)
#define VIRT_FS_MAX_QUEUE_SIZE         1024

enum
{
    VQ_TYPE_HIPRIO = 0,
    VQ_TYPE_REQUEST = 1,
    VQ_TYPE_MAX = 2
};

typedef struct _VIRTIO_FS_CONFIG
{
    CHAR Tag[MAX_FILE_SYSTEM_NAME];
    UINT32 RequestQueues;

} VIRTIO_FS_CONFIG, *PVIRTIO_FS_CONFIG;

typedef struct _VIRTIO_FS_REQUEST
{
    SINGLE_LIST_ENTRY ListEntry;

    // The memory object of the allocated virtio fs request. Required because
    // virtio fs requests are allocated from a look aside list.
    WDFMEMORY Handle;

    WDFREQUEST Request;

#if !VIRT_FS_DMAR
    // Device-readable part.
    PMDL InputBuffer;
    size_t InputBufferLength;

    // Device-writable part.
    PMDL OutputBuffer;
    size_t OutputBufferLength;
#else
    VIRTIO_DMA_TRANSACTION_PARAMS H2D_Params;
    VIRTIO_DMA_TRANSACTION_PARAMS D2H_Params;
    struct virtqueue *VQ;
    WDFSPINLOCK VQ_Lock;
    BOOLEAN Use_Indirect;
    BOOLEAN Cancellable;
    struct VirtIOBufferDescriptor SGTable[VIRT_FS_MAX_QUEUE_SIZE];
    PMDL Mdl;
    // Links the request into DmbWaitList while it waits for DMB space.
    LIST_ENTRY DmbWaitEntry;
    BOOLEAN DmbRetried;
    // The request is counted in DmbHolders.
    BOOLEAN DmbHolder;
    // VirtFsResubmitDmbWaiters took the request off DmbWaitList; if it has to
    // wait again it goes back to the head.
    BOOLEAN DmbWoken;
    // The request is being submitted, and a cancel that arrived meanwhile is
    // left to the submitting path. See VirtFsEndSubmit().
    BOOLEAN Submitting;
    BOOLEAN CancelDeferred;
#endif
} VIRTIO_FS_REQUEST, *PVIRTIO_FS_REQUEST;

// Per-request context for IOCTL_VIRTFS_FUSE_REQUEST_READ. The caller's read buffer
// is probed and locked by VirtFsEvtIoInCallerContext in the requestor's context; the
// resulting memory object is a child of the request, so the framework releases it
// when the request completes on any path. HandleFuseRead takes the buffer from here.
typedef struct _VIRTIO_FS_READ_REQUEST_CONTEXT
{
    WDFMEMORY LockedReadBuffer;
} VIRTIO_FS_READ_REQUEST_CONTEXT, *PVIRTIO_FS_READ_REQUEST_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VIRTIO_FS_READ_REQUEST_CONTEXT, GetReadRequestContext);

typedef struct _DEVICE_CONTEXT
{

    VIRTIO_WDF_DRIVER VDevice;
    UINT32 NumQueues;
    UINT32 QueueSize;
    struct virtqueue **VirtQueues;
    BOOLEAN UseIndirect;
    BOOLEAN SplitToPages;
    PVOID IndirectVA;
    PHYSICAL_ADDRESS IndirectPA;

    WDFINTERRUPT WdfInterrupt[VQ_TYPE_MAX];
    WDFSPINLOCK *VirtQueueLocks;

    WDFLOOKASIDE RequestsLookaside;
    SINGLE_LIST_ENTRY RequestsList;
    WDFSPINLOCK RequestsLock;

    // Requests that found the Device Memory Buffer full, in arrival order, and
    // the number of requests that may hold DMB space (see VirtFsStartTx).
    // DmbParks counts additions to DmbWaitList. DmbDraining is set while
    // VirtFsResubmitDmbWaiters runs, and DmbWakePending asks it for another
    // round. All are protected by RequestsLock.
    LIST_ENTRY DmbWaitList;
    LONG DmbHolders;
    ULONG DmbParks;
    BOOLEAN DmbDraining;
    BOOLEAN DmbWakePending;

} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext);

#ifndef _IRQL_requires_
#define _IRQL_requires_(level)
#endif

//
// WDFDRIVER Events
//

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD VirtFsEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP VirtFsEvtDeviceContextCleanup;

// Context cleanup callbacks generally run at IRQL <= DISPATCH_LEVEL but
// WDFDRIVER context cleanup is guaranteed to run at PASSIVE_LEVEL.
// Annotate the prototype to make static analysis happy.
EVT_WDF_OBJECT_CONTEXT_CLEANUP
_IRQL_requires_(PASSIVE_LEVEL) VirtFsEvtDriverContextCleanup;

EVT_WDF_DEVICE_PREPARE_HARDWARE VirtFsEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE VirtFsEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY VirtFsEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT VirtFsEvtDeviceD0Exit;

EVT_WDF_INTERRUPT_ISR VirtFsEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC VirtFsEvtInterruptDpc;
EVT_WDF_INTERRUPT_ENABLE VirtFsEvtInterruptEnable;
EVT_WDF_INTERRUPT_DISABLE VirtFsEvtInterruptDisable;

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VirtFsEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_STOP VirtFsEvtIoStop;
EVT_WDF_IO_IN_CALLER_CONTEXT VirtFsEvtIoInCallerContext;

typedef enum _VIRT_FS_DEQUEUE_WDF_RESULT
{
    // No request on RequestsList refers to the WDF request.
    VirtFsWdfRequestNotFound,
    // The request no longer refers to it; the caller completes it.
    VirtFsWdfRequestCleared,
    // The request is being submitted; the submitting path completes it.
    VirtFsWdfRequestDeferred,
} VIRT_FS_DEQUEUE_WDF_RESULT;

BOOLEAN VirtFsDequeueRequest(PDEVICE_CONTEXT Context, PVIRTIO_FS_REQUEST Req);
VIRT_FS_DEQUEUE_WDF_RESULT VirtFsDequeueWdfRequest(PDEVICE_CONTEXT Context, WDFREQUEST WdfRequest);
#if VIRT_FS_DMAR
VOID VirtFsResubmitDmbWaiters(PDEVICE_CONTEXT Context);
VOID VirtFsDropRequests(PDEVICE_CONTEXT Context);
BOOLEAN VirtFsReleaseTransfers(PDEVICE_CONTEXT Context, PVIRTIO_FS_REQUEST Request);
#endif
NTSTATUS AllocateVirtFSRequest(IN PDEVICE_CONTEXT Context, OUT PVIRTIO_FS_REQUEST *Request, PVOID InBuf);
void FreeVirtFsRequest(IN PVIRTIO_FS_REQUEST Request);
