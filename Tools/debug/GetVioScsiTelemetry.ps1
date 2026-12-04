<#
.SYNOPSIS
    Read and summarize vioscsi per-queue and per-target I/O, latency and error telemetry.

.DESCRIPTION
    Queries every vioscsi adapter in the running system over WMI (the root\wmi class
    VioScsiTelemetryGuid, its GetChunk method hands out the driver's live STOR_TELEMETRY
    block in chunks) and prints a summary: reset counts,
    then per-queue I/O counts, bytes, latency (avg/min/max and approximate p50/p99 from
    the log2 histogram), in-flight high-water mark and queue-full count, and a
    non-zero SRB status histogram. Stall indicators are the in-flight count, the age of
    the oldest in-flight request, the time since the last completion, counts of requests
    slower than 1s/5s/30s, and the time since the last reset. A request that never
    completes is not in the latency figures, so look at the oldest in-flight age when
    chasing storage timeouts.

    Requests of one SCSI target are spread over all queues, so on an adapter with several
    targets the per-queue view cannot say which disk has the problem. The per-target
    section lists each active target with its I/O counts, latency, stall indicators and
    error counters (BUSY, ABORTED/BUS_RESET, NO_DEVICE, other errors, INVALID_TARGET_ID),
    and flags a target that has requests in flight but none completing (STALLED: oldest
    request outstanding 5 seconds or more). Counters are cumulative since the adapter was
    started; take two snapshots to compute rates.

    Requires Administrator rights and a vioscsi driver with telemetry version 1. A blob saved
    with -SaveRaw can be parsed later, on any machine, with -InputFile.

.PARAMETER InstanceName
    Query only WMI instances whose InstanceName matches this (wildcard) pattern,
    instead of every vioscsi adapter.

.PARAMETER All
    Also list queues that have not completed any request and targets with no activity.

.PARAMETER PassThru
    Emit one object per adapter instead of printing a summary. Its Queues and Targets
    properties hold one object per queue and per reported target.

.PARAMETER SaveRaw
    Directory to write each adapter's raw telemetry blob to (as a .bin file).

.PARAMETER InputFile
    Parse a previously saved raw blob instead of querying the driver.

.EXAMPLE
    .\GetVioScsiTelemetry.ps1

.EXAMPLE
    .\GetVioScsiTelemetry.ps1 -SaveRaw C:\temp

.EXAMPLE
    .\GetVioScsiTelemetry.ps1 -InstanceName '*PCIID*'

.EXAMPLE
    (.\GetVioScsiTelemetry.ps1 -PassThru)[0].Queues | Format-Table

.EXAMPLE
    (.\GetVioScsiTelemetry.ps1 -PassThru)[0].Targets | Where-Object Stalled
#>

#  Copyright (c) 2026 Red Hat, Inc. and/or its affiliates. All rights reserved.

#  Redistribution and use in source and binary forms, with or without
#  modification, are permitted provided that the following conditions
#  are met:
#  1. Redistributions of source code must retain the above copyright
#     notice, this list of conditions and the following disclaimer.
#  2. Redistributions in binary form must reproduce the above copyright
#     notice, this list of conditions and the following disclaimer in the
#     documentation and/or other materials provided with the distribution.
#  3. Neither the names of the copyright holders nor the names of their contributors
#     may be used to endorse or promote products derived from this software
#     without specific prior written permission.
#  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
#  ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
#  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
#  ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
#  FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
#  DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
#  OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
#  HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
#  LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
#  OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
#  SUCH DAMAGE.

