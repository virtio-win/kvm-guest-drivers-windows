/*
 * Main include file
 * This file contains various routines and globals
 *
 * Copyright (c) 2012-2017 Red Hat, Inc.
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

#ifndef ___VIOSCSI_H__
#define ___VIOSCSI_H__

#include <ntddk.h>
#include <storport.h>
#include <ntddscsi.h>
#include "scsiwmi.h"

#include "osdep.h"
#include "virtio_pci.h"
#include "virtio.h"
#include "virtio_ring.h"

typedef struct VirtIOBufferDescriptor VIO_SG, *PVIO_SG;

#define VIRTIO_SCSI_CDB_SIZE   32
#define VIRTIO_SCSI_SENSE_SIZE 96

#ifndef NTDDI_WINTHRESHOLD
#define NTDDI_WINTHRESHOLD 0x0A000000 /* ABRACADABRA_THRESHOLD */
#endif

#define PHYS_SEGMENTS                        32
#define MAX_PHYS_SEGMENTS                    512
#define VIOSCSI_POOL_TAG                     'SoiV'
#define VIRTIO_MAX_SG                        (1 + 1 + MAX_PHYS_SEGMENTS + 1) // cmd + resp + (MAX_PHYS_SEGMENTS + extra_page)

#define SECTOR_SIZE                          512
#define IO_PORT_LENGTH                       0x40
#define MAX_CPU                              256

#define REGISTRY_MAX_PH_BREAKS               "PhysicalBreaks"
#define REGISTRY_ACTION_ON_RESET             "VioscsiActionOnReset"
#define REGISTRY_RESP_TIME_LIMIT             "TraceResponseTime"
#define REGISTRY_TELEMETRY_ENABLED           "TelemetryEnabled"

/* Feature Bits */
#define VIRTIO_SCSI_F_INOUT                  0
#define VIRTIO_SCSI_F_HOTPLUG                1
#define VIRTIO_SCSI_F_CHANGE                 2

/* Response codes */
#define VIRTIO_SCSI_S_OK                     0
#define VIRTIO_SCSI_S_UNDERRUN               1
#define VIRTIO_SCSI_S_ABORTED                2
#define VIRTIO_SCSI_S_BAD_TARGET             3
#define VIRTIO_SCSI_S_RESET                  4
#define VIRTIO_SCSI_S_BUSY                   5
#define VIRTIO_SCSI_S_TRANSPORT_FAILURE      6
#define VIRTIO_SCSI_S_TARGET_FAILURE         7
#define VIRTIO_SCSI_S_NEXUS_FAILURE          8
#define VIRTIO_SCSI_S_FAILURE                9
#define VIRTIO_SCSI_S_FUNCTION_SUCCEEDED     10
#define VIRTIO_SCSI_S_FUNCTION_REJECTED      11
#define VIRTIO_SCSI_S_INCORRECT_LUN          12

/* Controlq type codes.  */
#define VIRTIO_SCSI_T_TMF                    0
#define VIRTIO_SCSI_T_AN_QUERY               1
#define VIRTIO_SCSI_T_AN_SUBSCRIBE           2

/* Valid TMF subtypes.  */
#define VIRTIO_SCSI_T_TMF_ABORT_TASK         0
#define VIRTIO_SCSI_T_TMF_ABORT_TASK_SET     1
#define VIRTIO_SCSI_T_TMF_CLEAR_ACA          2
#define VIRTIO_SCSI_T_TMF_CLEAR_TASK_SET     3
#define VIRTIO_SCSI_T_TMF_I_T_NEXUS_RESET    4
#define VIRTIO_SCSI_T_TMF_LOGICAL_UNIT_RESET 5
#define VIRTIO_SCSI_T_TMF_QUERY_TASK         6
#define VIRTIO_SCSI_T_TMF_QUERY_TASK_SET     7

/* Events.  */
#define VIRTIO_SCSI_T_EVENTS_MISSED          0x80000000
#define VIRTIO_SCSI_T_NO_EVENT               0
#define VIRTIO_SCSI_T_TRANSPORT_RESET        1
#define VIRTIO_SCSI_T_ASYNC_NOTIFY           2
#define VIRTIO_SCSI_T_PARAM_CHANGE           3

/* Reasons of transport reset event */
#define VIRTIO_SCSI_EVT_RESET_HARD           0
#define VIRTIO_SCSI_EVT_RESET_RESCAN         1
#define VIRTIO_SCSI_EVT_RESET_REMOVED        2

#define VIRTIO_SCSI_S_SIMPLE                 0
#define VIRTIO_SCSI_S_ORDERED                1
#define VIRTIO_SCSI_S_HEAD                   2
#define VIRTIO_SCSI_S_ACA                    3

#define VIRTIO_SCSI_CONTROL_QUEUE            0
#define VIRTIO_SCSI_EVENTS_QUEUE             1
#define VIRTIO_SCSI_REQUEST_QUEUE_0          2
#define VIRTIO_SCSI_QUEUE_LAST               VIRTIO_SCSI_REQUEST_QUEUE_0 + MAX_CPU

#define VIRTIO_SCSI_MAX_BUSES_PER_HBA        1

/* MSI messages and virtqueue indices are offset by 1, MSI 0 is not used */
#define QUEUE_TO_MESSAGE(QueueId)            ((QueueId) + 1)
#define MESSAGE_TO_QUEUE(MessageId)          ((MessageId)-1)

/* SCSI command request, followed by data-out */
#pragma pack(1)
typedef struct
{
    u8 lun[8];    /* Logical Unit Number */
    u64 tag;      /* Command identifier */
    u8 task_attr; /* Task attribute */
    u8 prio;
    u8 crn;
    u8 cdb[VIRTIO_SCSI_CDB_SIZE];
} VirtIOSCSICmdReq, *PVirtIOSCSICmdReq;
#pragma pack()

