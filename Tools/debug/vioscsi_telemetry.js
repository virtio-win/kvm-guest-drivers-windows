// WinDbg script: summarize vioscsi STOR_TELEMETRY from a kernel dump or live kernel session.
//
// Usage:
//   .scriptload <path>\vioscsi_telemetry.js
//   !vioscsi_telemetry                     summary of every registered vioscsi adapter
//   !vioscsi_telemetry <adapter extension> summary of one adapter, by its miniport device extension
//   !vioscsi_telemetry 0 1                 all adapters, including queues and targets with no activity
//   !vioscsi_telemetry_at <address> [1]    parse a STOR_TELEMETRY at a known address (no symbols needed)
//   !vioscsi_telemetry_scan <start> <len> [1]
//                                          scan a memory range for STOR_TELEMETRY blocks (no symbols needed)
//   dx @$vioscsiTelemetry()                the same data as data model objects
//   dx -r3 @$vioscsiTelemetry()[0].Queues  drill into per-queue values and raw histograms
//   dx @$vioscsiTelemetry()[0].Targets     per-SCSI-target values (active targets only)
//
// With matching vioscsi symbols, !vioscsi_telemetry locates vioscsi!VioScsiTelemetryDirectory by
// name. Without them it finds the vioscsi image in the module list and scans its writable
// sections for the directory's magic. Either way each adapter's STOR_TELEMETRY is then parsed from
// the raw layout described by the block's own header (see vioscsi/vioscsi.h). With symbols the
// result also carries a typed STOR_TELEMETRY pointer (Telemetry) for dx drill-down. The block is a
// separate allocation that the adapter extension points to.
//
// Besides the per-queue view the script prints each active SCSI target (a target's requests span
// all queues) with its in-flight count, last completion, latency, errors and resets, and flags
// a target whose oldest request was already 5 s old at the last scan as STALLED (or, without
// scan data, one that is in flight with no recent completion as a "possible stall"). Per-target oldest
// in-flight ages are only as fresh as the driver's last WMI telemetry read (it is computed there,
// not on the I/O path), so a dump shows it "as of" that scan. The driver shards the per-target
// I/O counters per queue for target IDs below QueueTargetCount and aggregates them on a read, so
// this script performs the same aggregation when reading the per-queue table from a dump.
//
// Copyright (c) 2026 Red Hat, Inc. and/or its affiliates. All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
// 1. Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
// 2. Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the distribution.
// 3. Neither the names of the copyright holders nor the names of their contributors
//    may be used to endorse or promote products derived from this software
//    without specific prior written permission.
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
// ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
// FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
// OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
// HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
// LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
// OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
// SUCH DAMAGE.

// How this extension works (WinDbg JavaScript)
//
// .scriptload loads the file into the debugger's own JS engine; no PDB and no build step
// are needed. initializeScript() runs once and returns host metadata:
//   host.apiVersionSupport(1, 7)   gates the host features used here
//   host.functionAlias(fn, "name") exports fn as !name and @$name(...); both call fn
// Arguments to !name are parsed by the debugger's expression evaluator (integers arrive
// as host.Int64); output goes through host.diagnostics.debugLog(). dx @$name() instead
// renders the returned object graph. host.memory.readMemoryValues() reads target memory
// in 1/2/4/8-byte units. Values above 2^53 arrive as host.Int64, so addresses stay Int64
// (add/subtract/compareTo) and counters pass through num()/low32()/high32().
// With symbols the telemetry directory is found by name (host.getModuleSymbolAddress);
// without them this file parses the vioscsi PE headers, scans writable sections for the
// magic, and reads each block using the header's own layout. Engine commands such as
// "s -d" run through host.namespace.Debugger.Utility.Control.ExecuteCommand().
// Top-level vars persist while the script is loaded; .scriptunload removes it.

"use strict";

// Mirrors vioscsi/vioscsi.h.
var MODULE = "vioscsi";
var DIRECTORY_SYMBOL = "VioScsiTelemetryDirectory";
var TELEMETRY_POINTER_TYPE = "_STOR_TELEMETRY *";
var STOR_TELEMETRY_MAGIC = 0x53505331;
var STOR_TELEMETRY_VERSION = 1;
var VIOSCSI_TELEMETRY_DIRECTORY_VERSION = 1;
var MAX_CPU = 256; // upper bound on QueueCount/QueueCapacity (the driver sizes the table by max_queues)
var MAX_TARGETS = 256; // entries in the target table (STOR_TELEMETRY_MAX_TARGETS)
var VIOSCSI_TELEMETRY_DIRECTORY_MAGIC = 0x44545356; // 'VSTD'

// Raw layout, matching Tools/debug/GetVioScsiTelemetry.ps1.
// STOR_TELEMETRY header: Magic, Version, HeaderSize, QueueSize, QueueCount, TargetSize, TargetCount,
// TargetsOffset, LatencyBuckets, StatusSlots, QueueCapacity, Reserved, QueueTargetSize,
// QueueTargetCount, QueueTargetsOffset, Reserved2 (16 ULONGs), then ten adapter-wide ULONG64s, then
// StatusCodes[StatusSlots] UCHARs.
var HEADER_ULONGS = 16;
var STATUS_CODES_OFFSET = 144; // StatusCodes[StatusSlots] follows the fixed part, HeaderSize is 160
// Exact version-1 layout sizes, enforced by C_ASSERT in vioscsi.h. A layout change must
// bump STOR_TELEMETRY_VERSION; these checks reject a driver whose layout differs.
var STOR_TELEMETRY_HEADER_SIZE = 160;
var STOR_TELEMETRY_QUEUE_SIZE = 608;
var STOR_TELEMETRY_TARGET_SIZE = 184;
// Block layout: [header][Queues[QueueCapacity]][QueueTargets[QueueCapacity][QueueTargetCount]]
// [Targets[TargetCount]]. The per-queue target shards reuse the TARGET_TELEMETRY layout; their
// counters are aggregated into the shared target table when a read starts (driver side), so a
// dump reader has to do the same summing for target IDs below QueueTargetCount.
var STOR_TELEMETRY_STATUS_OTHER = 0xFF; // StatusCodes value of the catch-all last slot
var RESET_FIELDS = ["BusResetCount", "DeviceResetCount", "LogicalUnitResetCount", "LastResetDurationUs",
                    "MaxResetDurationUs", "DeviceResetTmfInFlightCount"];
// After RESET_FIELDS: LastResetTime, SnapshotTime, OutOfRangeTargetCount, TargetScanTime.
var HEADER_TAIL_FIELDS = ["LastResetTime", "SnapshotTime", "OutOfRangeTargetCount", "TargetScanTime"];
// QUEUE_TELEMETRY, in ULONG64 slots: 7 counters, Buckets[B], Count/SumUs/MinUs/MaxUs,
// StatusHistogram[S], InFlightHighWaterMark + Reserved (two ULONGs), QueueFullCount, then six
// ULONG64s (OldestInFlightTime, LastCompletionTime, MaxLatencyTime, Slow1sCount, Slow5sCount,
// Slow30sCount) and one slot of InFlightCount + Reserved2 (two ULONGs).
var QUEUE_COUNTER_SLOTS = 7;
var QUEUE_LATENCY_SLOTS = 4;
var QUEUE_TRAILER_SLOTS = 2;
var QUEUE_TAIL_SLOTS = 7;
// TARGET_TELEMETRY, in ULONG64 slots (184 bytes): TargetId + InFlightCount (two ULONGs), then
// Read/Write/OtherCount, Read/WriteBytes, OldestInFlightTime, LastCompletionTime, LatencyCount,
// LatencySumUs, MaxLatencyUs, MaxLatencyTime, Slow1s/5s/30sCount, Busy/Aborted/NoDevice/Error/
// InvalidTargetCount, DeviceResetCount, LogicalUnitResetCount and LastResetTime.
var TARGET_SLOTS = 23;
// Timestamps are interrupt time in 100 ns units. In a dump or live session "now" is that same
// clock read from KUSER_SHARED_DATA (InterruptTime is a KSYSTEM_TIME at offset 8).
var HNS_PER_US = 10;
// The x86 address is given sign-extended: the debugger engine keeps 32-bit target addresses in
// that canonical 64-bit form, and the zero-extended 0xffdf0000 is not guaranteed to resolve.
var KUSER_SHARED_DATA_ADDRESSES = ["fffff78000000000", "ffffffffffdf0000"]; // x64/arm64, x86 (hex)
var KUSER_INTERRUPT_TIME_OFFSET = 8;
// A request outstanding this long is flagged in the summary.
var STALL_WARN_US = 5000000;
// Sanity bounds for header-described sizes in the raw path, so a corrupt header can't make
// the script read megabytes per queue. The driver's own values are HeaderSize 160, QueueSize 608,
// TargetSize == QueueTargetSize 184, QueueTargetsOffset = HeaderSize + QueueCapacity * QueueSize,
// and TargetsOffset = QueueTargetsOffset + QueueCapacity * QueueTargetCount * QueueTargetSize.
var RAW_MAX_ARRAY_SLOTS = 256;
var RAW_MAX_HEADER_SIZE = 4 * 1024;
var RAW_MAX_QUEUE_SIZE = 64 * 1024;
var RAW_MAX_TARGET_SIZE = 4 * 1024;
var RAW_MAX_TARGETS_OFFSET = 16 * 1024 * 1024;
// VIOSCSI_TELEMETRY_DIRECTORY: Magic, Version, PointerSize, MaxAdapters, TelemetryOffset,
// Reserved (6 ULONGs), then Adapters[MaxAdapters] of PointerSize each.
var DIRECTORY_ULONGS = 6;
var DIRECTORY_MAX_ADAPTERS = 64;
var DIRECTORY_MAX_TELEMETRY_OFFSET = 4 * 1024 * 1024;
var IMAGE_SCN_MEM_WRITE = 0x80000000;
var PAGE_SIZE = 4096;
var SCAN_WARN_BYTES = 256 * 1024 * 1024;
var SCAN_HINT = "use !vioscsi_telemetry_at <STOR_TELEMETRY address> or " +
                "!vioscsi_telemetry_scan <start> <length> instead";

