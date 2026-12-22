/**
 * StorSplitter.c
 * * A WDF storage filter driver that intercepts Read/Write requests.
 * If a request exceeds the maximum transfer size the underlying LUN advertises
 * (queried dynamically via SCSI VPD page 0xB0), the driver splits the request
 * into smaller, safe-sized chunks, dispatches them asynchronously, and
 * reconstructs the final completion status for the OS.
 *
 * It installs as a BOOT-START disk-class UPPER filter (see StorSplitterFilter.inf).
 * That placement is deliberate and required by the target scenario:
 *   - virtio-scsi (vioscsi) pass-through LUNs carry the backend's SCSI inquiry,
 *     so there is no stable per-device hardware ID to match in an INF. A disk
 *     class filter attaches regardless of inquiry, covering every LUN.
 *   - The affected disk can be the BOOT/system disk, so the filter must load at
 *     boot-start and attach as the storage stack comes up, not on demand later.
 * Because it attaches to EVERY disk, it must be transparent on disks that do not
 * advertise a per-LUN limit (see NO_TRANSFER_LIMIT below).
 */

#include <ntddk.h>
#include <wdf.h>
#include <ntddscsi.h>
#include <scsi.h>
#include <ntddstor.h>
#include <ntdddisk.h> // Required for DISK_GEOMETRY and IOCTL_DISK_GET_DRIVE_GEOMETRY

#include <wdmsec.h>
#pragma comment(lib, "wdmsec.lib")

// Sentinel "no limit". As a disk-class upper filter we attach to EVERY disk
// (needed to cover virtio-scsi pass-through LUNs and the boot disk, neither of
// which can be matched by a stable per-device hardware ID). On a disk that does
// not advertise a per-LUN transfer limit we must stay completely transparent
// rather than impose an artificial cap, or we would throttle ordinary disks.
// We clamp to a finite value only when SCSI VPD page 0xB0 reports a real per-LUN
// MaximumTransferLength.
#define NO_TRANSFER_LIMIT ((size_t)-1)

// Master Switch: 1 = Enabled (Default), 0 = Disabled system-wide.
// Can be toggled dynamically from user-mode via IOCTLs.
LONG g_SplitterEnabled = 1;

// Lifetime management for the single, shared control device. A mixed PnP driver
// must delete its control device itself (the framework does not do it), otherwise
// the driver can never unload. We therefore create the control device lazily for
// the first filtered disk and delete it when the last filtered disk is removed.
// g_FilterDeviceCollection tracks the attached filter devices; the wait lock
// serializes access to both the collection and g_ControlDevice.
WDFWAITLOCK g_FilterDeviceCollectionLock = NULL;
WDFCOLLECTION g_FilterDeviceCollection = NULL;
WDFDEVICE g_ControlDevice = NULL;

// Point this to the header that is shared between user and kernel
#include "../StorSplitterFilter/SharedIoctls.h"

// Standard SCSI VPD Page 0xB0 (Block Limits)
// Used to ask the storage controller exactly how much data it can handle at once.
#pragma pack(push, 1)
typedef struct _CUSTOM_VPD_BLOCK_LIMITS_PAGE
{
    UCHAR DeviceType : 5;
    UCHAR PeripheralQualifier : 3;
    UCHAR PageCode; // Will be 0xB0
    USHORT PageLength;
    UCHAR WSNZ;
    UCHAR MaxCompareAndWriteLength;
    USHORT OptimalTransferLengthGranularity;
    ULONG MaximumTransferLength; // Max hardware transfer size in Blocks/Sectors
    ULONG OptimalTransferLength;
    ULONG MaximumPrefetchLength;
} CUSTOM_VPD_BLOCK_LIMITS_PAGE, *PCUSTOM_VPD_BLOCK_LIMITS_PAGE;
#pragma pack(pop)

// Attached to the WDFDEVICE. Holds state specific to the physical disk we are filtering.
typedef struct _FILTER_DEVICE_CONTEXT
{
    size_t MaxSafeTransferSizeBytes; // Calculated max size we are allowed to send
    ULONG SectorSize;                // Added to track logical sector size dynamically
    BOOLEAN Registered;              // TRUE once the device is in g_FilterDeviceCollection
} FILTER_DEVICE_CONTEXT, *PFILTER_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILTER_DEVICE_CONTEXT, GetDeviceContext)