/* Response, followed by sense data and data-in */
#pragma pack(1)
typedef struct
{
    u32 sense_len;        /* Sense data length */
    u32 resid;            /* Residual bytes in data buffer */
    u16 status_qualifier; /* Status qualifier */
    u8 status;            /* Command completion status */
    u8 response;          /* Response values */
    u8 sense[VIRTIO_SCSI_SENSE_SIZE];
} VirtIOSCSICmdResp, *PVirtIOSCSICmdResp;
#pragma pack()

/* Task Management Request */
#pragma pack(1)
typedef struct
{
    u32 type;
    u32 subtype;
    u8 lun[8];
    u64 tag;
} VirtIOSCSICtrlTMFReq, *PVirtIOSCSICtrlTMFReq;
#pragma pack()

#pragma pack(1)
typedef struct
{
    u8 response;
} VirtIOSCSICtrlTMFResp, *PVirtIOSCSICtrlTMFResp;
#pragma pack()

/* Asynchronous notification query/subscription */
#pragma pack(1)
typedef struct
{
    u32 type;
    u8 lun[8];
    u32 event_requested;
} VirtIOSCSICtrlANReq, *PVirtIOSCSICtrlANReq;
#pragma pack()

#pragma pack(1)
typedef struct
{
    u32 event_actual;
    u8 response;
} VirtIOSCSICtrlANResp, *PVirtIOSCSICtrlANResp;
#pragma pack()

#pragma pack(1)
typedef struct
{
    u32 event;
    u8 lun[8];
    u32 reason;
} VirtIOSCSIEvent, *PVirtIOSCSIEvent;
#pragma pack()

#pragma pack(1)
typedef struct
{
    u32 num_queues;
    u32 seg_max;
    u32 max_sectors;
    u32 cmd_per_lun;
    u32 event_info_size;
    u32 sense_size;
    u32 cdb_size;
    u16 max_channel;
    u16 max_target;
    u32 max_lun;
} VirtIOSCSIConfig, *PVirtIOSCSIConfig;
#pragma pack()

#pragma pack(1)
typedef struct
{
    PVOID srb;
    PVOID comp;
    union {
        VirtIOSCSICmdReq cmd;
        VirtIOSCSICtrlTMFReq tmf;
        VirtIOSCSICtrlANReq an;
    } req;
    union {
        VirtIOSCSICmdResp cmd;
        VirtIOSCSICtrlTMFResp tmf;
        VirtIOSCSICtrlANResp an;
        VirtIOSCSIEvent event;
    } resp;
} VirtIOSCSICmd, *PVirtIOSCSICmd;
#pragma pack()

#pragma pack(1)
typedef struct
{
    PVOID adapter;
    VirtIOSCSIEvent event;
    VIO_SG sg;
} VirtIOSCSIEventNode, *PVirtIOSCSIEventNode;
#pragma pack()

typedef struct _VRING_DESC_ALIAS
{
    union {
        ULONGLONG data[2];
        UCHAR chars[SIZE_OF_SINGLE_INDIRECT_DESC];
    } u;
} VRING_DESC_ALIAS, *PVRING_DESC_ALIAS;

#pragma pack(1)
typedef struct _SRB_EXTENSION
{
    LIST_ENTRY list_entry;
    PSCSI_REQUEST_BLOCK Srb;
    ULONG out;
    ULONG in;
    ULONG Xfer;
    VirtIOSCSICmd cmd;
    PVIO_SG POINTER_ALIGN psgl;
    PVRING_DESC_ALIAS POINTER_ALIGN pdesc;
    VIO_SG vio_sg[VIRTIO_MAX_SG];
    VRING_DESC_ALIAS desc_alias[VIRTIO_MAX_SG];
    ULONGLONG time;
    ULONG_PTR id;
    ULONG QueueIndex;     // index into ADAPTER_EXTENSION.processing_srbs / Telemetry->Queues, set by SendSRB
    ULONGLONG SubmitTime; // StorPerfInterruptTime() when queued, 0 if never submitted; feeds OldestInFlightTime
    ULONG TargetId; // SRB_TARGET_ID, set by VioScsiBuildIo; indexes the Telemetry target table (bounds-checked there)
    ULONG TelemetryCounted; // nonzero if counted in the in-flight counters; zeroed by VioScsiBuildIo
} SRB_EXTENSION, *PSRB_EXTENSION;
#pragma pack()

#pragma pack(1)
typedef struct
{
    SCSI_REQUEST_BLOCK Srb;
    PSRB_EXTENSION SrbExtension;
} TMF_COMMAND, *PTMF_COMMAND;
#pragma pack()

typedef struct _REQUEST_LIST
{
    LIST_ENTRY srb_list;
    ULONG srb_cnt;
    ULONG_PTR next_id;
} REQUEST_LIST, *PREQUEST_LIST;