// Keyed by SRB_STATUS_* with SRB_STATUS_QUEUE_FROZEN/AUTOSENSE_VALID masked off (srb.h).
var SRB_STATUS_NAMES = {
    0x00: "PENDING", 0x01: "SUCCESS", 0x02: "ABORTED", 0x03: "ABORT_FAILED", 0x04: "ERROR",
    0x05: "BUSY", 0x06: "INVALID_REQUEST", 0x07: "INVALID_PATH_ID", 0x08: "NO_DEVICE",
    0x09: "TIMEOUT", 0x0A: "SELECTION_TIMEOUT", 0x0B: "COMMAND_TIMEOUT", 0x0D: "MESSAGE_REJECTED",
    0x0E: "BUS_RESET", 0x0F: "PARITY_ERROR", 0x10: "REQUEST_SENSE_FAILED", 0x11: "NO_HBA",
    0x12: "DATA_OVERRUN", 0x13: "UNEXPECTED_BUS_FREE", 0x14: "PHASE_SEQUENCE_FAILURE",
    0x15: "BAD_SRB_BLOCK_LENGTH", 0x16: "REQUEST_FLUSHED", 0x20: "INVALID_LUN",
    0x21: "INVALID_TARGET_ID", 0x22: "BAD_FUNCTION", 0x23: "ERROR_RECOVERY", 0x24: "NOT_POWERED",
    0x25: "LINK_DOWN", 0x26: "INSUFFICIENT_RESOURCES", 0x27: "THROTTLED_REQUEST", 0x30: "INTERNAL_ERROR"
};

// Name for histogram slot i. header.StatusCodes maps slot to SRB status.
function statusName(header, i) {
    var code = header.StatusCodes[i];
    var name;
    if (code === STOR_TELEMETRY_STATUS_OTHER) {
        return "OTHER";
    }
    name = SRB_STATUS_NAMES[code];
    if (name) {
        return name;
    }
    return "0x" + (code < 16 ? "0" : "") + code.toString(16).toUpperCase();
}

var COUNTER_FIELDS = ["Reads", "Writes", "Flushes", "Unmaps", "Other", "ReadBytes", "WriteBytes",
                      "Completions", "LatencySumUs", "QueueFull", "InFlight", "Slow1s", "Slow5s", "Slow30s"];

function log(s) {
    host.diagnostics.debugLog(s + "\n");
}

// 64-bit fields arrive as host.Int64 objects (smaller ones may arrive as plain numbers).
// Counters are converted to JS numbers for arithmetic and display: exact up to 2^53,
// which no realistic counter (e.g. 8 PiB of I/O) reaches. Addresses are never converted:
// they stay host.Int64 and are offset with add().
//
// JavaScript note: typeof x === "number" is true only for a plain JS number; host.Int64
// objects are not numbers.
function num(v) {
    if (typeof v === "number") {
        return v;
    }
    return v.convertToNumber();
}

// JavaScript note: ">>> 0" converts a value to an unsigned 32-bit integer.
function low32(v) {
    if (typeof v === "number") {
        return v % 4294967296;
    }
    return v.getLowPart() >>> 0;
}

function high32(v) {
    if (typeof v === "number") {
        return Math.floor(v / 4294967296);
    }
    return v.getHighPart() >>> 0;
}

function isZero(v) {
    if (typeof v === "number") {
        return v === 0;
    }
    return v.getLowPart() === 0 && v.getHighPart() === 0;
}

function toAddress(v) {
    if (typeof v === "number") {
        return new host.Int64(v);
    }
    return v;
}

// JavaScript note: toString(16) formats the value in base 16.
function hex(v) {
    var text;
    if (typeof v === "number") {
        text = v.toString(16);
    } else {
        text = v.toString(16).replace(/^0x/, "");
    }
    return "0x" + text;
}

function readValues(address, count, size) {
    var values = host.memory.readMemoryValues(address, count, size);
    // JavaScript note: Array.isArray tells whether values is already a plain JS array.
    // Array.from copies a host collection into a plain JS array so it can be indexed.
    if (Array.isArray(values)) {
        return values;
    }
    return Array.from(values);
}

// Bucket N holds [2^N, 2^(N+1)) us (bucket 0 also holds 0), so report the upper bound. The last
// bucket also holds everything above its range, so its bound is only a lower limit.
function percentileUs(buckets, fraction) {
    var total = 0;
    var i;
    var target;
    var seen;
    for (i = 0; i < buckets.length; i++) {
        total += buckets[i];
    }
    if (total === 0) {
        return null;
    }
    target = Math.ceil(total * fraction);
    seen = 0;
    for (i = 0; i < buckets.length; i++) {
        seen += buckets[i];
        if (seen >= target) {
            return Math.pow(2, i + 1);
        }
    }
    return Math.pow(2, buckets.length);
}

// Current interrupt time (100 ns units) of the target, from KUSER_SHARED_DATA, or null if the
// page isn't available (e.g. not captured in the dump).
function readInterruptTimeHns() {
    var bases = KUSER_SHARED_DATA_ADDRESSES;
    var i;
    var base;
    var address;
    var attempt;
    var raw;
    var t;
    var j;
    for (i = 0; i < bases.length; i++) {
        base = bases[i];
        try {
            // JavaScript note: host.parseInt64 parses a hexadecimal string into a host.Int64.
            address = host.parseInt64(base, 16).add(KUSER_INTERRUPT_TIME_OFFSET);
            for (attempt = 0; attempt < 3; attempt++) {
                // KSYSTEM_TIME: LowPart, High1Time, High2Time; equal highs mean a consistent read.
                raw = readValues(address, 3, 4);
                t = [];
                for (j = 0; j < raw.length; j++) {
                    t.push(low32(raw[j]));
                }
                if (t[1] === t[2]) {
                    return t[1] * 4294967296 + t[0];
                }
            }
        } catch (e) {
            // Try the next layout.
        }
    }
    return null;
}

// Microseconds from a timestamp to now; null if the timestamp is unset (0), clamped to 0 if it
// is slightly newer than now (a request queued just after the reference time was taken).
function ageUs(now, then) {
    if (!now || !then) {
        return null;
    }
    if (then >= now) {
        return 0;
    }
    return Math.floor((now - then) / HNS_PER_US);
}

function addLatencyStats(row) {
    if (row.Completions) {
        row.AvgUs = Math.round((row.LatencySumUs / row.Completions) * 10) / 10;
    } else {
        row.AvgUs = null;
    }
    row.P50Us = percentileUs(row.LatencyBuckets, 0.50);
    row.P99Us = percentileUs(row.LatencyBuckets, 0.99);
    return row;
}