// Attached to each large WDFREQUEST (the Parent). Tracks the progress of the split pieces.
typedef struct _PARENT_REQUEST_CONTEXT
{
    LONG OutstandingChildren; // Reference counter: how many pieces are still in flight?
    NTSTATUS FinalStatus;     // Holds the merged result (if any child fails, this records the failure)
    WDFSPINLOCK Lock;         // Thread-safe lock to protect FinalStatus overwrites from concurrent callbacks
} PARENT_REQUEST_CONTEXT, *PPARENT_REQUEST_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PARENT_REQUEST_CONTEXT, GetParentContext)

// Forward declarations of WDF Event Callbacks
EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
EVT_WDF_IO_QUEUE_IO_READ EvtIoRead;
EVT_WDF_IO_QUEUE_IO_WRITE EvtIoWrite;
EVT_WDF_REQUEST_COMPLETION_ROUTINE EvtChildRequestCompleted;
EVT_WDF_OBJECT_CONTEXT_CLEANUP FilterEvtDeviceContextCleanup;

// Handles IOCTLs sent from user-mode applications (e.g., a GUI or CLI tool)
VOID EvtControlDeviceIoControl(WDFQUEUE Queue,
                               WDFREQUEST Request,
                               size_t OutputBufferLength,
                               size_t InputBufferLength,
                               ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);

    NTSTATUS status = STATUS_SUCCESS;
    size_t bytesReturned = 0;

    switch (IoControlCode)
    {
        case IOCTL_SPLITTER_ENABLE:
            InterlockedExchange(&g_SplitterEnabled, 1);
            DbgPrint("[STOR-SPLIT] Splitter is now ENABLED system-wide.\n");
            break;

        case IOCTL_SPLITTER_DISABLE:
            InterlockedExchange(&g_SplitterEnabled, 0);
            DbgPrint("[STOR-SPLIT] Splitter is now DISABLED system-wide.\n");
            break;

        case IOCTL_SPLITTER_QUERY_STATUS:
            if (OutputBufferLength < sizeof(LONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
            }
            else
            {
                LONG *outBuffer = NULL;
                // Retrieve the memory buffer provided by the user-mode app
                status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LONG), (PVOID *)&outBuffer, NULL);
                if (NT_SUCCESS(status))
                {
                    *outBuffer = InterlockedCompareExchange(&g_SplitterEnabled, 0, 0);
                    bytesReturned = sizeof(LONG);
                }
            }
            break;

        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