[CmdletBinding()]
param (
    [string]$InstanceName,
    [switch]$All,
    [switch]$PassThru,
    [string]$SaveRaw,
    [string]$InputFile
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

# How this script is laid out
# ---------------------------
# The main flow is at the bottom of the file, marked with numbered step banners:
# Step 1 handles -InputFile, Step 2 finds the adapters, Step 3 prepares the
# -SaveRaw directory, and Step 4 reads and reports every adapter. All the helper
# functions used by those steps are defined above the main flow.
#
# A few PowerShell building blocks used below, for readers who do not write
# PowerShell, like me :-)
#   $name                         a variable; names are not case sensitive
#   [uint32], [byte[]]            .NET types; the bracket form also casts a value
#   @( ... )                      an array
#   @{ Name = value }             a hashtable (a set of named values)
#   [PSCustomObject]@{ ... }      an object with named properties
#   function Name { param(...) }  a helper, called as Name -First value, or
#                                 positionally as Name value
#   -eq -ne -lt -gt -ge           comparisons; -and -or -not combine conditions
#   "text $variable"              a string with a variable filled in
#   "{0} and {1}" -f $a, $b       a string with values filled in by position
#   -join ', '                    joins a list of values into one string
#   $_                            the current object inside Where-Object { ... },
#                                 or the error inside a catch { ... } block
#   | Out-Host                    sends a table to the console
#   $value.Property               reads one property of an object
#   $value.PSObject.Properties    lists every property of an object
#
# This script can only be used on a running system, or a saved raw blob from a running system.
# If the system crashed, we need a full crash dump, and then we can use the debugging js extension
# to dump the data.

# Mirrors vioscsi/vioscsi.h and vioscsi/vioscsidt.h; keep in sync.
$STOR_TELEMETRY_MAGIC           = [uint32]0x53505331
$STOR_TELEMETRY_VERSION         = 1
# STOR_TELEMETRY header: Magic, Version, HeaderSize, QueueSize, QueueCount, TargetSize,
# TargetCount, TargetsOffset, LatencyBuckets, StatusSlots, QueueCapacity, Reserved,
# QueueTargetSize, QueueTargetCount, QueueTargetsOffset and Reserved2 (16 ULONGs), then the
# adapter-wide ULONG64s up to TargetScanTime, then StatusCodes[StatusSlots] (UCHARs, at offset
# 144), which makes HeaderSize 160.
$STATUS_CODES_OFFSET            = 144
# StatusCodes value of the catch-all last slot (STOR_TELEMETRY_STATUS_OTHER).
$STATUS_CODE_OTHER              = 0xFF
# QUEUE_TELEMETRY ends with 56 bytes after QueueFullCount: OldestInFlightTime,
# LastCompletionTime, MaxLatencyTime, Slow1s/5s/30sCount (ULONG64s), InFlightCount and a
# ULONG of padding.
$QUEUE_TAIL_SIZE                = 56
# Exact version-1 layout sizes, enforced by C_ASSERT in vioscsi.h. A layout change must
# bump the telemetry version; these exact sizes reject a driver whose layout differs.
$STOR_TELEMETRY_HEADER_SIZE     = 160
$STOR_TELEMETRY_QUEUE_SIZE      = 608
# TARGET_TELEMETRY: TargetId, InFlightCount (ULONGs), then 22 ULONG64s. The per-queue shards
# (QUEUE_TARGET_TELEMETRY) reuse the same layout.
$STOR_TELEMETRY_TARGET_SIZE     = 184
# STOR_TELEMETRY_MAX_TARGETS: entries in the shared target table and the upper bound for the
# sharded target ID count.
$STOR_TELEMETRY_MAX_TARGETS     = 256
# Timestamps are interrupt time in 100 ns units; ages are taken against SnapshotTime.
# There are 10 such units in one microsecond.
$HNS_PER_US                     = 10
# A request outstanding this long is flagged in the summary.
$STALL_WARN_US                  = 5000000
# VIOSCSI_TELEMETRY_MAX_CHUNK: the largest chunk the WMI GetChunk method returns.
$CHUNK_SIZE                     = 4096
# Upper bound for a full read: header (160 bytes) + QueueCapacity queue slots (608 bytes each) +
# QueueCapacity * QueueTargetCount per-queue target shards (184 bytes each; the driver budgets
# those at 64 KiB, with at least one row per queue) + 256 targets (184 bytes each). A few hundred
# KB is typical; 4 MB leaves
# headroom for a very large QueueCapacity while still rejecting an absurd TotalSize.
$MAX_SNAPSHOT_SIZE              = 4MB

# Keyed by SRB_STATUS_* with SRB_STATUS_QUEUE_FROZEN/AUTOSENSE_VALID masked off (srb.h).
$SrbStatusNames = @{
    0x00 = 'PENDING'; 0x01 = 'SUCCESS'; 0x02 = 'ABORTED'; 0x03 = 'ABORT_FAILED'; 0x04 = 'ERROR'
    0x05 = 'BUSY'; 0x06 = 'INVALID_REQUEST'; 0x07 = 'INVALID_PATH_ID'; 0x08 = 'NO_DEVICE'
    0x09 = 'TIMEOUT'; 0x0A = 'SELECTION_TIMEOUT'; 0x0B = 'COMMAND_TIMEOUT'; 0x0D = 'MESSAGE_REJECTED'
    0x0E = 'BUS_RESET'; 0x0F = 'PARITY_ERROR'; 0x10 = 'REQUEST_SENSE_FAILED'; 0x11 = 'NO_HBA'
    0x12 = 'DATA_OVERRUN'; 0x13 = 'UNEXPECTED_BUS_FREE'; 0x14 = 'PHASE_SEQUENCE_FAILURE'
    0x15 = 'BAD_SRB_BLOCK_LENGTH'; 0x16 = 'REQUEST_FLUSHED'; 0x20 = 'INVALID_LUN'
    0x21 = 'INVALID_TARGET_ID'; 0x22 = 'BAD_FUNCTION'; 0x23 = 'ERROR_RECOVERY'; 0x24 = 'NOT_POWERED'
    0x25 = 'LINK_DOWN'; 0x26 = 'INSUFFICIENT_RESOURCES'; 0x27 = 'THROTTLED_REQUEST'; 0x30 = 'INTERNAL_ERROR'
}

function Get-VioScsiTelemetryInstances {
    # One instance per vioscsi adapter that has WMI telemetry. Needs Administrator rights.
    $instances = @(Get-CimInstance -Namespace root\wmi -ClassName VioScsiTelemetryGuid -ErrorAction Stop)
    if ($InstanceName) {
        $instances = @($instances | Where-Object { $_.InstanceName -like $InstanceName })
    }
    return $instances
}

function Get-ErrorText {
    param($ErrorRecord)
    # CIM errors can arrive wrapped in an inner exception; surface that message when
    # present, because it is the one that names the real problem.
    $exception = $ErrorRecord.Exception
    if ($exception.InnerException) {
        $exception = $exception.InnerException
    }
    return $exception.Message
}

function Read-UInt64 {
    param(
        [byte[]]$Data,
        [int]$Offset
    )
    # Read one little-endian 64-bit field at a byte offset in the blob.
    return [BitConverter]::ToUInt64($Data, $Offset)
}

function Read-UInt64Array {
    param(
        [byte[]]$Data,
        [int]$Offset,
        [int]$Count
    )
    # Read Count consecutive 64-bit fields starting at Offset. They are stored back
    # to back, so field number i sits at Offset + 8 * i. -TypeName and -ArgumentList
    # say what to create and how many elements.
    $values = New-Object -TypeName 'uint64[]' -ArgumentList $Count
    for ($i = 0; $i -lt $Count; $i++) {
        $values[$i] = [BitConverter]::ToUInt64($Data, $Offset + 8 * $i)
    }
    # -NoEnumerate keeps the array itself as one result. Without it PowerShell would
    # send each element down the pipeline separately, and a one-element array would
    # arrive at the caller as a plain number instead of an array.
    Write-Output -NoEnumerate $values
}

function Invoke-TelemetryRead {
    param($Instance)
    # Read the adapter's full live STOR_TELEMETRY block through the WMI GetChunk
    # method. The first call (Offset 0) also aggregates the per-queue target counters into the
    # shared target table and refreshes SnapshotTime and the per-target OldestInFlightTime
    # values in the driver. GetChunk returns at most $CHUNK_SIZE
    # bytes per call, so keep asking for the next chunk until it returns 0 bytes.
    $firstChunk = Invoke-CimMethod -InputObject $Instance -MethodName GetChunk `
                                   -Arguments @{ Offset = [uint32]0; Length = [uint32]$CHUNK_SIZE } -ErrorAction Stop
    $totalSize = [uint32]$firstChunk.TotalSize
    if ($totalSize -gt $MAX_SNAPSHOT_SIZE) {
        throw "telemetry block of $totalSize bytes exceeds the $MAX_SNAPSHOT_SIZE byte bound"
    }

    $blob = New-Object System.Collections.Generic.List[byte]
    $chunk = $firstChunk
    while ($true) {
        $chunkLength = [uint32]$chunk.ChunkLength
        if ($chunkLength -eq 0) {
            # A zero-length chunk means the driver has no more data.
            break
        }
        if ($null -ne $chunk.Data) {
            # The WMI class sizes Data by ChunkLength, but never copy past the array
            # that actually arrived.
            $take = [int][math]::Min($chunkLength, $chunk.Data.Length)
            for ($i = 0; $i -lt $take; $i++) {
                $blob.Add($chunk.Data[$i])
            }
        }
        if ($blob.Count -ge $totalSize) {
            break
        }
        $remaining = [uint32]($totalSize - $blob.Count)
        if ($remaining -lt $CHUNK_SIZE) {
            # A final chunk shorter than the MOF's Max(4096) Data array makes WMI
            # reject the returned instance with "Invalid object". Ask instead for a
            # full-size window that ends exactly at TotalSize and append only the
            # tail that is still missing. Full-size chunks work on every driver,
            # including builds whose MOF still carries the Max(4096) qualifier;
            # keep the workaround so this reader works against all of them.
            if ($totalSize -lt $CHUNK_SIZE) {
                throw "telemetry block of $totalSize bytes is smaller than one $CHUNK_SIZE-byte chunk"
            }
            $windowOffset = [uint32]($totalSize - $CHUNK_SIZE)
            $tail = Invoke-CimMethod -InputObject $Instance -MethodName GetChunk `
                                     -Arguments @{ Offset = $windowOffset; Length = [uint32]$CHUNK_SIZE } -ErrorAction Stop
            if ($null -eq $tail.Data) {
                throw "driver returned no data for the final $CHUNK_SIZE-byte window"
            }
            $tailLength = [int][math]::Min([uint32]$tail.ChunkLength, $tail.Data.Length)
            $skip = [int]($blob.Count - $windowOffset)
            for ($i = $skip; $i -lt $tailLength; $i++) {
                $blob.Add($tail.Data[$i])
            }
            break
        }
        $chunk = Invoke-CimMethod -InputObject $Instance -MethodName GetChunk `
                                  -Arguments @{ Offset = [uint32]$blob.Count; Length = [uint32]$CHUNK_SIZE } -ErrorAction Stop
    }

    $readCount = $blob.Count
    if ($readCount -lt $totalSize) {
        throw "telemetry read stopped at $readCount of $totalSize bytes"
    }
    # -NoEnumerate keeps the byte array as one object. Without it PowerShell would
    # emit every byte as a separate pipeline item.
    Write-Output -NoEnumerate $blob.ToArray()
}

function Get-HistogramPercentileUs {
    param(
        [uint64[]]$Buckets,
        [double]$Fraction
    )
    # Bucket N holds latencies from 2^N up to (but not including) 2^(N+1)
    # microseconds; bucket 0 also holds 0. A request in bucket N is reported as the
    # bucket's upper bound, 2^(N+1). The last bucket also holds everything above its
    # range, so the value for that bucket is only a lower limit.
    $totalCount = [uint64]0
    foreach ($bucketCount in $Buckets) {
        $totalCount = $totalCount + $bucketCount
    }
    if ($totalCount -eq 0) {
        return $null
    }

    # The requested fraction of all requests gives a rank, rounded up to a whole
    # request. Walk the buckets until that many requests have been counted.
    $rank = [math]::Ceiling($totalCount * $Fraction)
    $seen = [uint64]0
    for ($i = 0; $i -lt $Buckets.Length; $i++) {
        $seen = $seen + $Buckets[$i]
        if ($seen -ge $rank) {
            return [math]::Pow(2, $i + 1)
        }
    }
    return [math]::Pow(2, $Buckets.Length)
}

function Get-AgeUs {
    param($Now, $Then)
    # Convert a stored timestamp to an age in microseconds. Timestamps are interrupt
    # time in 100 ns units, and 0 means "never" or "none", for which there is no age.
    # A request queued just after the read started can be slightly newer than the
    # snapshot time, so clamp that case to 0 instead of returning a negative age.
    if (-not $Now -or -not $Then) {
        return $null
    }
    if ($Then -ge $Now) {
        return [uint64]0
    }
    $elapsed100ns = $Now - $Then
    return [uint64][math]::Floor($elapsed100ns / $HNS_PER_US)
}

function ConvertFrom-VioScsiTelemetry {
    param(
        [byte[]]$Data,
        [string]$Source
    )
    # Decode one raw STOR_TELEMETRY blob. This is the thin orchestrator: read and
    # validate the header, clamp the counts, then build the queues, targets, totals
    # and status counts, and finally the result object.
    $header = Read-TelemetryHeader -Data $Data -Source $Source
    Limit-TelemetryCounts -Header $header
    $queues = Read-QueueTable -Header $header
    $targets = Read-TargetTable -Header $header
    $totals = Get-QueueTotals -Queues $queues -LatencyBuckets $header.LatencyBuckets -StatusSlots $header.StatusSlots
    $status = Get-StatusCounts -StatusCodes $header.StatusCodes -StatusSlots $header.StatusSlots -TotalStatus $totals.StatusHistogram
    return New-TelemetryResult -Header $header -Queues $queues -Targets $targets -Total $totals -Status $status
}

# --- Telemetry header ---------------------------------------------------------

function Read-TelemetryHeader {
    param(
        [byte[]]$Data,
        [string]$Source
    )
    # Read and validate the fixed part of the STOR_TELEMETRY header, plus the
    # variable StatusCodes array that names the status histogram slots. The returned
    # object also carries Data and Source so the later helpers need few parameters.
    $header = Read-TelemetryHeaderFields -Data $Data -Source $Source
    Assert-TelemetryHeader -Header $header
    $header['StatusCodes'] = [byte[]]$Data[$STATUS_CODES_OFFSET..($STATUS_CODES_OFFSET + $header['StatusSlots'] - 1)]
    return [PSCustomObject]$header
}

function Read-TelemetryHeaderFields {
    param(
        [byte[]]$Data,
        [string]$Source
    )
    # Read the fixed header fields into an ordered hashtable. This function only
    # ensures the fixed fields are present; the magic, version and header-consistency
    # checks are left to Assert-TelemetryHeader.
    $dataLength = $Data.Length
    if ($dataLength -lt $STATUS_CODES_OFFSET) {
        throw "${Source}: blob is only $dataLength bytes, too short for a telemetry header"
    }

    $magic = [BitConverter]::ToUInt32($Data, 0)
    $version = [BitConverter]::ToUInt32($Data, 4)
    $headerSize = [BitConverter]::ToUInt32($Data, 8)
    $queueSize = [BitConverter]::ToUInt32($Data, 12)
    $queueCount = [BitConverter]::ToUInt32($Data, 16)
    $targetSize = [BitConverter]::ToUInt32($Data, 20)
    $targetCount = [BitConverter]::ToUInt32($Data, 24)
    $targetsOffset = [BitConverter]::ToUInt32($Data, 28)
    $latencyBuckets = [int][BitConverter]::ToUInt32($Data, 32)
    $statusSlots = [int][BitConverter]::ToUInt32($Data, 36)
    $queueCapacity = [BitConverter]::ToUInt32($Data, 40)
    $queueTargetSize = [BitConverter]::ToUInt32($Data, 48)
    $queueTargetCount = [BitConverter]::ToUInt32($Data, 52)
    $queueTargetsOffset = [BitConverter]::ToUInt32($Data, 56)
    $reserved2 = [BitConverter]::ToUInt32($Data, 60)

    # Ages are relative to the time the driver started the read (interrupt time,
    # 100 ns units). TargetScanTime is when it last computed the per-target oldest
    # in-flight request; 0 means that has never happened.
    $snapshotTime = Read-UInt64 -Data $Data -Offset 120
    $targetScanTime = Read-UInt64 -Data $Data -Offset 136

    return [ordered]@{
        Source             = $Source
        Data               = $Data
        DataLength         = $dataLength
        Magic              = $magic
        Version            = $version
        HeaderSize         = $headerSize
        QueueSize          = $queueSize
        QueueCount         = $queueCount
        QueueCapacity      = $queueCapacity
        TargetSize         = $targetSize
        TargetCount        = $targetCount
        TargetsOffset      = $targetsOffset
        LatencyBuckets     = $latencyBuckets
        StatusSlots        = $statusSlots
        QueueTargetSize    = $queueTargetSize
        QueueTargetCount   = $queueTargetCount
        QueueTargetsOffset = $queueTargetsOffset
        Reserved2          = $reserved2
        SnapshotTime       = $snapshotTime
        TargetScanTime     = $targetScanTime
        StatusCodes        = $null
    }
}

function Assert-TelemetryHeader {
    param($Header)
    # Throw when the blob is not this telemetry format or when its sizes cannot fit
    # the bytes that arrived. Also record the QUEUE_TELEMETRY field offsets on the
    # header for Read-QueueRecord to use.
    if ($Header['Magic'] -ne $STOR_TELEMETRY_MAGIC) {
        throw ("{0}: bad telemetry magic 0x{1:X8}, expected 0x{2:X8}" -f
               $Header['Source'], $Header['Magic'], $STOR_TELEMETRY_MAGIC)
    }
    if ($Header['Version'] -ne $STOR_TELEMETRY_VERSION) {
        throw "$($Header['Source']): telemetry version $($Header['Version']) is not supported (need $STOR_TELEMETRY_VERSION)"
    }
    # Version 1 has exactly one layout. A different size means this blob cannot be parsed
    # with the offsets below, even if its version says otherwise.
    if ($Header['HeaderSize'] -ne $STOR_TELEMETRY_HEADER_SIZE -or
        $Header['QueueSize'] -ne $STOR_TELEMETRY_QUEUE_SIZE -or
        $Header['TargetSize'] -ne $STOR_TELEMETRY_TARGET_SIZE -or
        $Header['QueueTargetSize'] -ne $STOR_TELEMETRY_TARGET_SIZE) {
        throw ("$($Header['Source']): telemetry version $STOR_TELEMETRY_VERSION requires " +
               "HeaderSize=$STOR_TELEMETRY_HEADER_SIZE QueueSize=$STOR_TELEMETRY_QUEUE_SIZE " +
               "TargetSize=$STOR_TELEMETRY_TARGET_SIZE QueueTargetSize=$STOR_TELEMETRY_TARGET_SIZE, got " +
               "HeaderSize=$($Header['HeaderSize']) QueueSize=$($Header['QueueSize']) " +
               "TargetSize=$($Header['TargetSize']) QueueTargetSize=$($Header['QueueTargetSize'])")
    }

    # Field offsets inside one QUEUE_TELEMETRY entry. The variable-size arrays come
    # first, so every field after them is calculated from the header sizes.
    $offLatencyCount = 56 + 8 * $Header['LatencyBuckets']
    $offStatus = $offLatencyCount + 32
    $offHwm = $offStatus + 8 * $Header['StatusSlots']
    $offQueueFull = $offHwm + 8
    $offTail = $offQueueFull + 8
    # The variable-size arrays must still fit the exact version-1 sizes.
    $maxStatusSlots = $STOR_TELEMETRY_HEADER_SIZE - $STATUS_CODES_OFFSET
    $minQueue = $offTail + $QUEUE_TAIL_SIZE
    # The per-queue target table follows the queue table, and the shared target table follows it.
    $expectedQueueTargetsOffset = [uint64]$Header['HeaderSize'] +
                                  [uint64]$Header['QueueCapacity'] * [uint64]$Header['QueueSize']
    $expectedTargetsOffset = $expectedQueueTargetsOffset +
                             [uint64]$Header['QueueCapacity'] * [uint64]$Header['QueueTargetCount'] *
                             [uint64]$STOR_TELEMETRY_TARGET_SIZE
    if ($Header['StatusSlots'] -lt 1 -or $Header['LatencyBuckets'] -lt 1 -or
        $Header['StatusSlots'] -gt $maxStatusSlots -or
        $minQueue -gt $STOR_TELEMETRY_QUEUE_SIZE -or
        $Header['QueueTargetCount'] -gt $STOR_TELEMETRY_MAX_TARGETS -or $Header['Reserved2'] -ne 0 -or
        $Header['QueueTargetsOffset'] -ne $expectedQueueTargetsOffset -or
        $Header['TargetsOffset'] -ne $expectedTargetsOffset -or
        $Header['TargetsOffset'] -lt $Header['HeaderSize'] -or $Header['DataLength'] -lt $Header['HeaderSize']) {
        throw ("$($Header['Source']): inconsistent telemetry header (StatusSlots=$($Header['StatusSlots']) LatencyBuckets=$($Header['LatencyBuckets']) " +
               "HeaderSize=$($Header['HeaderSize']) QueueSize=$($Header['QueueSize']) " +
               "TargetSize=$($Header['TargetSize']) QueueTargetCount=$($Header['QueueTargetCount']) " +
               "QueueTargetsOffset=$($Header['QueueTargetsOffset']) TargetsOffset=$($Header['TargetsOffset']), " +
               "$($Header['DataLength']) bytes)")
    }

    $Header['OffLatencyCount'] = $offLatencyCount
    $Header['OffStatus'] = $offStatus
    $Header['OffHwm'] = $offHwm
    $Header['OffQueueFull'] = $offQueueFull
    $Header['OffTail'] = $offTail
}

function Limit-TelemetryCounts {
    param($Header)
    # Reduce QueueCount and TargetCount to what the blob can actually hold, warning
    # for each clamp. The header object is updated in place.
    # QueueCapacity (offset 40) is the number of queue slots the block was sized for,
    # so a larger QueueCount means a corrupt header.
    if ($Header.QueueCount -gt $Header.QueueCapacity) {
        Write-Warning ("{0}: QueueCount {1} exceeds QueueCapacity {2}" -f
                       $Header.Source, $Header.QueueCount, $Header.QueueCapacity)
        $Header.QueueCount = $Header.QueueCapacity
    }
    # Never trust the header further than the bytes that actually arrived: clamp the
    # queue and target counts to what this blob can hold.
    $availableQueues = [uint32][math]::Floor(($Header.DataLength - $Header.HeaderSize) / $Header.QueueSize)
    if ($availableQueues -lt $Header.QueueCount) {
        Write-Warning ("{0}: blob holds {1} of {2} queues" -f
                       $Header.Source, $availableQueues, $Header.QueueCount)
        $Header.QueueCount = $availableQueues
    }

    # The queue table has QueueCapacity slots but only the first QueueCount are valid; the
    # per-queue target shards follow it, and the shared target table is located by TargetsOffset
    # after those. A blob that stops before TargetsOffset holds no targets at all.
    $availableTargets = [uint32]0
    if ($Header.DataLength -gt $Header.TargetsOffset) {
        $targetBytes = $Header.DataLength - $Header.TargetsOffset
        $availableTargets = [uint32][math]::Floor($targetBytes / $Header.TargetSize)
    }
    if ($availableTargets -lt $Header.TargetCount) {
        Write-Warning ("{0}: blob holds {1} of {2} targets" -f
                       $Header.Source, $availableTargets, $Header.TargetCount)
        $Header.TargetCount = $availableTargets
    }
}

# --- Per-queue counters -------------------------------------------------------

function Read-QueueTable {
    param($Header)
    # Build one object per valid queue slot. The array is returned whole so that an
    # empty or single-entry table keeps its array type.
    $queues = @()
    for ($q = 0; $q -lt $Header.QueueCount; $q++) {
        $record = Read-QueueRecord -Header $Header -Index $q
        $queues += New-QueueObject -Header $Header -Record $record
    }
    return ,$queues
}

function Read-QueueRecord {
    param($Header, [int]$Index)
    # Read the raw fields of one QUEUE_TELEMETRY entry. Only reading happens here;
    # New-QueueObject derives the average, percentiles and ages from these values.
    $Data = $Header.Data
    $base = $Header.HeaderSize + $Index * $Header.QueueSize

    $buckets = Read-UInt64Array -Data $Data -Offset ($base + 56) -Count $Header.LatencyBuckets
    $completionCount = Read-UInt64 -Data $Data -Offset ($base + $Header.OffLatencyCount)
    $latencySumUs = Read-UInt64 -Data $Data -Offset ($base + $Header.OffLatencyCount + 8)
    $reads = Read-UInt64 -Data $Data -Offset ($base + 0)
    $writes = Read-UInt64 -Data $Data -Offset ($base + 8)
    $flushes = Read-UInt64 -Data $Data -Offset ($base + 16)
    $unmaps = Read-UInt64 -Data $Data -Offset ($base + 24)
    $other = Read-UInt64 -Data $Data -Offset ($base + 32)
    $readBytes = Read-UInt64 -Data $Data -Offset ($base + 40)
    $writeBytes = Read-UInt64 -Data $Data -Offset ($base + 48)
    $minUs = Read-UInt64 -Data $Data -Offset ($base + $Header.OffLatencyCount + 16)
    $maxUs = Read-UInt64 -Data $Data -Offset ($base + $Header.OffLatencyCount + 24)
    $inFlightHwm = [BitConverter]::ToUInt32($Data, $base + $Header.OffHwm)
    $queueFull = Read-UInt64 -Data $Data -Offset ($base + $Header.OffQueueFull)
    $inFlight = [BitConverter]::ToUInt32($Data, $base + $Header.OffTail + 48)
    $oldestInFlightTime = Read-UInt64 -Data $Data -Offset ($base + $Header.OffTail)
    $lastCompletionTime = Read-UInt64 -Data $Data -Offset ($base + $Header.OffTail + 8)
    $maxLatencyTime = Read-UInt64 -Data $Data -Offset ($base + $Header.OffTail + 16)
    $slow1s = Read-UInt64 -Data $Data -Offset ($base + $Header.OffTail + 24)
    $slow5s = Read-UInt64 -Data $Data -Offset ($base + $Header.OffTail + 32)
    $slow30s = Read-UInt64 -Data $Data -Offset ($base + $Header.OffTail + 40)
    $statusHistogram = Read-UInt64Array -Data $Data -Offset ($base + $Header.OffStatus) -Count $Header.StatusSlots

    return [PSCustomObject]@{
        Index              = $Index
        LatencyBuckets     = $buckets
        Completions        = $completionCount
        LatencySumUs       = $latencySumUs
        Reads              = $reads
        Writes             = $writes
        Flushes            = $flushes
        Unmaps             = $unmaps
        Other              = $other
        ReadBytes          = $readBytes
        WriteBytes         = $writeBytes
        MinUs              = $minUs
        MaxUs              = $maxUs
        InFlightHwm        = $inFlightHwm
        QueueFull          = $queueFull
        InFlight           = $inFlight
        OldestInFlightTime = $oldestInFlightTime
        LastCompletionTime = $lastCompletionTime
        MaxLatencyTime     = $maxLatencyTime
        Slow1s             = $slow1s
        Slow5s             = $slow5s
        Slow30s            = $slow30s
        StatusHistogram    = $statusHistogram
    }
}

function New-QueueObject {
    param($Header, $Record)
    # Turn a raw queue record into the queue object the caller sees: average latency
    # from the sum and count, approximate percentiles from the histogram, and ages
    # measured against the snapshot time.
    # An average needs at least one completion; with none it is undefined, which
    # later prints as a dash.
    $avgUs = $null
    if ($Record.Completions) {
        $avgUs = [math]::Round($Record.LatencySumUs / $Record.Completions, 1)
    }

    return [PSCustomObject]@{
        Queue               = $Record.Index
        Reads               = $Record.Reads
        Writes              = $Record.Writes
        Flushes             = $Record.Flushes
        Unmaps              = $Record.Unmaps
        Other               = $Record.Other
        ReadBytes           = $Record.ReadBytes
        WriteBytes          = $Record.WriteBytes
        Completions         = $Record.Completions
        LatencySumUs        = $Record.LatencySumUs
        AvgUs               = $avgUs
        MinUs               = $Record.MinUs
        MaxUs               = $Record.MaxUs
        P50Us               = Get-HistogramPercentileUs -Buckets $Record.LatencyBuckets -Fraction 0.50
        P99Us               = Get-HistogramPercentileUs -Buckets $Record.LatencyBuckets -Fraction 0.99
        InFlightHwm         = $Record.InFlightHwm
        QueueFull           = $Record.QueueFull
        InFlight            = $Record.InFlight
        OldestInFlightAgeUs = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.OldestInFlightTime
        LastCompletionAgeUs = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.LastCompletionTime
        MaxLatencyAgeUs     = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.MaxLatencyTime
        Slow1s              = $Record.Slow1s
        Slow5s              = $Record.Slow5s
        Slow30s             = $Record.Slow30s
        LatencyBuckets      = $Record.LatencyBuckets
        StatusHistogram     = $Record.StatusHistogram
    }
}

# --- Per-target counters ------------------------------------------------------

function Read-TargetTable {
    param($Header)
    # Build one object per valid target slot. The array is returned whole so that an
    # empty or single-entry table keeps its array type.
    $targets = @()
    for ($t = 0; $t -lt $Header.TargetCount; $t++) {
        $record = Read-TargetRecord -Header $Header -Index $t
        $targets += New-TargetObject -Header $Header -Record $record
    }
    return ,$targets
}

function Read-TargetRecord {
    param($Header, [int]$Index)
    # Read the raw fields of one TARGET_TELEMETRY entry. It has a fixed layout (no
    # variable-size arrays), so the field offsets below are constants from vioscsi.h.
    $Data = $Header.Data
    $base = $Header.TargetsOffset + $Index * $Header.TargetSize

    $inFlight = [BitConverter]::ToUInt32($Data, $base + 4)
    $reads = Read-UInt64 -Data $Data -Offset ($base + 8)
    $writes = Read-UInt64 -Data $Data -Offset ($base + 16)
    $other = Read-UInt64 -Data $Data -Offset ($base + 24)
    $readBytes = Read-UInt64 -Data $Data -Offset ($base + 32)
    $writeBytes = Read-UInt64 -Data $Data -Offset ($base + 40)
    $oldestInFlightTime = Read-UInt64 -Data $Data -Offset ($base + 48)
    $lastCompletionTime = Read-UInt64 -Data $Data -Offset ($base + 56)
    $latencyCount = Read-UInt64 -Data $Data -Offset ($base + 64)
    $latencySumUs = Read-UInt64 -Data $Data -Offset ($base + 72)
    $maxUs = Read-UInt64 -Data $Data -Offset ($base + 80)
    $maxLatencyTime = Read-UInt64 -Data $Data -Offset ($base + 88)
    $slow1s = Read-UInt64 -Data $Data -Offset ($base + 96)
    $slow5s = Read-UInt64 -Data $Data -Offset ($base + 104)
    $slow30s = Read-UInt64 -Data $Data -Offset ($base + 112)
    $busy = Read-UInt64 -Data $Data -Offset ($base + 120)
    $aborted = Read-UInt64 -Data $Data -Offset ($base + 128)
    $noDevice = Read-UInt64 -Data $Data -Offset ($base + 136)
    $errors = Read-UInt64 -Data $Data -Offset ($base + 144)
    $invalidTarget = Read-UInt64 -Data $Data -Offset ($base + 152)
    $deviceResets = Read-UInt64 -Data $Data -Offset ($base + 160)
    $lunResets = Read-UInt64 -Data $Data -Offset ($base + 168)
    $lastResetTime = Read-UInt64 -Data $Data -Offset ($base + 176)

    return [PSCustomObject]@{
        Target             = [BitConverter]::ToUInt32($Data, $base)
        InFlight           = $inFlight
        Reads              = $reads
        Writes             = $writes
        Other              = $other
        ReadBytes          = $readBytes
        WriteBytes         = $writeBytes
        OldestInFlightTime = $oldestInFlightTime
        LastCompletionTime = $lastCompletionTime
        LatencyCount       = $latencyCount
        LatencySumUs       = $latencySumUs
        MaxUs              = $maxUs
        MaxLatencyTime     = $maxLatencyTime
        Slow1s             = $slow1s
        Slow5s             = $slow5s
        Slow30s            = $slow30s
        Busy               = $busy
        Aborted            = $aborted
        NoDevice           = $noDevice
        Errors             = $errors
        InvalidTarget      = $invalidTarget
        DeviceResets       = $deviceResets
        LunResets          = $lunResets
        LastResetTime      = $lastResetTime
    }
}

function Get-TargetStallInfo {
    param(
        [uint32]$InFlight,
        [uint64]$TargetScanTime,
        $OldestAgeUs,
        $LastCompletionAgeUs
    )
    # Decide whether one target is stalled and which oldest age to report.
    # Stalled: requests are outstanding and the oldest has waited too long. A
    # request that arrived after the driver's scan has no oldest age yet and is
    # too young to judge. Only a blob that was never scanned has to fall back to
    # the time since the last completion.
    $stallReason = $null
    if ($InFlight) {
        if ($TargetScanTime) {
            if ($null -ne $OldestAgeUs -and $OldestAgeUs -ge $STALL_WARN_US) {
                $oldestText = Format-Us $OldestAgeUs
                $stallReason = "oldest request outstanding $oldestText"
            }
        } else {
            if ($null -ne $LastCompletionAgeUs -and $LastCompletionAgeUs -ge $STALL_WARN_US) {
                $completionText = Format-Us $LastCompletionAgeUs
                $stallReason = "no completion for $completionText"
            }
        }
    }
    $stalled = $false
    if ($stallReason) {
        $stalled = $true
    }

    # With nothing in flight there is no meaningful oldest request to report.
    $reportedOldestAgeUs = $null
    if ($InFlight) {
        $reportedOldestAgeUs = $OldestAgeUs
    }

    return [PSCustomObject]@{
        OldestInFlightAgeUs = $reportedOldestAgeUs
        Stalled             = $stalled
        StallReason         = $stallReason
    }
}

function New-TargetObject {
    param($Header, $Record)
    # Turn a raw target record into the target object the caller sees: ages against
    # the snapshot time, stall state, and the average latency.
    # The driver computes the oldest in-flight request per target only while a
    # telemetry read starts. A blob that has never been scanned (TargetScanTime 0)
    # has no such value, so the stall check falls back to the last completion below.
    $oldestAgeUs = $null
    if ($Header.TargetScanTime) {
        $oldestAgeUs = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.OldestInFlightTime
    }
    $lastCompletionAgeUs = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.LastCompletionTime

    $stallInfo = Get-TargetStallInfo -InFlight $Record.InFlight -TargetScanTime $Header.TargetScanTime `
                                     -OldestAgeUs $oldestAgeUs -LastCompletionAgeUs $lastCompletionAgeUs

    $avgUs = $null
    if ($Record.LatencyCount) {
        $avgUs = [math]::Round($Record.LatencySumUs / $Record.LatencyCount, 1)
    }

    return [PSCustomObject]@{
        Target              = $Record.Target
        InFlight            = $Record.InFlight
        OldestInFlightAgeUs = $stallInfo.OldestInFlightAgeUs
        LastCompletionAgeUs = $lastCompletionAgeUs
        Stalled             = $stallInfo.Stalled
        StallReason         = $stallInfo.StallReason
        Reads               = $Record.Reads
        Writes              = $Record.Writes
        Other               = $Record.Other
        ReadBytes           = $Record.ReadBytes
        WriteBytes          = $Record.WriteBytes
        Completions         = $Record.LatencyCount
        LatencySumUs        = $Record.LatencySumUs
        AvgUs               = $avgUs
        MaxUs               = $Record.MaxUs
        MaxLatencyAgeUs     = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.MaxLatencyTime
        Slow1s              = $Record.Slow1s
        Slow5s              = $Record.Slow5s
        Slow30s             = $Record.Slow30s
        Busy                = $Record.Busy
        Aborted             = $Record.Aborted
        NoDevice            = $Record.NoDevice
        Errors              = $Record.Errors
        InvalidTarget       = $Record.InvalidTarget
        DeviceResets        = $Record.DeviceResets
        LunResets           = $Record.LunResets
        LastResetAgeUs      = Get-AgeUs -Now $Header.SnapshotTime -Then $Record.LastResetTime
    }
}