// A target is reported (and shown by default) once it has seen any I/O, a refusal or a reset.
// Mirrors StorPerfTargetActive() in the driver.
function isTargetActive(t) {
    // JavaScript note: Boolean(x) is the same as !!x.
    return Boolean(t.InFlight || t.Reads || t.Writes || t.Other || t.NoDevice || t.DeviceResets || t.LunResets);
}

// Adds ages and the stall verdict to each target. The oldest in-flight request is only computed
// when a telemetry read starts, so it is reported as its age at that scan (scanTime),
// not against "now": in a dump the request may have completed since.
//
// Two levels of confidence, because "nothing completed for a while" alone proves little (the
// request in flight may have been submitted a moment before the dump):
//   Stalled       a request was already outstanding 5 s or more at the last scan, and the target
//                 has completed nothing since that scan (scan evidence still current).
//   PossibleStall the scan saw an old request but the target completed I/O after the scan, so
//                 that request may have finished and the in-flight ones be new; or there is no
//                 scan evidence for this target (never scanned, or its request arrived after the
//                 scan) and either nothing completed for 5 s or more, or nothing ever did.
// The in-flight count is read at dump time while the oldest request is from the scan, so a
// completion after the scan is what makes the two disagree. A target whose oldest request was
// young at the scan is not flagged, however long ago its last completion was. StallReason says
// which evidence was used, including how long before the dump the scan was taken.
function summarizeTargets(targets, now, scanTime) {
    var i;
    var t;
    var idleFor;
    var idleText;
    var scanText;
    for (i = 0; i < targets.length; i++) {
        t = targets[i];
        t.LastCompletionAgeUs = ageUs(now, t.LastCompletionTime);
        t.MaxLatencyAgeUs = ageUs(now, t.MaxLatencyTime);
        t.LastResetAgeUs = ageUs(now, t.LastResetTime);
        if (t.InFlight && scanTime) {
            t.OldestAtScanUs = ageUs(scanTime, t.OldestInFlightTime);
        } else {
            t.OldestAtScanUs = null;
        }
        t.Stalled = false;
        t.PossibleStall = false;
        t.StallReason = "";
        if (!t.InFlight) {
            continue;
        }
        idleFor = t.LastCompletionAgeUs !== null && t.LastCompletionAgeUs >= STALL_WARN_US;
        if (t.OldestAtScanUs !== null) {
            if (t.OldestAtScanUs >= STALL_WARN_US) {
                scanText = "oldest request outstanding " + fmtUs(t.OldestAtScanUs) + " at the last scan (taken " +
                    fmtUs(ageUs(now, scanTime)) + " earlier)";
                if (t.LastCompletionTime > scanTime) {
                    t.PossibleStall = true;
                    t.StallReason = scanText + ", but it completed I/O " + fmtUs(t.LastCompletionAgeUs) +
                        " ago, after the scan, so that request may have finished";
                } else {
                    t.Stalled = true;
                    idleText = "";
                    if (idleFor) {
                        idleText = ", no completion for " + fmtUs(t.LastCompletionAgeUs);
                    }
                    t.StallReason = scanText + idleText;
                }
            }
        } else if (!t.LastCompletionTime) {
            t.PossibleStall = true;
            t.StallReason = "in flight, never completed (no scan data for its oldest request)";
        } else if (idleFor) {
            t.PossibleStall = true;
            t.StallReason = "no completion for " + fmtUs(t.LastCompletionAgeUs) +
                " (no scan data for its oldest request, so it may be recent)";
        }
    }
}

// Builds the normalized per-adapter result.
// header: { Version, LatencyBuckets, StatusSlots, StatusCodes, <RESET_FIELDS>, <HEADER_TAIL_FIELDS> }
// targets: every entry read, active or not.
function summarize(source, header, queues, targets, typed) {
    var total = { Queue: "Total", MinUs: 0, MaxUs: 0, InFlightHwm: 0 };
    var i;
    var j;
    var now;
    var nowSource;
    var q;
    var field;
    var value;
    var result;
    var resetField;
    var status;
    for (i = 0; i < COUNTER_FIELDS.length; i++) {
        total[COUNTER_FIELDS[i]] = 0;
    }
    // "Now" is the target's current interrupt time when it can be read; otherwise the time of the
    // driver's last WMI telemetry read, which may be long before a dump.
    now = readInterruptTimeHns();
    nowSource = null;
    if (now) {
        nowSource = "dump/session interrupt time";
    } else if (header.SnapshotTime) {
        now = header.SnapshotTime;
        nowSource = "last WMI read time (current time unavailable, ages may be understated)";
    }
    total.OldestInFlightAgeUs = null;
    total.LastCompletionAgeUs = null;
    total.MaxLatencyAgeUs = null;
    total.LatencyBuckets = [];
    for (i = 0; i < header.LatencyBuckets; i++) {
        total.LatencyBuckets.push(0);
    }
    total.StatusHistogram = [];
    for (i = 0; i < header.StatusSlots; i++) {
        total.StatusHistogram.push(0);
    }
    for (i = 0; i < queues.length; i++) {
        q = queues[i];
        for (j = 0; j < COUNTER_FIELDS.length; j++) {
            field = COUNTER_FIELDS[j];
            total[field] += q[field];
        }
        q.OldestInFlightAgeUs = ageUs(now, q.OldestInFlightTime);
        q.LastCompletionAgeUs = ageUs(now, q.LastCompletionTime);
        q.MaxLatencyAgeUs = ageUs(now, q.MaxLatencyTime);
        // Oldest request: the largest age. Last completion: the smallest age (most recent).
        if (q.OldestInFlightAgeUs !== null &&
            (total.OldestInFlightAgeUs === null || q.OldestInFlightAgeUs > total.OldestInFlightAgeUs)) {
            total.OldestInFlightAgeUs = q.OldestInFlightAgeUs;
        }
        if (q.LastCompletionAgeUs !== null &&
            (total.LastCompletionAgeUs === null || q.LastCompletionAgeUs < total.LastCompletionAgeUs)) {
            total.LastCompletionAgeUs = q.LastCompletionAgeUs;
        }
        // The max latency time belongs to the queue holding the overall max.
        if (q.MaxUs > total.MaxUs) {
            total.MaxLatencyAgeUs = q.MaxLatencyAgeUs;
        }
        if (q.MinUs && (!total.MinUs || q.MinUs < total.MinUs)) {
            total.MinUs = q.MinUs;
        }
        if (q.MaxUs > total.MaxUs) {
            total.MaxUs = q.MaxUs;
        }
        if (q.InFlightHwm > total.InFlightHwm) {
            total.InFlightHwm = q.InFlightHwm;
        }
        for (j = 0; j < q.LatencyBuckets.length; j++) {
            total.LatencyBuckets[j] += q.LatencyBuckets[j];
        }
        for (j = 0; j < q.StatusHistogram.length; j++) {
            total.StatusHistogram[j] += q.StatusHistogram[j];
        }
    }
    addLatencyStats(total);
    summarizeTargets(targets, now, header.TargetScanTime);

    status = {};
    for (i = 0; i < total.StatusHistogram.length; i++) {
        value = total.StatusHistogram[i];
        if (value) {
            status[statusName(header, i)] = value;
        }
    }

    result = { Source: source, Version: header.Version, QueueCount: queues.length };
    for (i = 0; i < RESET_FIELDS.length; i++) {
        resetField = RESET_FIELDS[i];
        result[resetField] = header[resetField];
    }
    result.LastResetTime = header.LastResetTime;
    result.LastResetAgeUs = ageUs(now, header.LastResetTime);
    result.OutOfRangeTargetCount = header.OutOfRangeTargetCount;
    result.TargetScanTime = header.TargetScanTime;
    result.TargetScanAgeUs = ageUs(now, header.TargetScanTime);
    result.AgesRelativeTo = nowSource;
    result.Queues = queues;
    // Targets: the ones that have seen activity; AllTargets: every entry read (the in-memory table
    // has 256; the live view read over WMI also uses this full table, the script filters it).
    result.Targets = [];
    for (i = 0; i < targets.length; i++) {
        if (isTargetActive(targets[i])) {
            result.Targets.push(targets[i]);
        }
    }
    result.AllTargets = targets;
    result.Total = total;
    result.Status = status;
    // The typed STOR_TELEMETRY pointer, for dx drill-down; null when read without symbols.
    result.Telemetry = typed;
    return result;
}