// Creates a standalone "Control Device" side-by-side with the filter.
// This allows user-mode apps to communicate with the driver even if the storage volumes are locked.
NTSTATUS CreateControlDevice(WDFDRIVER Driver)
{
    // SDDL string restricts access: SYSTEM and Built-in Administrators get Full Access (GA)
    DECLARE_CONST_UNICODE_STRING(sddlString, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");

    PWDFDEVICE_INIT deviceInit = WdfControlDeviceInitAllocate(Driver, &sddlString);
    if (deviceInit == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetExclusive(deviceInit, TRUE);

    // The names required for user-mode to open a handle
    DECLARE_CONST_UNICODE_STRING(ntDeviceName, L"\\Device\\StorSplitterCtrl");
    DECLARE_CONST_UNICODE_STRING(symbolicLinkName, L"\\DosDevices\\StorSplitterCtrl");

    NTSTATUS status = WdfDeviceInitAssignName(deviceInit, &ntDeviceName);
    if (!NT_SUCCESS(status))
    {
        WdfDeviceInitFree(deviceInit);
        return status;
    }

    WDFDEVICE controlDevice;
    status = WdfDeviceCreate(&deviceInit, WDF_NO_OBJECT_ATTRIBUTES, &controlDevice);
    if (!NT_SUCCESS(status))
    {
        WdfDeviceInitFree(deviceInit);
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(controlDevice, &symbolicLinkName);
    if (!NT_SUCCESS(status))
    {
        WdfObjectDelete(controlDevice);
        return status;
    }

    // Set up a sequential queue purely for handling user-mode IOCTLs
    WDF_IO_QUEUE_CONFIG ioQueueConfig;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ioQueueConfig, WdfIoQueueDispatchSequential);
    ioQueueConfig.EvtIoDeviceControl = EvtControlDeviceIoControl;

    status = WdfIoQueueCreate(controlDevice, &ioQueueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
    {
        WdfObjectDelete(controlDevice);
        return status;
    }

    WdfControlFinishInitializing(controlDevice);

    g_ControlDevice = controlDevice;
    return STATUS_SUCCESS;
}

// Deletes the shared control device, if one exists.
// The caller must hold g_FilterDeviceCollectionLock.
VOID DeleteControlDevice(VOID)
{
    if (g_ControlDevice != NULL)
    {
        WdfObjectDelete(g_ControlDevice);
        g_ControlDevice = NULL;
    }
}

// The absolute entry point for the kernel driver.
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd); // Register the AddDevice callback

    WDFDRIVER driver;
    NTSTATUS status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    // Create the collection + lock used to track attached filter devices and to
    // manage the shared control device lifetime. Both are parented to the driver so
    // the framework frees them automatically on unload. The control device itself is
    // NOT created here: it is created with the first filtered device (EvtDeviceAdd)
    // and deleted with the last (FilterEvtDeviceContextCleanup) so the driver can
    // unload cleanly.
    WDF_OBJECT_ATTRIBUTES collectionAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&collectionAttributes);
    collectionAttributes.ParentObject = driver;
    status = WdfCollectionCreate(&collectionAttributes, &g_FilterDeviceCollection);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES lockAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
    lockAttributes.ParentObject = driver;
    status = WdfWaitLockCreate(&lockAttributes, &g_FilterDeviceCollectionLock);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    return STATUS_SUCCESS;
}

// Called every time the Plug-and-Play manager discovers a storage device in the driver stack.
NTSTATUS EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;

    // Tell WDF that we are acting as a Filter driver, not a Function driver.
    WdfFdoInitSetFilter(DeviceInit);

    // Register PnP callbacks so we know when the hardware is powered up and ready to be queried
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    // Allocate our per-device context space and hook a cleanup callback so we can
    // tear down the shared control device when the last filter device is removed.
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttributes, FILTER_DEVICE_CONTEXT);
    deviceAttributes.EvtCleanupCallback = FilterEvtDeviceContextCleanup;

    WDFDEVICE device;
    status = WdfDeviceCreate(&DeviceInit, &deviceAttributes, &device);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    // Set up a parallel queue to intercept Read and Write operations concurrently.
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoRead = EvtIoRead;
    queueConfig.EvtIoWrite = EvtIoWrite;

    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    // Track this device and, if it is the first one, create the shared control
    // device. The matching teardown happens in FilterEvtDeviceContextCleanup.
    WdfWaitLockAcquire(g_FilterDeviceCollectionLock, NULL);

    status = WdfCollectionAdd(g_FilterDeviceCollection, device);
    if (NT_SUCCESS(status))
    {
        // Remember the membership: the cleanup callback also runs for a device whose
        // EvtDeviceAdd failed before this point, and such a device must not tear down
        // state it never joined.
        GetDeviceContext(device)->Registered = TRUE;
    }

    if (NT_SUCCESS(status) && WdfCollectionGetCount(g_FilterDeviceCollection) == 1)
    {
        // Control device failure is not fatal to the filtering path; it only means
        // the user-mode enable/disable interface is unavailable. Log and continue.
        NTSTATUS controlStatus = CreateControlDevice(Driver);
        if (!NT_SUCCESS(controlStatus))
        {
            DbgPrint("[STOR-SPLIT] Control device creation failed: 0x%08X\n", controlStatus);
        }
    }

    WdfWaitLockRelease(g_FilterDeviceCollectionLock);

    return status;
}

