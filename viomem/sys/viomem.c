/*
 * This file contains virtio-mem driver routines
 *
 * Copyright (c) 2022-2024  Red Hat, Inc.
 *
 * Author(s):
 *  Marek Kedzierski <mkedzier@redhat.com>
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
#include "viomem.tmh"
#endif

NTSTATUS
ViomemInit(IN WDFOBJECT WdfDevice)
{
    NTSTATUS status = STATUS_SUCCESS;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    u64 u64HostFeatures;
    u64 u64GuestFeatures = 0;
    bool notify_stat_queue = false;
    VIRTIO_WDF_QUEUE_PARAM params[3];
    virtio_mem_config configReqest = {0};
    PVIOQUEUE vqs[3];
    ULONG nvqs;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Entry\n", __FUNCTION__);

    WdfObjectAcquireLock(WdfDevice);

    //
    // Read features offered by the virtio-mem.
    //

    u64HostFeatures = VirtIOWdfGetDeviceFeatures(&devCtx->VDevice);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_PNP, "VirtIO device features: %I64X\n", u64HostFeatures);

    //
    // Currently, two features are supported:
    // VIRTIO_MEM_F_ACPI_PXM and VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE
    //
    // VIRTIO_MEM_F_ACPI_PXM is related to NUMA per node memory
    // plug / unplug support.Windows' physical memory add function doesn't
    // provide a way to specify the node number. The driver informs that
    // this feature is supported because the Windows memory manager
    // implicitly makes decisions about nodes based on memory ACPI configuration.
    //

    if (virtio_is_feature_enabled(u64HostFeatures, VIRTIO_MEM_F_ACPI_PXM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "VIRTIO_MEM_F_ACPI_PXM enabled, virtio-mem is NUMA aware\n");

        virtio_feature_enable(u64GuestFeatures, VIRTIO_MEM_F_ACPI_PXM);
        devCtx->ACPIProximityIdActive = TRUE;
    }

    //
    // According to the official virtio-mem specs, VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE
    // support requires unplugged (removed) memory not to be accessed.
    //
    // This requirement is met because:
    //
    // - The driver doesn't access the removed memory.
    // - The Windows memory manager guarantees that removed memory will not
    //   be accessed, even when the OS runs under Hyper-V as root partition
    //   (proved by empirical study).
    //

    if (virtio_is_feature_enabled(u64HostFeatures, VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE enabled\n");

        virtio_feature_enable(u64GuestFeatures, VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE);
    }

    status = VirtIOWdfSetDriverFeatures(&devCtx->VDevice, u64GuestFeatures, 0);
    if (NT_SUCCESS(status))
    {
        params[0].Interrupt = devCtx->WdfInterrupt;
        nvqs = 1;
        status = VirtIOWdfInitQueues(&devCtx->VDevice, nvqs, vqs, params);
        if (NT_SUCCESS(status))
        {
            devCtx->infVirtQueue = vqs[0];

            VirtIOWdfDeviceGet(&devCtx->VDevice, 0, &configReqest, sizeof(configReqest));

            //
            // Validate that block_size is non-zero to prevent division by zero.
            //
            if (configReqest.block_size == 0)
            {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "Invalid block_size (0) received from device\n");
                VirtIOWdfSetDriverFailed(&devCtx->VDevice);
                status = STATUS_DEVICE_DATA_ERROR;
                goto Exit;
            }

            //
            // Calculate the size of bitmap representing memory region and
            // try to allocate memory for the bitmap.
            //
            // Note: each bit represents one block of memory where size of block
            //	     is equal to block_size field of VIRTIO_MEM_CONFIG.
            //
            ULONGLONG blockCount;
            ULONG bitmapSizeInBits;
            ULONG bitmapSizeInBytes;

            blockCount = configReqest.region_size / configReqest.block_size;

            //
            // RtlInitializeBitMap/RtlClearAllBits/RtlSetBits operate on ULONG
            // units: the backing buffer must cover SizeOfBitMap rounded up to
            // 32 bits.  The block count must therefore fit in ULONG; rejecting
            // it here also keeps (blockCount + 31) from wrapping below.
            //
            if ((blockCount == 0) || (blockCount > MAXULONG))
            {
                TraceEvents(TRACE_LEVEL_ERROR,
                            DBG_HW_ACCESS,
                            "Invalid block count %I64u for region_size 0x%I64x block_size 0x%I64x\n",
                            blockCount,
                            configReqest.region_size,
                            configReqest.block_size);
                VirtIOWdfSetDriverFailed(&devCtx->VDevice);
                status = STATUS_DEVICE_DATA_ERROR;
                goto Exit;
            }

            bitmapSizeInBits = (ULONG)blockCount;

            //
            // Round up to whole ULONGs.  Bits/8 (floor) under-allocates
            // whenever the block count is not a multiple of 32, and allocates
            // zero bytes below eight blocks, so RtlClearAllBits can write past
            // the pool block.
            //
            bitmapSizeInBytes = (ULONG)(((blockCount + 31) / 32) * sizeof(ULONG));

            //
            // ViomemInit runs on every D0 entry. Allocate the bitmap only on
            // the first entry after PrepareHardware and reuse it on later
            // entries (resume from sleep), so that it is not leaked.
            //
            if (devCtx->bitmapBuffer == NULL)
            {
                devCtx->bitmapBuffer = (ULONG *)ExAllocatePoolZero(NonPagedPool,
                                                                   bitmapSizeInBytes,
                                                                   VIRTIO_MEM_POOL_TAG);
                if (devCtx->bitmapBuffer != NULL)
                {
                    RtlInitializeBitMap(&devCtx->memoryBitmapHandle, devCtx->bitmapBuffer, bitmapSizeInBits);

                    RtlClearAllBits(&devCtx->memoryBitmapHandle);
                }
            }

            //
            // Fail the driver initialization if the bitmap could not be
            // allocated.
            //
            if (devCtx->bitmapBuffer != NULL)
            {
                //
                // The device may or may not have kept its plugged blocks
                // across the power transition, so let the worker thread
                // rebuild the bitmap from the device state.
                //
                devCtx->state = VIOMEM_PROCESS_STATE_INIT;
            }
            else
            {
                TraceEvents(TRACE_LEVEL_FATAL, DBG_PNP, "Can't allocate memory for memory bitmap!\n");

                status = STATUS_INSUFFICIENT_RESOURCES;

                VirtIOWdfSetDriverFailed(&devCtx->VDevice);
            }
        }
        else
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VirtIOWdfInitQueues failed with %x\n", status);
            VirtIOWdfSetDriverFailed(&devCtx->VDevice);
        }
    }
    else
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VirtIOWdfSetDriverFeatures failed with %x\n", status);
        VirtIOWdfSetDriverFailed(&devCtx->VDevice);
    }

Exit:
    WdfObjectReleaseLock(WdfDevice);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Return\n", __FUNCTION__);
    return status;
}

VOID ViomemTerminate(IN WDFOBJECT WdfDevice)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Entry\n", __FUNCTION__);

    WdfObjectAcquireLock(WdfDevice);

    VirtIOWdfDestroyQueues(&devCtx->VDevice);

    WdfObjectReleaseLock(WdfDevice);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Return\n", __FUNCTION__);
}

//
// Function used for displaying debugging responses from the device.
//

VOID inline DumpViomemResponseType(virtio_mem_resp *MemoryResponse)
{
    switch (MemoryResponse->type)
    {
        case VIRTIO_MEM_RESP_ACK:
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VIRTIO_MEM_RESP_ACK \n");
            break;
        case VIRTIO_MEM_RESP_NACK:
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VIRTIO_MEM_RESP_NACK \n");
            break;
        case VIRTIO_MEM_RESP_BUSY:
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VIRTIO_MEM_RESP_BUSY \n");
            break;
        case VIRTIO_MEM_RESP_ERROR:
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "VIRTIO_MEM_RESP_ERROR \n");
            break;
        default:
            TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "UKNOWN memory response \n");
    }
}

//
// Function sends VIRTIO_MEM_REQ_UNPLUG_ALL request to a device.
//
//	Arguments: WdfDevice:		device
//
//  Return value: TRUE if all memory ranges were unplugged (device returned ACK
//				  and plugged_size was set to zero)
//				  FALSE if timeout occurred or device returned an error code or
//				  device returned ACK but plugged_size was not set to zero.
//

BOOLEAN SendUnplugAllRequest(IN WDFOBJECT WdfDevice)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    VIO_SG sg[2];
    BOOLEAN do_notify = FALSE;
    NTSTATUS status;
    PVOID buffer;
    UINT len;
    INT result = 0;
    virtio_mem_config configuration;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Entry\n", __FUNCTION__);

    //
    // Fill unplug request and response command buffers with zeros before submission.
    //

    memset(devCtx->MemoryResponse, 0, sizeof(virtio_mem_resp));
    memset(devCtx->plugRequest, 0, sizeof(virtio_mem_req));

    //
    // Build UNPLUG request command.
    //

    devCtx->plugRequest->type = VIRTIO_MEM_REQ_UNPLUG_ALL;

    sg[0].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->plugRequest);
    sg[0].length = sizeof(virtio_mem_req);

    sg[1].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->MemoryResponse);
    sg[1].length = sizeof(virtio_mem_resp);

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    result = virtqueue_add_buf(devCtx->infVirtQueue, sg, 1, 1, devCtx, NULL, 0);

    if (result < 0)
    {
        WdfSpinLockRelease(devCtx->infVirtQueueLock);

        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s: Cannot add buffer = [0x%x]\n", __FUNCTION__, result);
        return FALSE;
    }
    else
    {
        do_notify = virtqueue_kick_prepare(devCtx->infVirtQueue);
    }

    WdfSpinLockRelease(devCtx->infVirtQueueLock);

    if (do_notify)
    {
        virtqueue_notify(devCtx->infVirtQueue);
    }

    //
    // Wait indefinitely for the device's response.
    //

    status = KeWaitForSingleObject(&devCtx->hostAcknowledge, Executive, KernelMode, FALSE, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s KeWaitForSingleObject failed!\n", __FUNCTION__);

        return FALSE;
    }

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    if (virtqueue_has_buf(devCtx->infVirtQueue))
    {
        //
        // Remove buffer from the virtio queue.
        //

        buffer = virtqueue_get_buf(devCtx->infVirtQueue, &len);
        if (buffer)
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Buffer got, len = [%d]!\n", __FUNCTION__, len);
        }
        else
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Buffer got, len = [%d]!\n", __FUNCTION__, len);

            WdfSpinLockRelease(devCtx->infVirtQueueLock);
            return FALSE;
        }
    }

    WdfSpinLockRelease(devCtx->infVirtQueueLock);

#ifdef __DUMP_RESPONSE__
    DumpViomemResponseType(devCtx->MemoryResponse);
#endif

    if (devCtx->MemoryResponse->type == VIRTIO_MEM_RESP_ACK)
    {
        VirtIOWdfDeviceGet(&devCtx->VDevice, 0, &configuration, sizeof(virtio_mem_config));

        if (configuration.plugged_size != 0)
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_PNP,
                        "%s after VIRTIO_MEM_REQ_UNPLUG_ALL plugged_size is NOT 0!\n",
                        __FUNCTION__);

            return FALSE;
        }
        return TRUE;
    }
    else
    {

        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "%s sending VIRTIO_MEM_REQ_UNPLUG_ALL failed!\n", __FUNCTION__);
    }

    return FALSE;
}

//
// Function sends VIRTIO_MEM_REQ_UNPLUG request to a device.
//
//	Arguments: WdfDevice: device
//			   Address:			address of memory block to unplug
//			   NumberOfBlocks:	a number of contiguous blocks starting
//                              at Address
//
//  Return value: TRUE if plug operation finished with success
//				  FALSE if timeout occurred or device returned an error code
//

BOOLEAN SendUnPlugRequest(IN WDFOBJECT WdfDevice, __virtio64 Address, __virtio16 NumberOfBlocks)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    VIO_SG sg[2];
    BOOLEAN do_notify = FALSE;
    NTSTATUS status;
    PVOID buffer;
    UINT len;
    INT result = 0;

    //
    // Fill unplug request and response command buffers with zeros before submission.
    //

    memset(devCtx->MemoryResponse, 0, sizeof(virtio_mem_resp));
    memset(devCtx->plugRequest, 0, sizeof(virtio_mem_req));

    //
    // Build UNPLUG request command.
    //

    devCtx->plugRequest->type = VIRTIO_MEM_REQ_UNPLUG;
    devCtx->plugRequest->u.plug.addr = Address;
    devCtx->plugRequest->u.plug.nb_blocks = NumberOfBlocks;

    sg[0].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->plugRequest);
    sg[0].length = sizeof(virtio_mem_req);

    sg[1].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->MemoryResponse);
    sg[1].length = sizeof(virtio_mem_resp);

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    result = virtqueue_add_buf(devCtx->infVirtQueue, sg, 1, 1, devCtx, NULL, 0);

    if (result < 0)
    {
        WdfSpinLockRelease(devCtx->infVirtQueueLock);

        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s: Cannot add buffer = [0x%x]\n", __FUNCTION__, result);
        return FALSE;
    }
    else
    {
        do_notify = virtqueue_kick_prepare(devCtx->infVirtQueue);
    }

    WdfSpinLockRelease(devCtx->infVirtQueueLock);

    if (do_notify)
    {
        virtqueue_notify(devCtx->infVirtQueue);
    }

    //
    // Wait indefinitely for the device's response.
    //

    status = KeWaitForSingleObject(&devCtx->hostAcknowledge, Executive, KernelMode, FALSE, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s KeWaitForSingleObject failed!\n", __FUNCTION__);

        return FALSE;
    }

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    if (virtqueue_has_buf(devCtx->infVirtQueue))
    {
        //
        // Remove buffer from the virtio queue.
        //

        buffer = virtqueue_get_buf(devCtx->infVirtQueue, &len);
        if (buffer)
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Buffer got, len = [%d]!\n", __FUNCTION__, len);
        }
        else
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Buffer got, len = [%d]!\n", __FUNCTION__, len);

            WdfSpinLockRelease(devCtx->infVirtQueueLock);
            return FALSE;
        }
    }

    WdfSpinLockRelease(devCtx->infVirtQueueLock);

#if 0
	DumpViomemResponseType(devCtx->MemoryResponse);
#endif

    if (devCtx->MemoryResponse->type == VIRTIO_MEM_RESP_ACK)
    {
        return TRUE;
    }

    return FALSE;
}

//
// Function sends VIRTIO_MEM_REQ_PLUG request to a device.
//
//	Arguments: Address - address of memory block to plug
//			   NumberOfBlocks - a number of contiguous blocks starting
//                             at Address
//
//  Return value: TRUE if plug operation finished with success
//				  FALSE if timeout occured or device returned an error code
//

BOOLEAN SendPlugRequest(IN WDFOBJECT WdfDevice, __virtio64 Address, __virtio16 NumberOfBlocks)
{
    VIO_SG sg[2];
    bool doNotify;
    NTSTATUS status;
    PVOID buffer;
    UINT len;

    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);

    //
    // Fill plug request and response command buffers with zeros before submission.
    //

    memset(devCtx->MemoryResponse, 0, sizeof(virtio_mem_resp));
    memset(devCtx->plugRequest, 0, sizeof(virtio_mem_req));

    //
    // Build PLUG request command.
    //

    devCtx->plugRequest->type = VIRTIO_MEM_REQ_PLUG;
    devCtx->plugRequest->u.plug.addr = Address;
    devCtx->plugRequest->u.plug.nb_blocks = NumberOfBlocks;

    //
    // Build scatter-gather list for plug request and response.
    //

    sg[0].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->plugRequest);

    sg[0].length = sizeof(virtio_mem_req);

    sg[1].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->MemoryResponse);

    sg[1].length = sizeof(virtio_mem_resp);

    //
    // Under spin lock add prepared request and response to the virtio queue. After
    // preparation release the spin lock and notify queue about transmission request.
    //

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    if (virtqueue_add_buf(devCtx->infVirtQueue, sg, 1, 1, devCtx, NULL, 0) < 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s Cannot add buffer\n", __FUNCTION__);
    }
    doNotify = virtqueue_kick_prepare(devCtx->infVirtQueue);
    WdfSpinLockRelease(devCtx->infVirtQueueLock);

    if (doNotify)
    {
        virtqueue_notify(devCtx->infVirtQueue);
    }

    //
    // Wait indefinitely for the device's response.
    //

    status = KeWaitForSingleObject(&devCtx->hostAcknowledge, Executive, KernelMode, FALSE, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s KeWaitForSingleObject failed!\n", __FUNCTION__);

        return FALSE;
    }

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    if (virtqueue_has_buf(devCtx->infVirtQueue))
    {
        //
        // Remove buffer from the queue.
        //

        buffer = virtqueue_get_buf(devCtx->infVirtQueue, &len);
        if (buffer)
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "Buffer got, len = [%d]!\n", len);
        }
    }
    WdfSpinLockRelease(devCtx->infVirtQueueLock);

#if 0
	DumpViomemResponseType(devCtx->MemoryResponse);
#endif

    if (devCtx->MemoryResponse->type == VIRTIO_MEM_RESP_ACK)
    {
        return TRUE;
    }

    return FALSE;
}

//
// Function traverses MDL and returns number of consecutive pages.
// The function is used by GetMemoryRangesFromMdl.
//

LONGLONG FindConsecutivePagesCountMDL(PPFN_NUMBER Pages, LONGLONG Remaining)
{
    PFN_NUMBER start = Pages[0];
    ULONG index = 1;

    //
    // Calculate and return a number of consecutive PFNs.
    //

    while (index < Remaining)
    {
        if (Pages[index] != (start + index))
        {
            break;
        }

        index++;
    }

    return index;
}

//
// Function calculates and returns count of memory ranges from MDL.
//

ULONG GetMemoryRangesCountFromMdl(PMDL Mdl)
{
    PPFN_NUMBER pfnNumbers = 0;
    ULONG memoryBlockIndex = 0;

    //
    // Calculate a number of PFNs from the MDL.
    //

    LONGLONG pagesToScan = Mdl->ByteCount >> PAGE_SHIFT;

    //
    // Initialize starting position of a block and a number of consecutive
    // pages.
    //

    LONGLONG blockStartPosition = 0;
    LONGLONG consecutivePagesCount = 0;

    // Get a pointer to PFNs.

    pfnNumbers = MmGetMdlPfnArray(Mdl);

    //
    // Form memory ranges from arithmetics sequences of pages.
    //

    while (pagesToScan > 0)
    {
        //
        // Mark start of memory range and then scan for sequence of consecutive
        // pages.
        //

        consecutivePagesCount = FindConsecutivePagesCountMDL(&pfnNumbers[blockStartPosition], pagesToScan);

        memoryBlockIndex++;

        //
        // Update next block's start position and number of remaining pages to
        // check.
        //

        blockStartPosition += consecutivePagesCount;
        pagesToScan = pagesToScan - consecutivePagesCount;
    }

    //
    // Return number of memory ranges found.
    //

    return memoryBlockIndex;
}

//
// Function converts MDL returned by MmAllocateNodePagesForMdlEx call to memory
// ranges.
//

ULONG GetMemoryRangesFromMdl(PMDL Mdl, PHYSICAL_MEMORY_RANGE MemoryRanges[])
{
    PPFN_NUMBER pfnNumbers = 0;
    ULONG memoryBlockIndex = 0;

    //
    // Calculate a number of PFNs from the MDL.
    //

    LONGLONG pagesToScan = Mdl->ByteCount >> PAGE_SHIFT;

    //
    // Initialize starting position of a block and a number of consecutive
    // pages.
    //

    LONGLONG blockStartPosition = 0;
    LONGLONG consecutivePagesCount = 0;

    // Get a pointer to PFNs.

    pfnNumbers = MmGetMdlPfnArray(Mdl);

    //
    // Form memory ranges from arithmetics sequences of pages.
    //

    while (pagesToScan > 0)
    {
        //
        // Mark start of memory range and then scan for sequence of consecutive
        // pages.
        //

        consecutivePagesCount = FindConsecutivePagesCountMDL(&pfnNumbers[blockStartPosition], pagesToScan);

        //
        // Calculate both physical address of memory range and size. Add block to a list
        // of blocks and update memory block index.
        //

        MemoryRanges[memoryBlockIndex].BaseAddress.QuadPart = pfnNumbers[blockStartPosition] << PAGE_SHIFT;

        MemoryRanges[memoryBlockIndex].NumberOfBytes.QuadPart = consecutivePagesCount << PAGE_SHIFT;

        TraceEvents(TRACE_LEVEL_INFORMATION,
                    DBG_PNP,
                    "Found block at address 0x%.8I64x of size 0x%.8I64x\n",
                    MemoryRanges[memoryBlockIndex].BaseAddress.QuadPart,
                    MemoryRanges[memoryBlockIndex].NumberOfBytes.QuadPart);

        memoryBlockIndex++;

        //
        // Update next block's start position and number of remaining pages to
        // check.
        //

        blockStartPosition += consecutivePagesCount;
        pagesToScan = pagesToScan - consecutivePagesCount;
    }

    //
    // Return number of memory ranges found.
    //

    return memoryBlockIndex;
}

//
// Restore pages described by an MDL without allocating any additional storage.
// This is used if the MDL cannot be converted into the preallocated range array.
//

static VOID RestoreMemoryFromMdl(PMDL Mdl)
{
    PPFN_NUMBER pfnNumbers = MmGetMdlPfnArray(Mdl);
    LONGLONG pagesToScan = Mdl->ByteCount >> PAGE_SHIFT;
    LONGLONG blockStartPosition = 0;

    while (pagesToScan > 0)
    {
        LONGLONG consecutivePagesCount = FindConsecutivePagesCountMDL(&pfnNumbers[blockStartPosition], pagesToScan);
        PHYSICAL_ADDRESS baseAddress = {0};
        LARGE_INTEGER numberOfBytes = {0};
        NTSTATUS status;

        baseAddress.QuadPart = ((LONGLONG)pfnNumbers[blockStartPosition]) << PAGE_SHIFT;
        numberOfBytes.QuadPart = consecutivePagesCount << PAGE_SHIFT;

        status = MmAddPhysicalMemory(&baseAddress, &numberOfBytes);

        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_PNP,
                        "%s MmAddPhysicalMemory failed while restoring MDL range 0x%I64x (size 0x%I64x): 0x%x\n",
                        __FUNCTION__,
                        baseAddress.QuadPart,
                        numberOfBytes.QuadPart,
                        status);
        }

        blockStartPosition += consecutivePagesCount;
        pagesToScan -= consecutivePagesCount;
    }
}

//
// Function returns number of megabytes allocated in bitmap representing
// region_size
//

//
// Helper function used by HeapSortMemoryRanges to restore the max-heap property.
//

static VOID HeapSiftDownMemoryRanges(PHYSICAL_MEMORY_RANGE MemoryRanges[], ULONG Root, ULONG Last)
{
    ULONG child;
    PHYSICAL_MEMORY_RANGE temp;

    for (;;)
    {
        child = Root * 2 + 1;

        if (child > Last)
        {
            return;
        }

        //
        // Select the child with the larger base address.
        //

        if (child < Last && MemoryRanges[child].BaseAddress.QuadPart < MemoryRanges[child + 1].BaseAddress.QuadPart)
        {
            ++child;
        }

        if (MemoryRanges[Root].BaseAddress.QuadPart >= MemoryRanges[child].BaseAddress.QuadPart)
        {
            return;
        }

        temp = MemoryRanges[Root];
        MemoryRanges[Root] = MemoryRanges[child];
        MemoryRanges[child] = temp;

        Root = child;
    }
}

//
// Sort physical memory ranges by ascending base address in O(n log n) time.
// The sort is in-place and does not require an auxiliary array.
//

static VOID HeapSortMemoryRanges(PHYSICAL_MEMORY_RANGE MemoryRanges[], ULONG RangeCount)
{
    ULONG start;
    ULONG end;
    PHYSICAL_MEMORY_RANGE temp;

    if (RangeCount < 2)
    {
        return;
    }

    //
    // Build a max-heap.
    //

    start = RangeCount / 2;

    while (start > 0)
    {
        --start;
        HeapSiftDownMemoryRanges(MemoryRanges, start, RangeCount - 1);
    }

    //
    // Move the largest element to the end, then restore the heap.
    //

    for (end = RangeCount - 1; end > 0; --end)
    {
        temp = MemoryRanges[0];
        MemoryRanges[0] = MemoryRanges[end];
        MemoryRanges[end] = temp;

        HeapSiftDownMemoryRanges(MemoryRanges, 0, end - 1);
    }
}

//
// Function sorts memory ranges and merges overlapping or adjacent ranges.
// It logs each final merged range when that range is complete.
//

ULONG SortAndMergeMemoryRanges(PHYSICAL_MEMORY_RANGE MemoryRanges[], ULONG RangeCount)
{
    ULONG i;
    ULONG mergedCount = 0;
    PHYSICAL_MEMORY_RANGE *current;
    LONGLONG currentEnd;
    LONGLONG nextStart;
    LONGLONG nextEnd;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Entry\n", __FUNCTION__);

    if (MemoryRanges == NULL || RangeCount == 0)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Return [0]\n", __FUNCTION__);

        return 0;
    }

    //
    // The PFN order is not assumed; sort the extracted ranges first.
    //

    HeapSortMemoryRanges(MemoryRanges, RangeCount);

    //
    // Merge the sorted ranges in place. Log a range only when a gap proves
    // that it is complete; this avoids a second pass for tracing.
    //

    for (i = 0; i < RangeCount; i++)
    {
        if (mergedCount == 0)
        {
            MemoryRanges[mergedCount++] = MemoryRanges[i];
            continue;
        }

        current = &MemoryRanges[mergedCount - 1];

        currentEnd = current->BaseAddress.QuadPart + current->NumberOfBytes.QuadPart;
        nextStart = MemoryRanges[i].BaseAddress.QuadPart;
        nextEnd = nextStart + MemoryRanges[i].NumberOfBytes.QuadPart;

        if (nextStart <= currentEnd)
        {
            //
            // The ranges overlap or are adjacent. Extend the current range
            // only when the next range reaches farther.
            //

            if (nextEnd > currentEnd)
            {
                current->NumberOfBytes.QuadPart = nextEnd - current->BaseAddress.QuadPart;
            }
        }
        else
        {
            //
            // The gap finalizes the current merged range.
            //

            TraceEvents(TRACE_LEVEL_INFORMATION,
                        DBG_PNP,
                        "Found merged block at address 0x%.8I64x of size 0x%.8I64x\n",
                        current->BaseAddress.QuadPart,
                        current->NumberOfBytes.QuadPart);

            MemoryRanges[mergedCount++] = MemoryRanges[i];
        }
    }

    //
    // The last merged range is finalized when the scan ends.
    //

    current = &MemoryRanges[mergedCount - 1];

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "Found merged block at address 0x%.8I64x of size 0x%.8I64x\n",
                current->BaseAddress.QuadPart,
                current->NumberOfBytes.QuadPart);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Return [%lu]\n", __FUNCTION__, mergedCount);

    return mergedCount;
}

ULONG GetNumberOfMBytesAllocatedInBitmap(RTL_BITMAP *Bitmap, ULONG BlockSize)
{
    ULONG number = RtlNumberOfSetBits(Bitmap);
    number = (number * BlockSize) / 1048576;
    return number;
}

//
// Function dumps memory ranges allocated in bitmap.
//

void DumpBitmapMemoryRanges(LONGLONG BaseAddress, RTL_BITMAP *Bitmap, LONGLONG BlockSize)
{
    PHYSICAL_MEMORY_RANGE range;
    LONGLONG rangeStartIndex = 0;
    ULONG bitsNumberToScan = Bitmap->SizeOfBitMap;
    ULONG previousBitValue = RtlCheckBit(Bitmap, 0);
    ULONG i = 0;
    ULONG currentBitValue = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "Bitmap Memory ranges:\n");

    for (i = 1; i < bitsNumberToScan; i++)
    {
        currentBitValue = RtlCheckBit(Bitmap, i);
        if (previousBitValue != currentBitValue)
        {
            range.BaseAddress.QuadPart = BaseAddress + (rangeStartIndex * BlockSize);
            range.NumberOfBytes.QuadPart = (i - rangeStartIndex) * BlockSize;

            //
            // Display information about ranges. 'F' denotes range allocated (filled),
            // 'E' denotes range not allocated (empty).
            //

            TraceEvents(TRACE_LEVEL_INFORMATION,
                        DBG_PNP,
                        "[0x%.8I64x] [0x%.8I64x] type[%c]\n",
                        range.BaseAddress.QuadPart,
                        range.NumberOfBytes.QuadPart,
                        previousBitValue ? 'F' : 'E');

            //
            // Mark index of new memory range and update attribute of bit range.
            //

            rangeStartIndex = i;
            previousBitValue = currentBitValue;
        }
    }

    range.BaseAddress.QuadPart = BaseAddress + (rangeStartIndex * BlockSize);
    range.NumberOfBytes.QuadPart = (i - rangeStartIndex) * BlockSize;

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "[0x%.8I64x] [0x%.8I64x] type[%c]\n",
                range.BaseAddress.QuadPart,
                range.NumberOfBytes.QuadPart,
                currentBitValue ? 'F' : 'E');
}

//
// Function resizes given bitmap. Currently not used.
//

VOID ResizeBitmap(RTL_BITMAP *Bitmap, PULONG BitmapBuffer, ULONG NewSizeOfBitmap)
{
    //
    // Save previous size of bitmap.
    //

    ULONG oldSizeOfBitmap = Bitmap->SizeOfBitMap;

    //
    // Resize bitmap without discarding the underlying buffer.
    //

    RtlInitializeBitMap(Bitmap, BitmapBuffer, NewSizeOfBitmap);

    //
    // If the size of the bitmap is growing, then clear appended bitmap bits.
    //

    if (NewSizeOfBitmap > oldSizeOfBitmap)
    {
        RtlSetBits(Bitmap, oldSizeOfBitmap, NewSizeOfBitmap - oldSizeOfBitmap);
    }
}

//
// Function deallocates (sets to zero) given range in bitmap
// representation.
//

VOID DeallocateMemoryRangeInMemoryBitmap(LONGLONG BaseAddress,
                                         PPHYSICAL_MEMORY_RANGE RangeToDeallocate,
                                         RTL_BITMAP *Bitmap,
                                         ULONG BlockSizeBytes)
{
    //
    // Convert the range address to bit index and range size to the number of bits in
    // the bitmap. Finally clear the bits.
    //

    LONGLONG addressOffset = RangeToDeallocate->BaseAddress.QuadPart - BaseAddress;

    ULONG indexOfStartingBlock = (ULONG)(addressOffset / BlockSizeBytes);
    ULONG rangeLenth = (ULONG)(RangeToDeallocate->NumberOfBytes.QuadPart / BlockSizeBytes);

    RtlClearBits(Bitmap, indexOfStartingBlock, rangeLenth);
}

//
// Helper function that dumps system memory ranges information.
// Note: after each successful memory plug or memory unplug, the system memory ranges
//       are updated so this function is for just observability purposes.
//

VOID DumpSystemMemoryRanges(LONGLONG Start, LONGLONG End)
{
    PPHYSICAL_MEMORY_RANGE ranges;
    ULONG currentRange = 0;

    ranges = MmGetPhysicalMemoryRanges();

    if (ranges)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "start          end      size \n");
        for (currentRange = 0; ranges[currentRange].NumberOfBytes.QuadPart != 0; currentRange++)
        {
            LONGLONG startAddress = ranges[currentRange].BaseAddress.QuadPart;
            LONGLONG endAddress = startAddress + (ranges[currentRange].NumberOfBytes.QuadPart - 1);

            if (startAddress >= Start && endAddress <= End)
            {
                TraceEvents(TRACE_LEVEL_INFORMATION,
                            DBG_PNP,
                            "0x%.8I64x 0x%.8I64x 0x%.8I64x\n",
                            startAddress,
                            endAddress,
                            ranges[currentRange].NumberOfBytes.QuadPart);
            }
        }

        //
        // Free memory allocated for ranges structures.
        //

        ExFreePool(ranges);
    }
}

//
// This function searches for a free memory range that starts at the given address and is less
// or equal to LessOrEqualExpectedSizeInBlocks in size. If the function finds the range,
// it fills in the physical address of the range and the range's size and returns a boolean value
// of TRUE. Otherwise, it returns a boolean value of FALSE.
//

inline BOOLEAN FindFreeMemoryRangeInBitmap(RTL_BITMAP *Bitmap,
                                           LONGLONG BaseAddress,
                                           ULONGLONG BlockSize,
                                           ULONGLONG UsableRegionSize,
                                           ULONG LessOrEqualExpectedSizeInBlocks,
                                           PPHYSICAL_MEMORY_RANGE RangeFound)
{
    RTL_BITMAP usableBitmap;
    ULONG usableBlocks;
    ULONG indexOfContiguous = 0;
    ULONG numberOfBits;

    if (BlockSize == 0)
    {
        return FALSE;
    }

    //
    // Limit the search to the portion of the bitmap covered by the usable
    // device-managed memory region. The bitmap itself represents region_size
    // and remains unchanged when usable_region_size grows.
    //
    usableBlocks = (ULONG)min(UsableRegionSize / BlockSize, Bitmap->SizeOfBitMap);

    if (usableBlocks == 0)
    {
        return FALSE;
    }

    //
    // Create a view of the existing bitmap buffer that excludes blocks
    // outside usable_region_size.
    //
    RtlInitializeBitMap(&usableBitmap, Bitmap->Buffer, usableBlocks);

    numberOfBits = RtlFindLongestRunClear(&usableBitmap, &indexOfContiguous);

    if (numberOfBits)
    {
        numberOfBits = min(numberOfBits, LessOrEqualExpectedSizeInBlocks);
        RangeFound->BaseAddress.QuadPart = BaseAddress + (indexOfContiguous * BlockSize);
        RangeFound->NumberOfBytes.QuadPart = numberOfBits * BlockSize;
        return TRUE;
    }

    return FALSE;
}

//
// This function marks a range of memory as busy (used) in bitmap's memory representation.
//

inline VOID AllocateMemoryRangeInMemoryBitmap(LONGLONG BaseAddress,
                                              PPHYSICAL_MEMORY_RANGE RangeToAllocate,
                                              RTL_BITMAP *Bitmap,
                                              ULONG BlockSize)
{
    LONGLONG addressOffset = RangeToAllocate->BaseAddress.QuadPart - BaseAddress;

    ULONG indexOfStartingBlock = (ULONG)(addressOffset / BlockSize);
    ULONG rangeLenth = (ULONG)(RangeToAllocate->NumberOfBytes.QuadPart / BlockSize);

    RtlSetBits(Bitmap, indexOfStartingBlock, rangeLenth);
}

//
// Function is used to add physical memory range to the system.
//

BOOLEAN VirtioMemAddPhysicalMemory(IN WDFOBJECT Device, virtio_mem_config *Configuration)
{
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Entry\n", __FUNCTION__);

    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN result = FALSE;
    PHYSICAL_MEMORY_RANGE range;
    PHYSICAL_ADDRESS address = {0};
    LARGE_INTEGER amount = {0};
    __u64 sizeDifference = 0;

    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);

    //
    // Calculate the amount of memory we want to add.
    //

    sizeDifference = Configuration->requested_size - Configuration->plugged_size;

    address.QuadPart = (LONGLONG)Configuration->addr;
    amount.QuadPart = (LONGLONG)sizeDifference;

    //
    // Find the free block of memory that is less or equal to the size difference.
    //

    result = FindFreeMemoryRangeInBitmap(&devCtx->memoryBitmapHandle,
                                         address.QuadPart,
                                         Configuration->block_size,
                                         Configuration->usable_region_size,
                                         (ULONG)(sizeDifference / Configuration->block_size),
                                         &range);

    if (!result)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s FindFreeMemoryRangeInBitmap failed FALSE\n", __FUNCTION__);

        return FALSE;
    }

    LONGLONG startAddress = range.BaseAddress.QuadPart;
    LONGLONG endAddress = startAddress + (range.NumberOfBytes.QuadPart - 1);

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "Range to add start[0x%.8I64x] end[0x%.8I64x] size[0x%.8I64x]\n",
                startAddress,
                endAddress,
                range.NumberOfBytes.QuadPart);

    //
    // Calculate number of blocks to add and send plug request to the device.
    //

    __virtio16 numberOfBlocks = (__virtio16)(range.NumberOfBytes.QuadPart / Configuration->block_size);
    __virtio64 rangeAddress = (__virtio64)range.BaseAddress.QuadPart;
    result = SendPlugRequest(Device, rangeAddress, numberOfBlocks);

    if (!result)
    {
        //
        // Request failed. There is no need to update anything (as memory has
        // not been added) so return error.
        //
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s SendPlugRequest failed FALSE\n", __FUNCTION__);

        return FALSE;
    }
    else
    {
        //
        // Request sent and accepted, so try to add the memory range.
        //

        status = MmAddPhysicalMemory(&range.BaseAddress, &range.NumberOfBytes);

        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "%s MmAddPhysicalMemory failed 0x%x\n", __FUNCTION__, status);
            return FALSE;
        }

        //
        // Update the memory bitmap representation to reflect the change.
        //

        AllocateMemoryRangeInMemoryBitmap(address.QuadPart,
                                          &range,
                                          &devCtx->memoryBitmapHandle,
                                          (ULONG)Configuration->block_size);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Return TRUE\n", __FUNCTION__);

    return TRUE;
}

//
// Function used to remove physical memory range from the system.
//

BOOLEAN VirtioMemRemovePhysicalMemory(IN WDFOBJECT Device, virtio_mem_config *Configuration)
{
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Entry\n", __FUNCTION__);

    NTSTATUS status = STATUS_SUCCESS;
    PHYSICAL_ADDRESS highAddress = {0};
    LONGLONG sizeDifference = 0;
    LONGLONG bytesToRemove = 0;
    LONGLONG maxBytesToRemove = ((LONGLONG)4 * 1024 * 1024 * 1024) - PAGE_SIZE;
    SIZE_T bytesToRemoveCount = 0;
    ULONGLONG maxRangeCount = 0;
    ULONG rangeCapacity = 0;
    __virtio16 numberOfBlocks = 0;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    PHYSICAL_ADDRESS skip = {0};
    PHYSICAL_ADDRESS address = {0};
    ULONG rangeCount = 0;
    SIZE_T memoryRangesSize = 0;
    PHYSICAL_MEMORY_RANGE *memoryRanges = NULL;
    BOOLEAN success = TRUE;

    address.QuadPart = (LONGLONG)Configuration->addr;

#if 0
    DumpSystemMemoryRanges(Configuration->addr,
                           Configuration->addr + Configuration->plugged_size - 1);
#endif

    if (Configuration->plugged_size <= Configuration->requested_size)
    {
        return TRUE;
    }

    sizeDifference = (LONGLONG)(Configuration->plugged_size - Configuration->requested_size);

    //
    // MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS requires SkipBytes to be a
    // power of two, at least PAGE_SIZE, and TotalBytes to be a multiple
    // of SkipBytes.
    //

    if (Configuration->block_size < PAGE_SIZE || Configuration->block_size > (ULONGLONG)maxBytesToRemove ||
        (Configuration->block_size & (Configuration->block_size - 1)) != 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_PNP,
                    "%s - invalid block_size for hot-remove: 0x%I64x\n",
                    __FUNCTION__,
                    Configuration->block_size);
        return FALSE;
    }

    //
    // The MDL allocation is limited to 4 GiB - PAGE_SIZE per call.
    // Align the limit and the requested amount to block_size.
    //

    maxBytesToRemove -= maxBytesToRemove % (LONGLONG)Configuration->block_size;
    bytesToRemove = min(sizeDifference, maxBytesToRemove);
    bytesToRemove -= bytesToRemove % (LONGLONG)Configuration->block_size;

    if (bytesToRemove <= 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_PNP,
                    "%s - no complete block fits in the hot-remove request\n",
                    __FUNCTION__);
        return FALSE;
    }

    bytesToRemoveCount = (SIZE_T)bytesToRemove;

    //
    // Each contiguous chunk in the returned MDL is block_size bytes long.
    // Therefore, the number of PFN runs cannot exceed the number of blocks
    // requested. Allocate storage for that worst case before hot-remove,
    // so an allocation failure cannot strand pages already removed from
    // the Windows-managed physical memory pool.
    //

    maxRangeCount = (ULONGLONG)(bytesToRemove / (LONGLONG)Configuration->block_size);

    if (maxRangeCount == 0 || maxRangeCount > MAXULONG ||
        maxRangeCount > ((ULONGLONG)((SIZE_T)-1) / sizeof(PHYSICAL_MEMORY_RANGE)))
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_PNP,
                    "%s - invalid hot-remove range capacity: %I64u\n",
                    __FUNCTION__,
                    maxRangeCount);
        return FALSE;
    }

    rangeCapacity = (ULONG)maxRangeCount;
    memoryRangesSize = (SIZE_T)rangeCapacity * sizeof(PHYSICAL_MEMORY_RANGE);

    memoryRanges = (PHYSICAL_MEMORY_RANGE *)ExAllocatePoolZero(NonPagedPool, memoryRangesSize, VIRTIO_MEM_POOL_TAG);

    if (!memoryRanges)
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_PNP,
                    "%s - allocation memory for ranges failed before hot-remove\n",
                    __FUNCTION__);
        return FALSE;
    }

    //
    // The "skip" value is set to block_size, which means that the range address
    // is aligned to this value.
    //

    skip.QuadPart = (LONGLONG)Configuration->block_size;

    //
    // The function MmAllocateNodePagesForMdlEx with the MM_ALLOCATE_AND_HOT_REMOVE flag must be
    // used to remove the physical memory range from the system. While the name of this function
    // is misleading, it is the only correct and documented way
    // (https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-mmallocatepagesformdlex)
    //
    // Note that older DDKs also mention a function called MmRemovePhysicalMemory. However, the function
    // is not documented and has limitations that exclude it from current usage.
    //

    ULONG flagsContigRemove = MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_AND_HOT_REMOVE;

    //
    // Search the entire usable device-managed region for pages to hot-remove.
    // The byte count limits how much memory is removed; the address range
    // must cover the usable region because plugged blocks need not be adjacent.
    //

    highAddress.QuadPart = address.QuadPart + (LONGLONG)Configuration->usable_region_size;

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "Hot-remove search range: start[0x%.8I64x] end[0x%.8I64x] requested size[0x%.8I64x]\n",
                address.QuadPart,
                highAddress.QuadPart - 1,
                sizeDifference);

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "Hot-remove MDL request size[0x%.8I64x], range capacity[%lu]\n",
                bytesToRemove,
                rangeCapacity);

    //
    // TotalBytes has the SIZE_T type in the DDI. The capped value fits
    // in SIZE_T on both 32-bit and 64-bit builds.
    //

    PMDL removedMemoryMdl = MmAllocateNodePagesForMdlEx(address,
                                                        highAddress,
                                                        skip,
                                                        bytesToRemoveCount,
                                                        MmCached,
                                                        0,
                                                        flagsContigRemove);

    //
    // If the memory has been removed, convert the MDL to physical memory
    // ranges, inform the device about removal, and update the bitmap.
    //

    if (removedMemoryMdl)
    {
#if 0
        DumpSystemMemoryRanges(Configuration->addr,
                               Configuration->addr + Configuration->plugged_size - 1);
#endif

        rangeCount = GetMemoryRangesCountFromMdl(removedMemoryMdl);

        //
        // The count must fit in the buffer allocated before hot-remove.
        // A zero count is unexpected for a successful MDL allocation.
        //

        if (rangeCount == 0 || rangeCount > rangeCapacity)
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_PNP,
                        "%s - unexpected MDL range count: %lu (capacity %lu); restoring MDL pages\n",
                        __FUNCTION__,
                        rangeCount,
                        rangeCapacity);

            RestoreMemoryFromMdl(removedMemoryMdl);
            success = FALSE;
        }

        if (success)
        {
            GetMemoryRangesFromMdl(removedMemoryMdl, memoryRanges);

            rangeCount = SortAndMergeMemoryRanges(memoryRanges, rangeCount);

            if (rangeCount == 0)
            {
                TraceEvents(TRACE_LEVEL_ERROR,
                            DBG_PNP,
                            "%s - no ranges remained after MDL conversion; restoring MDL pages\n",
                            __FUNCTION__);

                RestoreMemoryFromMdl(removedMemoryMdl);
                success = FALSE;
            }
        }

        if (success)
        {
            for (ULONG i = 0; i < rangeCount; i++)
            {
                numberOfBlocks = (__virtio16)(memoryRanges[i].NumberOfBytes.QuadPart / Configuration->block_size);

                if (SendUnPlugRequest(Device, memoryRanges[i].BaseAddress.QuadPart, numberOfBlocks))
                {
                    TraceEvents(TRACE_LEVEL_INFORMATION,
                                DBG_PNP,
                                "HotRemove address [0x%I64x] len[0x%x]\n",
                                memoryRanges[i].BaseAddress.QuadPart,
                                memoryRanges[i].NumberOfBytes.QuadPart);

                    DeallocateMemoryRangeInMemoryBitmap(address.QuadPart,
                                                        &memoryRanges[i],
                                                        &devCtx->memoryBitmapHandle,
                                                        (ULONG)Configuration->block_size);
                }
                else
                {
                    //
                    // If it was not possible to inform the device about range removal then
                    // revert the operation.
                    //

                    status = MmAddPhysicalMemory(&memoryRanges[i].BaseAddress, &memoryRanges[i].NumberOfBytes);

                    if (!NT_SUCCESS(status))
                    {
                        //
                        // It's not clear what to do if this operation fails?
                        //

                        TraceEvents(TRACE_LEVEL_ERROR,
                                    DBG_PNP,
                                    "%s MmAddPhysicalMemory failed 0x%x\n",
                                    __FUNCTION__,
                                    status);
                    }
                }
            }
        }
    }

    //
    // Release the preallocated range array and MDL on every path.
    //

    ExFreePoolWithTag(memoryRanges, VIRTIO_MEM_POOL_TAG);

    if (removedMemoryMdl)
    {
        ExFreePool(removedMemoryMdl);
    }

    if (!success)
    {
        return FALSE;
    }

    //
    // Return status OK.
    // Removal may fail because the system may already use the memory, but
    // this situation (for obvious reasons) is not considered an error.
    //

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Return TRUE\n", __FUNCTION__);

    return TRUE;
}
#if 0
//
// Function returns TRUE if a given memory range is on the list of system
// memory ranges. Otherwise it returns FALSE.
//
// Currently, the function is not being used. However, it is kept here for 
// reference if needed.
//

BOOLEAN IsMemoryRangeInUse(LONGLONG StartAddress, LONGLONG Size)
{
	PPHYSICAL_MEMORY_RANGE ranges;
	ULONG currentRange = 0;

	ranges = MmGetPhysicalMemoryRanges();

	if (ranges)
	{
		TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "start          end      size \n");
		for (currentRange = 0; ranges[currentRange].NumberOfBytes.QuadPart != 0; 
			currentRange++)
		{
			LONGLONG startAddress = ranges[currentRange].BaseAddress.QuadPart;
			LONGLONG endAddress = startAddress + (ranges[currentRange].NumberOfBytes.QuadPart - 1);

			if (startAddress >= StartAddress && endAddress <= Size)
			{
				//
				// Check if range is on the list of ranges allocated by the OS.
				//

				TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, 
					"Range 0x%.8I64x 0x%.8I64x 0x%.8I64x in USE!\n",
					startAddress,
					endAddress,
					ranges[currentRange].NumberOfBytes.QuadPart);

				ExFreePool(ranges);
				return TRUE;
			}
		}

		//
		// Free memory allocated for ranges structures.
		//

		ExFreePool(ranges);
	}
	else
	{
		//
		// It should never happen as there is ALWAYS at least 
		// range used by the system.
		//

		TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP,
			"MmGetPhysicalMemoryRanges returned 0 ranges!");
	}

	return FALSE;
}
#endif

//
// Function sends VIRTIO_MEM_REQ_STATE request to a device.
//
//	Arguments: WdfDevice: device
//			   Address:			address of memory block to unplug
//			   NumberOfBlocks:	a number of contiguous blocks starting
//                              at Address
//
//  Return value: TRUE if STATE operation finished with success and
//						set state variable
//				  FALSE if timeout occurred or device returned an error code
//

BOOLEAN SendStateRequest(IN WDFOBJECT WdfDevice, __virtio64 Address, __virtio16 NumberOfBlocks, __virtio16 *state)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);
    VIO_SG sg[2];
    BOOLEAN do_notify = FALSE;
    NTSTATUS status;
    PVOID buffer;
    UINT len;
    INT result = 0;

    //
    // Fill unplug request and response command buffers with zeros before submission.
    //

    memset(devCtx->MemoryResponse, 0, sizeof(virtio_mem_resp));
    memset(devCtx->plugRequest, 0, sizeof(virtio_mem_req));

    //
    // Build STATE request command.
    //

    devCtx->plugRequest->type = VIRTIO_MEM_REQ_STATE;
    devCtx->plugRequest->u.state.addr = Address;
    devCtx->plugRequest->u.state.nb_blocks = NumberOfBlocks;

    sg[0].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->plugRequest);
    sg[0].length = sizeof(virtio_mem_req);

    sg[1].physAddr = VirtIOWdfDeviceGetPhysicalAddress(&devCtx->VDevice.VIODevice, devCtx->MemoryResponse);
    sg[1].length = sizeof(virtio_mem_resp);

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    result = virtqueue_add_buf(devCtx->infVirtQueue, sg, 1, 1, devCtx, NULL, 0);

    if (result < 0)
    {
        WdfSpinLockRelease(devCtx->infVirtQueueLock);

        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s: Cannot add buffer = [0x%x]\n", __FUNCTION__, result);
        return FALSE;
    }
    else
    {
        do_notify = virtqueue_kick_prepare(devCtx->infVirtQueue);
    }

    WdfSpinLockRelease(devCtx->infVirtQueueLock);

    if (do_notify)
    {
        virtqueue_notify(devCtx->infVirtQueue);
    }

    //
    // Wait indefinitely for the device's response.
    //

    status = KeWaitForSingleObject(&devCtx->hostAcknowledge, Executive, KernelMode, FALSE, NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_HW_ACCESS, "%s KeWaitForSingleObject failed!\n", __FUNCTION__);

        return FALSE;
    }

    WdfSpinLockAcquire(devCtx->infVirtQueueLock);
    if (virtqueue_has_buf(devCtx->infVirtQueue))
    {
        //
        // Remove buffer from the virtio queue.
        //

        buffer = virtqueue_get_buf(devCtx->infVirtQueue, &len);
        if (buffer)
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s Buffer got, len = [%d]!\n", __FUNCTION__, len);
        }
        else
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s No buffer got, len = [%d]!\n", __FUNCTION__, len);

            WdfSpinLockRelease(devCtx->infVirtQueueLock);
            return FALSE;
        }
    }

    WdfSpinLockRelease(devCtx->infVirtQueueLock);

#if 0
	DumpViomemResponseType(devCtx->MemoryResponse);
#endif

    if (devCtx->MemoryResponse->type == VIRTIO_MEM_RESP_ACK)
    {
        *state = devCtx->MemoryResponse->u.state.state;
        TraceEvents(TRACE_LEVEL_INFORMATION,
                    DBG_PNP,
                    "%s For address 0x%I64x, blocks count %hu get state %hu\n",
                    __FUNCTION__,
                    Address,
                    NumberOfBlocks,
                    devCtx->MemoryResponse->u.state.state);

        return TRUE;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "%s Failed to get state for address 0x%I64x, blocks count %hu\n",
                __FUNCTION__,
                Address,
                NumberOfBlocks);

    return FALSE;
}

//
// Function synchronizes host virtio-mem device and guest driver during
// initialization.
//
// Notes:
//		   1. According to virtio-spec, if after reset driver detects that memory
//		   is plugged (plugged_size > 0) the driver should: unplug memory or
//         issue a STATE command. In this function STATE is issued.
//
//		   2. According to section 5.15.6.2 of virtio spec[Device Requirements:
//	       Device Operation], "the device should unplug all memory blocks
//		   during system resets". So this code is for hypothetical scenario
//		   because after reset plugged_size will be always set to zero.
//
// The optimization is based on replacing simple loop iteration with a query
// and processing a set of blocks at once. The performance depends on block
// distribution in a given range, i.e., 'holes' between blocks.
//
// It can be described with simplified (recursive) code:
//
// void process_recursive(int address, int blockCount)
// {
//	unsigned char state = get_state(address, blockCount);
//	if (state == VIRTIO_MEM_STATE_PLUGGED || state == VIRTIO_MEM_STATE_UNPLUGGED)
//	{
//		for (int i = 0; i < blockCount; i++)
//		{
//			memory[address + i] = 1;
//		}
//	}
//	else
//		if (state == STATE_MIXED)
//		{
//			process_recursive(address, blockCount / 2);
//			process_recursive(address + (blockCount / 2), (blockCount / 2));
//		}
// }
//
// If a range consists of plugged and unplugged blocks(is 'mixed'), then the
// range is split into two subranges, and the function checks further if it
// is possible to plug the range.If subrange(s) is also 'mixed,' the subrange
// is split further. Finally, at some point, the range consists of a block(s)
// of only one state : plugged or unplugged.Then, the function plugs block(s)
// and returns.The operation is similar to tree traversal.
//
// Since recurrency can't be used in kernel mode, the function has been
// modified to use iteration by introducing 'stack' to emulate recurrency:
//
// void process_iterative(int address, int blockCount)
// {
//	private_stack.push({ address, blockCount });
//
//	while (!private_stack.empty())
//	{
//		unsigned char state = get_state_iterative(address, blockCount);
//		if (state == STATE_PLUGGED || state == STATE_NOT_PLUGGED)
//		{
//			if (state == STATE_PLUGGED)
//			{
//				for (int i = 0; i < blockCount; i++)
//				{
//					memory[address + i] = 1;
//				}
//			}
//			std::pair<int, int> p = private_stack.top();
//			private_stack.pop();
//
//			address = p.first;
//			blockCount = p.second;
//
//			address = address + blockCount;
//		}//
//		else
//			if (state == STATE_MIXED)
//			{
//				blockCount = blockCount / 2;
//				private_stack.push({ address, blockCount });
//			}
//	}
// }
//

#pragma pack(push, 1)
typedef struct _stack
{
    PHYSICAL_ADDRESS address;
    ULONG numberOfBlocks;
} stack;
#pragma pack(pop)

BOOLEAN SynchronizeDeviceAndDriverMemory(IN WDFOBJECT Device, virtio_mem_config *Config)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    if (devCtx)
    {
        ULONG Top = 0;
        stack *st = NULL;
        __virtio64 startBlockAddr = 0;
        __virtio16 state = 0;
        PHYSICAL_ADDRESS address = {0};

        //
        // Set all bit for unplugged state
        // The bitmap will be filled during STATE requests
        //

        RtlClearAllBits(&devCtx->memoryBitmapHandle);

        // region_size
        //		is the size of device-managed memory region in bytes. Cannot change.
        // usable_region_size
        //	    is the size of the usable device-managed memory region. Can grow up to region_size.
        //	    Can only shrink due to VIRTIO_MEM_REQ_UNPLUG_ALL requests.
        //
        // STATE request for memory > usable_region_size always FAIL
        //

        ULONG NumberOfBlocks = (ULONG)(min(Config->region_size, Config->usable_region_size) / Config->block_size);

        //
        // Currently synchronization of up to 65535 blocks is possible
        // (member virtio_mem_req_state::nb_blocks is type of DWORD)
        //

        if (NumberOfBlocks > 65535)
        {
            return FALSE;
        }

        address.QuadPart = (LONGLONG)Config->addr;

        //
        // If the number of blocks for processing is not even, then process
        // the odd block separately.
        //

        ULONG remaining = NumberOfBlocks & 1;

        if (remaining)
        {
            //
            // Decrease the number of blocks for further processing.
            //

            --NumberOfBlocks;

            //
            // Get the state of a block.If the block is in a 'plugged' state,
            // then mark the block as allocated in the bitmap representation.
            //

            startBlockAddr = Config->addr;
            if (SendStateRequest(Device, startBlockAddr, 1, &state))
            {
                if (state == VIRTIO_MEM_STATE_PLUGGED)
                {
                    PHYSICAL_MEMORY_RANGE range;

                    range.BaseAddress.QuadPart = (LONGLONG)startBlockAddr;
                    range.NumberOfBytes.QuadPart = (LONGLONG)Config->block_size;

                    AllocateMemoryRangeInMemoryBitmap(address.QuadPart,
                                                      &range,
                                                      &devCtx->memoryBitmapHandle,
                                                      (ULONG)Config->block_size);
                }
            }
            else
            {
                //
                // It should not happen because a device will always respond.
                //

                return FALSE;
            }
        }

        //
        // Check if there are still blocks for processing. The number of blocks
        // left for further processing is even because the odd block (if there was one)
        // was processed earlier.
        //

        if (NumberOfBlocks)
        {
            //
            // Allocate memory for the 'stack' used for emulating recurrency.
            //

            st = (stack *)ExAllocatePoolZero(NonPagedPool, NumberOfBlocks * sizeof(stack), VIRTIO_MEM_POOL_TAG);

            if (!st)
            {
                return FALSE;
            }

            //
            // The correct start address is needed if an odd remaining block
            // has already been processed.
            //

            startBlockAddr = Config->addr + remaining * Config->block_size;

            //
            // Push on the top of the 'stack' address and number of blocks.
            //

            st[Top].address.QuadPart = startBlockAddr;
            st[Top].numberOfBlocks = NumberOfBlocks;
            Top++;

            //
            // As long as there is data for processing, do it in a loop:
            //

            while (Top)
            {

                //
                // Send STATE request and check the state of blocks at the given address.
                // If all blocks of memory are plugged, the state VIRTIO_MEM_STATE_PLUGGED
                // is returned. The bitmap representation of memory must be updated to
                // reflect the state. For VIRTIO_MEM_STATE_UNPLUGGED, there is no need
                // to do anything (the bitmap representation is filled with zeros already).
                //

                if (SendStateRequest(Device, startBlockAddr, (__virtio16)NumberOfBlocks, &state))
                {
                    if (state == VIRTIO_MEM_STATE_PLUGGED || state == VIRTIO_MEM_STATE_UNPLUGGED)
                    {
                        if (state == VIRTIO_MEM_STATE_PLUGGED)
                        {
                            PHYSICAL_MEMORY_RANGE range;

                            range.BaseAddress.QuadPart = (LONGLONG)startBlockAddr;
                            range.NumberOfBytes.QuadPart = (LONGLONG)Config->block_size * NumberOfBlocks;

                            AllocateMemoryRangeInMemoryBitmap(address.QuadPart,
                                                              &range,
                                                              &devCtx->memoryBitmapHandle,
                                                              (ULONG)Config->block_size);
                        }

                        //
                        // Pop from the 'stack' the number of blocks and address
                        // of memory for the subsequent processing.
                        //

                        NumberOfBlocks = st[--Top].numberOfBlocks;
                        startBlockAddr = st[Top].address.QuadPart;

                        //
                        // Update address with number of recently processed
                        // blocks.
                        //

                        startBlockAddr = startBlockAddr + NumberOfBlocks * Config->block_size;
                    }
                    else
                    {
                        //
                        // If VIRTIO_MEM_STATE_MIXED is returned, the given
                        // block range consists of both plugged and unplugged blocks.
                        //

                        if (state == VIRTIO_MEM_STATE_MIXED)
                        {
                            //
                            // Split number of blocks, push this information
                            // on 'stack' for subsequent processing.
                            //

                            NumberOfBlocks = NumberOfBlocks / 2;

                            st[Top].address.QuadPart = startBlockAddr;
                            st[Top++].numberOfBlocks = NumberOfBlocks;
                        }
                    }
                }
                else
                {
                    if (st)
                    {
                        ExFreePoolWithTag(st, VIRTIO_MEM_POOL_TAG);
                    }

                    //
                    // It should not happen because a device will always respond.
                    //

                    return FALSE;
                }
            }
        }
        if (st)
        {
            ExFreePoolWithTag(st, VIRTIO_MEM_POOL_TAG);
        }

        return TRUE;
    }
    return FALSE;
}

//
// Main worker thread that processes init and virtio-mem configuration changes.
//

VOID ViomemWorkerThread(IN PVOID pContext)
{
    NTSTATUS status = STATUS_SUCCESS;
    virtio_mem_config configReqest = {0};
    BOOLEAN result = FALSE;
    WDFOBJECT Device = (WDFOBJECT)pContext;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "virtio-mem thread entry\n");

    for (;;)
    {
        status = KeWaitForSingleObject(&devCtx->WakeUpThread, Executive, KernelMode, FALSE, NULL);
        if (STATUS_WAIT_0 == status)
        {
            if (devCtx->finishProcessing)
            {
                //
                // If shutdown requested finish processing loop and finish this thread.
                //

                break;
            }
            else
            {
                //
                // Read virtio-mem configuration and take action according to the configuration
                // changes: memory plug request or memory unplug request.
                //
                // Note: virtio-mem doesn't specify request type directly - it has to be deduced
                //	     based on memory configuration (requested size and plugged size fields).
                //

                VirtIOWdfDeviceGet(&devCtx->VDevice, 0, &configReqest, sizeof(configReqest));

                TraceEvents(TRACE_LEVEL_INFORMATION,
                            DBG_PNP,
                            "Memory config: address [%I64x] requested_size [%I64x] plugged_size[%I64x] "
                            "usable_region_size[%I64x]\n",
                            configReqest.addr,
                            configReqest.requested_size,
                            configReqest.plugged_size,
                            configReqest.usable_region_size);

                if (devCtx->state == VIOMEM_PROCESS_STATE_INIT)
                {
                    //
                    // If memory is plugged then issue STATE requests.
                    //

                    if (configReqest.plugged_size > 0)
                    {
                        TraceEvents(TRACE_LEVEL_INFORMATION,
                                    DBG_PNP,
                                    "Plugged memory detected during init, syncing...\n");

                        result = SynchronizeDeviceAndDriverMemory(Device, &configReqest);
                        if (result == FALSE)
                        {
                            //
                            // Synchronization failed so quit this thread.
                            //
                            TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "Failed to SynchronizeDeviceAndDriverMemory...\n");
                            break;
                        }
                    }
                    else
                    {
                        RtlClearAllBits(&devCtx->memoryBitmapHandle);
                    }

                    //
                    // Change state to processing continue processing.
                    //

                    devCtx->state = VIOMEM_PROCESS_STATE_RUNNING;
                }

                //
                // The host device may send configuration update even if
                // nothing changed (requested_size == plugged_size) so
                // in this condition will be ignored.
                //

                if (configReqest.requested_size > configReqest.plugged_size)
                {
                    //
                    // Try to add memory to the system.
                    //

                    VirtioMemAddPhysicalMemory(Device, &configReqest);
                }
                else if (configReqest.requested_size < configReqest.plugged_size)
                {
                    //
                    // Try to remove memory from the system.
                    //

                    VirtioMemRemovePhysicalMemory(Device, &configReqest);
                }
            }
        }
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "virtio-mem thread exit\n");

    PsTerminateSystemThread(STATUS_SUCCESS);
}