//
// Runtime performance/error telemetry. The block is carved once from the adapter's uncached
// extension pool, so its cumulative counters survive an adapter restart and it is in a crash dump
// without extra plumbing. ADAPTER_EXTENSION.Telemetry is NULL when there is no block (crash dump mode, or
// the carve failed).
//
// Per-I/O collection can be switched off at run time (TelemetryEnabled registry default, WMI
// SetEnabled) to take most of its cost off the I/O path. The block stays allocated, so a read
// still works: the cumulative counters just stop moving, and the oldest-request times are rebuilt
// from the request lists whenever a read starts at Offset 0, so a stall is still visible.
//
// The table sizes vary per adapter (QueueCapacity, QueueTargetCount), so the block is
// self-describing: a WMI reader, an offline tool or a debugger script locates everything from the
// header:
//
//   [ header + adapter-wide ][ Queues[QueueCapacity] ]
//   [ QueueTargets[QueueCapacity][QueueTargetCount] ][ Targets[TargetCount] ]
//
// A reader takes every offset, size and count from the header, and each entry's target ID from
// the entry itself. Only the first QueueCount queues are active.
//
// Per-target counters for the low target IDs are sharded per queue, so CPUs completing I/O on
// different queues do not contend on one cache line. Targets[] is the sum of those shards as of
// the last read that started at Offset 0 (WMI GetChunk); a dump reader must sum the shards itself.
// The shard table is bounded by a memory budget, so higher target IDs are counted directly in
// Targets[].
//
// Layout rules, so a reader can tell whether it knows a layout and refuse one it doesn't rather
// than misparse it, and so support for a new version can build on the previous one:
//   - Only grow: new header fields go at the end of the ULONG group (growing HeaderSize), new
//     per-queue/per-target fields at the end of QUEUE_TELEMETRY/TARGET_TELEMETRY.
//   - Keep every field naturally aligned with explicit padding, so x86 and x64 layouts match.
//   - Bump STOR_TELEMETRY_VERSION on any change.
//
// Timestamps are KeQueryInterruptTime (100 ns units, 0 meaning never/none) because a debugger can
// read the same clock from KUSER_SHARED_DATA in a dump, so ages can be computed after the fact.
// Latencies use the Storport performance counter.
//
#define STOR_TELEMETRY_MAGIC              0x53505331 // 'SPS1'
#define STOR_TELEMETRY_VERSION            1
#define STOR_TELEMETRY_HISTOGRAM_BUCKETS  40
#define STOR_TELEMETRY_STATUS_SLOTS       16
#define STOR_TELEMETRY_STATUS_OTHER       0xFF // catch-all last status slot, never a masked SRB status

// SRB_TARGET_ID is a UCHAR, so 256 entries cover every value an SRB can carry without a range
// check being load-bearing (ConfigInfo->MaximumNumberOfTargets is capped at 255, i.e. IDs 0..254
// are real). Every index is still checked through StorPerfTarget()/StorPerfQueueTarget().
#define STOR_TELEMETRY_MAX_TARGETS        256

// The per-queue target table is QueueCapacity * QueueTargetCount entries, so bound it in both
// dimensions: by target ID count (only the device's real targets need sharding) and by a total
// byte budget over all queues (so a many-queue adapter does not carve an outsized block).
// Target 0 is sharded even when the budget cannot fit a single row.
#define STOR_TELEMETRY_QUEUE_TARGETS_MAX   64
#define STOR_TELEMETRY_QUEUE_TARGET_BUDGET (64u * 1024u)

// Requests slower than these are counted in QUEUE_TELEMETRY/TARGET_TELEMETRY.Slow*Count (each count
// includes the slower ones too: a 40 s request is in all three). A request that never completes
// shows up in OldestInFlightTime instead.
#define STOR_TELEMETRY_SLOW_1S_US         1000000ULL
#define STOR_TELEMETRY_SLOW_5S_US         5000000ULL
#define STOR_TELEMETRY_SLOW_30S_US        30000000ULL

typedef struct _LATENCY_STATS
{
    // bucket N covers [2^N, 2^(N+1)) microseconds, bucket 0 also holds 0, and the last bucket
    // holds everything >= 2^(BUCKETS-1) us (2^39 us is about 6.4 days)
    ULONG64 Buckets[STOR_TELEMETRY_HISTOGRAM_BUCKETS];
    ULONG64 Count;
    ULONG64 SumUs;
    ULONG64 MinUs; // 0 until the first sample
    ULONG64 MaxUs;
} LATENCY_STATS, *PLATENCY_STATS;

// Latency, slow-request and LastCompletionTime state only count requests that reached the device,
// so completions made without it (queue full, reset, removal) cannot hide a stall. The request,
// byte and status counters count those too, since they record what the initiator was told.
//
// InFlightCount and OldestInFlightTime are kept live only while telemetry is on; otherwise they
// are as of the last read at Offset 0 or adapter restart.
//
// Read without a lock, so a 64-bit field can tear on x86.
typedef struct _QUEUE_TELEMETRY
{
    ULONG64 ReadCount;
    ULONG64 WriteCount;
    ULONG64 FlushCount;
    ULONG64 UnmapCount;
    ULONG64 OtherCount;
    ULONG64 ReadBytes;
    ULONG64 WriteBytes;
    LATENCY_STATS Latency;
    // Slot i counts completions whose SRB status (flag bits masked off) == STOR_TELEMETRY.StatusCodes[i];
    // the last slot (code STOR_TELEMETRY_STATUS_OTHER) counts every other status.
    ULONG64 StatusHistogram[STOR_TELEMETRY_STATUS_SLOTS];
    ULONG InFlightHighWaterMark;
    ULONG Reserved;         // explicit padding, keeps QueueFullCount 8-byte aligned on x86 too
    ULONG64 QueueFullCount; // virtqueue_add_buf() failed (normally no free descriptors)

    // OldestInFlightTime comes from SRB_EXTENSION.SubmitTime, which is stamped after the latency
    // clock (SRB_EXTENSION.time), so it can read slightly younger than the latency of a slow request.
    ULONG64 OldestInFlightTime; // SubmitTime of the oldest request still on the virtqueue, 0 if none
    ULONG64 LastCompletionTime; // when the last device completion happened on this queue
    ULONG64 MaxLatencyTime;     // when Latency.MaxUs was last raised
    ULONG64 Slow1sCount;        // completions slower than STOR_TELEMETRY_SLOW_1S_US
    ULONG64 Slow5sCount;
    ULONG64 Slow30sCount;
    ULONG InFlightCount; // requests on the virtqueue (InFlightHighWaterMark is the peak)
    ULONG Reserved2;     // explicit padding, keeps sizeof(QUEUE_TELEMETRY) a multiple of 8
} QUEUE_TELEMETRY, *PQUEUE_TELEMETRY;