function checkMagicAndVersion(source, magic, version) {
    if (magic !== STOR_TELEMETRY_MAGIC) {
        throw new Error(source + ": bad telemetry magic " + hex(magic));
    }
    if (version !== STOR_TELEMETRY_VERSION) {
        throw new Error(source + ": telemetry version " + version + " is not supported (need " +
                        STOR_TELEMETRY_VERSION + ")");
    }
}

// ---- Block parsing: layout taken from the in-memory headers ----

function finishTarget(row) {
    if (row.Completions) {
        row.AvgUs = Math.round((row.LatencySumUs / row.Completions) * 10) / 10;
    } else {
        row.AvgUs = null;
    }
    return row;
}

// Reads and validates a STOR_TELEMETRY header at address; throws if it doesn't look like one.
// strict additionally requires the header's Reserved to be zero, to weed out stray matches
// of the magic when scanning arbitrary memory.
function readRawHeader(address, source, strict) {
    var rawU = readValues(address, HEADER_ULONGS, 4);
    var u = [];
    var i;
    var magic;
    var version;
    var headerSize;
    var queueSize;
    var queueCount;
    var targetSize;
    var targetCount;
    var targetsOffset;
    var latencyBuckets;
    var statusSlots;
    var queueCapacity;
    var reserved;
    var queueTargetSize;
    var queueTargetCount;
    var queueTargetsOffset;
    var reserved2;
    var expectedQueueTargetsOffset;
    var expectedTargetsOffset;
    var minHeaderSize;
    var queueSlots;
    var header;
    var fields;
    var values;
    var codes;
    for (i = 0; i < rawU.length; i++) {
        u.push(low32(rawU[i]));
    }
    magic = u[0];
    version = u[1];
    headerSize = u[2];
    queueSize = u[3];
    queueCount = u[4];
    targetSize = u[5];
    targetCount = u[6];
    targetsOffset = u[7];
    latencyBuckets = u[8];
    statusSlots = u[9];
    queueCapacity = u[10];
    reserved = u[11];
    queueTargetSize = u[12];
    queueTargetCount = u[13];
    queueTargetsOffset = u[14];
    reserved2 = u[15];

    function implausible(what) {
        return new Error(source + ": implausible telemetry header: " + what);
    }

    checkMagicAndVersion(source, magic, version);
    // Version 1 has exactly one layout. A different size means this block cannot be parsed
    // with the offsets below, even if its version says otherwise.
    if (headerSize !== STOR_TELEMETRY_HEADER_SIZE || queueSize !== STOR_TELEMETRY_QUEUE_SIZE ||
        targetSize !== STOR_TELEMETRY_TARGET_SIZE || queueTargetSize !== STOR_TELEMETRY_TARGET_SIZE) {
        throw new Error(source + ": telemetry version " + STOR_TELEMETRY_VERSION + " requires HeaderSize=" +
                        STOR_TELEMETRY_HEADER_SIZE + " QueueSize=" + STOR_TELEMETRY_QUEUE_SIZE +
                        " TargetSize=" + STOR_TELEMETRY_TARGET_SIZE + " QueueTargetSize=" +
                        STOR_TELEMETRY_TARGET_SIZE + ", got HeaderSize=" + headerSize +
                        " QueueSize=" + queueSize + " TargetSize=" + targetSize +
                        " QueueTargetSize=" + queueTargetSize);
    }
    if (strict && reserved !== 0) {
        throw new Error(source + ": telemetry header Reserved is " + hex(reserved));
    }
    if (strict && reserved2 !== 0) {
        throw new Error(source + ": telemetry header Reserved2 is " + hex(reserved2));
    }
    if (latencyBuckets < 1 || latencyBuckets > RAW_MAX_ARRAY_SLOTS) {
        throw implausible("LatencyBuckets " + latencyBuckets + " not in 1.." + RAW_MAX_ARRAY_SLOTS);
    }
    if (statusSlots < 1 || statusSlots > RAW_MAX_ARRAY_SLOTS) {
        throw implausible("StatusSlots " + statusSlots + " not in 1.." + RAW_MAX_ARRAY_SLOTS);
    }
    minHeaderSize = STATUS_CODES_OFFSET + statusSlots;
    if (headerSize < minHeaderSize || headerSize > RAW_MAX_HEADER_SIZE || headerSize % 8 !== 0) {
        throw implausible("HeaderSize " + headerSize + " is not a multiple of 8 in " + minHeaderSize + ".." +
                          RAW_MAX_HEADER_SIZE);
    }
    // The queue and target struct sizes are fixed by version 1; only a subset of their fields is read.
    queueSlots = QUEUE_COUNTER_SLOTS + latencyBuckets + QUEUE_LATENCY_SLOTS + statusSlots +
                 QUEUE_TRAILER_SLOTS + QUEUE_TAIL_SLOTS;
    if (queueSize < queueSlots * 8 || queueSize > RAW_MAX_QUEUE_SIZE || queueSize % 8 !== 0) {
        throw implausible("QueueSize " + queueSize + " is not a multiple of 8 in " + queueSlots * 8 + ".." +
                          RAW_MAX_QUEUE_SIZE);
    }
    if (queueCount > MAX_CPU) {
        throw implausible("QueueCount " + queueCount + " exceeds " + MAX_CPU);
    }
    if (queueCount > queueCapacity) {
        throw implausible("QueueCount " + queueCount + " exceeds QueueCapacity " + queueCapacity);
    }
    if (targetSize < TARGET_SLOTS * 8 || targetSize > RAW_MAX_TARGET_SIZE || targetSize % 8 !== 0) {
        throw implausible("TargetSize " + targetSize + " is not a multiple of 8 in " + TARGET_SLOTS * 8 + ".." +
                          RAW_MAX_TARGET_SIZE);
    }
    if (targetCount > MAX_TARGETS) {
        throw implausible("TargetCount " + targetCount + " exceeds " + MAX_TARGETS);
    }
    if (queueTargetCount > MAX_TARGETS) {
        throw implausible("QueueTargetCount " + queueTargetCount + " exceeds " + MAX_TARGETS);
    }
    if (queueTargetSize < TARGET_SLOTS * 8 || queueTargetSize > RAW_MAX_TARGET_SIZE || queueTargetSize % 8 !== 0) {
        throw implausible("QueueTargetSize " + queueTargetSize + " is not a multiple of 8 in " + TARGET_SLOTS * 8 +
                          ".." + RAW_MAX_TARGET_SIZE);
    }
    // The tables are laid out back to back: header, queues, per-queue target shards, targets.
    expectedQueueTargetsOffset = headerSize + queueCapacity * queueSize;
    if (queueTargetsOffset !== expectedQueueTargetsOffset || queueTargetsOffset > RAW_MAX_TARGETS_OFFSET ||
        queueTargetsOffset % 8 !== 0) {
        throw implausible("QueueTargetsOffset " + queueTargetsOffset + " is not HeaderSize + QueueCapacity * " +
                          "QueueSize (" + expectedQueueTargetsOffset + ")");
    }
    expectedTargetsOffset = expectedQueueTargetsOffset +
                            queueCapacity * queueTargetCount * queueTargetSize;
    if (targetsOffset !== expectedTargetsOffset || targetsOffset > RAW_MAX_TARGETS_OFFSET || targetsOffset % 8 !== 0) {
        throw implausible("TargetsOffset " + targetsOffset + " is not QueueTargetsOffset + QueueCapacity * " +
                          "QueueTargetCount * QueueTargetSize (" + expectedTargetsOffset + ")");
    }
    header = {
        Version: version, HeaderSize: headerSize, QueueSize: queueSize, QueueCount: queueCount,
        QueueCapacity: queueCapacity, TargetSize: targetSize, TargetCount: targetCount,
        TargetsOffset: targetsOffset, QueueTargetSize: queueTargetSize,
        QueueTargetCount: queueTargetCount, QueueTargetsOffset: queueTargetsOffset,
        LatencyBuckets: latencyBuckets, StatusSlots: statusSlots, QueueSlots: queueSlots
    };
    fields = RESET_FIELDS.concat(HEADER_TAIL_FIELDS);
    values = readValues(address.add(HEADER_ULONGS * 4), fields.length, 8);
    for (i = 0; i < fields.length; i++) {
        header[fields[i]] = num(values[i]);
    }
    codes = readValues(address.add(STATUS_CODES_OFFSET), statusSlots, 1);
    header.StatusCodes = [];
    for (i = 0; i < codes.length; i++) {
        header.StatusCodes.push(low32(codes[i]));
    }
    return header;
}

