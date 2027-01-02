/*
 * Internal type definitions and prototypes for the viovideo driver.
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
#if !defined(_PROTOTYPES_H_)
#define _PROTOTYPES_H_

#include "virtio.h"
#include "public.h"
#include "viovideo.h"
#include "trace.h"

/* The transport and the buffered IOCTLs use the same layout on all targets. */
C_ASSERT(sizeof(struct virtio_video_config) == 44);
C_ASSERT(sizeof(struct virtio_video_cmd_hdr) == 8);
C_ASSERT(sizeof(struct virtio_video_mem_entry) == 16);
C_ASSERT(sizeof(struct virtio_video_resource_create) == 88);
C_ASSERT(sizeof(struct virtio_video_resource_queue) == 64);
C_ASSERT(sizeof(struct virtio_video_resource_queue_resp) == 24);
C_ASSERT(sizeof(VIOVIDEO_RESOURCE_QUEUE_INPUT) == 24);

#define VIOVIDEO_POOL_TAG        'oVvV'
#define VIOVIDEO_DMA_TAG_CMD     'cVvV'
#define VIOVIDEO_DMA_TAG_EVT     'eVvV'

/* Number of command descriptors pre-allocated per device */
#define VIOVIDEO_CMD_POOL_SIZE   64
/* Events buffered while no IOCTL_VIOVIDEO_GET_EVENT is pending */
#define VIOVIDEO_EVENT_RING_SIZE 16
/* Size of the response area, bounded by the device max_resp_length */
#define VIOVIDEO_MIN_RESP_SIZE   512
#define VIOVIDEO_MAX_RESP_SIZE   8192
/* Command area: largest command followed by its memory entries */
#define VIOVIDEO_CMD_AREA_SIZE                                                                                         \
    (sizeof(struct virtio_video_resource_create) + VIRTIO_VIDEO_MAX_PLANES * sizeof(struct virtio_video_mem_entry))
/* Entries area: memory entries following a RESOURCE_CREATE command */
#define VIOVIDEO_ENTRIES_AREA_SIZE (VIRTIO_VIDEO_MAX_PLANES * sizeof(struct virtio_video_mem_entry))
/* Device accessible block of a command descriptor: [command][entries][response] */
#define VIOVIDEO_BLOCK_HEADER_SIZE (VIOVIDEO_CMD_AREA_SIZE + VIOVIDEO_ENTRIES_AREA_SIZE)
/* Time to wait for a synchronous command response, in milliseconds */
#define VIOVIDEO_COMMAND_TIMEOUT   5000

typedef struct virtqueue VIOQUEUE, *PVIOQUEUE;
typedef struct VirtIOBufferDescriptor VIO_SG, *PVIO_SG;

typedef struct _DEVICE_CONTEXT DEVICE_CONTEXT, *PDEVICE_CONTEXT;
typedef struct _VIOVIDEO_STREAM VIOVIDEO_STREAM, *PVIOVIDEO_STREAM;

/* A resource is a contiguous, device accessible memory block registered with the device */
typedef struct _VIOVIDEO_RESOURCE
{
    LIST_ENTRY ListEntry; /* VIOVIDEO_STREAM.ResourceList */
    ULONG ResourceId;
    ULONG QueueType;
    PVOID Va;
    SIZE_T Size;
    WDFCOMMONBUFFER Buffer;
    LIST_ENTRY MappingLink;
    PMDL Mdl;
    PEPROCESS Owner;
    PVOID UserVa;
    BOOLEAN Mapped;
    BOOLEAN Busy;    /* device or completion worker owns this buffer */
    BOOLEAN Retired; /* release when ownership returns */
} VIOVIDEO_RESOURCE, *PVIOVIDEO_RESOURCE;

struct _VIOVIDEO_STREAM
{
    ULONG StreamId;
    WDFFILEOBJECT FileObject;
    LIST_ENTRY OwnerLink;
    WDFWORKITEM ExitWork;
    LONG OwnerExited;
    PEPROCESS Owner;
    LIST_ENTRY ResourceList;
};

/*
 * A command descriptor carries one command through the command virtqueue.
 * Layout of the device accessible block: [command][entries][response].
 * Descriptors live on CmdFreeList, CmdPendingList or CmdDoneList, protected by CmdQueueLock.
 */
typedef struct _VIOVIDEO_CMD_ENTRY
{
    LIST_ENTRY ListEntry;
    PVOID Va;
    PHYSICAL_ADDRESS Pa;
    ULONG RespSize; /* writable length advertised for this submission */
    VIO_SG Sg[3];
    /* per-submission state */
    WDFREQUEST Request;          /* asynchronous owner, may be NULL */
    PKEVENT SyncEvent;           /* synchronous waiter, may be NULL */
    ULONG ExpectedType;          /* response type that means success */
    ULONG UsedLen;               /* bytes written by the device */
    NTSTATUS Status;             /* completion status for the owner */
    PVIOVIDEO_RESOURCE Resource; /* RESOURCE_QUEUE only */
    BOOLEAN OutputQueue;         /* RESOURCE_QUEUE only */
    PVOID OutputBuffer;          /* METHOD_BUFFERED system buffer of Request */
} VIOVIDEO_CMD_ENTRY, *PVIOVIDEO_CMD_ENTRY;

typedef struct _VIOVIDEO_FILE
{
    BOOLEAN Closing;
    BOOLEAN Disconnected; /* retain views across a power transition until file cleanup */
} VIOVIDEO_FILE, *PVIOVIDEO_FILE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VIOVIDEO_FILE, GetVideoFile);

struct _DEVICE_CONTEXT
{
    VIRTIO_WDF_DRIVER VDevice;
    WDFINTERRUPT Interrupt;
    EX_RUNDOWN_REF DpcRundown;
    BOOLEAN MessageSignaled;
    WDFDEVICE Device;
    BOOLEAN InterfaceRegistered;
    BOOLEAN Encoder;