//
// Per SCSI target (SRB_TARGET_ID), so a stall or error storm on an adapter with several targets
// can be pinned on one of them. Low target IDs are sharded per queue, see STOR_TELEMETRY.
//
// OldestInFlightTime is not kept on the I/O path: a target's requests are spread over all queues,
// and a cross-queue minimum would need a lock shared by all of them. A read at Offset 0 computes
// it from the request lists and stamps TargetScanTime, so in a crash dump it is only as fresh as
// the last read (TargetScanTime 0 means never). Queues[].OldestInFlightTime is kept live while
// telemetry is on, so use it to spot a stall in a dump.
//
// As in QUEUE_TELEMETRY, latency, slow-request and LastCompletionTime state only count requests
// that reached the device.
//
// The reset fields are rare, so they are not sharded and live in Targets[] for every ID.
//
typedef struct _TARGET_TELEMETRY
{
    ULONG TargetId; // SCSI target ID this entry describes (in a per-queue shard: its index)
    // Requests on a virtqueue. In a per-queue shard, that queue's live count. In the shared entry,
    // the all-queue count: as of the last read for a sharded ID, live for an unsharded one (which
    // misses requests submitted while telemetry is off, until SetEnabled resyncs it).
    ULONG InFlightCount;

    ULONG64 ReadCount;
    ULONG64 WriteCount;
    ULONG64 OtherCount; // everything else: flush, unmap, inquiry, ...
    ULONG64 ReadBytes;
    ULONG64 WriteBytes;

    ULONG64 OldestInFlightTime; // SubmitTime of the oldest outstanding request as of TargetScanTime, 0 if none
    ULONG64 LastCompletionTime; // when the last device completion happened for this target
    ULONG64 LatencyCount;       // device completions measured
    ULONG64 LatencySumUs;
    ULONG64 MaxLatencyUs;
    ULONG64 MaxLatencyTime; // when MaxLatencyUs was last raised
    ULONG64 Slow1sCount;
    ULONG64 Slow5sCount;
    ULONG64 Slow30sCount;

    ULONG64 BusyCount;          // SRB_STATUS_BUSY (device busy or queue full)
    ULONG64 AbortedCount;       // SRB_STATUS_ABORTED / SRB_STATUS_BUS_RESET
    ULONG64 NoDeviceCount;      // SRB_STATUS_NO_DEVICE, including requests refused by VioScsiBuildIo
    ULONG64 ErrorCount;         // SRB_STATUS_ERROR (check condition, transport/target/nexus failure, ...)
    ULONG64 InvalidTargetCount; // SRB_STATUS_INVALID_TARGET_ID, i.e. the device answered BAD_TARGET

    ULONG64 DeviceResetCount; // SRB_FUNCTION_RESET_DEVICE addressed to this target
    ULONG64 LogicalUnitResetCount;
    ULONG64 LastResetTime; // when the last of those two arrived
} TARGET_TELEMETRY, *PTARGET_TELEMETRY;

// Per-queue shard of the per-target counters. Same layout as a shared target entry, indexed
// [queue][targetId] starting at QueueTargetsOffset.
typedef TARGET_TELEMETRY QUEUE_TARGET_TELEMETRY, *PQUEUE_TARGET_TELEMETRY;

typedef struct _STOR_TELEMETRY
{
    // Header, see layout rules above.
    ULONG Magic;
    ULONG Version;
    ULONG HeaderSize;     // FIELD_OFFSET(STOR_TELEMETRY, Queues), also the offset of the queue table
    ULONG QueueSize;      // sizeof(QUEUE_TELEMETRY)
    ULONG QueueCount;     // number of valid Queues[] entries, min(ADAPTER_EXTENSION.num_queues, QueueCapacity)
    ULONG TargetSize;     // sizeof(TARGET_TELEMETRY)
    ULONG TargetCount;    // entries in the target table, always STOR_TELEMETRY_MAX_TARGETS
    ULONG TargetsOffset;  // byte offset of the target table from the start of the block
    ULONG LatencyBuckets; // STOR_TELEMETRY_HISTOGRAM_BUCKETS
    ULONG StatusSlots;    // STOR_TELEMETRY_STATUS_SLOTS
    ULONG QueueCapacity;  // number of Queues[] slots allocated, QueueCount <= QueueCapacity
    ULONG Reserved;
    ULONG QueueTargetSize;    // sizeof(QUEUE_TARGET_TELEMETRY)
    ULONG QueueTargetCount;   // target IDs sharded per queue, 1..STOR_TELEMETRY_QUEUE_TARGETS_MAX
    ULONG QueueTargetsOffset; // byte offset of the per-queue target table from the start of the block
    ULONG Reserved2;          // always 0, explicit padding

    // Adapter-wide.
    ULONG64 BusResetCount;
    ULONG64 DeviceResetCount;
    ULONG64 LogicalUnitResetCount;
    // Time spent completing the pending requests of a reset; only recorded when ActionOnReset is
    // VioscsiResetCompleteRequests.
    ULONG64 LastResetDurationUs;
    ULONG64 MaxResetDurationUs;
    ULONG64 DeviceResetTmfInFlightCount; // DeviceReset() entered while a TMF was already in flight
    ULONG64 LastResetTime;               // when the last bus/device/LUN reset request arrived
    ULONG64 SnapshotTime;          // when the last read at Offset 0 finished its scan, the "now" for ages; 0 never
    ULONG64 OutOfRangeTargetCount; // requests VioScsiBuildIo refused for a target ID the device doesn't have
    ULONG64 TargetScanTime;        // when Targets[] was last refreshed from the request lists and shards; 0 never

    // Meaning of each QUEUE_TELEMETRY.StatusHistogram slot, a copy of StorTelemetryStatusCodes
    // (StatusSlots entries). Last entry is STOR_TELEMETRY_STATUS_OTHER.
    UCHAR StatusCodes[STOR_TELEMETRY_STATUS_SLOTS];

    // Really QueueCapacity entries, followed by the per-queue target table at QueueTargetsOffset
    // and the shared target table at TargetsOffset. Must remain the last member.
    QUEUE_TELEMETRY Queues[ANYSIZE_ARRAY];
} STOR_TELEMETRY, *PSTOR_TELEMETRY;