# --- Totals across the queues -------------------------------------------------

function New-QueueTotals {
    param(
        [int]$LatencyBuckets,
        [int]$StatusSlots
    )
    # Start a zeroed totals accumulator. Counter fields start at zero; the ages start
    # at $null because no queue has contributed one yet.
    return [PSCustomObject]@{
        Reads               = [uint64]0
        Writes              = [uint64]0
        Flushes             = [uint64]0
        Unmaps              = [uint64]0
        Other               = [uint64]0
        ReadBytes           = [uint64]0
        WriteBytes          = [uint64]0
        Completions         = [uint64]0
        LatencySumUs        = [uint64]0
        MinUs               = [uint64]0
        MaxUs               = [uint64]0
        InFlightHwm         = [uint32]0
        QueueFull           = [uint64]0
        InFlight            = [uint64]0
        OldestInFlightAgeUs = $null
        LastCompletionAgeUs = $null
        MaxLatencyAgeUs     = $null
        Slow1s              = [uint64]0
        Slow5s              = [uint64]0
        Slow30s             = [uint64]0
        LatencyBuckets      = New-Object -TypeName 'uint64[]' -ArgumentList $LatencyBuckets
        StatusHistogram     = New-Object -TypeName 'uint64[]' -ArgumentList $StatusSlots
    }
}