    PVIOQUEUE CmdVirtQueue;
    PVIOQUEUE EventVirtQueue;
    BOOLEAN Stopping; /* no new commands while interrupts are being disabled */
    BOOLEAN Ready;    /* queues initialized and device marked OK */

    WDFSPINLOCK CmdQueueLock;
    LIST_ENTRY CmdFreeList;
    LIST_ENTRY CmdPendingList;
    LIST_ENTRY CmdDoneList;
    WDFWORKITEM CompletionWork;

    WDFSPINLOCK EventQueueLock;
    ULONG EventBufferCount;
    struct virtio_video_event *EventBuffers;
    PHYSICAL_ADDRESS EventBufferPa;
    struct virtio_video_event EventRing[VIOVIDEO_EVENT_RING_SIZE];
    ULONG EventRingHead;
    ULONG EventRingCount;
    WDFREQUEST EventRequest;
    ULONG EventStreamId;

    /* Serialize passive operations, never taken by the DPC or cancel callback. */
    WDFWORKITEM ExitWork;
    WDFWAITLOCK StreamLock;
    PVIOVIDEO_STREAM Stream;
    ULONG NextResourceId;
    SIZE_T AllocatedBytes;
    ULONG AllocatedResources;
    ULONG Outstanding;
    BOOLEAN Failed;

    struct virtio_video_config Config;
    ULONG RespSize;
    ULONG CapsSize;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext);

NTSTATUS VioVideoMappingsInit(VOID);
VOID VioVideoMappingsCleanup(VOID);
NTSTATUS VioVideoMapResource(PVIOVIDEO_RESOURCE Resource, UINT64 *Address);
EVT_WDF_IO_IN_CALLER_CONTEXT VioVideoInCallerContext;

/* Device.c */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDriverContextCleanup;
EVT_WDF_DRIVER_DEVICE_ADD VioVideoDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE VioVideoEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE _IRQL_requires_(PASSIVE_LEVEL) VioVideoEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY VioVideoEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED VioVideoD0ExitPreInterruptsDisabled;
EVT_WDF_DEVICE_SURPRISE_REMOVAL VioVideoSurpriseRemoval;
EVT_WDF_DEVICE_D0_EXIT VioVideoEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR VioVideoInterruptIsr;
EVT_WDF_INTERRUPT_DPC VioVideoInterruptDpc;

NTSTATUS VioVideoInitialize(IN WDFDEVICE Device);
VOID VioVideoTerminate(IN WDFDEVICE Device);

/* Video.c */
EVT_WDF_WORKITEM VioVideoCompleteWork;
VOID VioVideoProcessVirtQueues(IN PDEVICE_CONTEXT DevExt);
VOID VioVideoFailDevice(IN PDEVICE_CONTEXT DevExt);
NTSTATUS VioVideoCommandSync(IN PDEVICE_CONTEXT DevExt,
                             IN ULONG ExpectedType,
                             IN PVOID Command,
                             IN ULONG CommandSize,
                             IN PVOID Entries,
                             IN ULONG EntriesSize,
                             OUT PVOID Response,
                             IN ULONG ResponseBufferLength,
                             OUT PULONG ResponseLength);
NTSTATUS VioVideoResourceQueueAsync(IN PDEVICE_CONTEXT DevExt,
                                    IN PVIOVIDEO_RESOURCE Resource,
                                    IN struct virtio_video_resource_queue *Command,
                                    IN WDFREQUEST Request,
                                    IN PVOID OutputBuffer);
NTSTATUS VioVideoStreamClearQueues(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_STREAM Stream);
NTSTATUS VioVideoCommandMapResponse(IN ULONG ExpectedType, IN ULONG ResponseType);

/* Stream.c */
PVIOVIDEO_STREAM VioVideoStreamCreate(IN PDEVICE_CONTEXT DevExt, IN WDFFILEOBJECT FileObject);
VOID VioVideoStreamDestroy(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_STREAM Stream);
NTSTATUS VioVideoCloseStream(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_STREAM Stream);
PVIOVIDEO_RESOURCE VioVideoResourceCreate(IN PDEVICE_CONTEXT DevExt,
                                          IN PVIOVIDEO_STREAM Stream,
                                          IN ULONG QueueType,
                                          IN SIZE_T Size);
PVIOVIDEO_RESOURCE VioVideoResourceFind(IN PVIOVIDEO_STREAM Stream, IN ULONG ResourceId, IN ULONG QueueType);
VOID VioVideoResourceDestroyAll(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_STREAM Stream, IN ULONG QueueType);
VOID VioVideoResourceRetire(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_RESOURCE Resource);
VOID VioVideoResourceComplete(IN PDEVICE_CONTEXT DevExt, IN PVIOVIDEO_RESOURCE Resource);

/* Queue.c */
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VioVideoEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_STOP VioVideoEvtIoStop;
EVT_WDF_REQUEST_CANCEL VioVideoEvtRequestCancel;
EVT_WDF_FILE_CLEANUP VioVideoEvtFileCleanup;
EVT_WDF_WORKITEM VioVideoOwnerExitWork;
VOID VioVideoTrackOwner(PVIOVIDEO_STREAM Stream, WDFWORKITEM WorkItem);
NTSTATUS VioVideoQueueInitialize(IN WDFDEVICE Device);
VOID VioVideoProcessEvents(IN PDEVICE_CONTEXT DevExt);
VOID VioVideoDeliverEvents(IN PDEVICE_CONTEXT DevExt);
VOID VioVideoCancelEvent(IN PDEVICE_CONTEXT DevExt);

#endif /* _PROTOTYPES_H_ */