function readRawQueue(address, index, header) {
    var v = readValues(address, header.QueueSlots, 8);
    var buckets = QUEUE_COUNTER_SLOTS;
    var latency = buckets + header.LatencyBuckets;
    var status = latency + QUEUE_LATENCY_SLOTS;
    var trailer = status + header.StatusSlots;
    var tail = trailer + QUEUE_TRAILER_SLOTS;

    function sliceValues(from, count) {
        var raw = v.slice(from, from + count);
        var out = [];
        var j;
        for (j = 0; j < raw.length; j++) {
            out.push(num(raw[j]));
        }
        return out;
    }

    return addLatencyStats({
        Queue: index,
        Reads: num(v[0]),
        Writes: num(v[1]),
        Flushes: num(v[2]),
        Unmaps: num(v[3]),
        Other: num(v[4]),
        ReadBytes: num(v[5]),
        WriteBytes: num(v[6]),
        Completions: num(v[latency]),
        LatencySumUs: num(v[latency + 1]),
        MinUs: num(v[latency + 2]),
        MaxUs: num(v[latency + 3]),
        InFlightHwm: low32(v[trailer]), // ULONG InFlightHighWaterMark, then ULONG Reserved
        QueueFull: num(v[trailer + 1]),
        LatencyBuckets: sliceValues(buckets, header.LatencyBuckets),
        StatusHistogram: sliceValues(status, header.StatusSlots),
        OldestInFlightTime: num(v[tail]),
        LastCompletionTime: num(v[tail + 1]),
        MaxLatencyTime: num(v[tail + 2]),
        Slow1s: num(v[tail + 3]),
        Slow5s: num(v[tail + 4]),
        Slow30s: num(v[tail + 5]),
        InFlight: low32(v[tail + 6]) // ULONG InFlightCount, then ULONG Reserved2
    });
}

// The entries are located by the header (TargetsOffset/TargetSize), and each says which target it
// is: the in-memory table (and the live WMI view) has an entry per ID.
function readRawTarget(address) {
    var v = readValues(address, TARGET_SLOTS, 8);
    return finishTarget({
        Target: low32(v[0]), // ULONG TargetId, then ULONG InFlightCount
        InFlight: high32(v[0]),
        Reads: num(v[1]),
        Writes: num(v[2]),
        Other: num(v[3]),
        ReadBytes: num(v[4]),
        WriteBytes: num(v[5]),
        OldestInFlightTime: num(v[6]),
        LastCompletionTime: num(v[7]),
        Completions: num(v[8]),
        LatencySumUs: num(v[9]),
        MaxUs: num(v[10]),
        MaxLatencyTime: num(v[11]),
        Slow1s: num(v[12]),
        Slow5s: num(v[13]),
        Slow30s: num(v[14]),
        Busy: num(v[15]),
        Aborted: num(v[16]),
        NoDevice: num(v[17]),
        Errors: num(v[18]),
        InvalidTarget: num(v[19]),
        DeviceResets: num(v[20]),
        LunResets: num(v[21]),
        LastResetTime: num(v[22])
    });
}

// Sums one target's per-queue shards into the shared target row, as the driver does when a WMI
// read starts (Offset 0). Cumulative counters are summed; LastCompletionTime and the max latency
// come from the shard holding the maximum; in-flight is the sum of the shards' live counts
// (a dump has no request lists to walk). Reset counters and LastResetTime are live on the shared
// entry only and are left alone.
function aggregateQueueTargets(target, shards) {
    var i;
    var shard;
    var maxUs = 0;
    var maxLatencyTime = 0;
    var lastCompletionTime = 0;
    var inFlight = 0;
    var fields = ["Reads", "Writes", "Other", "ReadBytes", "WriteBytes", "Completions",
                  "LatencySumUs", "Slow1s", "Slow5s", "Slow30s", "Busy", "Aborted", "NoDevice",
                  "Errors", "InvalidTarget"];
    for (i = 0; i < fields.length; i++) {
        target[fields[i]] = 0;
    }
    for (i = 0; i < shards.length; i++) {
        shard = shards[i];
        target.Reads += shard.Reads;
        target.Writes += shard.Writes;
        target.Other += shard.Other;
        target.ReadBytes += shard.ReadBytes;
        target.WriteBytes += shard.WriteBytes;
        target.Completions += shard.Completions;
        target.LatencySumUs += shard.LatencySumUs;
        target.Slow1s += shard.Slow1s;
        target.Slow5s += shard.Slow5s;
        target.Slow30s += shard.Slow30s;
        target.Busy += shard.Busy;
        target.Aborted += shard.Aborted;
        target.NoDevice += shard.NoDevice;
        target.Errors += shard.Errors;
        target.InvalidTarget += shard.InvalidTarget;
        if (shard.LastCompletionTime > lastCompletionTime) {
            lastCompletionTime = shard.LastCompletionTime;
        }
        if (shard.MaxUs > maxUs) {
            maxUs = shard.MaxUs;
            maxLatencyTime = shard.MaxLatencyTime;
        }
        inFlight += shard.InFlight;
    }
    target.LastCompletionTime = lastCompletionTime;
    target.MaxUs = maxUs;
    target.MaxLatencyTime = maxLatencyTime;
    target.InFlight = inFlight;
    return finishTarget(target);
}

function readRawTelemetry(address, source, strict, typed) {
    var header = readRawHeader(address, source, strict);
    var queues = [];
    var targets = [];
    var shards;
    var shard;
    var shardedCount;
    var i;
    var j;
    for (i = 0; i < header.QueueCount; i++) {
        queues.push(readRawQueue(address.add(header.HeaderSize + i * header.QueueSize), i, header));
    }
    for (i = 0; i < header.TargetCount; i++) {
        targets.push(readRawTarget(address.add(header.TargetsOffset + i * header.TargetSize)));
    }
    // IDs below QueueTargetCount keep their hot counters in the per-queue table instead of the
    // shared one. Aggregate them here so the output matches a live WMI read. Every QueueCapacity
    // row is summed, not just the active queues: a restart that lowers QueueCount leaves the
    // cumulative counters of the retired queues behind, and the driver keeps them in the view.
    shardedCount = Math.min(header.QueueTargetCount, targets.length);
    for (j = 0; j < shardedCount; j++) {
        shards = [];
        for (i = 0; i < header.QueueCapacity; i++) {
            shard = readRawTarget(address.add(header.QueueTargetsOffset +
                                              (i * header.QueueTargetCount + j) * header.QueueTargetSize));
            if (shard.Target !== j) {
                throw new Error(source + ": per-queue target shard " + i + "," + j + " has TargetId " +
                                shard.Target + ", expected " + j);
            }
            shards.push(shard);
        }
        aggregateQueueTargets(targets[j], shards);
    }
    return summarize(source, header, queues, targets, typed || null);
}

// Calls visit(pageAddress, ulongs) for each readable page overlapping [start, start + length).
function forEachPage(start, length, visit, progress) {
    var first = start.subtract(low32(start) % PAGE_SIZE);
    var end = (low32(start) % PAGE_SIZE) + length;
    var step = Math.max(PAGE_SIZE, Math.ceil(end / 10 / PAGE_SIZE) * PAGE_SIZE);
    var off;
    var page;
    var ulongs;
    for (off = 0; off < end; off += PAGE_SIZE) {
        if (progress && off > 0 && off % step === 0) {
            log("  ... scanned " + Math.round(off / 1048576) + " MB of " + Math.round(end / 1048576) + " MB");
        }
        page = first.add(off);
        try {
            ulongs = readValues(page, PAGE_SIZE / 4, 4);
        } catch (e) {
            continue; // not present in the dump
        }
        visit(page, ulongs);
    }
}