function Add-QueueToTotals {
    param($Totals, $Queue)
    # Add one queue to the running totals. Counters add up. Ages and high-water marks
    # do not: the oldest in-flight request is the largest age, the last completion is
    # the smallest age (the most recent), and a high-water mark is the largest of the
    # queues.
    $Totals.Reads = $Totals.Reads + $Queue.Reads
    $Totals.Writes = $Totals.Writes + $Queue.Writes
    $Totals.Flushes = $Totals.Flushes + $Queue.Flushes
    $Totals.Unmaps = $Totals.Unmaps + $Queue.Unmaps
    $Totals.Other = $Totals.Other + $Queue.Other
    $Totals.ReadBytes = $Totals.ReadBytes + $Queue.ReadBytes
    $Totals.WriteBytes = $Totals.WriteBytes + $Queue.WriteBytes
    $Totals.Completions = $Totals.Completions + $Queue.Completions
    $Totals.LatencySumUs = $Totals.LatencySumUs + $Queue.LatencySumUs
    $Totals.QueueFull = $Totals.QueueFull + $Queue.QueueFull
    $Totals.InFlight = $Totals.InFlight + $Queue.InFlight
    $Totals.Slow1s = $Totals.Slow1s + $Queue.Slow1s
    $Totals.Slow5s = $Totals.Slow5s + $Queue.Slow5s
    $Totals.Slow30s = $Totals.Slow30s + $Queue.Slow30s

    # Oldest request across the queues: keep the largest age.
    if ($null -ne $Queue.OldestInFlightAgeUs -and
        ($null -eq $Totals.OldestInFlightAgeUs -or $Queue.OldestInFlightAgeUs -gt $Totals.OldestInFlightAgeUs)) {
        $Totals.OldestInFlightAgeUs = $Queue.OldestInFlightAgeUs
    }
    # Last completion: keep the smallest age, i.e. the most recent completion.
    if ($null -ne $Queue.LastCompletionAgeUs -and
        ($null -eq $Totals.LastCompletionAgeUs -or $Queue.LastCompletionAgeUs -lt $Totals.LastCompletionAgeUs)) {
        $Totals.LastCompletionAgeUs = $Queue.LastCompletionAgeUs
    }
    # The time of the maximum latency belongs to the queue that holds the overall
    # maximum, so record its age before updating the maximum itself.
    if ($Queue.MaxUs -gt $Totals.MaxUs) {
        $Totals.MaxLatencyAgeUs = $Queue.MaxLatencyAgeUs
    }
    # Smallest queue minimum, but a queue with no completions has MinUs 0 and must
    # not count as a zero-length request.
    if ($Queue.MinUs -and (-not $Totals.MinUs -or $Queue.MinUs -lt $Totals.MinUs)) {
        $Totals.MinUs = $Queue.MinUs
    }
    if ($Queue.MaxUs -gt $Totals.MaxUs) {
        $Totals.MaxUs = $Queue.MaxUs
    }
    if ($Queue.InFlightHwm -gt $Totals.InFlightHwm) {
        $Totals.InFlightHwm = $Queue.InFlightHwm
    }

    # Histograms are summed, so the percentile of the total stays meaningful.
    for ($i = 0; $i -lt $Totals.LatencyBuckets.Length; $i++) {
        $Totals.LatencyBuckets[$i] = $Totals.LatencyBuckets[$i] + $Queue.LatencyBuckets[$i]
    }
    for ($i = 0; $i -lt $Totals.StatusHistogram.Length; $i++) {
        $Totals.StatusHistogram[$i] = $Totals.StatusHistogram[$i] + $Queue.StatusHistogram[$i]
    }
}