// Offset of the per-queue target table, offset of the shared target table, and total size of a
// block, for a given number of queue slots and sharded target IDs.
#define STOR_TELEMETRY_QUEUE_TARGETS_OFFSET(QueueCapacity)                                                             \
    ((ULONG)FIELD_OFFSET(STOR_TELEMETRY, Queues) + (ULONG)(QueueCapacity) * (ULONG)sizeof(QUEUE_TELEMETRY))
#define STOR_TELEMETRY_TARGETS_OFFSET(QueueCapacity, QueueTargetCount)                                                 \
    (STOR_TELEMETRY_QUEUE_TARGETS_OFFSET(QueueCapacity) +                                                              \
     (ULONG)(QueueCapacity) * (ULONG)(QueueTargetCount) * (ULONG)sizeof(QUEUE_TARGET_TELEMETRY))
#define STOR_TELEMETRY_SIZE(QueueCapacity, QueueTargetCount)                                                           \
    (STOR_TELEMETRY_TARGETS_OFFSET(QueueCapacity, QueueTargetCount) +                                                  \
     STOR_TELEMETRY_MAX_TARGETS * (ULONG)sizeof(TARGET_TELEMETRY))

C_ASSERT(sizeof(LATENCY_STATS) % sizeof(ULONG64) == 0);
C_ASSERT(sizeof(QUEUE_TELEMETRY) % sizeof(ULONG64) == 0);
C_ASSERT(FIELD_OFFSET(QUEUE_TELEMETRY, QueueFullCount) % sizeof(ULONG64) == 0);
C_ASSERT(FIELD_OFFSET(QUEUE_TELEMETRY, OldestInFlightTime) ==
         FIELD_OFFSET(QUEUE_TELEMETRY, QueueFullCount) + sizeof(ULONG64));
C_ASSERT(FIELD_OFFSET(QUEUE_TELEMETRY, InFlightCount) == FIELD_OFFSET(QUEUE_TELEMETRY, Slow30sCount) + sizeof(ULONG64));
C_ASSERT(sizeof(TARGET_TELEMETRY) % sizeof(ULONG64) == 0);
C_ASSERT(FIELD_OFFSET(TARGET_TELEMETRY, ReadCount) == 2 * sizeof(ULONG));
C_ASSERT(sizeof(TARGET_TELEMETRY) == 184);
C_ASSERT(STOR_TELEMETRY_MAX_TARGETS > MAXUCHAR);
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, TargetCount) == 6 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, QueueCapacity) == 10 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, QueueTargetSize) == 12 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, QueueTargetCount) == 13 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, QueueTargetsOffset) == 14 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, Reserved2) == 15 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, BusResetCount) == 16 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, LastResetTime) == 112);
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, SnapshotTime) == 120);
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, TargetScanTime) == 136);
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, StatusCodes) == 144);
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, Queues) == 160);
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, Queues) ==
         FIELD_OFFSET(STOR_TELEMETRY, StatusCodes) + STOR_TELEMETRY_STATUS_SLOTS);
C_ASSERT(sizeof(QUEUE_TELEMETRY) == 608);
C_ASSERT(sizeof(QUEUE_TARGET_TELEMETRY) == sizeof(TARGET_TELEMETRY));
C_ASSERT(FIELD_OFFSET(STOR_TELEMETRY, Queues) % sizeof(ULONG64) == 0);
C_ASSERT(STOR_TELEMETRY_QUEUE_TARGETS_OFFSET(1) == FIELD_OFFSET(STOR_TELEMETRY, Queues) + 608);
C_ASSERT(STOR_TELEMETRY_QUEUE_TARGETS_OFFSET(1) % sizeof(ULONG64) == 0);
C_ASSERT(STOR_TELEMETRY_TARGETS_OFFSET(1, 1) == STOR_TELEMETRY_QUEUE_TARGETS_OFFSET(1) + 184);
C_ASSERT(STOR_TELEMETRY_TARGETS_OFFSET(1, 1) % sizeof(ULONG64) == 0);
C_ASSERT(STOR_TELEMETRY_SIZE(1, 1) == STOR_TELEMETRY_TARGETS_OFFSET(1, 1) + 256 * 184);

// Driver-private working tables for TelemetryScanTargets (oldest submit time and in-flight count
// per target ID). Not part of the exported layout. Kept in the pool carve instead of on the stack
// because together they are 3 KB, too much for one frame on the I/O path (12 KB x86 kernel stack).
typedef struct _TELEMETRY_SCAN_SCRATCH
{
    ULONGLONG Oldest[STOR_TELEMETRY_MAX_TARGETS];
    ULONG InFlight[STOR_TELEMETRY_MAX_TARGETS];
} TELEMETRY_SCAN_SCRATCH, *PTELEMETRY_SCAN_SCRATCH;

//
// The telemetry block is read live through the WMI class VioScsiTelemetryGuid
// (vioscsidt.h / vioscsi.mof): its GetChunk method returns up to
// VIOSCSI_TELEMETRY_MAX_CHUNK bytes of the single in-memory layout described
// above, starting at a caller-chosen offset, with TotalSize reporting
// STOR_TELEMETRY_SIZE(QueueCapacity, QueueTargetCount). A reader that starts at Offset 0 also
// gets the per-queue target counters aggregated into Targets[], plus fresh SnapshotTime and
// per-target OldestInFlightTime values (see the layout comment).
// The block is only exposed through this WMI method; a debugger or dump
// reader sees the identical layout via VioScsiTelemetryDirectory
// (Tools/debug/vioscsi_telemetry.js). Tools/debug/GetVioScsiTelemetry.ps1 mirrors
// these values.
//

#define VIOSCSI_MAX_TELEMETRY_ADAPTERS 16