// Runs (at PASSIVE_LEVEL) when a filter device object is being deleted, i.e. when the
// device is removed. If this is the last filter device we own, delete the shared
// control device first so the driver can unload. The lock serializes this against
// concurrent EvtDeviceAdd calls.
VOID FilterEvtDeviceContextCleanup(WDFOBJECT Object)
{
    WDFDEVICE device = (WDFDEVICE)Object;

    // A device whose EvtDeviceAdd failed before it joined the collection has nothing
    // to undo, and must not delete the control device that other disks still use.
    if (!GetDeviceContext(device)->Registered)
    {
        return;
    }

    WdfWaitLockAcquire(g_FilterDeviceCollectionLock, NULL);

    // The device being cleaned up is still in the collection, so a count of 1 means
    // this is the last one. Delete the control device before removing ourselves.
    if (WdfCollectionGetCount(g_FilterDeviceCollection) == 1)
    {
        DeleteControlDevice();
    }

    WdfCollectionRemove(g_FilterDeviceCollection, device);

    WdfWaitLockRelease(g_FilterDeviceCollectionLock);
}

// Called after the device is powered up. Perfect time to query hardware limits.
NTSTATUS EvtDevicePrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    WDFIOTARGET target = WdfDeviceGetIoTarget(Device);

    // Default: no limit -> stay transparent (pass everything through) unless this
    // device advertises a real per-LUN limit via VPD 0xB0 below. This keeps the
    // class-wide filter inert on disks that do not need splitting (the boot disk
    // and ordinary local disks), and active only on LUNs that report a constraint.
    devCtx->MaxSafeTransferSizeBytes = NO_TRANSFER_LIMIT;
    devCtx->SectorSize = 512; // Fallback default (overwritten by geometry below)

    // Bound both synchronous IOCTLs with a finite WDF timeout. spt.TimeOutValue only
    // limits the SCSI command inside the port driver; it does not limit the WDF send.
    // Without this, a lower stack that never completes the request would block the
    // PnP start of the disk indefinitely. On timeout the send returns a non-success
    // status and we simply keep the safe defaults set above.
    WDF_REQUEST_SEND_OPTIONS sendOptions;
    WDF_REQUEST_SEND_OPTIONS_INIT(&sendOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&sendOptions, WDF_REL_TIMEOUT_IN_SEC(5));

    // Step 1: Get actual logical sector size via IOCTL_DISK_GET_DRIVE_GEOMETRY
    DISK_GEOMETRY geometry = {0};
    WDF_MEMORY_DESCRIPTOR geometryDescriptor;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&geometryDescriptor, &geometry, sizeof(DISK_GEOMETRY));

    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(target,
                                                        NULL,
                                                        IOCTL_DISK_GET_DRIVE_GEOMETRY,
                                                        NULL,
                                                        &geometryDescriptor,
                                                        &sendOptions,
                                                        NULL);

    if (NT_SUCCESS(status) && geometry.BytesPerSector != 0)
    {
        devCtx->SectorSize = geometry.BytesPerSector; // Will properly detect 4Kn drives
    }
    else
    {
        // The VPD limit is expressed in logical blocks. Without a verified sector
        // size it cannot be converted to bytes safely: assuming 512 on a 4Kn disk
        // would produce children that are not sector-aligned. Stay transparent.
        DbgPrint("[STOR-SPLIT] Sector size query failed (0x%08X); splitting stays off for this disk\n", status);
        return STATUS_SUCCESS;
    }

    // Step 2: Query SCSI VPD Page 0xB0 (Block Limits)
    SCSI_PASS_THROUGH spt = {0};
    spt.Length = sizeof(SCSI_PASS_THROUGH);
    spt.CdbLength = 6;
    spt.DataIn = SCSI_IOCTL_DATA_IN;
    spt.DataTransferLength = sizeof(CUSTOM_VPD_BLOCK_LIMITS_PAGE);
    spt.TimeOutValue = 2;
    spt.DataBufferOffset = sizeof(SCSI_PASS_THROUGH);

    // Craft the raw SCSI Command Descriptor Block (CDB)
    spt.Cdb[0] = SCSIOP_INQUIRY;
    spt.Cdb[1] = 0x01; // Enable Vital Product Data (EVPD)
    spt.Cdb[2] = 0xB0; // The Block Limits page
    spt.Cdb[4] = sizeof(CUSTOM_VPD_BLOCK_LIMITS_PAGE);

    size_t totalBufferSize = sizeof(SCSI_PASS_THROUGH) + sizeof(CUSTOM_VPD_BLOCK_LIMITS_PAGE);

    // Use Non-Paged pool because we are doing hardware I/O (NX for security; the
    // project opts in via POOL_NX_OPTIN). ExAllocatePoolWithTag is used instead of
    // ExAllocatePool2 to keep the Windows 10 base target compatible with the rest
    // of the tree.
    PUCHAR buffer = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, totalBufferSize, 'IPDS');
    if (!buffer)
    {
        return STATUS_SUCCESS; // Silently fail and use defaults
    }

    // ExAllocatePoolWithTag does not zero the allocation, so clear it before use.
    // The data region must start zeroed in case the device returns a short reply
    // (fewer bytes than requested), and the header is then copied over the top.
    RtlZeroMemory(buffer, totalBufferSize);
    RtlCopyMemory(buffer, &spt, sizeof(SCSI_PASS_THROUGH));

    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, buffer, (ULONG)totalBufferSize);

    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputDescriptor, buffer, (ULONG)totalBufferSize);

    status = WdfIoTargetSendIoctlSynchronously(target,
                                               NULL,
                                               IOCTL_SCSI_PASS_THROUGH,
                                               &inputDescriptor,
                                               &outputDescriptor,
                                               &sendOptions,
                                               NULL);

    if (NT_SUCCESS(status))
    {
        PSCSI_PASS_THROUGH pSpt = (PSCSI_PASS_THROUGH)buffer;

        // The port driver writes the actual number of bytes transferred back into
        // DataTransferLength. Only trust MaximumTransferLength if the device returned
        // enough data to cover it; otherwise fall back to the safe defaults.
        ULONG requiredLength = FIELD_OFFSET(CUSTOM_VPD_BLOCK_LIMITS_PAGE, MaximumTransferLength) + sizeof(ULONG);

        if (pSpt->ScsiStatus == SCSISTAT_GOOD && pSpt->DataTransferLength >= requiredLength)
        {
            PCUSTOM_VPD_BLOCK_LIMITS_PAGE pVpd = (PCUSTOM_VPD_BLOCK_LIMITS_PAGE)(buffer + sizeof(SCSI_PASS_THROUGH));

            // PageLength counts the bytes that follow the 4-byte page header. Require
            // the page itself to declare that it carries MaximumTransferLength, so a
            // truncated or legacy page is not misread.
            if (pVpd->PageCode == 0xB0 && (ULONG)_byteswap_ushort(pVpd->PageLength) + 4 >= requiredLength)
            {
                // SCSI returns big-endian values, we must byte-swap to Windows little-endian
                ULONG maxTransferBlocks = _byteswap_ulong(pVpd->MaximumTransferLength);

                if (maxTransferBlocks > 0)
                {
                    // Use dynamically retrieved logical sector size instead of hardcoded 512.
                    // Compute in 64-bit: on the x86 build size_t is 32-bit, so blocks *
                    // sectorSize can wrap to zero for a large hardware maximum. A zero
                    // MaxSafeTransferSizeBytes would make the split loops clamp chunkSize to
                    // zero and never advance memoryOffset. Only accept a result that is at
                    // least one sector and still fits a single transfer (MAXULONG);
                    // otherwise keep the safe default set above.
                    ULONGLONG maxBytes = (ULONGLONG)maxTransferBlocks * devCtx->SectorSize;
                    DbgPrint("[SCSI INQUIRY] HW Max Transfer: %u blocks (%I64u bytes)\n", maxTransferBlocks, maxBytes);
                    if (maxBytes >= devCtx->SectorSize && maxBytes <= MAXULONG)
                    {
                        devCtx->MaxSafeTransferSizeBytes = (size_t)maxBytes;
                    }
                }
            }
        }
    }

    ExFreePoolWithTag(buffer, 'IPDS');
    return STATUS_SUCCESS;
}