function Get-QueueTotals {
    param($Queues, [int]$LatencyBuckets, [int]$StatusSlots)
    # Sum every queue into the totals, then finish the average and percentiles and
    # build the Total object.
    $totals = New-QueueTotals -LatencyBuckets $LatencyBuckets -StatusSlots $StatusSlots
    foreach ($queue in $Queues) {
        Add-QueueToTotals -Totals $totals -Queue $queue
    }

    $totalAvgUs = $null
    if ($totals.Completions) {
        $totalAvgUs = [math]::Round($totals.LatencySumUs / $totals.Completions, 1)
    }
    $totalP50Us = Get-HistogramPercentileUs -Buckets $totals.LatencyBuckets -Fraction 0.50
    $totalP99Us = Get-HistogramPercentileUs -Buckets $totals.LatencyBuckets -Fraction 0.99

    return [PSCustomObject]@{
        Queue               = 'Total'
        Reads               = $totals.Reads
        Writes              = $totals.Writes
        Flushes             = $totals.Flushes
        Unmaps              = $totals.Unmaps
        Other               = $totals.Other
        ReadBytes           = $totals.ReadBytes
        WriteBytes          = $totals.WriteBytes
        Completions         = $totals.Completions
        LatencySumUs        = $totals.LatencySumUs
        MinUs               = $totals.MinUs
        MaxUs               = $totals.MaxUs
        InFlightHwm         = $totals.InFlightHwm
        QueueFull           = $totals.QueueFull
        InFlight            = $totals.InFlight
        OldestInFlightAgeUs = $totals.OldestInFlightAgeUs
        LastCompletionAgeUs = $totals.LastCompletionAgeUs
        MaxLatencyAgeUs     = $totals.MaxLatencyAgeUs
        Slow1s              = $totals.Slow1s
        Slow5s              = $totals.Slow5s
        Slow30s             = $totals.Slow30s
        AvgUs               = $totalAvgUs
        P50Us               = $totalP50Us
        P99Us               = $totalP99Us
        LatencyBuckets      = $totals.LatencyBuckets
        StatusHistogram     = $totals.StatusHistogram
    }
}