// SRB status (flag bits masked off) for each QUEUE_TELEMETRY.StatusHistogram slot, in slot order:
// the common SUCCESS first so the hot path matches at once, then the statuses a miniport can
// plausibly return, and STOR_TELEMETRY_STATUS_OTHER last as the catch-all. Defined in vioscsi.c.
extern const UCHAR StorTelemetryStatusCodes[STOR_TELEMETRY_STATUS_SLOTS];

// Histogram slot for a masked SRB status, the last (OTHER) slot if it has none of its own.
FORCEINLINE ULONG
StorPerfStatusSlot(IN UCHAR MaskedStatus)
{
    ULONG slot;
    for (slot = 0; slot < STOR_TELEMETRY_STATUS_SLOTS - 1; slot++)
    {
        if (StorTelemetryStatusCodes[slot] == MaskedStatus)
        {
            return slot;
        }
    }
    return STOR_TELEMETRY_STATUS_SLOTS - 1;
}

FORCEINLINE ULONG
StorPerfLatencyBucket(IN ULONGLONG ElapsedUs)
{
    ULONG bucket = 0;
    ULONGLONG value = ElapsedUs;
    while (value > 1 && bucket < (STOR_TELEMETRY_HISTOGRAM_BUCKETS - 1))
    {
        value >>= 1;
        bucket++;
    }
    return bucket;
}

FORCEINLINE VOID
StorPerfUpdateMin(IN OUT PULONG64 Target, IN ULONG64 Value)
{
    ULONG64 current = *Target;
    while (current == 0 || Value < current)
    {
        ULONG64 prior = (ULONG64)InterlockedCompareExchange64((PLONG64)Target, (LONG64)Value, (LONG64)current);
        if (prior == current)
        {
            return;
        }
        current = prior;
    }
}

FORCEINLINE BOOLEAN
StorPerfUpdateMax(IN OUT PULONG64 Target, IN ULONG64 Value)
{
    ULONG64 current = *Target;
    while (Value > current)
    {
        ULONG64 prior = (ULONG64)InterlockedCompareExchange64((PLONG64)Target, (LONG64)Value, (LONG64)current);
        if (prior == current)
        {
            return TRUE;
        }
        current = prior;
    }
    return FALSE;
}

// Republishes a queue's in-flight count and oldest submit time from its request list.
// Requests are appended to srb_list in submission order, so the head is the oldest. Call with
// the queue's VioScsiVQLock held after any change to srb_list/srb_cnt. A NULL QueueStats (no
// telemetry, or an index past its capacity: see StorPerfQueue) is ignored.
FORCEINLINE VOID
StorPerfSyncInFlight(IN OUT PQUEUE_TELEMETRY QueueStats, IN PREQUEST_LIST Element)
{
    if (QueueStats == NULL)
    {
        return;
    }
    QueueStats->InFlightCount = Element->srb_cnt;
    if (IsListEmpty(&Element->srb_list))
    {
        QueueStats->OldestInFlightTime = 0;
    }
    else
    {
        PSRB_EXTENSION oldest = CONTAINING_RECORD(Element->srb_list.Flink, SRB_EXTENSION, list_entry);

        QueueStats->OldestInFlightTime = oldest->SubmitTime;
    }
}

// The shared telemetry entry for a SCSI target ID, or NULL if the ID is outside the table.
// Bounds-checked so a bogus ID in an SRB can never index out of bounds. Hot I/O updates select a
// per-queue shard first (StorPerfTargetForIo) and only fall back to this entry for unsharded IDs.
FORCEINLINE PTARGET_TELEMETRY
StorPerfTarget(IN OUT PSTOR_TELEMETRY Telemetry, IN ULONG TargetId)
{
    if (Telemetry == NULL || TargetId >= STOR_TELEMETRY_MAX_TARGETS)
    {
        return NULL;
    }
    return (PTARGET_TELEMETRY)((PUCHAR)Telemetry + Telemetry->TargetsOffset) + TargetId;
}

// The per-queue target shard for (queue, target ID), or NULL if there is no telemetry block or
// either index is outside the tables the header describes. All sharded per-target updates go
// through this (via StorPerfTargetForIo) so a bogus ID or queue can never index out of bounds.
FORCEINLINE PQUEUE_TARGET_TELEMETRY
StorPerfQueueTarget(IN OUT PSTOR_TELEMETRY Telemetry, IN ULONG QueueIndex, IN ULONG TargetId)
{
    if (Telemetry == NULL || QueueIndex >= Telemetry->QueueCapacity || TargetId >= Telemetry->QueueTargetCount)
    {
        return NULL;
    }
    return (PQUEUE_TARGET_TELEMETRY)((PUCHAR)Telemetry + Telemetry->QueueTargetsOffset) +
           (QueueIndex * Telemetry->QueueTargetCount + TargetId);
}

// The target entry an I/O update should use: the per-queue shard when that ID is sharded, or the
// shared live entry for IDs at or above QueueTargetCount. NULL if there is no telemetry block, or
// for a sharded ID on a queue past QueueCapacity: such a queue has no shard row, and the shared
// entry of a sharded ID is overwritten by every read, so it must never take live updates.
FORCEINLINE PTARGET_TELEMETRY
StorPerfTargetForIo(IN OUT PSTOR_TELEMETRY Telemetry, IN ULONG QueueIndex, IN ULONG TargetId)
{
    if (Telemetry != NULL && TargetId < Telemetry->QueueTargetCount)
    {
        return (PTARGET_TELEMETRY)StorPerfQueueTarget(Telemetry, QueueIndex, TargetId);
    }
    return StorPerfTarget(Telemetry, TargetId);
}

// The telemetry entry for a queue index, or NULL if there is no telemetry block or the index is
// at or past the allocated QueueCapacity. num_queues should never exceed QueueCapacity (both are
// bounded by FindAdapter's max_queues, and HwInitialize only lowers num_queues), but the block is
// carved once and nothing ties the two together, so every user of a queue index checks it.
FORCEINLINE PQUEUE_TELEMETRY
StorPerfQueue(IN OUT PSTOR_TELEMETRY Telemetry, IN ULONG QueueIndex)
{
    if (Telemetry == NULL || QueueIndex >= Telemetry->QueueCapacity)
    {
        return NULL;
    }
    return &Telemetry->Queues[QueueIndex];
}