function findModule() {
    // JavaScript note: Array.from copies the host collection into a plain JS array.
    var modules = Array.from(host.currentSession.Modules);
    var i;
    var m;
    var name;
    var parts;
    var fileName;
    var base;
    for (i = 0; i < modules.length; i++) {
        m = modules[i];
        name = String(m.Name);
        // JavaScript note: /[\\/]/ is a regular expression matching either kind of slash.
        parts = name.split(/[\\/]/);
        fileName = parts[parts.length - 1];
        // JavaScript note: /\.[^.]*$/ is a regular expression matching the file extension.
        base = fileName.replace(/\.[^.]*$/, "").toLowerCase();
        if (base === MODULE) {
            return m;
        }
    }
    return null;
}

function readU16(address) {
    return low32(readValues(address, 1, 2)[0]);
}

function readU32(address) {
    return low32(readValues(address, 1, 4)[0]);
}

// Writable section ranges of the image as [{ start, length }], or the whole image if the
// PE headers can't be read.
function writableRanges(base, size) {
    var nt;
    var sectionCount;
    var sections;
    var ranges;
    var i;
    var rawSection;
    var s;
    var j;
    var virtualSize;
    var virtualAddress;
    var characteristics;
    try {
        if (readU16(base) !== 0x5A4D) { // "MZ"
            throw new Error("no MZ header");
        }
        nt = base.add(readU32(base.add(0x3C)));
        if (readU32(nt) !== 0x00004550) { // "PE\0\0"
            throw new Error("no PE signature");
        }
        sectionCount = readU16(nt.add(6));
        sections = nt.add(24 + readU16(nt.add(20)));
        ranges = [];
        for (i = 0; i < sectionCount; i++) {
            rawSection = readValues(sections.add(i * 40), 10, 4);
            s = [];
            for (j = 0; j < rawSection.length; j++) {
                s.push(low32(rawSection[j]));
            }
            virtualSize = s[2];
            virtualAddress = s[3];
            characteristics = s[9];
            if ((characteristics & IMAGE_SCN_MEM_WRITE) && virtualSize) {
                ranges.push({ start: base.add(virtualAddress), length: virtualSize });
            }
        }
        if (ranges.length) {
            return ranges;
        }
    } catch (e) {
        log("warning: cannot parse " + MODULE + " PE headers (" + e.message + "), scanning the whole image");
    }
    return [{ start: base, length: size }];
}

// Validates a VIOSCSI_TELEMETRY_DIRECTORY candidate; returns it or null.
function readDirectoryAt(address) {
    var raw;
    var u;
    var i;
    var magic;
    var version;
    var pointerSize;
    var maxAdapters;
    var telemetryOffset;
    var reserved;
    var rawAdapters;
    var adapters;
    var p;
    try {
        raw = readValues(address, DIRECTORY_ULONGS, 4);
        u = [];
        for (i = 0; i < raw.length; i++) {
            u.push(low32(raw[i]));
        }
        magic = u[0];
        version = u[1];
        pointerSize = u[2];
        maxAdapters = u[3];
        telemetryOffset = u[4];
        reserved = u[5];
        if (magic !== VIOSCSI_TELEMETRY_DIRECTORY_MAGIC || version !== VIOSCSI_TELEMETRY_DIRECTORY_VERSION ||
            reserved !== 0 ||
            (pointerSize !== 4 && pointerSize !== 8) ||
            maxAdapters < 1 || maxAdapters > DIRECTORY_MAX_ADAPTERS || telemetryOffset % 8 !== 0 ||
            telemetryOffset >= DIRECTORY_MAX_TELEMETRY_OFFSET || low32(address) % pointerSize !== 0) {
            return null;
        }
        rawAdapters = readValues(address.add(DIRECTORY_ULONGS * 4), maxAdapters, pointerSize);
        adapters = [];
        for (i = 0; i < rawAdapters.length; i++) {
            p = rawAdapters[i];
            if (!isZero(p)) {
                adapters.push(toAddress(p));
            }
        }
        return { Address: address, Version: version, PointerSize: pointerSize, TelemetryOffset: telemetryOffset,
                 Adapters: adapters };
    } catch (e) {
        return null;
    }
}

function scanDirectory() {
    var module = findModule();
    if (!module) {
        throw new Error(MODULE + ".sys is not in the module list");
    }
    var base = toAddress(module.BaseAddress);
    var found = [];
    var ranges = writableRanges(base, num(module.Size));
    var r;
    var range;
    var chosen;

    function visitDirectoryPage(page, ulongs) {
        var i;
        var d;
        for (i = 0; i < ulongs.length; i++) {
            if (low32(ulongs[i]) === VIOSCSI_TELEMETRY_DIRECTORY_MAGIC) {
                d = readDirectoryAt(page.add(i * 4));
                if (d) {
                    found.push(d);
                }
            }
        }
    }

    for (r = 0; r < ranges.length; r++) {
        range = ranges[r];
        forEachPage(range.start, range.length, visitDirectoryPage);
    }
    if (found.length === 0) {
        throw new Error("no telemetry directory found in " + MODULE + " at " + hex(base) +
                        " (driver predates it, or its data pages aren't in the dump); " + SCAN_HINT);
    }
    // Only one directory should exist; if stray data also validates, prefer one that
    // actually lists adapters.
    chosen = found[0];
    for (r = 0; r < found.length; r++) {
        if (found[r].Adapters.length > 0) {
            chosen = found[r];
            break;
        }
    }
    if (found.length > 1) {
        log("warning: " + found.length + " telemetry directories found, using the one at " + hex(chosen.Address));
    }
    return chosen;
}

// Whether the most recent call found the directory by symbol, for the empty-result message
// and to decide if a typed pointer can be made.
var lastDirectoryFromSymbols = false;

// The directory by symbol name, or null when vioscsi symbols (or this symbol) aren't available.
// Only its address is used: the contents are parsed like a scanned directory, so there is one
// reader for both paths.
function symbolDirectory() {
    var address;
    try {
        address = host.getModuleSymbolAddress(MODULE, DIRECTORY_SYMBOL);
        if (address && !isZero(address)) {
            return readDirectoryAt(toAddress(address));
        }
    } catch (e) {
        // Fall through to the symbol-free path.
    }
    return null;
}

// The "symbols unavailable" notice is logged once per script load for dx evaluations, and
// on every printing command.
var fallbackNoticeShown = false;

function findDirectory(printing) {
    var bySymbol = symbolDirectory();
    if (bySymbol) {
        lastDirectoryFromSymbols = true;
        return bySymbol;
    }
    if (printing || !fallbackNoticeShown) {
        log("vioscsi symbols unavailable; scanning the " + MODULE + " image for the telemetry directory");
        fallbackNoticeShown = true;
    }
    lastDirectoryFromSymbols = false;
    return scanDirectory();
}

// Where an adapter's STOR_TELEMETRY is: TelemetryOffset locates a pointer to the separately
// allocated block (null if the adapter has none).
function telemetryAddress(directory, adapter) {
    var field = adapter.add(directory.TelemetryOffset);
    var pointer = readValues(field, 1, directory.PointerSize)[0];
    if (isZero(pointer)) {
        return null;
    }
    return toAddress(pointer);
}

// A typed STOR_TELEMETRY pointer for dx drill-down. Queues[] is declared with one element and the
// target table is not a member, so only the header and Queues[0] are meaningful through it; the
// normalized Queues/Targets of the result are the way to see everything. null if the type isn't
// available.
function typedTelemetry(address) {
    try {
        return host.createPointerObject(address, MODULE, TELEMETRY_POINTER_TYPE);
    } catch (e) {
        return null;
    }
}

// ---- Entry points ----

function collectTelemetry(address, printing) {
    var directory = findDirectory(printing);
    var adapters;
    var result = [];
    var i;
    var a;
    var telemetry;
    var typed;
    var directorySource;
    if (address !== undefined && !isZero(address)) {
        adapters = [toAddress(address)];
    } else {
        adapters = directory.Adapters;
    }
    for (i = 0; i < adapters.length; i++) {
        a = adapters[i];
        try {
            telemetry = telemetryAddress(directory, a);
            if (telemetry === null) {
                log("warning: " + MODULE + " adapter " + hex(a) + " has no telemetry block");
                continue;
            }
            if (lastDirectoryFromSymbols) {
                typed = typedTelemetry(telemetry);
            } else {
                typed = null;
            }
            result.push(readRawTelemetry(telemetry,
                                         MODULE + " adapter " + hex(a) + " (telemetry " + hex(telemetry) + ")",
                                         false,
                                         typed));
        } catch (e) {
            log("warning: " + e.message);
        }
    }
    if (lastDirectoryFromSymbols) {
        directorySource = MODULE + "!" + DIRECTORY_SYMBOL;
    } else {
        directorySource = "found";
    }
    return {
        adapters: result,
        empty: "No vioscsi adapters registered in the telemetry directory " +
               directorySource + " at " + hex(directory.Address)
    };
}

