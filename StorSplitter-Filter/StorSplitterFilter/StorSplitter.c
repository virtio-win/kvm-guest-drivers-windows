/**
 * StorSplitter.c
 * * A WDF storage filter driver that intercepts Read/Write requests.
 * If a request exceeds the maximum transfer size the underlying LUN advertises
 * (queried dynamically via SCSI VPD page 0xB0), the driver splits the request
 * into smaller, safe-sized chunks, dispatches them asynchronously, and
 * reconstructs the final completion status and byte count for the OS.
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
#define NO_TRANSFER_LIMIT              ((size_t)-1)

// Largest chunk the per-device reserve can carry (see "Split path" below). The
// reserve MDL is sized for it once, when the device is added.
#define SPLIT_RESERVE_MAX_BYTES        (64 * PAGE_SIZE)

// Request objects the framework keeps in reserve per device for incoming reads and
// writes it cannot allocate a request object for (forward progress policy).
#define SPLIT_RESERVED_PARENT_REQUESTS 4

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
    BOOLEAN TargetDirectIo;          // The stack below uses direct I/O (buffers described by MDLs)

    // Reserve: one preallocated child request and MDL per device. When a split
    // request cannot allocate its children, the rest of it goes out through the
    // reserve, one chunk at a time. ReserveRequest is NULL if it could not be set up.
    WDFREQUEST ReserveRequest;
    PMDL ReserveMdl;
    WDFSPINLOCK ReserveLock;      // Protects ReserveBusy and ReserveWaiters
    BOOLEAN ReserveBusy;          // A parent is being carried out through the reserve
    LIST_ENTRY ReserveWaiters;    // Parents waiting for the reserve (PARENT_REQUEST_CONTEXT.ReserveLink)
    PVOID volatile ReserveSender; // See SPLIT_RESERVE_DONE
} FILTER_DEVICE_CONTEXT, *PFILTER_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILTER_DEVICE_CONTEXT, GetDeviceContext)

// Part of every request the framework creates for a filter device
// (WdfDeviceInitSetRequestAttributes), so that splitting a request (the Parent)
// needs no allocation for its bookkeeping. The framework does not clear it between
// uses of a reserved request: SplitDispatch initializes every field.
typedef struct _PARENT_REQUEST_CONTEXT
{
    WDFREQUEST Self;       // The request this context belongs to
    PMDL Mdl;              // Describes the parent buffer
    PUCHAR BaseVa;         // Virtual address of the first byte of the buffer
    LONGLONG DeviceOffset; // Byte offset on the disk of the first byte
    ULONG Length;          // Total transfer length
    ULONG NextOffset;      // First byte not yet handed to a child
    size_t Limit;          // Transfer limit of the disk when the split started
    ULONG SectorSize;      // Sector size of the disk when the split started
    BOOLEAN IsWrite;
    volatile LONG OutstandingChildren; // References: children in flight, plus the issuer
    volatile LONG FinalStatus;         // NTSTATUS of the first failed chunk, else STATUS_SUCCESS
    volatile LONG ValidPrefix;         // (ULONG) bytes transferred contiguously from the start
    LIST_ENTRY ReserveLink;            // Entry in FILTER_DEVICE_CONTEXT.ReserveWaiters
} PARENT_REQUEST_CONTEXT, *PPARENT_REQUEST_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PARENT_REQUEST_CONTEXT, GetParentContext)

// Attached to every child request (one chunk of a parent).
typedef struct _CHILD_REQUEST_CONTEXT
{
    PMDL Mdl;          // Partial MDL describing this chunk of the parent buffer
    ULONG Offset;      // Offset of the chunk within the parent
    ULONG Length;      // Length of the chunk
    BOOLEAN IsReserve; // The per-device reserve request, not an allocated one
} CHILD_REQUEST_CONTEXT, *PCHILD_REQUEST_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHILD_REQUEST_CONTEXT, GetChildContext)

// Forward declarations of WDF Event Callbacks
EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
EVT_WDF_IO_QUEUE_IO_READ EvtIoRead;
EVT_WDF_IO_QUEUE_IO_WRITE EvtIoWrite;
EVT_WDF_REQUEST_COMPLETION_ROUTINE EvtChildRequestCompleted;
static VOID CreateSplitReserve(WDFDEVICE Device);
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

// Sets up the per-device reserve used by the split path under memory pressure: a
// child request, an MDL large enough for SPLIT_RESERVE_MAX_BYTES at any page offset,
// and the lock for the list of waiting parents. On failure the device runs without
// a reserve (DevCtx->ReserveRequest stays NULL).
static VOID CreateSplitReserve(WDFDEVICE Device)
{
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFREQUEST request;
    NTSTATUS status;

    InitializeListHead(&devCtx->ReserveWaiters);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfSpinLockCreate(&attributes, &devCtx->ReserveLock);
    if (!NT_SUCCESS(status))
    {
        DbgPrint("[STOR-SPLIT] No split reserve (lock): 0x%08X\n", status);
        return;
    }

    // The virtual address only sizes the MDL: PAGE_SIZE - 1 is the worst-case offset
    // of a buffer within its first page.
    devCtx->ReserveMdl = IoAllocateMdl((PVOID)(ULONG_PTR)(PAGE_SIZE - 1), SPLIT_RESERVE_MAX_BYTES, FALSE, FALSE, NULL);
    if (devCtx->ReserveMdl == NULL)
    {
        DbgPrint("[STOR-SPLIT] No split reserve (MDL)\n");
        return;
    }

    // Parented to the device: the framework deletes it with the device.
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CHILD_REQUEST_CONTEXT);
    attributes.ParentObject = Device;
    status = WdfRequestCreate(&attributes, WdfDeviceGetIoTarget(Device), &request);
    if (!NT_SUCCESS(status))
    {
        DbgPrint("[STOR-SPLIT] No split reserve (request): 0x%08X\n", status);
        return;
    }

    devCtx->ReserveRequest = request;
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

    // Make the split bookkeeping part of every request object of this device, so the
    // split path does not have to allocate it per request.
    WDF_OBJECT_ATTRIBUTES requestAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&requestAttributes, PARENT_REQUEST_CONTEXT);
    WdfDeviceInitSetRequestAttributes(DeviceInit, &requestAttributes);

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

    WDFQUEUE queue;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    // This filter sits in the paging path of every disk. Let the framework keep a
    // few request objects in reserve, so that a read or write still reaches the
    // driver when a request object cannot be allocated for it. Not fatal if the
    // reserve itself cannot be allocated: the device then works as before.
    WDF_IO_QUEUE_FORWARD_PROGRESS_POLICY forwardProgressPolicy;
    WDF_IO_QUEUE_FORWARD_PROGRESS_POLICY_DEFAULT_INIT(&forwardProgressPolicy, SPLIT_RESERVED_PARENT_REQUESTS);
    NTSTATUS reserveStatus = WdfIoQueueAssignForwardProgressPolicy(queue, &forwardProgressPolicy);
    if (!NT_SUCCESS(reserveStatus))
    {
        DbgPrint("[STOR-SPLIT] No reserved request objects: 0x%08X\n", reserveStatus);
    }

    CreateSplitReserve(device);

    // Splitting works on MDLs, so it needs a direct I/O stack below (disk stacks are).
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(device);
    devCtx->TargetDirectIo = (WdfDeviceWdmGetAttachedDevice(device)->Flags & DO_DIRECT_IO) != 0;
    devCtx->MaxSafeTransferSizeBytes = NO_TRANSFER_LIMIT;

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
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(device);

    // No I/O is in flight any more. The reserve request is deleted by the framework
    // (it is a child of the device); the reserve MDL is ours.
    if (devCtx->ReserveMdl != NULL)
    {
        IoFreeMdl(devCtx->ReserveMdl);
        devCtx->ReserveMdl = NULL;
    }

    // A device whose EvtDeviceAdd failed before it joined the collection has nothing
    // to undo, and must not delete the control device that other disks still use.
    if (!devCtx->Registered)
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

    // The split path slices the MDL of a request. A stack that does not use direct
    // I/O for reads and writes (not expected below a disk class filter) is left alone.
    if (!devCtx->TargetDirectIo)
    {
        DbgPrint("[STOR-SPLIT] Lower stack does not use direct I/O; splitting stays off for this disk\n");
        return STATUS_SUCCESS;
    }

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

    // Accept only a sane sector size: a power of two that the reserve can carry in
    // one chunk (a transfer cannot be smaller than one sector).
    if (NT_SUCCESS(status) && geometry.BytesPerSector != 0 &&
        (geometry.BytesPerSector & (geometry.BytesPerSector - 1)) == 0 &&
        geometry.BytesPerSector <= SPLIT_RESERVE_MAX_BYTES)
    {
        devCtx->SectorSize = geometry.BytesPerSector; // Will properly detect 4Kn drives
    }
    else
    {
        // The VPD limit is expressed in logical blocks. Without a verified sector
        // size it cannot be converted to bytes safely: assuming 512 on a 4Kn disk
        // would produce children that are not sector-aligned. Stay transparent.
        DbgPrint("[STOR-SPLIT] No usable sector size (0x%08X, %lu bytes); splitting stays off for this disk\n",
                 status,
                 geometry.BytesPerSector);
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

// ---------------------------------------------------------------------------------
// Split path
//
// An oversized read or write (the "parent") is carried out as a series of child
// requests. Every child describes its slice of the parent buffer with a partial MDL
// (IoBuildPartialMdl), so the buffer is never mapped into system address space by
// this driver, and inherits the parent IRP's semantics (write-through, paging,
// no-cache, I/O priority).
//
// Children are normally allocated per chunk and run in parallel. When an allocation
// fails, the rest of the parent is carried out one chunk at a time through the
// per-device reserve (a preallocated request and MDL), so the request still makes
// progress under memory pressure. This matters most for paging I/O.
// ---------------------------------------------------------------------------------

// Records the first failure of a parent. Later failures do not overwrite it.
static VOID SplitRecordFailure(PPARENT_REQUEST_CONTEXT ParentCtx, NTSTATUS Status)
{
    // Called for a chunk that did not happen: never let a success code through,
    // or the chunk would be skipped silently.
    if (NT_SUCCESS(Status))
    {
        Status = STATUS_UNSUCCESSFUL;
    }

    InterlockedCompareExchange(&ParentCtx->FinalStatus, Status, STATUS_SUCCESS);
}

// Records the outcome of one chunk.
static VOID SplitRecordResult(PPARENT_REQUEST_CONTEXT ParentCtx,
                              ULONG Offset,
                              ULONG Length,
                              NTSTATUS Status,
                              ULONG_PTR Information)
{
    if (!NT_SUCCESS(Status))
    {
        SplitRecordFailure(ParentCtx, Status);
        return;
    }

    if (Information < Length)
    {
        // The chunk succeeded but transferred less than requested. Only the bytes
        // up to the end of what this chunk moved can be reported to the caller, so
        // lower the valid prefix of the parent to that point (keep the minimum when
        // several chunks come back short).
        ULONG candidate = Offset + (ULONG)Information;

        for (;;)
        {
            LONG current = ParentCtx->ValidPrefix;

            if ((ULONG)current <= candidate ||
                InterlockedCompareExchange(&ParentCtx->ValidPrefix, (LONG)candidate, current) == current)
            {
                break;
            }
        }
    }
}

// Drops one reference on the parent and completes it when the last one goes away.
static VOID SplitReleaseParent(WDFREQUEST Parent, PPARENT_REQUEST_CONTEXT ParentCtx)
{
    if (InterlockedDecrement(&ParentCtx->OutstandingChildren) == 0)
    {
        NTSTATUS status = (NTSTATUS)ParentCtx->FinalStatus;

        // Report the bytes that were really transferred: the whole length when every
        // chunk was complete, the contiguous prefix when a chunk came back short,
        // nothing on failure.
        ULONG_PTR information = NT_SUCCESS(status) ? (ULONG)ParentCtx->ValidPrefix : 0;

        WdfRequestCompleteWithInformation(Parent, status, information);
    }
}

// Returns the length of the chunk that starts at Offset of the parent buffer.
//
// The backend limit behind VPD 0xB0 can be a segment count (max_segments), reported
// as max_segments * PAGE_SIZE bytes. A chunk of exactly that many bytes that does
// not start on a page boundary spans one page more. So the chunk is limited by the
// pages it touches: (offset within the first page + length) <= limit.
static ULONG SplitChunkLength(PPARENT_REQUEST_CONTEXT ParentCtx, ULONG Offset, size_t Cap)
{
    size_t limit = ParentCtx->Limit;
    size_t pageOffset = BYTE_OFFSET(ParentCtx->BaseVa + Offset);
    ULONG remaining = ParentCtx->Length - Offset;
    size_t chunk;

    if (limit > Cap)
    {
        limit = Cap;
    }

    chunk = (limit > pageOffset) ? (limit - pageOffset) : 0;
    chunk -= chunk % ParentCtx->SectorSize;

    if (chunk == 0)
    {
        // Nothing fits under the limit from this position. A transfer cannot be
        // smaller than one sector, so send exactly one.
        chunk = ParentCtx->SectorSize;
    }

    if (chunk > remaining)
    {
        chunk = remaining;
    }

    return (ULONG)chunk;
}

// Decides whether a request has to be split. When it does, *ParentMdl receives the
// MDL that describes its buffer and *Limit the transfer limit the decision was
// based on.
static BOOLEAN SplitIsNeeded(PFILTER_DEVICE_CONTEXT DevCtx,
                             WDFREQUEST Request,
                             size_t Length,
                             PMDL *ParentMdl,
                             size_t *Limit)
{
    size_t limit = DevCtx->MaxSafeTransferSizeBytes;
    PMDL mdl;

    if (g_SplitterEnabled == 0 || limit == NO_TRANSFER_LIMIT)
    {
        return FALSE;
    }

    // Small enough wherever the buffer starts within its first page.
    if (limit >= PAGE_SIZE && Length <= limit - PAGE_SIZE)
    {
        return FALSE;
    }

    // The limit is only ever set for a direct I/O stack (see EvtDevicePrepareHardware),
    // so the buffer of a read or write is described by Irp->MdlAddress. A request
    // this driver cannot slice (no MDL, an MDL chain, a length that does not match)
    // is passed down unchanged, exactly as it would be without the filter.
    mdl = WdfRequestWdmGetIrp(Request)->MdlAddress;
    if (mdl == NULL || mdl->Next != NULL || Length > MAXULONG || MmGetMdlByteCount(mdl) < Length)
    {
        return FALSE;
    }

    // Fits under the limit including the offset of the buffer within its first page.
    if (MmGetMdlByteOffset(mdl) + Length <= limit)
    {
        return FALSE;
    }

    *ParentMdl = mdl;
    *Limit = limit;
    return TRUE;
}

// Passes a request down the stack unchanged. Send-and-forget: the filter does not
// see the completion.
static VOID SplitForward(WDFREQUEST Request, WDFIOTARGET Target)
{
    WDF_REQUEST_SEND_OPTIONS options;

    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
    if (!WdfRequestSend(Request, Target, &options))
    {
        WdfRequestComplete(Request, WdfRequestGetStatus(Request));
    }
}

// Turns Child into the request for one chunk of Parent. ChildMdl must be large
// enough for the chunk; it becomes a partial MDL of the parent buffer.
static VOID SplitFormatChild(WDFREQUEST Parent,
                             WDFREQUEST Child,
                             PMDL ChildMdl,
                             ULONG Offset,
                             ULONG Length,
                             BOOLEAN IsReserve)
{
    PPARENT_REQUEST_CONTEXT parentCtx = GetParentContext(Parent);
    PCHILD_REQUEST_CONTEXT childCtx = GetChildContext(Child);
    PIRP parentIrp = WdfRequestWdmGetIrp(Parent);
    PIRP childIrp = WdfRequestWdmGetIrp(Child);
    PIO_STACK_LOCATION parentStack = IoGetCurrentIrpStackLocation(parentIrp);
    IO_STACK_LOCATION stack;

    // Describe the slice without mapping it.
    IoBuildPartialMdl(parentCtx->Mdl, ChildMdl, parentCtx->BaseVa + Offset, Length);
    childIrp->MdlAddress = ChildMdl;

    RtlZeroMemory(&stack, sizeof(stack));
    if (parentCtx->IsWrite)
    {
        stack.MajorFunction = IRP_MJ_WRITE;
        stack.Parameters.Write.Length = Length;
        stack.Parameters.Write.Key = parentStack->Parameters.Write.Key;
        stack.Parameters.Write.ByteOffset.QuadPart = parentCtx->DeviceOffset + Offset;
    }
    else
    {
        stack.MajorFunction = IRP_MJ_READ;
        stack.Parameters.Read.Length = Length;
        stack.Parameters.Read.Key = parentStack->Parameters.Read.Key;
        stack.Parameters.Read.ByteOffset.QuadPart = parentCtx->DeviceOffset + Offset;
    }

    // Per-request semantics of the parent. Without these a write-through (FUA)
    // write would reach the disk as an ordinary cached write and be reported as
    // durable when it is not.
    stack.Flags = parentStack->Flags; // SL_WRITE_THROUGH, SL_OVERRIDE_VERIFY_VOLUME, ...
    WdfRequestWdmFormatUsingStackLocation(Child, &stack);

    childIrp->Flags |= parentIrp->Flags & (IRP_PAGING_IO | IRP_NOCACHE | IRP_SYNCHRONOUS_PAGING_IO);
    childIrp->Tail.Overlay.Thread = parentIrp->Tail.Overlay.Thread;
    (VOID) IoSetIoPriorityHint(childIrp, IoGetIoPriorityHint(parentIrp));

    childCtx->Mdl = ChildMdl;
    childCtx->Offset = Offset;
    childCtx->Length = Length;
    childCtx->IsReserve = IsReserve;

    WdfRequestSetCompletionRoutine(Child, EvtChildRequestCompleted, Parent);
}

// Frees a child that was allocated for a single chunk.
static VOID SplitFreeChild(WDFREQUEST Child)
{
    PCHILD_REQUEST_CONTEXT childCtx = GetChildContext(Child);

    // The partial MDL is ours: detach it from the IRP before the request goes away.
    WdfRequestWdmGetIrp(Child)->MdlAddress = NULL;
    IoFreeMdl(childCtx->Mdl);
    WdfObjectDelete(Child);
}

// Allocates and sends the child for one chunk. Returns STATUS_INSUFFICIENT_RESOURCES
// when nothing was sent because an allocation failed; the caller then switches to
// the reserve. Any other failure is recorded in the parent.
static NTSTATUS SplitSendChunk(WDFIOTARGET Target, WDFREQUEST Parent, ULONG Offset, ULONG Length)
{
    PPARENT_REQUEST_CONTEXT parentCtx = GetParentContext(Parent);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFREQUEST child;
    PMDL mdl;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CHILD_REQUEST_CONTEXT);
    if (!NT_SUCCESS(WdfRequestCreate(&attributes, Target, &child)))
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    mdl = IoAllocateMdl(parentCtx->BaseVa + Offset, Length, FALSE, FALSE, NULL);
    if (mdl == NULL)
    {
        WdfObjectDelete(child);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    SplitFormatChild(Parent, child, mdl, Offset, Length, FALSE);

    InterlockedIncrement(&parentCtx->OutstandingChildren);
    if (!WdfRequestSend(child, Target, WDF_NO_SEND_OPTIONS))
    {
        // Not sent (the target is stopped or removed): the completion routine does
        // not run, so undo here. The caller still holds its own reference.
        SplitRecordFailure(parentCtx, WdfRequestGetStatus(child));
        SplitFreeChild(child);
        InterlockedDecrement(&parentCtx->OutstandingChildren);
    }

    return STATUS_SUCCESS;
}

// Marks the reserve as "being sent by this thread" / "completed in this thread".
// The reserve can complete inside WdfRequestSend. The completion routine then runs
// on the stack of the sending thread and must not continue the pump itself (that
// would recurse, one frame per chunk); it leaves the tagged marker and the sender
// carries on. The sender holds DISPATCH_LEVEL from the send until it has looked at
// the marker, so no DPC can run a completion routine in its thread context in
// between and it cannot be preempted while others wait for it to carry on.
#define SPLIT_RESERVE_DONE(Thread) ((PVOID)((ULONG_PTR)(Thread) | 1))

// Carries out the rest of Parent, and then of every parent waiting for the reserve,
// one chunk at a time. Runs in the context that owns the reserve: the thread that
// took it, or the completion routine of the previous reserve chunk.
static VOID SplitReservePump(WDFDEVICE Device, WDFREQUEST Parent)
{
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    WDFIOTARGET target = WdfDeviceGetIoTarget(Device);
    WDFREQUEST child = devCtx->ReserveRequest;
    PVOID self = KeGetCurrentThread();

    for (;;)
    {
        PPARENT_REQUEST_CONTEXT parentCtx = GetParentContext(Parent);
        WDF_REQUEST_REUSE_PARAMS reuse;
        ULONG offset;
        ULONG length;
        KIRQL oldIrql;
        BOOLEAN sent;
        PVOID marker;

        if (parentCtx->NextOffset >= parentCtx->Length || parentCtx->FinalStatus != STATUS_SUCCESS)
        {
            // This parent is finished with the reserve. Hand the reserve to the next
            // waiter, or free it, before the parent is released (it may complete).
            WDFREQUEST next = NULL;

            WdfSpinLockAcquire(devCtx->ReserveLock);
            if (IsListEmpty(&devCtx->ReserveWaiters))
            {
                devCtx->ReserveBusy = FALSE;
            }
            else
            {
                PLIST_ENTRY entry = RemoveHeadList(&devCtx->ReserveWaiters);
                next = CONTAINING_RECORD(entry, PARENT_REQUEST_CONTEXT, ReserveLink)->Self;
            }
            WdfSpinLockRelease(devCtx->ReserveLock);

            SplitReleaseParent(Parent, parentCtx);

            if (next == NULL)
            {
                return;
            }
            Parent = next;
            continue;
        }

        offset = parentCtx->NextOffset;
        length = SplitChunkLength(parentCtx, offset, SPLIT_RESERVE_MAX_BYTES);
        parentCtx->NextOffset = offset + length;

        WDF_REQUEST_REUSE_PARAMS_INIT(&reuse, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
        (VOID) WdfRequestReuse(child, &reuse);
        MmPrepareMdlForReuse(devCtx->ReserveMdl);
        SplitFormatChild(Parent, child, devCtx->ReserveMdl, offset, length, TRUE);

        InterlockedIncrement(&parentCtx->OutstandingChildren);

        KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);
        InterlockedExchangePointer(&devCtx->ReserveSender, self);
        sent = WdfRequestSend(child, target, WDF_NO_SEND_OPTIONS);
        marker = sent ? InterlockedCompareExchangePointer(&devCtx->ReserveSender, NULL, self)
                      : InterlockedExchangePointer(&devCtx->ReserveSender, NULL);
        KeLowerIrql(oldIrql);

        if (!sent)
        {
            // Not sent: the completion routine does not run. Record the failure; the
            // next turn of the loop finishes this parent.
            SplitRecordFailure(parentCtx, WdfRequestGetStatus(child));
            WdfRequestWdmGetIrp(child)->MdlAddress = NULL;
            InterlockedDecrement(&parentCtx->OutstandingChildren);
            continue;
        }

        if (marker != SPLIT_RESERVE_DONE(self))
        {
            // Still in flight, or already taken over by a completion routine in
            // another thread. Either way the pump continues from there.
            return;
        }

        // The chunk completed inside WdfRequestSend: consume the marker and carry on
        // with the next chunk here.
        InterlockedExchangePointer(&devCtx->ReserveSender, NULL);
    }
}

// Switches a parent to the reserve after an allocation failure. The caller's
// reference on the parent is handed over to the pump.
static VOID SplitEnterReserve(WDFDEVICE Device, WDFREQUEST Parent)
{
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    PPARENT_REQUEST_CONTEXT parentCtx = GetParentContext(Parent);
    BOOLEAN owner = FALSE;

    if (devCtx->ReserveRequest == NULL)
    {
        // No reserve could be set up for this device: nothing left but to fail.
        SplitRecordFailure(parentCtx, STATUS_INSUFFICIENT_RESOURCES);
        SplitReleaseParent(Parent, parentCtx);
        return;
    }

    WdfSpinLockAcquire(devCtx->ReserveLock);
    if (devCtx->ReserveBusy)
    {
        InsertTailList(&devCtx->ReserveWaiters, &parentCtx->ReserveLink);
    }
    else
    {
        devCtx->ReserveBusy = TRUE;
        owner = TRUE;
    }
    WdfSpinLockRelease(devCtx->ReserveLock);

    if (owner)
    {
        SplitReservePump(Device, Parent);
    }
}

// Completion routine of every chunk, allocated or reserve.
VOID EvtChildRequestCompleted(WDFREQUEST ChildRequest,
                              WDFIOTARGET Target,
                              PWDF_REQUEST_COMPLETION_PARAMS Params,
                              WDFCONTEXT Context)
{
    WDFREQUEST parent = (WDFREQUEST)Context;
    PPARENT_REQUEST_CONTEXT parentCtx = GetParentContext(parent);
    PCHILD_REQUEST_CONTEXT childCtx = GetChildContext(ChildRequest);
    PIRP childIrp = WdfRequestWdmGetIrp(ChildRequest);

    UNREFERENCED_PARAMETER(Params);

    // Take status and byte count straight from the IRP: the request was formatted
    // from a WDM stack location, so the framework has no typed completion parameters.
    SplitRecordResult(parentCtx,
                      childCtx->Offset,
                      childCtx->Length,
                      childIrp->IoStatus.Status,
                      childIrp->IoStatus.Information);

    if (childCtx->IsReserve)
    {
        WDFDEVICE device = WdfIoTargetGetDevice(Target);
        PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(device);
        PVOID self = KeGetCurrentThread();

        // Detach the reserve MDL and drop any mapping a lower driver made of it.
        childIrp->MdlAddress = NULL;
        MmPrepareMdlForReuse(devCtx->ReserveMdl);

        // Cannot reach zero: the pump holds its own reference on the parent.
        InterlockedDecrement(&parentCtx->OutstandingChildren);

        if (InterlockedCompareExchangePointer(&devCtx->ReserveSender, SPLIT_RESERVE_DONE(self), self) == self)
        {
            // Completed in the context of the thread that is sending it: that
            // thread continues the pump (see SplitReservePump).
            return;
        }

        SplitReservePump(device, parent);
        return;
    }

    SplitFreeChild(ChildRequest);
    SplitReleaseParent(parent, parentCtx);
}

// Common handler for reads and writes.
static VOID SplitDispatch(WDFQUEUE Queue, WDFREQUEST Request, size_t Length, BOOLEAN IsWrite)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    WDFIOTARGET target = WdfDeviceGetIoTarget(device);
    PFILTER_DEVICE_CONTEXT devCtx = GetDeviceContext(device);
    PPARENT_REQUEST_CONTEXT parentCtx;
    WDF_REQUEST_PARAMETERS params;
    PMDL parentMdl = NULL;
    size_t limit = NO_TRANSFER_LIMIT;

    // FAST PATH: splitting is off, the disk has no limit, or the request fits.
    if (!SplitIsNeeded(devCtx, Request, Length, &parentMdl, &limit))
    {
        SplitForward(Request, target);
        return;
    }

    // SPLIT PATH. The parent context is part of every request object of this device
    // (WdfDeviceInitSetRequestAttributes), so nothing is allocated for it here.
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);

    parentCtx = GetParentContext(Request);
    parentCtx->Self = Request;
    parentCtx->Mdl = parentMdl;
    parentCtx->BaseVa = (PUCHAR)MmGetMdlVirtualAddress(parentMdl);
    parentCtx->DeviceOffset = IsWrite ? params.Parameters.Write.DeviceOffset : params.Parameters.Read.DeviceOffset;
    parentCtx->Length = (ULONG)Length;
    parentCtx->NextOffset = 0;
    parentCtx->Limit = limit; // One consistent pair for the whole parent
    parentCtx->SectorSize = devCtx->SectorSize;
    parentCtx->IsWrite = IsWrite;
    parentCtx->FinalStatus = STATUS_SUCCESS;
    parentCtx->ValidPrefix = (LONG)(ULONG)Length;

    // One reference for this function (or for the reserve pump it hands over to), so
    // the parent cannot complete while chunks are still being issued.
    parentCtx->OutstandingChildren = 1;

    // Stop issuing chunks once one has failed: the parent fails anyway.
    while (parentCtx->NextOffset < parentCtx->Length && parentCtx->FinalStatus == STATUS_SUCCESS)
    {
        ULONG offset = parentCtx->NextOffset;
        ULONG length = SplitChunkLength(parentCtx, offset, NO_TRANSFER_LIMIT);

        if (SplitSendChunk(target, Request, offset, length) == STATUS_INSUFFICIENT_RESOURCES)
        {
            // Out of memory. Chunks already sent keep running; the rest goes out
            // one at a time through the reserve.
            SplitEnterReserve(device, Request);
            return;
        }

        parentCtx->NextOffset = offset + length;
    }

    SplitReleaseParent(Request, parentCtx);
}

VOID EvtIoRead(WDFQUEUE Queue, WDFREQUEST Request, size_t Length)
{
    SplitDispatch(Queue, Request, Length, FALSE);
}

VOID EvtIoWrite(WDFQUEUE Queue, WDFREQUEST Request, size_t Length)
{
    SplitDispatch(Queue, Request, Length, TRUE);
}