// A request was added to a virtqueue / removed from its request list (completed, aborted by a
// reset or unit removal). Call under the queue's VioScsiVQLock next to the srb_list change, so the
// per-target count always matches the lists the snapshot scan walks. QueueIndex is the SRB
// extension's own queue, i.e. srbExt->QueueIndex.
//
// Submission records TelemetryCounted so removal can pair with it across a run-time
// disable/enable: a request submitted while telemetry was off was never incremented, and must not
// be decremented. Removal clears the flag before decrementing.
FORCEINLINE VOID
StorPerfTargetSubmitted(IN OUT PSTOR_TELEMETRY Telemetry, IN ULONG QueueIndex, IN PSRB_EXTENSION SrbExt)
{
    PTARGET_TELEMETRY target = StorPerfTargetForIo(Telemetry, QueueIndex, SrbExt->TargetId);

    if (target != NULL)
    {
        SrbExt->TelemetryCounted = 1;
        InterlockedIncrement((PLONG)&target->InFlightCount);
    }
}

FORCEINLINE VOID
StorPerfTargetRemoved(IN OUT PSTOR_TELEMETRY Telemetry, IN ULONG QueueIndex, IN PSRB_EXTENSION SrbExt)
{
    PTARGET_TELEMETRY target;

    if (SrbExt->TelemetryCounted == 0)
    {
        return;
    }
    // Clear first: a second removal for the same SRB descriptor must not decrement again.
    SrbExt->TelemetryCounted = 0;
    target = StorPerfTargetForIo(Telemetry, QueueIndex, SrbExt->TargetId);
    if (target != NULL)
    {
        InterlockedDecrement((PLONG)&target->InFlightCount);
    }
}

// True for a target that has seen anything worth reporting. The live table holds all 256
// target IDs, so this is what the tools show by default.
FORCEINLINE BOOLEAN
StorPerfTargetActive(IN PTARGET_TELEMETRY Target)
{
    return (Target->InFlightCount | Target->ReadCount | Target->WriteCount | Target->OtherCount | Target->NoDeviceCount |
            Target->DeviceResetCount | Target->LogicalUnitResetCount) != 0;
}

typedef struct virtio_bar
{
    PHYSICAL_ADDRESS BasePA;
    ULONG uLength;
    PVOID pBase;
    BOOLEAN bPortSpace;
} VIRTIO_BAR, *PVIRTIO_BAR;

typedef enum ACTION_ON_RESET
{
    VioscsiResetCompleteRequests,
    VioscsiResetDoNothing,
    VioscsiResetBugCheck = 0xDEADDEAD,
} ACTION_ON_RESET;

typedef struct _ADAPTER_EXTENSION
{
    VirtIODevice vdev;

    PVOID pageAllocationVa;
    ULONG pageAllocationSize;
    ULONG pageOffset;

    PVOID poolAllocationVa;
    ULONG poolAllocationSize;
    ULONG poolOffset;

    struct virtqueue *vq[VIRTIO_SCSI_QUEUE_LAST];
    ULONG_PTR device_base;
    VirtIOSCSIConfig scsi_config;
    union {
        PCI_COMMON_HEADER pci_config;
        UCHAR pci_config_buf[sizeof(PCI_COMMON_CONFIG)];
    };
    VIRTIO_BAR pci_bars[PCI_TYPE0_ADDRESSES];
    ULONG system_io_bus_number;
    ULONG slot_number;

    ULONG queue_depth;
    BOOLEAN dump_mode;

    ULONGLONG features;

    ULONG msix_vectors;
    BOOLEAN msix_enabled;
    BOOLEAN msix_one_vector;
    BOOLEAN indirect;

    TMF_COMMAND tmf_cmd;
    BOOLEAN tmf_infly;

    PVirtIOSCSIEventNode events;

    ULONG num_queues;
    REQUEST_LIST processing_srbs[MAX_CPU];
    ULONG perfFlags;
    PGROUP_AFFINITY pmsg_affinity;
    ULONG num_affinity;
    BOOLEAN dpc_ok;
    PSTOR_DPC dpc;
    ULONG max_physical_breaks;
    SCSI_WMILIB_CONTEXT WmiLibContext;
    ULONGLONG hba_id;
    PUCHAR ser_num;
    ULONGLONG wwn;
    ULONGLONG port_wwn;
    ULONG port_idx;
    UCHAR ven_id[8 + 1];
    UCHAR prod_id[16 + 1];
    UCHAR rev_id[4 + 1];
    BOOLEAN reset_in_progress;
    ACTION_ON_RESET action_on_reset;
    ULONGLONG fw_ver;
    ULONG resp_time;
    BOOLEAN bRemoved;

    struct
    {
        DECLSPEC_ALIGN(8) volatile LONG64 srbs_sent;
        DECLSPEC_ALIGN(8) volatile LONG64 srbs_completed;
        volatile LONG queue_full;
        volatile LONG reset_count;
        DECLSPEC_ALIGN(8) volatile LONG64 srbs_completed_on_reset;
        volatile LONG slow_responses;
        volatile LONG unmatched_completions;
    } diagCounters;
    PSTOR_TELEMETRY Telemetry;        // NULL in dump mode or if the carve failed, see STOR_TELEMETRY
    volatile LONG telemetry_live;     // boot default from TelemetryEnabled, changed at run time by SetEnabled
    ULONG telemetry_queue_capacity;   // Queues[] slots to allocate, chosen by VioScsiFindAdapter
    ULONG telemetry_queue_target_count; // target IDs sharded per queue, chosen by VioScsiFindAdapter
    PTELEMETRY_SCAN_SCRATCH TelemetryScanScratch; // carved with Telemetry, guarded by telemetry_scan_busy
    volatile LONG telemetry_scan_busy;            // 1 while a TelemetryScanTargets call uses the scratch
} ADAPTER_EXTENSION, *PADAPTER_EXTENSION;