// Callback invoked asynchronously when one of our split "Child" chunks finishes at the hardware level.
VOID EvtChildRequestCompleted(WDFREQUEST ChildRequest,
                              WDFIOTARGET Target,
                              PWDF_REQUEST_COMPLETION_PARAMS Params,
                              WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Target);
    WDFREQUEST parentRequest = (WDFREQUEST)Context; // Context contains the original huge request
    PPARENT_REQUEST_CONTEXT parentCtx = GetParentContext(parentRequest);
    NTSTATUS childStatus = Params->IoStatus.Status;

    // If this chunk failed, record the failure. Protect with a spinlock since chunks complete concurrently on different
    // CPU cores.
    if (!NT_SUCCESS(childStatus))
    {
        WdfSpinLockAcquire(parentCtx->Lock);
        parentCtx->FinalStatus = childStatus;
        WdfSpinLockRelease(parentCtx->Lock);
    }

    WdfObjectDelete(ChildRequest); // Free the memory used by this sub-request

    // Atomically decrement the active chunk counter.
    // If it hits 0, all chunks are done, and we can finally complete the parent.
    if (InterlockedDecrement(&parentCtx->OutstandingChildren) == 0)
    {
        NTSTATUS finalStatus = parentCtx->FinalStatus;

        WDF_REQUEST_PARAMETERS parentParams;
        WDF_REQUEST_PARAMETERS_INIT(&parentParams);
        WdfRequestGetParameters(parentRequest, &parentParams);

        // Calculate how many bytes we technically completed for the OS
        size_t bytesCompleted = NT_SUCCESS(finalStatus) ? (parentParams.Type == WdfRequestTypeRead ? parentParams.Parameters.Read.Length
                                                                                                   : parentParams.Parameters.Write.Length)
                                                        : 0;

        // Inform the OS that the original massive request is done
        WdfRequestCompleteWithInformation(parentRequest, finalStatus, bytesCompleted);
    }
}