# --- Per-status counts and the final result -----------------------------------

function Get-StatusCounts {
    param(
        [byte[]]$StatusCodes,
        [int]$StatusSlots,
        [uint64[]]$TotalStatus
    )
    # StatusCodes in the header names the SRB status each histogram slot counts. The
    # last slot is the catch-all OTHER status. [ordered] keeps first-seen order, which
    # the one-line summary below prints.
    $status = [ordered]@{}
    for ($i = 0; $i -lt $StatusSlots; $i++) {
        if ($TotalStatus[$i]) {
            $code = [int]$StatusCodes[$i]
            if ($code -eq $STATUS_CODE_OTHER) {
                $name = 'OTHER'
            } elseif ($SrbStatusNames.ContainsKey($code)) {
                $name = $SrbStatusNames[$code]
            } else {
                $name = '0x{0:X2}' -f $code
            }
            $status[$name] = $TotalStatus[$i]
        }
    }
    return [PSCustomObject]$status
}

function New-TelemetryResult {
    param($Header, $Queues, $Targets, $Total, $Status)
    # Build the object -PassThru emits and Write-TelemetrySummary reads. Property
    # order and .NET types are part of the output contract.
    $Data = $Header.Data
    return [PSCustomObject]@{
        Source                      = $Header.Source
        Version                     = $Header.Version
        QueueCount                  = $Header.QueueCount
        TargetCount                 = $Header.TargetCount
        QueueTargetCount            = $Header.QueueTargetCount
        BusResetCount               = Read-UInt64 -Data $Data -Offset 64
        DeviceResetCount            = Read-UInt64 -Data $Data -Offset 72
        LogicalUnitResetCount       = Read-UInt64 -Data $Data -Offset 80
        LastResetDurationUs         = Read-UInt64 -Data $Data -Offset 88
        MaxResetDurationUs          = Read-UInt64 -Data $Data -Offset 96
        DeviceResetTmfInFlightCount = Read-UInt64 -Data $Data -Offset 104
        LastResetTime               = Read-UInt64 -Data $Data -Offset 112
        LastResetAgeUs              = Get-AgeUs -Now $Header.SnapshotTime -Then (Read-UInt64 -Data $Data -Offset 112)
        OutOfRangeTargetCount       = Read-UInt64 -Data $Data -Offset 128
        Queues                      = $Queues
        Targets                     = $Targets
        Total                       = $Total
        Status                      = $Status
    }
}

