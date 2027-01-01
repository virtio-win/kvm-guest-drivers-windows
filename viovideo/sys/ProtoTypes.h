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

#define VIOVIDEO_POOL_TAG      'oVvV'

/* Size of the response area, bounded by the device max_resp_length */
#define VIOVIDEO_MIN_RESP_SIZE 512
#define VIOVIDEO_MAX_RESP_SIZE 8192

typedef struct virtqueue VIOQUEUE, *PVIOQUEUE;

typedef struct _DEVICE_CONTEXT DEVICE_CONTEXT, *PDEVICE_CONTEXT;

typedef struct _VIOVIDEO_FILE
{
    BOOLEAN Closing;
} VIOVIDEO_FILE, *PVIOVIDEO_FILE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VIOVIDEO_FILE, GetVideoFile);

struct _DEVICE_CONTEXT
{
    VIRTIO_WDF_DRIVER VDevice;
    WDFINTERRUPT Interrupt;
    BOOLEAN MessageSignaled;
    WDFDEVICE Device;

    PVIOQUEUE CmdVirtQueue;
    PVIOQUEUE EventVirtQueue;
    BOOLEAN Ready; /* queues initialized and device marked OK */

    /* Serialize passive operations, never taken by the DPC or cancel callback. */
    WDFWAITLOCK StreamLock;
    BOOLEAN Failed;

    struct virtio_video_config Config;
    ULONG RespSize;
    ULONG CapsSize;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext);

/* Device.c */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDriverContextCleanup;
EVT_WDF_DRIVER_DEVICE_ADD VioVideoDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE VioVideoEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE _IRQL_requires_(PASSIVE_LEVEL) VioVideoEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY VioVideoEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT VioVideoEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR VioVideoInterruptIsr;

NTSTATUS VioVideoInitialize(IN WDFDEVICE Device);
VOID VioVideoTerminate(IN WDFDEVICE Device);

/* Queue.c */
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VioVideoEvtIoDeviceControl;
EVT_WDF_FILE_CLEANUP VioVideoEvtFileCleanup;
NTSTATUS VioVideoQueueInitialize(IN WDFDEVICE Device);

#endif /* _PROTOTYPES_H_ */