VOID EvtIoRead(WDFQUEUE Queue, WDFREQUEST Request, size_t Length)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    WDFIOTARGET target = WdfDeviceGetIoTarget(device);
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(device);
    size_t activeSafeSize = devCtx->MaxSafeTransferSizeBytes;

    // FAST PATH: If the splitter is disabled, or the request is naturally small enough,
    // just pass it down the stack immediately. Send-and-Forget means we don't even wait for the result.
    if (g_SplitterEnabled == 0 || Length <= activeSafeSize)
    {
        WDF_REQUEST_SEND_OPTIONS options;
        WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
        if (!WdfRequestSend(Request, target, &options))
        {
            WdfRequestComplete(Request, WdfRequestGetStatus(Request));
        }
        return;
    }

    // SPLIT PATH: The request is too large. We must slice it.
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    LONGLONG deviceOffset = params.Parameters.Read.DeviceOffset;

    WDFMEMORY parentMemory; // The giant buffer the OS wants us to read into
    NTSTATUS status = WdfRequestRetrieveOutputMemory(Request, &parentMemory);
    if (!NT_SUCCESS(status))
    {
        WdfRequestComplete(Request, status);
        return;
    }

    // Allocate a tracking context for the Parent request
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, PARENT_REQUEST_CONTEXT);
    PPARENT_REQUEST_CONTEXT parentCtx;
    status = WdfObjectAllocateContext(Request, &attributes, (PVOID *)&parentCtx);
    if (!NT_SUCCESS(status))
    {
        // INSUFFICIENT RESOURCES GUARD: Graceful failure if the system is out of memory
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    parentCtx->FinalStatus = STATUS_SUCCESS;

    // Create a spinlock to safely update FinalStatus later
    WDF_OBJECT_ATTRIBUTES lockAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
    lockAttributes.ParentObject = Request;
    status = WdfSpinLockCreate(&lockAttributes, &parentCtx->Lock);
    if (!NT_SUCCESS(status))
    {
        // Without the lock we cannot coordinate concurrent child completions safely
        // (a later WdfSpinLockAcquire on a NULL handle would bugcheck). Fail gracefully.
        WdfRequestComplete(Request, status);
        return;
    }

    // LOOP BIAS: We start the counter at 1. This prevents the request from completing
    // prematurely if chunk #1 finishes processing before we even finish submitting chunk #2.
    parentCtx->OutstandingChildren = 1;

    size_t memoryOffset = 0;

    // Slicing loop
    while (memoryOffset < Length)
    {
        size_t chunkSize = Length - memoryOffset;
        if (chunkSize > activeSafeSize)
        {
            chunkSize = activeSafeSize; // Clamp size to hardware max
        }

        WDFREQUEST childRequest;
        status = WdfRequestCreate(WDF_NO_OBJECT_ATTRIBUTES, target, &childRequest);
        if (!NT_SUCCESS(status))
        {
            // INSUFFICIENT RESOURCES GUARD: If we run out of memory mid-split, abort.
            WdfSpinLockAcquire(parentCtx->Lock);
            parentCtx->FinalStatus = STATUS_INSUFFICIENT_RESOURCES;
            WdfSpinLockRelease(parentCtx->Lock);
            break;
        }

        // Map the child's buffer to a specific slice of the parent's giant buffer
        WDFMEMORY_OFFSET memOffset;
        memOffset.BufferOffset = memoryOffset;
        memOffset.BufferLength = chunkSize;

        // Format the child request for reading
        status = WdfIoTargetFormatRequestForRead(target, childRequest, parentMemory, &memOffset, &deviceOffset);

        if (!NT_SUCCESS(status))
        {
            WdfObjectDelete(childRequest);
            WdfSpinLockAcquire(parentCtx->Lock);
            parentCtx->FinalStatus = status;
            WdfSpinLockRelease(parentCtx->Lock);
            break;
        }

        // Hook the completion routine
        WdfRequestSetCompletionRoutine(childRequest, EvtChildRequestCompleted, Request);
        InterlockedIncrement(&parentCtx->OutstandingChildren);

        // Send the chunk down to the disk driver
        if (!WdfRequestSend(childRequest, target, WDF_NO_SEND_OPTIONS))
        {
            // If it fails immediately (e.g. device removed), record the error
            status = WdfRequestGetStatus(childRequest);
            WdfSpinLockAcquire(parentCtx->Lock);
            parentCtx->FinalStatus = status;
            WdfSpinLockRelease(parentCtx->Lock);
            WdfObjectDelete(childRequest);
            InterlockedDecrement(&parentCtx->OutstandingChildren);
        }

        // Advance pointers for the next slice
        memoryOffset += chunkSize;
        deviceOffset += chunkSize;
    }

    // Remove the initial loop bias. If all chunks completed synchronously, this drops
    // the counter to 0 and completes the parent request.
    if (InterlockedDecrement(&parentCtx->OutstandingChildren) == 0)
    {
        status = parentCtx->FinalStatus;

        // Report the transferred byte count so the caller sees the full length on
        // success. Plain WdfRequestComplete would set Information to 0, making a
        // successful split read look like it returned no data.
        size_t bytesCompleted = NT_SUCCESS(status) ? Length : 0;
        WdfRequestCompleteWithInformation(Request, status, bytesCompleted);
    }
}