function Format-Us {
    param($Us)
    # Turn a microsecond count into a short string: seconds, milliseconds or
    # microseconds. $null means "no value" and is shown as a dash. The parameter is
    # deliberately untyped so that $null survives; a typed parameter would turn it
    # into 0.
    if ($null -eq $Us) {
        return '-'
    }
    if ($Us -ge 1000000) {
        $seconds = $Us / 1000000
        return '{0:N1}s' -f $seconds
    }
    if ($Us -ge 1000) {
        $milliseconds = $Us / 1000
        return '{0:N1}ms' -f $milliseconds
    }
    return '{0:N0}us' -f $Us
}

function Format-Ago {
    param($Us)
    # An age, in the same units as Format-Us, with " ago" appended.
    if ($null -eq $Us) {
        return '-'
    }
    $ageText = Format-Us $Us
    return "$ageText ago"
}

function New-RightAlignedCell {
    param([string]$Text)
    # Format-Table chooses a column's alignment from the .NET type names of its
    # values: text is left-aligned and numbers are right-aligned. These columns hold
    # formatted text but belong with the numeric columns, so they are right-aligned.
    # Adding a numeric type name to the text keeps that layout while the cell still
    # prints the text itself unchanged. This affects table layout only: the value is
    # still a string and the objects returned by -PassThru do not use it.
    $cell = [System.Management.Automation.PSObject]::AsPSObject($Text)
    $cell.PSObject.TypeNames.Insert(0, 'System.UInt64')
    return $cell
}

function New-QueueDisplayRow {
    param($Queue)
    # Build one row for the two queue tables. All text is formatted here so the
    # Format-Table calls only name properties. 1MB is 1048576 bytes; the N1 format
    # means one digit after the decimal point.
    $readMbText = '{0:N1}' -f ($Queue.ReadBytes / 1MB)
    $writeMbText = '{0:N1}' -f ($Queue.WriteBytes / 1MB)
    $avgText = Format-Us $Queue.AvgUs
    $p50Text = Format-Us $Queue.P50Us
    $p99Text = Format-Us $Queue.P99Us

    # Min and Max are only meaningful once at least one request has completed.
    $minText = '-'
    $maxText = '-'
    if ($Queue.Completions) {
        $minText = Format-Us $Queue.MinUs
        $maxText = Format-Us $Queue.MaxUs
    }

    $row = [PSCustomObject]@{
        Queue   = $Queue.Queue
        Reads   = $Queue.Reads
        Writes  = $Queue.Writes
        Flushes = $Queue.Flushes
        Unmaps  = $Queue.Unmaps
        Other   = $Queue.Other
        ReadMB  = New-RightAlignedCell $readMbText
        WriteMB = New-RightAlignedCell $writeMbText
        Avg     = New-RightAlignedCell $avgText
        Min     = New-RightAlignedCell $minText
        Max     = New-RightAlignedCell $maxText
        'p50<=' = New-RightAlignedCell $p50Text
        'p99<=' = New-RightAlignedCell $p99Text
        HWM     = $Queue.InFlightHwm
        QFull   = $Queue.QueueFull
    }
    return $row
}

function New-QueueStallDisplayRow {
    param($Queue)
    # Build one row for the queue stall-indicator table.
    $row = [PSCustomObject]@{
        Queue          = $Queue.Queue
        InFlight       = $Queue.InFlight
        OldestInFlight = New-RightAlignedCell (Format-Us $Queue.OldestInFlightAgeUs)
        LastCompletion = New-RightAlignedCell (Format-Ago $Queue.LastCompletionAgeUs)
        MaxLatencyAt   = New-RightAlignedCell (Format-Ago $Queue.MaxLatencyAgeUs)
        '>1s'          = $Queue.Slow1s
        '>5s'          = $Queue.Slow5s
        '>30s'         = $Queue.Slow30s
    }
    return $row
}

function New-TargetDisplayRow {
    param($Target)
    # Build one row for the per-target I/O and latency table.
    $stateText = ''
    if ($Target.Stalled) {
        $stateText = 'STALLED'
    }
    $readMbText = '{0:N1}' -f ($Target.ReadBytes / 1MB)
    $writeMbText = '{0:N1}' -f ($Target.WriteBytes / 1MB)

    # Max has no meaning before the first completion.
    $maxText = '-'
    if ($Target.Completions) {
        $maxText = Format-Us $Target.MaxUs
    }

    $row = [PSCustomObject]@{
        Target         = $Target.Target
        State          = $stateText
        InFlight       = $Target.InFlight
        OldestInFlight = New-RightAlignedCell (Format-Us $Target.OldestInFlightAgeUs)
        LastCompletion = New-RightAlignedCell (Format-Ago $Target.LastCompletionAgeUs)
        Reads          = $Target.Reads
        Writes         = $Target.Writes
        Other          = $Target.Other
        ReadMB         = New-RightAlignedCell $readMbText
        WriteMB        = New-RightAlignedCell $writeMbText
        Avg            = New-RightAlignedCell (Format-Us $Target.AvgUs)
        Max            = New-RightAlignedCell $maxText
        '>1s'          = $Target.Slow1s
        '>5s'          = $Target.Slow5s
        '>30s'         = $Target.Slow30s
    }
    return $row
}

function New-TargetErrorDisplayRow {
    param($Target)
    # Build one row for the per-target error and reset table.
    $row = [PSCustomObject]@{
        Target        = $Target.Target
        Busy          = $Target.Busy
        Aborted       = $Target.Aborted
        NoDevice      = $Target.NoDevice
        Errors        = $Target.Errors
        InvalidTarget = $Target.InvalidTarget
        DevResets     = $Target.DeviceResets
        LunResets     = $Target.LunResets
        LastReset     = New-RightAlignedCell (Format-Ago $Target.LastResetAgeUs)
    }
    return $row
}

function Test-TargetActive {
    param($Target)
    # Mirrors StorPerfTargetActive() in the driver. The live table holds all 256
    # target IDs, so this decides which ones are reported.
    if ($Target.InFlight) { return $true }
    if ($Target.Reads) { return $true }
    if ($Target.Writes) { return $true }
    if ($Target.Other) { return $true }
    if ($Target.NoDevice) { return $true }
    if ($Target.DeviceResets) { return $true }
    if ($Target.LunResets) { return $true }
    return $false
}

function Write-TelemetrySummary {
    param($T)
    # Print the human-readable summary. Each section is written by its own helper so
    # this function only shows the order of the output.
    Write-AdapterInfo $T
    Write-QueueTables -Queues $T.Queues -Total $T.Total
    Write-TargetTables -Targets $T.Targets
    Write-StatusLine -Status $T.Status
}