// dx @$vioscsiTelemetry([adapter extension address])
function vioscsiTelemetry(address) {
    return collectTelemetry(address, false).adapters;
}

// dx @$vioscsiTelemetryAt(<STOR_TELEMETRY address>)
function vioscsiTelemetryAt(address) {
    var a = toAddress(address);
    return [readRawTelemetry(a, "STOR_TELEMETRY " + hex(a))];
}

// Parses "ffffa580`10008008  53505331 ..." style hit lines from the engine's "s -d" output.
// Returns the hit addresses, or null if the output contains anything unrecognized, so the
// caller can fall back to the script's own page loop rather than silently miss hits.
function parseSearchOutput(lines) {
    // JavaScript note: Array.from turns the engine's output collection into a plain JS array.
    var lineList = Array.from(lines);
    var hits = [];
    var i;
    var raw;
    var line;
    var m;
    var digits;
    var high;
    for (i = 0; i < lineList.length; i++) {
        raw = lineList[i];
        line = String(raw).trim();
        if (line === "") {
            continue;
        }
        // JavaScript note: the slashes mark a regular expression literal; exec() returns
        // the match (with capture groups) or null.
        m = /^([0-9a-f`]+)\s+53505331\b/i.exec(line);
        if (!m) {
            return null;
        }
        digits = m[1].replace(/`/g, "");
        if (digits.length > 16) {
            return null;
        }
        high = 0;
        if (digits.length > 8) {
            // JavaScript note: parseInt(text, 16) parses a hexadecimal string.
            high = parseInt(digits.slice(0, -8), 16);
        }
        hits.push(new host.Int64(parseInt(digits.slice(-8), 16), high));
    }
    return hits;
}

// Candidate magic addresses from the debugger engine's native memory search, or null if the
// command isn't available or its output can't be parsed.
function engineSearch(start, len) {
    var control;
    var command;
    try {
        control = host.namespace.Debugger.Utility.Control;
        command = "s -d " + hex(start) + " L?" + hex(len) + " " + STOR_TELEMETRY_MAGIC.toString(16);
        return parseSearchOutput(control.ExecuteCommand(command));
    } catch (e) {
        return null;
    }
}

// Candidate magic addresses from reading the range page by page in script.
function scriptSearch(start, len) {
    var hits = [];

    function visitSearchPage(page, ulongs) {
        var i;
        for (i = 0; i < ulongs.length; i++) {
            if (low32(ulongs[i]) === STOR_TELEMETRY_MAGIC) {
                hits.push(page.add(i * 4));
            }
        }
    }

    forEachPage(start, len, visitSearchPage, len > SCAN_WARN_BYTES);
    return hits;
}

// dx @$vioscsiTelemetryScan(<start>, <length>)
function vioscsiTelemetryScan(start, length) {
    var s = toAddress(start);
    var len = num(length);
    var end = s.add(len);
    var hits;
    var result = [];
    var i;
    var a;
    if (len > SCAN_WARN_BYTES) {
        log("warning: scanning " + Math.round(len / 1048576) + " MB, this may take a while");
    }
    hits = engineSearch(s, len);
    if (hits === null) {
        hits = scriptSearch(s, len);
    }
    for (i = 0; i < hits.length; i++) {
        a = hits[i];
        // STOR_TELEMETRY is 8-byte aligned; the page loop also sees the partial pages around
        // the range, so clip to [start, start + length).
        if (low32(a) % 8 !== 0 || a.compareTo(s) < 0 || a.compareTo(end) >= 0) {
            continue;
        }
        try {
            result.push(readRawTelemetry(a, "STOR_TELEMETRY " + hex(a), true));
        } catch (e) {
            // Not a telemetry block, just the same 4 bytes.
        }
    }
    return result;
}

function fmtUs(us) {
    if (us === null || us === undefined) {
        return "-";
    }
    if (us >= 1000000) {
        return (us / 1000000).toFixed(1) + "s";
    }
    if (us >= 1000) {
        return (us / 1000).toFixed(1) + "ms";
    }
    return Math.round(us) + "us";
}

// JavaScript note: replaces String.prototype.repeat with a plain loop.
function repeatChar(ch, count) {
    var out = "";
    var i;
    for (i = 0; i < count; i++) {
        out += ch;
    }
    return out;
}

function pad(s, width, left) {
    var fill = repeatChar(" ", Math.max(0, width - s.length));
    if (left) {
        return s + fill;
    }
    return fill + s;
}

function fmtTable(columns, rows) {
    var cells = [];
    var i;
    var j;
    var r;
    var rowCells;
    var c;
    var width;
    var widths;
    var names;
    var dashes;
    for (i = 0; i < rows.length; i++) {
        r = rows[i];
        rowCells = [];
        for (j = 0; j < columns.length; j++) {
            c = columns[j];
            rowCells.push(String(c.value(r)));
        }
        cells.push(rowCells);
    }
    widths = [];
    for (i = 0; i < columns.length; i++) {
        width = columns[i].name.length;
        for (j = 0; j < cells.length; j++) {
            if (cells[j][i].length > width) {
                width = cells[j][i].length;
            }
        }
        widths.push(width);
    }

    function line(vals) {
        var parts = [];
        var k;
        for (k = 0; k < vals.length; k++) {
            parts.push(pad(vals[k], widths[k], k === 0));
        }
        return parts.join("  ");
    }

    names = [];
    for (i = 0; i < columns.length; i++) {
        names.push(columns[i].name);
    }
    log(line(names));
    dashes = [];
    for (i = 0; i < widths.length; i++) {
        dashes.push(repeatChar("-", widths[i]));
    }
    log(line(dashes));
    for (i = 0; i < cells.length; i++) {
        log(line(cells[i]));
    }
}

// JavaScript note: in these column tables, "value" is a function and not an arrow function;
// the extra function keyword is the old, plain way to write one.
var SUMMARY_COLUMNS = [
    { name: "Queue", value: function (r) { return r.Queue; } },
    { name: "Reads", value: function (r) { return r.Reads; } },
    { name: "Writes", value: function (r) { return r.Writes; } },
    { name: "Flushes", value: function (r) { return r.Flushes; } },
    { name: "Unmaps", value: function (r) { return r.Unmaps; } },
    { name: "Other", value: function (r) { return r.Other; } },
    { name: "ReadMB", value: function (r) { return (r.ReadBytes / 1048576).toFixed(1); } },
    { name: "WriteMB", value: function (r) { return (r.WriteBytes / 1048576).toFixed(1); } },
    { name: "Avg", value: function (r) { return fmtUs(r.AvgUs); } },
    { name: "Min", value: function (r) { return fmtUs(r.Completions ? r.MinUs : null); } },
    { name: "Max", value: function (r) { return fmtUs(r.Completions ? r.MaxUs : null); } },
    { name: "p50<=", value: function (r) { return fmtUs(r.P50Us); } },
    { name: "p99<=", value: function (r) { return fmtUs(r.P99Us); } },
    { name: "HWM", value: function (r) { return r.InFlightHwm; } },
    { name: "QFull", value: function (r) { return r.QueueFull; } }
];

function fmtAgo(us) {
    if (us === null || us === undefined) {
        return "-";
    }
    return fmtUs(us) + " ago";
}

var STALL_COLUMNS = [
    { name: "Queue", value: function (r) { return r.Queue; } },
    { name: "InFlight", value: function (r) { return r.InFlight; } },
    { name: "OldestInFlight", value: function (r) { return fmtUs(r.OldestInFlightAgeUs); } },
    { name: "LastCompletion", value: function (r) { return fmtAgo(r.LastCompletionAgeUs); } },
    { name: "MaxLatencyAt", value: function (r) { return fmtAgo(r.MaxLatencyAgeUs); } },
    { name: ">1s", value: function (r) { return r.Slow1s; } },
    { name: ">5s", value: function (r) { return r.Slow5s; } },
    { name: ">30s", value: function (r) { return r.Slow30s; } }
];

var TARGET_COLUMNS = [
    { name: "Target", value: function (r) { return r.Target; } },
    { name: "State", value: function (r) {
        if (r.Stalled) {
            return "STALLED";
        }
        if (r.PossibleStall) {
            return "possible stall";
        }
        return "";
    } },
    { name: "InFlight", value: function (r) { return r.InFlight; } },
    { name: "OldestAtScan", value: function (r) { return fmtUs(r.OldestAtScanUs); } },
    { name: "LastCompletion", value: function (r) { return fmtAgo(r.LastCompletionAgeUs); } },
    { name: "Reads", value: function (r) { return r.Reads; } },
    { name: "Writes", value: function (r) { return r.Writes; } },
    { name: "Other", value: function (r) { return r.Other; } },
    { name: "ReadMB", value: function (r) { return (r.ReadBytes / 1048576).toFixed(1); } },
    { name: "WriteMB", value: function (r) { return (r.WriteBytes / 1048576).toFixed(1); } },
    { name: "Avg", value: function (r) { return fmtUs(r.AvgUs); } },
    { name: "Max", value: function (r) { return fmtUs(r.Completions ? r.MaxUs : null); } },
    { name: ">1s", value: function (r) { return r.Slow1s; } },
    { name: ">5s", value: function (r) { return r.Slow5s; } },
    { name: ">30s", value: function (r) { return r.Slow30s; } }
];

var TARGET_ERROR_COLUMNS = [
    { name: "Target", value: function (r) { return r.Target; } },
    { name: "Busy", value: function (r) { return r.Busy; } },
    { name: "Aborted", value: function (r) { return r.Aborted; } },
    { name: "NoDevice", value: function (r) { return r.NoDevice; } },
    { name: "Errors", value: function (r) { return r.Errors; } },
    { name: "InvalidTarget", value: function (r) { return r.InvalidTarget; } },
    { name: "DevResets", value: function (r) { return r.DeviceResets; } },
    { name: "LunResets", value: function (r) { return r.LunResets; } },
    { name: "LastReset", value: function (r) { return fmtAgo(r.LastResetAgeUs); } }
];

function printTargets(a, showAll) {
    var targets;
    var i;
    var scanText;
    var t;
    var verdict;
    if (showAll) {
        targets = a.AllTargets;
    } else {
        targets = a.Targets;
    }
    log("");
    if (targets.length === 0) {
        log("No target has seen any I/O yet.");
        return;
    }
    // The oldest in-flight request is computed when a WMI read starts (GetChunk with Offset 0).
    if (!a.TargetScanTime) {
        scanText = "never scanned";
    } else if (a.TargetScanAgeUs !== null) {
        scanText = fmtAgo(a.TargetScanAgeUs);
    } else {
        scanText = "time unknown";
    }
    log("Per target (a target spans all queues). OldestAtScan is the age of the oldest in-flight request at " +
        "the driver's last scan: " + scanText + ".");
    fmtTable(TARGET_COLUMNS, targets);
    log("");
    log("Per target errors and resets:");
    fmtTable(TARGET_ERROR_COLUMNS, targets);
    for (i = 0; i < targets.length; i++) {
        t = targets[i];
        if (t.Stalled || t.PossibleStall) {
            if (t.Stalled) {
                verdict = "STALLED: ";
            } else {
                verdict = "possible stall (low confidence): ";
            }
            log("WARNING: target " + t.Target + " has " + t.InFlight + " request(s) in flight, " +
                verdict + t.StallReason);
        }
    }
}

function printAdapters(adapters, all, emptyMessage) {
    var showAll = all !== undefined && !isZero(all);
    var i;
    var j;
    var a;
    var lastResetText;
    var rows;
    var q;
    var queue;
    var keys;
    var statusParts;
    var status;
    if (adapters.length === 0) {
        log(emptyMessage);
        return;
    }
    for (i = 0; i < adapters.length; i++) {
        a = adapters[i];
        log("");
        log("== " + a.Source + "  (telemetry v" + a.Version + ", " + a.QueueCount + " queues, " +
            a.Targets.length + " active targets)");
        log("Resets: bus " + a.BusResetCount + ", device " + a.DeviceResetCount + ", LUN " +
            a.LogicalUnitResetCount + "; last " + fmtUs(a.LastResetDurationUs) + ", max " +
            fmtUs(a.MaxResetDurationUs) + "; DeviceReset with TMF in flight " + a.DeviceResetTmfInFlightCount);
        // No age means either no reset yet (time 0) or no time reference to measure it against.
        if (a.LastResetAgeUs !== null) {
            lastResetText = fmtAgo(a.LastResetAgeUs);
        } else if (a.LastResetTime) {
            lastResetText = "unknown";
        } else {
            lastResetText = "never";
        }
        log("Last reset: " + lastResetText);
        if (a.OutOfRangeTargetCount) {
            log("Requests refused for a target ID beyond the device's maximum: " + a.OutOfRangeTargetCount);
        }
        log("");
        rows = [];
        for (j = 0; j < a.Queues.length; j++) {
            q = a.Queues[j];
            if (showAll || q.Completions || q.QueueFull || q.InFlight) {
                rows.push(q);
            }
        }
        rows.push(a.Total);
        fmtTable(SUMMARY_COLUMNS, rows);
        log("");
        log("Stall indicators (ages relative to " + (a.AgesRelativeTo || "an unknown time") + "):");
        fmtTable(STALL_COLUMNS, rows);
        for (j = 0; j < a.Queues.length; j++) {
            queue = a.Queues[j];
            if (queue.InFlight && queue.OldestInFlightAgeUs !== null && queue.OldestInFlightAgeUs >= STALL_WARN_US) {
                log("WARNING: queue " + queue.Queue + " has " + queue.InFlight + " request(s) in flight, the oldest for " +
                    fmtUs(queue.OldestInFlightAgeUs));
            }
        }
        printTargets(a, showAll);
        log("");
        keys = Object.keys(a.Status);
        statusParts = [];
        for (j = 0; j < keys.length; j++) {
            statusParts.push(keys[j] + "=" + a.Status[keys[j]]);
        }
        status = statusParts.join(", ");
        log("SRB status: " + (status || "(none)"));
    }
}

// Errors are reported as one line rather than a script exception.
function run(fn) {
    try {
        fn();
    } catch (e) {
        log("error: " + e.message);
    }
}

// !vioscsi_telemetry [adapter extension address, 0 = all registered] [1 = include idle queues and targets]
function printTelemetry(address, all) {
    function action() {
        var r = collectTelemetry(address, true);
        printAdapters(r.adapters, all, r.empty);
    }
    run(action);
}

// !vioscsi_telemetry_at <STOR_TELEMETRY address> [1 = include idle queues and targets]
function printTelemetryAt(address, all) {
    function action() {
        if (address === undefined) {
            throw new Error("usage: !vioscsi_telemetry_at <STOR_TELEMETRY address> [1]");
        }
        printAdapters(vioscsiTelemetryAt(address), all, "");
    }
    run(action);
}

// !vioscsi_telemetry_scan <start> <length> [1 = include idle queues and targets]
function printTelemetryScan(start, length, all) {
    function action() {
        if (start === undefined || length === undefined) {
            throw new Error("usage: !vioscsi_telemetry_scan <start> <length> [1]");
        }
        printAdapters(vioscsiTelemetryScan(start, length), all,
                      "No STOR_TELEMETRY found in " + hex(start) + " L" + hex(length));
    }
    run(action);
}

function initializeScript() {
    return [
        new host.apiVersionSupport(1, 7),
        new host.functionAlias(printTelemetry, "vioscsi_telemetry"),
        new host.functionAlias(printTelemetryAt, "vioscsi_telemetry_at"),
        new host.functionAlias(printTelemetryScan, "vioscsi_telemetry_scan"),
        new host.functionAlias(vioscsiTelemetry, "vioscsiTelemetry"),
        new host.functionAlias(vioscsiTelemetryAt, "vioscsiTelemetryAt"),
        new host.functionAlias(vioscsiTelemetryScan, "vioscsiTelemetryScan")
    ];
}