// EvtIoWrite is functionally identical to EvtIoRead,
// except it retrieves Input memory and formats for Write.
VOID EvtIoWrite(WDFQUEUE Queue, WDFREQUEST Request, size_t Length)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    WDFIOTARGET target = WdfDeviceGetIoTarget(device);
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(device);
    size_t activeSafeSize = devCtx->MaxSafeTransferSizeBytes;

    // Fast Path: Pass-through if Disabled OR if the request is small enough
    if (g_SplitterEnabled == 0 || Length <= activeSafeSize)
    {
        WDF_REQUEST_SEND_OPTIONS options;
        WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
        if (!WdfRequestSend(Request, target, &options))
        {
            WdfRequestComplete(Request, WdfRequestGetStatus(Request));
        }
        return;
    }

    // SPLIT PATH: The request is too large. We must slice it.
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    LONGLONG deviceOffset = params.Parameters.Write.DeviceOffset;

    WDFMEMORY parentMemory;
    NTSTATUS status = WdfRequestRetrieveInputMemory(Request, &parentMemory); // Input memory for Write
    if (!NT_SUCCESS(status))
    {
        WdfRequestComplete(Request, status);
        return;
    }

    // Allocate a tracking context for the Parent request
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, PARENT_REQUEST_CONTEXT);
    PPARENT_REQUEST_CONTEXT parentCtx;
    status = WdfObjectAllocateContext(Request, &attributes, (PVOID *)&parentCtx);
    if (!NT_SUCCESS(status))
    {
        // INSUFFICIENT RESOURCES GUARD
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    parentCtx->FinalStatus = STATUS_SUCCESS;

    // Create a spinlock to safely update FinalStatus later
    WDF_OBJECT_ATTRIBUTES lockAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
    lockAttributes.ParentObject = Request;
    status = WdfSpinLockCreate(&lockAttributes, &parentCtx->Lock);
    if (!NT_SUCCESS(status))
    {
        // Without the lock we cannot coordinate concurrent child completions safely
        // (a later WdfSpinLockAcquire on a NULL handle would bugcheck). Fail gracefully.
        WdfRequestComplete(Request, status);
        return;
    }

    parentCtx->OutstandingChildren = 1; // Initial bias

    size_t memoryOffset = 0;

    // Slicing loop
    while (memoryOffset < Length)
    {
        size_t chunkSize = Length - memoryOffset;
        if (chunkSize > activeSafeSize)
        {
            chunkSize = activeSafeSize; // Clamp size to hardware max
        }

        WDFREQUEST childRequest;
        status = WdfRequestCreate(WDF_NO_OBJECT_ATTRIBUTES, target, &childRequest);
        if (!NT_SUCCESS(status))
        {
            // INSUFFICIENT RESOURCES GUARD
            WdfSpinLockAcquire(parentCtx->Lock);
            parentCtx->FinalStatus = STATUS_INSUFFICIENT_RESOURCES;
            WdfSpinLockRelease(parentCtx->Lock);
            break;
        }

        // Map the child's buffer to a specific slice of the parent's giant buffer
        WDFMEMORY_OFFSET memOffset;
        memOffset.BufferOffset = memoryOffset;
        memOffset.BufferLength = chunkSize;

        // Format the child request for writing
        status = WdfIoTargetFormatRequestForWrite(target, childRequest, parentMemory, &memOffset, &deviceOffset);

        if (!NT_SUCCESS(status))
        {
            WdfObjectDelete(childRequest);
            WdfSpinLockAcquire(parentCtx->Lock);
            parentCtx->FinalStatus = status;
            WdfSpinLockRelease(parentCtx->Lock);
            break;
        }

        // Hook the completion routine
        WdfRequestSetCompletionRoutine(childRequest, EvtChildRequestCompleted, Request);
        InterlockedIncrement(&parentCtx->OutstandingChildren);

        // Send the chunk down to the disk driver
        if (!WdfRequestSend(childRequest, target, WDF_NO_SEND_OPTIONS))
        {
            // If it fails immediately (e.g. device removed), record the error
            status = WdfRequestGetStatus(childRequest);
            WdfSpinLockAcquire(parentCtx->Lock);
            parentCtx->FinalStatus = status;
            WdfSpinLockRelease(parentCtx->Lock);
            WdfObjectDelete(childRequest);
            InterlockedDecrement(&parentCtx->OutstandingChildren);
        }

        // Advance pointers for the next slice
        memoryOffset += chunkSize;
        deviceOffset += chunkSize;
    }

    // Remove loop bias
    if (InterlockedDecrement(&parentCtx->OutstandingChildren) == 0)
    {
        status = parentCtx->FinalStatus;
        // Report the transferred byte count so the caller sees the full length on success
        // (a Write that completes synchronously here would otherwise report zero bytes).
        size_t bytesCompleted = NT_SUCCESS(status) ? Length : 0;
        WdfRequestCompleteWithInformation(Request, status, bytesCompleted);
    }
}