function Write-AdapterInfo {
    param($T)
    # Print the adapter-wide line, the reset counters, the last reset age and the
    # out-of-range target count.
    Write-Host ''
    Write-Host ("== {0}  (telemetry v{1}, {2} queues, {3} target table entries)" -f
                $T.Source, $T.Version, $T.QueueCount, $T.TargetCount)
    if ($T.QueueTargetCount -gt 0) {
        Write-Host ("Per-target counters for target IDs below {0} are aggregated across queues when a read starts." -f
                    $T.QueueTargetCount)
    }
    Write-Host ("Resets: bus {0}, device {1}, LUN {2}; last {3}, max {4}; DeviceReset with TMF in flight {5}" -f
                $T.BusResetCount, $T.DeviceResetCount, $T.LogicalUnitResetCount,
                (Format-Us $T.LastResetDurationUs), (Format-Us $T.MaxResetDurationUs), $T.DeviceResetTmfInFlightCount)

    # No age means either no reset yet (time 0) or no time reference to measure it
    # against. A reset time with no age can only mean the latter, so call it unknown.
    $lastResetText = 'never'
    if ($null -ne $T.LastResetAgeUs) {
        $lastResetText = Format-Ago $T.LastResetAgeUs
    } elseif ($T.LastResetTime) {
        $lastResetText = 'unknown'
    }
    Write-Host ("Last reset: {0}" -f $lastResetText)

    if ($T.OutOfRangeTargetCount) {
        Write-Host ("Requests refused for a target ID beyond the device's maximum: {0}" -f $T.OutOfRangeTargetCount)
    }
}

function Write-QueueTables {
    param($Queues, $Total)
    # Print the queue counters table and the stall-indicator table, then warn about
    # every queue that has an old request in flight.
    # The queue and stall tables share the same set of rows: queues with activity,
    # plus the Total row. -All skips the activity filter.
    $queueTableRows = @()
    $stallTableRows = @()
    foreach ($queue in $Queues) {
        if ($All -or $queue.Completions -or $queue.QueueFull -or $queue.InFlight) {
            $queueTableRows += New-QueueDisplayRow $queue
            $stallTableRows += New-QueueStallDisplayRow $queue
        }
    }
    $queueTableRows += New-QueueDisplayRow $Total
    $stallTableRows += New-QueueStallDisplayRow $Total

    $queueTableRows | Format-Table -AutoSize -Property Queue, Reads, Writes, Flushes, Unmaps, Other,
        ReadMB, WriteMB, Avg, Min, Max, 'p50<=', 'p99<=', HWM, QFull | Out-Host

    Write-Host ''
    Write-Host 'Stall indicators (ages are relative to the start of the read):'
    $stallTableRows | Format-Table -AutoSize -Property Queue, InFlight, OldestInFlight,
        LastCompletion, MaxLatencyAt, '>1s', '>5s', '>30s' | Out-Host

    # Warn about the queues the driver reports as stalled. This walks the queue
    # objects themselves, not the display rows built above.
    foreach ($queue in $Queues) {
        if ($queue.InFlight -and $null -ne $queue.OldestInFlightAgeUs -and
            $queue.OldestInFlightAgeUs -ge $STALL_WARN_US) {
            $oldestText = Format-Us $queue.OldestInFlightAgeUs
            Write-Host ("WARNING: queue {0} has {1} request(s) in flight, the oldest for {2}" -f
                        $queue.Queue, $queue.InFlight, $oldestText) -ForegroundColor Yellow
        }
    }
}

function Write-TargetTables {
    param($Targets)
    # Print the per-target I/O table, the per-target error and reset table, and a
    # warning per stalled target, or a note when no target has seen I/O.
    # Same activity filter as the driver for the target section.
    $shownTargets = @()
    foreach ($target in $Targets) {
        if ($All -or (Test-TargetActive $target)) {
            $shownTargets += $target
        }
    }

    if ($shownTargets.Count -gt 0) {
        $targetTableRows = @()
        $targetErrorTableRows = @()
        foreach ($target in $shownTargets) {
            $targetTableRows += New-TargetDisplayRow $target
            $targetErrorTableRows += New-TargetErrorDisplayRow $target
        }

        Write-Host ''
        Write-Host 'Per target (a target spans all queues):'
        $targetTableRows | Format-Table -AutoSize -Property Target, State, InFlight,
            OldestInFlight, LastCompletion, Reads, Writes, Other, ReadMB, WriteMB,
            Avg, Max, '>1s', '>5s', '>30s' | Out-Host

        Write-Host 'Per target errors and resets:'
        $targetErrorTableRows | Format-Table -AutoSize -Property Target, Busy, Aborted,
            NoDevice, Errors, InvalidTarget, DevResets, LunResets, LastReset | Out-Host

        foreach ($target in $shownTargets) {
            if ($target.Stalled) {
                Write-Host ("WARNING: target {0} has {1} request(s) in flight, {2}" -f
                            $target.Target, $target.InFlight, $target.StallReason) -ForegroundColor Yellow
            }
        }
    } else {
        Write-Host ''
        Write-Host 'No target has seen any I/O yet.'
    }
}

function Write-StatusLine {
    param($Status)
    # Print one line listing the non-zero SRB status counters, in the order they
    # appear in the Status object.
    $statusParts = New-Object System.Collections.Generic.List[string]
    foreach ($statusProperty in $Status.PSObject.Properties) {
        $statusParts.Add($statusProperty.Name + '=' + $statusProperty.Value)
    }
    $statusText = $statusParts -join ', '
    $statusDisplay = $statusText
    if (-not $statusText) {
        $statusDisplay = '(none)'
    }
    Write-Host ("SRB status: {0}" -f $statusDisplay)
}

function Write-Result {
    param($Telemetry)
    # -PassThru emits the object; otherwise print the human-readable summary.
    if ($PassThru) {
        Write-Output $Telemetry
    } else {
        Write-TelemetrySummary $Telemetry
    }
}

# ===== Step 1: if a saved blob was given, parse it and stop =================
if ($InputFile) {
    $savedPath = (Resolve-Path $InputFile).Path
    $savedBytes = [IO.File]::ReadAllBytes($savedPath)
    $savedTelemetry = ConvertFrom-VioScsiTelemetry -Data $savedBytes -Source $savedPath
    Write-Result $savedTelemetry
    return
}

# ===== Step 2: find the vioscsi adapters ====================================
try {
    $instances = @(Get-VioScsiTelemetryInstances)
} catch {
    $errorText = Get-ErrorText $_
    Write-Warning "Cannot enumerate root\wmi class VioScsiTelemetryGuid (is the driver loaded and are you Administrator?): $errorText"
    return
}
if (-not $instances) {
    if ($InstanceName) {
        Write-Warning "No VioScsiTelemetryGuid instance matches '$InstanceName'"
    } else {
        Write-Warning 'No vioscsi adapters expose the VioScsiTelemetryGuid WMI class'
    }
    return
}

# ===== Step 3: prepare the -SaveRaw directory ===============================
if ($SaveRaw) {
    # .NET file APIs resolve relative paths against the process directory, not
    # $PWD, so turn the path into a full path first. This call just converts a
    # relative path to a full one.
    $SaveRaw = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($SaveRaw)
    if (-not (Test-Path $SaveRaw)) {
        New-Item -ItemType Directory -Path $SaveRaw | Out-Null
    }
}

# ===== Step 4: read and report every adapter ================================
foreach ($instance in $instances) {
    $source = $instance.InstanceName

    try {
        $data = Invoke-TelemetryRead -Instance $instance
    } catch {
        $errorText = Get-ErrorText $_
        Write-Warning "${source}: $errorText"
        continue
    }

    # Save the raw blob before parsing, so it is still available when parsing fails.
    if ($SaveRaw) {
        # Instance names can hold characters that are not valid in file names. This
        # keeps letters, digits, underscore, dot and dash, and replaces anything
        # else with an underscore.
        $safeName = $source -replace '[^\w.-]', '_'
        $timeStamp = Get-Date
        $fileName = 'vioscsi-telemetry-{0}-{1:yyyyMMdd-HHmmss}.bin' -f $safeName, $timeStamp
        $filePath = Join-Path $SaveRaw $fileName
        [IO.File]::WriteAllBytes($filePath, $data)
        Write-Verbose "Saved $filePath"
    }

    try {
        $telemetry = ConvertFrom-VioScsiTelemetry -Data $data -Source $source
    } catch {
        $errorText = Get-ErrorText $_
        Write-Warning "${source}: $errorText"
        continue
    }

    Write-Result $telemetry
}