// True when per-I/O telemetry updates should happen: the block exists and SetEnabled (or the boot
// default) has telemetry on. The hot path reads telemetry_live without a lock: an aligned 32-bit
// read is atomic, and run-time writers use InterlockedExchange.
FORCEINLINE BOOLEAN
TelemetryActive(IN PADAPTER_EXTENSION adaptExt)
{
    return adaptExt->telemetry_live != 0 && adaptExt->Telemetry != NULL;
}

// Current time for telemetry timestamps (see the STOR_TELEMETRY timestamp notes). Returns 0 in
// crash dump mode, which has no telemetry block, so dump-mode requests read as never submitted.
FORCEINLINE ULONGLONG
StorPerfInterruptTime(IN PADAPTER_EXTENSION adaptExt)
{
    return adaptExt->dump_mode ? 0 : KeQueryInterruptTime();
}

//
// Adapters that have a telemetry block are listed in the global VioScsiTelemetryDirectory, so a
// debugger script (Tools/debug/vioscsi_telemetry.js) can find each one's STOR_TELEMETRY in a
// kernel dump without walking Storport's internal structures. At most
// VIOSCSI_MAX_TELEMETRY_ADAPTERS are listed at a time; an adapter that finds no free slot is left
// out.
//
// Without symbols the script finds the directory by scanning the vioscsi image's writable sections
// for VIOSCSI_TELEMETRY_DIRECTORY_MAGIC. The magic is set only by the static initializer, never
// stored by code, so the directory is its only copy in a writable section. Versioning follows
// STOR_TELEMETRY, except that new fields go before Adapters[], whose length a reader takes from
// MaxAdapters; bump Version.
//
#define VIOSCSI_TELEMETRY_DIRECTORY_MAGIC   0x44545356 // 'VSTD' in memory byte order
#define VIOSCSI_TELEMETRY_DIRECTORY_VERSION 1

typedef struct _VIOSCSI_TELEMETRY_DIRECTORY
{
    ULONG Magic;
    ULONG Version;
    ULONG PointerSize;     // sizeof(PVOID) of this build: 4 on x86, 8 on x64/arm64
    ULONG MaxAdapters;     // length of Adapters[]
    ULONG TelemetryOffset; // FIELD_OFFSET(ADAPTER_EXTENSION, Telemetry), the offset of the pointer
    ULONG Reserved;
    PADAPTER_EXTENSION Adapters[VIOSCSI_MAX_TELEMETRY_ADAPTERS];
} VIOSCSI_TELEMETRY_DIRECTORY, *PVIOSCSI_TELEMETRY_DIRECTORY;

C_ASSERT(FIELD_OFFSET(VIOSCSI_TELEMETRY_DIRECTORY, Adapters) == 6 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(VIOSCSI_TELEMETRY_DIRECTORY, Adapters) % sizeof(PVOID) == 0);
// vioscsi_telemetry.js requires an 8-byte aligned TelemetryOffset.
C_ASSERT(FIELD_OFFSET(ADAPTER_EXTENSION, Telemetry) % sizeof(ULONG64) == 0);

#ifndef PCIX_TABLE_POINTER
typedef struct
{
    union {
        struct
        {
            ULONG BaseIndexRegister : 3;
            ULONG Reserved : 29;
        };
        ULONG TableOffset;
    };
} PCIX_TABLE_POINTER, *PPCIX_TABLE_POINTER;
#endif

#ifndef PCI_MSIX_CAPABILITY
typedef struct
{
    PCI_CAPABILITIES_HEADER Header;
    struct
    {
        USHORT TableSize : 11;
        USHORT Reserved : 3;
        USHORT FunctionMask : 1;
        USHORT MSIXEnable : 1;
    } MessageControl;
    PCIX_TABLE_POINTER MessageTable;
    PCIX_TABLE_POINTER PBATable;
} PCI_MSIX_CAPABILITY, *PPCI_MSIX_CAPABILITY;
#endif

#define SPC3_SCSI_SENSEQ_PARAMETERS_CHANGED        0x0
#define SPC3_SCSI_SENSEQ_MODE_PARAMETERS_CHANGED   0x01
#define SPC3_SCSI_SENSEQ_CAPACITY_DATA_HAS_CHANGED 0x09

typedef enum VIOSCSI_VPD_CODE_SET
{
    VioscsiVpdCodeSetBinary = 1,
    VioscsiVpdCodeSetAscii = 2,
} VIOSCSI_VPD_CODE_SET, *PVIOSCSI_VPD_CODE_SET;

typedef enum VIOSCSI_VPD_IDENTIFIER_TYPE
{
    VioscsiVpdIdentifierTypeVendorSpecific = 0,
    VioscsiVpdIdentifierTypeVendorId = 1,
    VioscsiVpdIdentifierTypeEUI64 = 2,
    VioscsiVpdIdentifierTypeFCPHName = 3, // NAA; also used for the target port's WWN, see VIOSCSI_VPD_ASSOCIATION
    VioscsiVpdIdentifierTypeFCTargetPortRelativeTargetPort = 4,
} VIOSCSI_VPD_IDENTIFIER_TYPE, *PVIOSCSI_VPD_IDENTIFIER_TYPE;

// SPC IDENTIFICATION DESCRIPTOR ASSOCIATION field (2 bits): what the identifier refers to.
typedef enum VIOSCSI_VPD_ASSOCIATION
{
    VioscsiVpdAssociationLogicalUnit = 0,
    VioscsiVpdAssociationTargetPort = 1,
    VioscsiVpdAssociationTargetDevice = 2,
} VIOSCSI_VPD_ASSOCIATION, *PVIOSCSI_VPD_ASSOCIATION;

#endif ___VIOSCSI__H__
