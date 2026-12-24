#include "precomp.h"

extern "C"
{
#include "osdep.h"
#include "virtio_pci.h"
#include "VirtIO.h"
}

#include <devpkey.h>
#include <wdmguid.h>

#define VIOSND_MAX_BARS                PCI_TYPE0_ADDRESSES
#define VIOSND_CONTROL_TIMEOUT_MS      5000u
#define VIOSND_RESET_TIMEOUT_MS        1000u
#define VIOSND_CONTROL_POLL_DELAY_US   1000u
#define VIOSND_CONTROL_RENOTIFY_US     100000u
#define VIOSND_MAX_PCM_STREAMS         64u
#define VIOSND_EVENT_BUFFER_COUNT      8u
#define VIOSND_EVENT_POLL_BUDGET       8u
#define VIOSND_PCM_INFO_RETRY_COUNT    8u
#define VIOSND_PCM_INFO_RETRY_DELAY_MS 100u
#define VIOSND_TX_MUTEX_TIMEOUT_MS     100u
#define PORT_MASK                      0xFFFF

typedef struct _VIOSND_BAR
{
    BOOLEAN Present;
    BOOLEAN PortSpace;
    PHYSICAL_ADDRESS BasePA;
    ULONG Length;
    PVOID BaseVA;
} VIOSND_BAR, *PVIOSND_BAR;

typedef struct _VIOSND_DMA_BLOCK
{
    PVOID Va;
    PHYSICAL_ADDRESS LogicalAddress;
    SIZE_T Size;
    SINGLE_LIST_ENTRY Entry;
} VIOSND_DMA_BLOCK, *PVIOSND_DMA_BLOCK;

typedef struct _VIOSND_EVENT_BUFFER
{
    VIRTIO_SND_EVENT *EventVa;
    PHYSICAL_ADDRESS EventPa;
} VIOSND_EVENT_BUFFER, *PVIOSND_EVENT_BUFFER;

struct _VIOSND_DEVICE
{
    LONG References;
    PVIOSND_DEVICE DeferredNext;
    WCHAR InstanceId[200]; // MAX_DEVICE_ID_LEN, including the terminator.
    ULONG InstanceIdSize;
    VIOSND_STREAMS Streams;
    PDEVICE_OBJECT DeviceObject;
    PDEVICE_OBJECT PhysicalDeviceObject;
    BUS_INTERFACE_STANDARD PciBus;
    BOOLEAN PciBusInterfaceValid;
    PCI_COMMON_HEADER PciHeader;
    VIOSND_BAR Bars[VIOSND_MAX_BARS];
    SINGLE_LIST_ENTRY DmaBlocks;
    KSPIN_LOCK DmaLock;
    PDMA_ADAPTER DmaAdapter;
    ULONG DmaMapRegisters;
    VirtIODevice Vdev;
    BOOLEAN VirtioInitialized;
    struct virtqueue *Queues[VIRTIO_SND_VQ_MAX];
    KSPIN_LOCK NotifyLock;
    KEVENT SurpriseRemoval;
    BOOLEAN FunctionResetPending;
    KMUTEX ControlQueueMutex;
    KMUTEX TxQueueMutex;
    KMUTEX RxQueueMutex;
    KMUTEX EventQueueMutex;
    VIRTIO_SND_CONFIG Config;
    u64 RenderRates;
    struct _VIOSND_CONTROL_MESSAGE *PendingControl;
    ULONG PendingPcm[2];
    VIOSND_EVENT_BUFFER EventBuffers[VIOSND_EVENT_BUFFER_COUNT];
    ULONG EventBufferCount;
};

static FAST_MUTEX ViosndDeferredLock;
static PVIOSND_DEVICE ViosndDeferredDevices;

VOID ViosndInitializeDeferredDevices()
{
    ExInitializeFastMutex(&ViosndDeferredLock);
}

static VOID ViosndReclaimDeferredDevices(_Inout_ PVIOSND_DEVICE Device);

static NTSTATUS ViosndPnpCompletion(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp, _In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

typedef struct _VIOSND_CONTROL_MESSAGE
{
    PVOID RequestVa;
    PHYSICAL_ADDRESS RequestPa;
    ULONG RequestLength;
    PVOID ResponseVa;
    PHYSICAL_ADDRESS ResponsePa;
    ULONG ResponseLength;
} VIOSND_CONTROL_MESSAGE, *PVIOSND_CONTROL_MESSAGE;

struct _VIOSND_PCM_IO
{
    PVOID RequestVa;
    PHYSICAL_ADDRESS RequestPa;
    ULONG RequestLength;
    PVOID AudioVa;
    PHYSICAL_ADDRESS AudioPa;
    ULONG MaxAudioLength;
    VIRTIO_SND_PCM_STATUS *StatusVa;
    PHYSICAL_ADDRESS StatusPa;
    ULONG AudioLength;
    ULONG SourceLength;
    ULONG PacketNumber;
    ULONG StreamId;
};

static u8 ViosndReadByte(_In_ ULONG_PTR Register)
{
    if (Register & ~PORT_MASK)
    {
        return READ_REGISTER_UCHAR((volatile UCHAR *)Register);
    }
    return READ_PORT_UCHAR((PUCHAR)Register);
}

static u16 ViosndReadWord(_In_ ULONG_PTR Register)
{
    if (Register & ~PORT_MASK)
    {
        return READ_REGISTER_USHORT((volatile USHORT *)Register);
    }
    return READ_PORT_USHORT((PUSHORT)Register);
}

static u32 ViosndReadDword(_In_ ULONG_PTR Register)
{
    if (Register & ~PORT_MASK)
    {
        return READ_REGISTER_ULONG((volatile ULONG *)Register);
    }
    return READ_PORT_ULONG((PULONG)Register);
}

static VOID ViosndWriteByte(_In_ ULONG_PTR Register, _In_ u8 Value)
{
    if (Register & ~PORT_MASK)
    {
        WRITE_REGISTER_UCHAR((volatile UCHAR *)Register, Value);
    }
    else
    {
        WRITE_PORT_UCHAR((PUCHAR)Register, Value);
    }
}

static VOID ViosndWriteWord(_In_ ULONG_PTR Register, _In_ u16 Value)
{
    if (Register & ~PORT_MASK)
    {
        WRITE_REGISTER_USHORT((volatile USHORT *)Register, Value);
    }
    else
    {
        WRITE_PORT_USHORT((PUSHORT)Register, Value);
    }
}

static VOID ViosndWriteDword(_In_ ULONG_PTR Register, _In_ u32 Value)
{
    if (Register & ~PORT_MASK)
    {
        WRITE_REGISTER_ULONG((volatile ULONG *)Register, Value);
    }
    else
    {
        WRITE_PORT_ULONG((PULONG)Register, Value);
    }
}

static void *ViosndAllocateDmaBuffer(_Inout_ PVIOSND_DEVICE Device,
                                     _In_ size_t Size,
                                     _Out_ PPHYSICAL_ADDRESS LogicalAddress)
{
    PVIOSND_DMA_BLOCK block;
    SIZE_T roundedSize = ROUND_TO_PAGES(Size);

    LogicalAddress->QuadPart = 0;
    if (Device->DmaAdapter == NULL || roundedSize > MAXULONG)
    {
        return NULL;
    }

    block = (PVIOSND_DMA_BLOCK)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(*block), VIOSND_POOL_TAG);
    if (block == NULL)
    {
        return NULL;
    }
    RtlZeroMemory(block, sizeof(*block));

    block->Va = Device->DmaAdapter->DmaOperations->AllocateCommonBuffer(Device->DmaAdapter,
                                                                        (ULONG)roundedSize,
                                                                        &block->LogicalAddress,
                                                                        FALSE);
    if (block->Va == NULL)
    {
        ExFreePoolWithTag(block, VIOSND_POOL_TAG);
        return NULL;
    }

    block->Size = roundedSize;
    RtlZeroMemory(block->Va, roundedSize);
    KIRQL irql;
    KeAcquireSpinLock(&Device->DmaLock, &irql);
    PushEntryList(&Device->DmaBlocks, &block->Entry);
    KeReleaseSpinLock(&Device->DmaLock, irql);
    *LogicalAddress = block->LogicalAddress;
    return block->Va;
}

static VOID ViosndFreeDmaBuffer(_Inout_ PVIOSND_DEVICE Device, _In_opt_ void *Virt)
{
    PSINGLE_LIST_ENTRY previous;
    PSINGLE_LIST_ENTRY current;

    if (Virt == NULL)
    {
        return;
    }

    KIRQL irql;
    KeAcquireSpinLock(&Device->DmaLock, &irql);
    previous = &Device->DmaBlocks;
    current = Device->DmaBlocks.Next;

    while (current != NULL)
    {
        PVIOSND_DMA_BLOCK block = CONTAINING_RECORD(current, VIOSND_DMA_BLOCK, Entry);
        if (block->Va == Virt)
        {
            previous->Next = current->Next;
            KeReleaseSpinLock(&Device->DmaLock, irql);
            if (Device->DmaAdapter != NULL)
            {
                Device->DmaAdapter->DmaOperations->FreeCommonBuffer(Device->DmaAdapter,
                                                                    (ULONG)block->Size,
                                                                    block->LogicalAddress,
                                                                    block->Va,
                                                                    FALSE);
            }
            ExFreePoolWithTag(block, VIOSND_POOL_TAG);
            return;
        }
        previous = current;
        current = current->Next;
    }
    KeReleaseSpinLock(&Device->DmaLock, irql);
}

static ULONGLONG ViosndGetDmaAddress(_Inout_ PVIOSND_DEVICE Device, _In_ void *Virt)
{
    ULONG_PTR va = (ULONG_PTR)Virt;
    KIRQL irql;
    KeAcquireSpinLock(&Device->DmaLock, &irql);
    PSINGLE_LIST_ENTRY current = Device->DmaBlocks.Next;

    while (current != NULL)
    {
        PVIOSND_DMA_BLOCK block = CONTAINING_RECORD(current, VIOSND_DMA_BLOCK, Entry);
        ULONG_PTR start = (ULONG_PTR)block->Va;
        ULONG_PTR end = start + block->Size;

        if (va >= start && va < end)
        {
            ULONGLONG address = block->LogicalAddress.QuadPart + (va - start);
            KeReleaseSpinLock(&Device->DmaLock, irql);
            return address;
        }
        current = current->Next;
    }

    KeReleaseSpinLock(&Device->DmaLock, irql);
    return 0;
}

static void *ViosndAllocContiguous(_In_ void *Context, _In_ size_t Size)
{
    PHYSICAL_ADDRESS logicalAddress;

    return ViosndAllocateDmaBuffer((PVIOSND_DEVICE)Context, Size, &logicalAddress);
}

static VOID ViosndFreeContiguous(_In_ void *Context, _In_ void *Virt)
{
    ViosndFreeDmaBuffer((PVIOSND_DEVICE)Context, Virt);
}

static ULONGLONG ViosndGetPhysicalAddress(_In_ void *Context, _In_ void *Virt)
{
    return ViosndGetDmaAddress((PVIOSND_DEVICE)Context, Virt);
}

static void *ViosndAllocNonPaged(_In_ void *Context, _In_ size_t Size)
{
    UNREFERENCED_PARAMETER(Context);
    PVOID address = ExAllocatePoolUninitialized(NonPagedPoolNx, Size, VIOSND_POOL_TAG);
    if (address != NULL)
    {
        RtlZeroMemory(address, Size);
    }
    return address;
}

static VOID ViosndFreeNonPaged(_In_ void *Context, _In_ void *Address)
{
    UNREFERENCED_PARAMETER(Context);
    if (Address != NULL)
    {
        ExFreePoolWithTag(Address, VIOSND_POOL_TAG);
    }
}

static int ViosndReadPciConfig(_In_ PVIOSND_DEVICE Device,
                               _In_ int Where,
                               _Out_writes_bytes_(Length) void *Buffer,
                               _In_ ULONG Length)
{
    ULONG read;

    if (!Device->PciBusInterfaceValid)
    {
        return -1;
    }

    read = Device->PciBus.GetBusData(Device->PciBus.Context, PCI_WHICHSPACE_CONFIG, Buffer, Where, Length);
    return read == Length ? 0 : -1;
}

static int ViosndReadConfigByte(_In_ void *Context, _In_ int Where, _Out_ u8 *Value)
{
    return ViosndReadPciConfig((PVIOSND_DEVICE)Context, Where, Value, sizeof(*Value));
}

static int ViosndReadConfigWord(_In_ void *Context, _In_ int Where, _Out_ u16 *Value)
{
    return ViosndReadPciConfig((PVIOSND_DEVICE)Context, Where, Value, sizeof(*Value));
}

static int ViosndReadConfigDword(_In_ void *Context, _In_ int Where, _Out_ u32 *Value)
{
    return ViosndReadPciConfig((PVIOSND_DEVICE)Context, Where, Value, sizeof(*Value));
}

static size_t ViosndGetResourceLength(_In_ void *Context, _In_ int Bar)
{
    PVIOSND_DEVICE device = (PVIOSND_DEVICE)Context;

    if (Bar < 0 || Bar >= VIOSND_MAX_BARS || !device->Bars[Bar].Present)
    {
        return 0;
    }

    return device->Bars[Bar].Length;
}

static void *ViosndMapAddressRange(_In_ void *Context, _In_ int Bar, _In_ size_t Offset, _In_ size_t MaxLength)
{
    PVIOSND_DEVICE device = (PVIOSND_DEVICE)Context;
    PVIOSND_BAR bar;

    UNREFERENCED_PARAMETER(MaxLength);

    if (Bar < 0 || Bar >= VIOSND_MAX_BARS || !device->Bars[Bar].Present)
    {
        return NULL;
    }

    bar = &device->Bars[Bar];
    if (Offset >= bar->Length)
    {
        return NULL;
    }

    if (bar->PortSpace)
    {
        return (PVOID)(ULONG_PTR)(bar->BasePA.QuadPart + Offset);
    }

    if (bar->BaseVA == NULL)
    {
        bar->BaseVA = MmMapIoSpaceEx(bar->BasePA, bar->Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (bar->BaseVA == NULL)
        {
            return NULL;
        }
    }

    return (PUCHAR)bar->BaseVA + Offset;
}

static u16 ViosndGetMsixVector(_In_ void *Context, _In_ int Queue)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Queue);
    return VIRTIO_MSI_NO_VECTOR;
}

static VOID ViosndSleep(_In_ void *Context, _In_ unsigned int Milliseconds)
{
    UNREFERENCED_PARAMETER(Context);

    if (KeGetCurrentIrql() <= APC_LEVEL)
    {
        LARGE_INTEGER interval;
        interval.QuadPart = Int32x32To64((LONG)Milliseconds, -10000);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
    else
    {
        KeStallExecutionProcessor(Milliseconds * 1000);
    }
}

static VirtIOSystemOps ViosndSystemOps = {ViosndReadByte,
                                          ViosndReadWord,
                                          ViosndReadDword,
                                          ViosndWriteByte,
                                          ViosndWriteWord,
                                          ViosndWriteDword,
                                          ViosndAllocContiguous,
                                          ViosndFreeContiguous,
                                          ViosndGetPhysicalAddress,
                                          ViosndAllocNonPaged,
                                          ViosndFreeNonPaged,
                                          ViosndReadConfigByte,
                                          ViosndReadConfigWord,
                                          ViosndReadConfigDword,
                                          ViosndGetResourceLength,
                                          ViosndMapAddressRange,
                                          ViosndGetMsixVector,
                                          ViosndSleep};

static VOID ViosndFreeControlBuffer(_Inout_ PVIOSND_DEVICE Device, _In_opt_ PVOID Buffer);

static NTSTATUS ViosndInitializeEventQueue(_Inout_ PVIOSND_DEVICE Device);

// Serialize the last queue doorbell with surprise removal. The worker cannot
// take Streams.Mutex because the PnP path holds it while joining the worker.
static VOID ViosndKickQueue(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG Index, _In_ BOOLEAN Force)
{
#if defined(_ARM64_) || defined(ARM64)
    Force = Force || Index == VIRTIO_SND_VQ_TX || Index == VIRTIO_SND_VQ_RX;
#endif
    KIRQL irql;
    KeAcquireSpinLock(&Device->NotifyLock, &irql);
    if (!KeReadStateEvent(&Device->SurpriseRemoval))
    {
        if (Force)
        {
            virtqueue_kick_always(Device->Queues[Index]);
        }
        else
        {
            virtqueue_kick(Device->Queues[Index]);
        }
    }
    KeReleaseSpinLock(&Device->NotifyLock, irql);
}

static VOID ViosndPublishDmaWrites()
{
    KeMemoryBarrier();
#if defined(_ARM64_) || defined(ARM64)
    __dmb(_ARM64_BARRIER_SY);
    KeMemoryBarrier();
#endif
}

static NTSTATUS ViosndAcquireTxQueue(_Inout_ PVIOSND_DEVICE Device, _In_z_ PCSTR Operation)
{
    LARGE_INTEGER timeout;
    NTSTATUS status;

    timeout.QuadPart = -(10LL * 1000LL * VIOSND_TX_MUTEX_TIMEOUT_MS);
    status = KeWaitForSingleObject(&Device->TxQueueMutex, Executive, KernelMode, FALSE, &timeout);
    if (status == STATUS_TIMEOUT)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: tx queue mutex timeout op=%s\n", Operation);
        return STATUS_IO_TIMEOUT;
    }

    return status;
}

VOID ViosndNotifyPcm(_Inout_ PVIOSND_DEVICE Device, _In_ BOOLEAN Capture, _In_ BOOLEAN Force)
{
    PKMUTEX mutex = Capture ? &Device->RxQueueMutex : &Device->TxQueueMutex;

    KeWaitForSingleObject(mutex, Executive, KernelMode, FALSE, NULL);
    ViosndPublishDmaWrites();
    ViosndKickQueue(Device, Capture ? VIRTIO_SND_VQ_RX : VIRTIO_SND_VQ_TX, Force);
    KeReleaseMutex(mutex, FALSE);
}

static NTSTATUS ViosndSendSynchronousPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    KEVENT event;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoSetCompletionRoutine(Irp, ViosndPnpCompletion, &event, TRUE, TRUE, TRUE);

    status = IoCallDriver(DeviceObject, Irp);
    if (status == STATUS_PENDING)
    {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = Irp->IoStatus.Status;
    }

    return status;
}

static NTSTATUS ViosndQueryBusInterface(_In_ PVIOSND_DEVICE Device,
                                        _In_ const GUID *Type,
                                        _In_ USHORT Size,
                                        _Out_ PINTERFACE Interface)
{
    PIRP irp;
    PIO_STACK_LOCATION stack;
    NTSTATUS status;

    if (Device->PhysicalDeviceObject == NULL)
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    irp = IoAllocateIrp(Device->PhysicalDeviceObject->StackSize, FALSE);
    if (irp == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    stack = IoGetNextIrpStackLocation(irp);
    stack->MajorFunction = IRP_MJ_PNP;
    stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    stack->Parameters.QueryInterface.InterfaceType = (LPGUID)Type;
    stack->Parameters.QueryInterface.Size = Size;
    stack->Parameters.QueryInterface.Version = 1;
    stack->Parameters.QueryInterface.Interface = Interface;
    stack->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    status = ViosndSendSynchronousPnp(Device->PhysicalDeviceObject, irp);
    IoFreeIrp(irp);

    return status;
}

static NTSTATUS ViosndReadPciHeader(_Inout_ PVIOSND_DEVICE Device)
{
    if (ViosndReadPciConfig(Device, 0, &Device->PciHeader, sizeof(Device->PciHeader)) != 0)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS ViosndInitializeDmaAdapter(_Inout_ PVIOSND_DEVICE Device)
{
    DEVICE_DESCRIPTION description;

    if (Device->PhysicalDeviceObject == NULL)
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    RtlZeroMemory(&description, sizeof(description));
    description.Version = DEVICE_DESCRIPTION_VERSION;
    description.Master = TRUE;
    description.ScatterGather = TRUE;
    description.Dma32BitAddresses = FALSE;
    description.Dma64BitAddresses = TRUE;
    description.InterfaceType = PCIBus;
    description.DmaWidth = Width64Bits;
    description.DmaSpeed = Compatible;
    description.MaximumLength = 0x0FFFFFFF;

    Device->DmaAdapter = IoGetDmaAdapter(Device->PhysicalDeviceObject, &description, &Device->DmaMapRegisters);
    if (Device->DmaAdapter == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: DMA adapter initialized mapRegisters=%u\n",
               Device->DmaMapRegisters);
    return STATUS_SUCCESS;
}

static NTSTATUS ViosndMapBars(_Inout_ PVIOSND_DEVICE Device, _In_ PRESOURCELIST ResourceList)
{
    ULONG count;

    count = ResourceList->NumberOfEntriesOfType(CmResourceTypeMemory);
    for (ULONG i = 0; i < count; ++i)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor;
        int barIndex;

        descriptor = ResourceList->FindTranslatedEntry(CmResourceTypeMemory, i);
        if (descriptor == NULL)
        {
            continue;
        }

        barIndex = virtio_get_bar_index(&Device->PciHeader, descriptor->u.Memory.Start);
        if (barIndex < 0 || barIndex >= VIOSND_MAX_BARS)
        {
            continue;
        }

        Device->Bars[barIndex].Present = TRUE;
        Device->Bars[barIndex].PortSpace = FALSE;
        Device->Bars[barIndex].BasePA = descriptor->u.Memory.Start;
        Device->Bars[barIndex].Length = descriptor->u.Memory.Length;
    }

    count = ResourceList->NumberOfEntriesOfType(CmResourceTypePort);
    for (ULONG i = 0; i < count; ++i)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor;
        int barIndex;

        descriptor = ResourceList->FindTranslatedEntry(CmResourceTypePort, i);
        if (descriptor == NULL)
        {
            continue;
        }

        barIndex = virtio_get_bar_index(&Device->PciHeader, descriptor->u.Port.Start);
        if (barIndex < 0 || barIndex >= VIOSND_MAX_BARS)
        {
            continue;
        }

        Device->Bars[barIndex].Present = TRUE;
        Device->Bars[barIndex].PortSpace = TRUE;
        Device->Bars[barIndex].BasePA = descriptor->u.Port.Start;
        Device->Bars[barIndex].Length = descriptor->u.Port.Length;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS ViosndInitVirtio(_Inout_ PVIOSND_DEVICE Device)
{
    NTSTATUS status;
    u64 features;

    status = virtio_device_initialize(&Device->Vdev, &ViosndSystemOps, Device, false);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    virtio_device_reset(&Device->Vdev);
    if (Device->InstanceIdSize != 0 && virtio_get_status(&Device->Vdev) == 0)
    {
        ViosndReclaimDeferredDevices(Device);
    }
    virtio_add_status(&Device->Vdev, VIRTIO_CONFIG_S_ACKNOWLEDGE);
    virtio_add_status(&Device->Vdev, VIRTIO_CONFIG_S_DRIVER);

    features = virtio_get_features(&Device->Vdev);
    VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: host features=0x%llx\n", features);
    // Both vrings and payloads use logical addresses from AllocateCommonBuffer.
    features &= (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_F_ACCESS_PLATFORM);
    VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: driver features=0x%llx\n", features);

    status = virtio_set_features(&Device->Vdev, features);
    if (!NT_SUCCESS(status))
    {
        goto Fail;
    }

    status = virtio_find_queues(&Device->Vdev, VIRTIO_SND_VQ_MAX, Device->Queues);
    if (!NT_SUCCESS(status))
    {
        goto Fail;
    }

    // All four queues are polled. Avoid injecting interrupts with no ISR.
    for (ULONG i = 0; i < VIRTIO_SND_VQ_MAX; ++i)
    {
        virtqueue_disable_cb(Device->Queues[i]);
    }
    virtio_device_ready(&Device->Vdev);
    status = ViosndInitializeEventQueue(Device);
    if (!NT_SUCCESS(status))
    {
        goto Fail;
    }

    Device->VirtioInitialized = TRUE;
    // controls is present only when VIRTIO_SND_F_CTLS was negotiated.
    virtio_get_config(&Device->Vdev, 0, &Device->Config, FIELD_OFFSET(VIRTIO_SND_CONFIG, controls));

    return STATUS_SUCCESS;

Fail:
    virtio_device_reset(&Device->Vdev);
    for (ULONG i = 0; i < VIOSND_EVENT_BUFFER_COUNT; ++i)
    {
        ViosndFreeControlBuffer(Device, Device->EventBuffers[i].EventVa);
        Device->EventBuffers[i].EventVa = NULL;
    }
    Device->EventBufferCount = 0;
    virtio_delete_queues(&Device->Vdev);
    virtio_device_shutdown(&Device->Vdev);
    return status;
}

static PVOID ViosndAllocControlBuffer(_Inout_ PVIOSND_DEVICE Device,
                                      _In_ ULONG Size,
                                      _Out_ PPHYSICAL_ADDRESS LogicalAddress)
{
    return ViosndAllocateDmaBuffer(Device, Size, LogicalAddress);
}

static VOID ViosndFreeControlBuffer(_Inout_ PVIOSND_DEVICE Device, _In_opt_ PVOID Buffer)
{
    ViosndFreeDmaBuffer(Device, Buffer);
}

static NTSTATUS ViosndPostEventBufferLocked(_Inout_ PVIOSND_DEVICE Device, _Inout_ PVIOSND_EVENT_BUFFER Buffer)
{
    VirtIOBufferDescriptor sg;

    if (Device->Queues[VIRTIO_SND_VQ_EVENT] == NULL || Buffer->EventVa == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(Buffer->EventVa, sizeof(*Buffer->EventVa));
    sg.physAddr = Buffer->EventPa;
    sg.length = sizeof(*Buffer->EventVa);

    if (virtqueue_add_buf(Device->Queues[VIRTIO_SND_VQ_EVENT], &sg, 0, 1, Buffer, NULL, 0) < 0)
    {
        return STATUS_DEVICE_BUSY;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS ViosndInitializeEventQueue(_Inout_ PVIOSND_DEVICE Device)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Device->Queues[VIRTIO_SND_VQ_EVENT] == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    KeWaitForSingleObject(&Device->EventQueueMutex, Executive, KernelMode, FALSE, NULL);

    for (ULONG i = 0; i < VIOSND_EVENT_BUFFER_COUNT; ++i)
    {
        Device->EventBuffers[i].EventVa = (VIRTIO_SND_EVENT *)ViosndAllocControlBuffer(Device,
                                                                                       sizeof(VIRTIO_SND_EVENT),
                                                                                       &Device->EventBuffers[i].EventPa);
        if (Device->EventBuffers[i].EventVa == NULL)
        {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        status = ViosndPostEventBufferLocked(Device, &Device->EventBuffers[i]);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        Device->EventBufferCount++;
    }

    if (NT_SUCCESS(status))
    {
        ViosndKickQueue(Device, VIRTIO_SND_VQ_EVENT, FALSE);
    }

    KeReleaseMutex(&Device->EventQueueMutex, FALSE);
    return status;
}

VOID ViosndPollEvents(_Inout_ PVIOSND_DEVICE Device)
{
    unsigned int usedLength;
    ULONG processed = 0;

    if (Device == NULL || Device->Queues[VIRTIO_SND_VQ_EVENT] == NULL)
    {
        return;
    }

    KeWaitForSingleObject(&Device->EventQueueMutex, Executive, KernelMode, FALSE, NULL);

    for (;;)
    {
        PVIOSND_EVENT_BUFFER buffer;

        if (processed >= VIOSND_EVENT_POLL_BUDGET)
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_WARNING_LEVEL,
                       "viosnd: event poll budget exhausted count=%u\n",
                       processed);
            break;
        }

        buffer = (PVIOSND_EVENT_BUFFER)virtqueue_get_buf(Device->Queues[VIRTIO_SND_VQ_EVENT], &usedLength);
        if (buffer == NULL)
        {
            break;
        }
        processed++;

        KeMemoryBarrier();
        if (buffer->EventVa != NULL && usedLength >= sizeof(VIRTIO_SND_EVENT))
        {
            switch (buffer->EventVa->hdr.code)
            {
                case VIRTIO_SND_EVT_PCM_PERIOD_ELAPSED:
                    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                               DPFLTR_TRACE_LEVEL,
                               "viosnd: event PERIOD_ELAPSED stream=%u\n",
                               buffer->EventVa->data);
                    break;
                case VIRTIO_SND_EVT_PCM_XRUN:
                    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                               DPFLTR_ERROR_LEVEL,
                               "viosnd: event XRUN stream=%u\n",
                               buffer->EventVa->data);
                    break;
                case VIRTIO_SND_EVT_JACK_CONNECTED:
                case VIRTIO_SND_EVT_JACK_DISCONNECTED:
                    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                               DPFLTR_TRACE_LEVEL,
                               "viosnd: event jack code=0x%x data=%u\n",
                               buffer->EventVa->hdr.code,
                               buffer->EventVa->data);
                    break;
                default:
                    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                               DPFLTR_WARNING_LEVEL,
                               "viosnd: unexpected event code=0x%x data=%u length=%u\n",
                               buffer->EventVa->hdr.code,
                               buffer->EventVa->data,
                               usedLength);
                    break;
            }
        }

        if (NT_SUCCESS(ViosndPostEventBufferLocked(Device, buffer)))
        {
            ViosndKickQueue(Device, VIRTIO_SND_VQ_EVENT, FALSE);
        }
    }

    KeReleaseMutex(&Device->EventQueueMutex, FALSE);
}

static VOID ViosndFreeControlMessage(_Inout_ PVIOSND_DEVICE Device, _In_opt_ PVIOSND_CONTROL_MESSAGE Message)
{
    if (Message == NULL)
    {
        return;
    }

    ViosndFreeControlBuffer(Device, Message->RequestVa);
    ViosndFreeControlBuffer(Device, Message->ResponseVa);
    ExFreePoolWithTag(Message, VIOSND_POOL_TAG);
}

// QEMU 8.2.2 writes every PCM_INFO record but reports only the status header.
// Accept this quirk only for an exact match of its initial stream configuration.
static BOOLEAN ViosndIsQemu82PcmInfo(_In_ const VIRTIO_SND_QUERY_INFO *Query,
                                     _In_reads_bytes_(Length) const VIRTIO_SND_HDR *Response,
                                     _In_ ULONG Length)
{
    if (Response->code != VIRTIO_SND_S_OK || Query->start_id != 0 || Query->size != sizeof(VIRTIO_SND_PCM_INFO) ||
        Query->count == 0 || Query->count > VIOSND_MAX_PCM_STREAMS ||
        Length != sizeof(*Response) + Query->count * sizeof(VIRTIO_SND_PCM_INFO))
    {
        return FALSE;
    }

    VIRTIO_SND_PCM_INFO expected = {};
    expected.formats = (1ULL << VIRTIO_SND_PCM_FMT_S8) | (1ULL << VIRTIO_SND_PCM_FMT_U8) |
                       (1ULL << VIRTIO_SND_PCM_FMT_S16) | (1ULL << VIRTIO_SND_PCM_FMT_U16) |
                       (1ULL << VIRTIO_SND_PCM_FMT_S32) | (1ULL << VIRTIO_SND_PCM_FMT_U32) |
                       (1ULL << VIRTIO_SND_PCM_FMT_FLOAT);
    expected.rates = (1ULL << (VIRTIO_SND_PCM_RATE_384000 + 1)) - 1;
    expected.channels_min = 1;
    expected.channels_max = 2;

    const u8 *records = (const u8 *)(Response + 1);
    for (ULONG i = 0; i < Query->count; ++i)
    {
        expected.direction = i < (Query->count + 1) / 2 ? VIRTIO_SND_D_OUTPUT : VIRTIO_SND_D_INPUT;
        if (!RtlEqualMemory(records + i * sizeof(expected), &expected, sizeof(expected)))
        {
            return FALSE;
        }
    }
    return TRUE;
}

_Success_(return >= 0) static NTSTATUS ViosndControlCommand(_Inout_ PVIOSND_DEVICE Device,
                                                            _In_reads_bytes_(RequestLength) const VOID *Request,
                                                            _In_ ULONG RequestLength,
                                                            _Out_writes_bytes_(ResponseLength) VOID *Response,
                                                            _In_range_(sizeof(VIRTIO_SND_HDR),
                                                                       MAXULONG) ULONG ResponseLength)
{
    PVIOSND_CONTROL_MESSAGE message;
    VirtIOBufferDescriptor sg[2];
    ULONG64 qpc;
    ULONGLONG started;
    ULONG elapsedUs = 0;
    ULONG nextNotifyUs = VIOSND_CONTROL_RENOTIFY_US;
    unsigned int usedLength = 0;
    PVOID used;
    int result;
    BOOLEAN lockHeld = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    if (Device->Queues[VIRTIO_SND_VQ_CONTROL] == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    message = (PVIOSND_CONTROL_MESSAGE)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(*message), VIOSND_POOL_TAG);
    if (message == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(message, sizeof(*message));
    message->RequestVa = ViosndAllocControlBuffer(Device, RequestLength, &message->RequestPa);
    message->ResponseVa = ViosndAllocControlBuffer(Device, ResponseLength, &message->ResponsePa);
    if (message->RequestVa == NULL || message->ResponseVa == NULL)
    {
        ViosndFreeControlMessage(Device, message);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message->RequestLength = RequestLength;
    message->ResponseLength = ResponseLength;
    RtlCopyMemory(message->RequestVa, Request, RequestLength);
    BOOLEAN pcmInfo = RequestLength == sizeof(VIRTIO_SND_QUERY_INFO) &&
                      ((const VIRTIO_SND_HDR *)Request)->code == VIRTIO_SND_R_PCM_INFO;
    if (pcmInfo)
    {
        // A partial write must not match the zero padding of a complete record.
        RtlFillMemory((PUCHAR)message->ResponseVa + sizeof(VIRTIO_SND_HDR),
                      ResponseLength - sizeof(VIRTIO_SND_HDR),
                      0xA5);
    }
    KeMemoryBarrier();

    sg[0].physAddr = message->RequestPa;
    sg[0].length = RequestLength;
    sg[1].physAddr = message->ResponsePa;
    sg[1].length = ResponseLength;

    KeWaitForSingleObject(&Device->ControlQueueMutex, Executive, KernelMode, FALSE, NULL);
    lockHeld = TRUE;

    if (KeReadStateEvent(&Device->SurpriseRemoval))
    {
        status = STATUS_DEVICE_REMOVED;
        goto Exit;
    }

    // A late START may have succeeded. Keep the request and its DMA buffers
    // until reset, and never issue another command against an unknown state.
    if (Device->PendingControl != NULL)
    {
        status = STATUS_IO_TIMEOUT;
        goto Exit;
    }

    result = virtqueue_add_buf(Device->Queues[VIRTIO_SND_VQ_CONTROL], sg, 1, 1, message, NULL, 0);
    if (result < 0)
    {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    started = KeQueryInterruptTimePrecise(&qpc);
    ViosndPublishDmaWrites();
    ViosndKickQueue(Device, VIRTIO_SND_VQ_CONTROL, TRUE);

    do
    {
        used = virtqueue_get_buf(Device->Queues[VIRTIO_SND_VQ_CONTROL], &usedLength);
        if (used != NULL)
        {
            BOOLEAN shortPcmInfo = pcmInfo && usedLength == sizeof(VIRTIO_SND_HDR);
            if (used != message || (usedLength != ResponseLength && !shortPcmInfo))
            {
                status = STATUS_DEVICE_PROTOCOL_ERROR;
                goto Exit;
            }
            KeMemoryBarrier();
            RtlCopyMemory(Response, message->ResponseVa, ResponseLength);
            if (shortPcmInfo && !ViosndIsQemu82PcmInfo((const VIRTIO_SND_QUERY_INFO *)Request,
                                                       (const VIRTIO_SND_HDR *)Response,
                                                       ResponseLength))
            {
                status = STATUS_DEVICE_PROTOCOL_ERROR;
                goto Exit;
            }
            if (((const VIRTIO_SND_HDR *)Request)->code >= VIRTIO_SND_R_PCM_INFO)
            {
                VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                           DPFLTR_ERROR_LEVEL,
                           "viosnd: control complete code=0x%x used=%u response0=0x%x\n",
                           ((const VIRTIO_SND_HDR *)Request)->code,
                           usedLength,
                           ((const VIRTIO_SND_HDR *)Response)->code);
            }
            status = STATUS_SUCCESS;
            ViosndFreeControlMessage(Device, message);
            message = NULL;
            goto Exit;
        }

        elapsedUs = (ULONG)((KeQueryInterruptTimePrecise(&qpc) - started) / 10);
        if (elapsedUs >= VIOSND_CONTROL_TIMEOUT_MS * 1000u)
        {
            break;
        }
        // Most local replies arrive before the first scheduler tick.
        if (elapsedUs < 25u)
        {
            YieldProcessor();
            continue;
        }
        if (elapsedUs >= nextNotifyUs)
        {
            ViosndKickQueue(Device, VIRTIO_SND_VQ_CONTROL, TRUE);
            nextNotifyUs = elapsedUs + VIOSND_CONTROL_RENOTIFY_US;
        }
        LARGE_INTEGER interval;
        interval.QuadPart = -(10LL * VIOSND_CONTROL_POLL_DELAY_US);
        if (KeWaitForSingleObject(&Device->SurpriseRemoval, Executive, KernelMode, FALSE, &interval) == STATUS_SUCCESS)
        {
            status = STATUS_DEVICE_REMOVED;
            break;
        }
    } while (TRUE);

    if (status != STATUS_DEVICE_REMOVED)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: control command timeout code=0x%x request=%u response=%u elapsedUs=%u\n",
                   ((const VIRTIO_SND_HDR *)Request)->code,
                   RequestLength,
                   ResponseLength,
                   elapsedUs);
        status = STATUS_IO_TIMEOUT;
    }
    // Cancelling the wait does not return the descriptor to the driver.
    Device->PendingControl = message;
    message = NULL;

Exit:
    if (lockHeld)
    {
        KeReleaseMutex(&Device->ControlQueueMutex, FALSE);
    }
    if (message != NULL)
    {
        ViosndFreeControlMessage(Device, message);
    }
    return status;
}

static NTSTATUS ViosndControlStatusCommandEx(_Inout_ PVIOSND_DEVICE Device,
                                             _In_reads_bytes_(RequestLength) const VOID *Request,
                                             _In_ ULONG RequestLength,
                                             _Out_opt_ PULONG ResponseCode)
{
    VIRTIO_SND_HDR response;
    NTSTATUS status = ViosndControlCommand(Device, Request, RequestLength, &response, sizeof(response));
    if (ResponseCode != NULL)
    {
        *ResponseCode = NT_SUCCESS(status) ? response.code : 0;
    }
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    switch (response.code)
    {
        case VIRTIO_SND_S_OK:
            return STATUS_SUCCESS;
        case VIRTIO_SND_S_NOT_SUPP:
            return STATUS_NOT_SUPPORTED;
        case VIRTIO_SND_S_IO_ERR:
            return STATUS_IO_DEVICE_ERROR;
        default:
            // Replaying START/STOP on an ambiguous reply may change the stream twice.
            return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static NTSTATUS ViosndControlStatusCommand(_Inout_ PVIOSND_DEVICE Device,
                                           _In_reads_bytes_(RequestLength) const VOID *Request,
                                           _In_ ULONG RequestLength)
{
    return ViosndControlStatusCommandEx(Device, Request, RequestLength, NULL);
}

static NTSTATUS ViosndPcmCommand(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG StreamId, _In_ ULONG Command)
{
    VIRTIO_SND_PCM_HDR request;
    NTSTATUS status;

    RtlZeroMemory(&request, sizeof(request));
    request.hdr.code = Command;
    request.stream_id = StreamId;

    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: pcm command begin stream=%u command=0x%x\n",
               StreamId,
               Command);
    status = ViosndControlStatusCommand(Device, &request, sizeof(request));
    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: pcm command done stream=%u command=0x%x status=0x%08x\n",
               StreamId,
               Command,
               status);
    return status;
}

NTSTATUS
ViosndCreateDevice(_In_ PDEVICE_OBJECT DeviceObject,
                   _In_ PDEVICE_OBJECT PhysicalDeviceObject,
                   _In_ PRESOURCELIST ResourceList,
                   _Outptr_ PVIOSND_DEVICE *Device)
{
    PVIOSND_DEVICE device;
    NTSTATUS status;

    *Device = NULL;
    device = (PVIOSND_DEVICE)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(*device), VIOSND_POOL_TAG);
    if (device == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(device, sizeof(*device));
    device->References = 1;
    KeInitializeMutex(&device->Streams.Mutex, 0);
    KeInitializeSpinLock(&device->DmaLock);
    KeInitializeSpinLock(&device->NotifyLock);
    KeInitializeEvent(&device->SurpriseRemoval, NotificationEvent, FALSE);
    KeInitializeMutex(&device->ControlQueueMutex, 0);
    KeInitializeMutex(&device->TxQueueMutex, 0);
    KeInitializeMutex(&device->RxQueueMutex, 0);
    KeInitializeMutex(&device->EventQueueMutex, 0);
    device->DeviceObject = DeviceObject;
    device->PhysicalDeviceObject = PhysicalDeviceObject;
    if (device->PhysicalDeviceObject != NULL)
    {
        ObReferenceObject(device->PhysicalDeviceObject);

        // Cache the instance ID while the PDO is live. Never match on a reused pointer.
        DEVPROPTYPE type;
        ULONG size;
        if (NT_SUCCESS(IoGetDevicePropertyData(PhysicalDeviceObject,
                                               &DEVPKEY_Device_InstanceId,
                                               LOCALE_NEUTRAL,
                                               0,
                                               sizeof(device->InstanceId),
                                               device->InstanceId,
                                               &size,
                                               &type)) &&
            type == DEVPROP_TYPE_STRING && size > sizeof(WCHAR) && size <= sizeof(device->InstanceId))
        {
            device->InstanceIdSize = size;
        }
    }

    status = ViosndQueryBusInterface(device,
                                     &GUID_BUS_INTERFACE_STANDARD,
                                     sizeof(device->PciBus),
                                     (PINTERFACE)&device->PciBus);
    if (!NT_SUCCESS(status))
    {
        ViosndDestroyDevice(device);
        return status;
    }
    device->PciBusInterfaceValid = TRUE;

    status = ViosndReadPciHeader(device);
    if (!NT_SUCCESS(status))
    {
        ViosndDestroyDevice(device);
        return status;
    }

    status = ViosndInitializeDmaAdapter(device);
    if (!NT_SUCCESS(status))
    {
        ViosndDestroyDevice(device);
        return status;
    }

    status = ViosndMapBars(device, ResourceList);
    if (!NT_SUCCESS(status))
    {
        ViosndDestroyDevice(device);
        return status;
    }

    *Device = device;
    return STATUS_SUCCESS;
}

VIOSND_STREAMS *ViosndGetStreams(_In_ PVIOSND_DEVICE Device)
{
    return &Device->Streams;
}

VOID ViosndReferenceDevice(_Inout_ PVIOSND_DEVICE Device)
{
    InterlockedIncrement(&Device->References);
}

VOID ViosndDereferenceDevice(_Inout_ PVIOSND_DEVICE Device)
{
    if (InterlockedDecrement(&Device->References) == 0)
    {
        ExFreePoolWithTag(Device, VIOSND_POOL_TAG);
    }
}

static BOOLEAN ViosndStopRemovedDevice(_Inout_ PVIOSND_DEVICE Device, _In_ BOOLEAN BarsAvailable)
{
    // Do not overlap a pending FLR or mistake temporary loss of PCI access for removal.
    if (Device->FunctionResetPending)
    {
        return FALSE;
    }

    USHORT vendor;
    int result = ViosndReadPciConfig(Device, 0, &vendor, sizeof(vendor));
    if (BarsAvailable && result != 0)
    {
        // Retry a short read while we still own the BARs.
        result = ViosndReadPciConfig(Device, 0, &vendor, sizeof(vendor));
    }
    if (result == 0 && vendor == PCI_INVALID_VENDORID)
    {
        return TRUE;
    }

    if (result == 0 && vendor != Device->PciHeader.VendorID)
    {
        return FALSE;
    }

    if (BarsAvailable && result == 0)
    {
        // The shared modern reset polls indefinitely. Bound the wait on the PnP thread.
        ULONG_PTR statusRegister = Device->Vdev.common != NULL ? (ULONG_PTR)&Device->Vdev.common->device_status
                                                               : Device->Vdev.addr + VIRTIO_PCI_STATUS;
        ViosndWriteByte(statusRegister, 0);
        ULONGLONG started = KeQueryInterruptTime();
        for (;;)
        {
            if (ViosndReadPciConfig(Device, 0, &vendor, sizeof(vendor)) != 0)
            {
                break;
            }
            if (vendor == PCI_INVALID_VENDORID)
            {
                return TRUE;
            }
            if (vendor != Device->PciHeader.VendorID)
            {
                return FALSE;
            }
            if (virtio_get_status(&Device->Vdev) == 0)
            {
                return TRUE;
            }
            if (KeQueryInterruptTime() - started >= VIOSND_RESET_TIMEOUT_MS * 10000ULL)
            {
                break;
            }
            ViosndSleep(Device, 1);
        }
    }

    // Try FLR before handing the device back to the bus. After surprise
    // removal, REMOVE_DEVICE can retry through the PDO without touching BARs.
    DEVICE_RESET_INTERFACE_STANDARD reset = {};
    NTSTATUS status = ViosndQueryBusInterface(Device,
                                              &GUID_DEVICE_RESET_INTERFACE_STANDARD,
                                              sizeof(reset),
                                              (PINTERFACE)&reset);
    if (!NT_SUCCESS(status))
    {
        return FALSE;
    }

    status = STATUS_NOT_SUPPORTED;
    if (reset.DeviceReset != NULL && (reset.SupportedResetTypes & (1u << FunctionLevelDeviceReset)) != 0)
    {
        status = reset.DeviceReset(reset.Context, FunctionLevelDeviceReset, 0, NULL);
        Device->FunctionResetPending = status == STATUS_PENDING;
    }
    reset.InterfaceDereference(reset.Context);
    return status == STATUS_SUCCESS;
}

// Called with Streams.Mutex held after reset or confirmed device absence.
static VOID ViosndFreeTransport(_Inout_ PVIOSND_DEVICE Device)
{
    if (Device->VirtioInitialized)
    {
        VirtIOSystemOps offlineOps;
        if (Device->Streams.Removed || KeReadStateEvent(&Device->SurpriseRemoval))
        {
            // Queue deletion must not write the queue selector or legacy PFN
            // after a bus reset, device disappearance or BAR unmapping.
            offlineOps = ViosndSystemOps;
            offlineOps.vdev_write_word = [](ULONG_PTR, u16) {};
            offlineOps.vdev_write_dword = [](ULONG_PTR, u32) {};
            Device->Vdev.system = &offlineOps;
        }
        // Once the device is reset or gone, it no longer owns the descriptors.
        for (ULONG i = VIRTIO_SND_VQ_TX; i <= VIRTIO_SND_VQ_RX; ++i)
        {
            PVIOSND_PCM_IO io;
            while ((io = (PVIOSND_PCM_IO)virtqueue_detach_unused_buf(Device->Queues[i])) != NULL)
            {
                if (i == VIRTIO_SND_VQ_RX)
                {
                    ViosndFreeReadPcmIo(Device, io);
                }
                else
                {
                    ViosndFreeWritePcmIo(Device, io);
                }
            }
        }
        ViosndFreeControlMessage(Device, Device->PendingControl);
        Device->PendingControl = NULL;
        virtio_delete_queues(&Device->Vdev);
        virtio_device_shutdown(&Device->Vdev);
        Device->Vdev.system = &ViosndSystemOps;
        RtlZeroMemory(Device->Queues, sizeof(Device->Queues));
        RtlZeroMemory(Device->PendingPcm, sizeof(Device->PendingPcm));
        Device->VirtioInitialized = FALSE;
    }

    for (ULONG i = 0; i < VIOSND_EVENT_BUFFER_COUNT; ++i)
    {
        ViosndFreeControlBuffer(Device, Device->EventBuffers[i].EventVa);
        Device->EventBuffers[i].EventVa = NULL;
    }
    Device->EventBufferCount = 0;

    if (Device->Streams.Removed)
    {
        while (Device->DmaBlocks.Next != NULL)
        {
            PSINGLE_LIST_ENTRY entry = PopEntryList(&Device->DmaBlocks);
            PVIOSND_DMA_BLOCK block = CONTAINING_RECORD(entry, VIOSND_DMA_BLOCK, Entry);
            if (Device->DmaAdapter != NULL)
            {
                Device->DmaAdapter->DmaOperations->FreeCommonBuffer(Device->DmaAdapter,
                                                                    (ULONG)block->Size,
                                                                    block->LogicalAddress,
                                                                    block->Va,
                                                                    FALSE);
            }
            ExFreePoolWithTag(block, VIOSND_POOL_TAG);
        }

        if (Device->DmaAdapter != NULL)
        {
            Device->DmaAdapter->DmaOperations->PutDmaAdapter(Device->DmaAdapter);
            Device->DmaAdapter = NULL;
        }
    }
}

// Called with Streams.Mutex held. A reset affects both directions.
VOID ViosndStopTransport(_Inout_ PVIOSND_DEVICE Device, _In_ BOOLEAN SurpriseRemoved)
{
    ViosndQuiesceStreams(&Device->Streams);
    if (Device->VirtioInitialized)
    {
        if (Device->Streams.Removed)
        {
            BOOLEAN barsAvailable = SurpriseRemoved || !KeReadStateEvent(&Device->SurpriseRemoval);
            if (!ViosndStopRemovedDevice(Device, barsAvailable))
            {
                // Neither a completed reset nor absence has been confirmed.
                return;
            }
        }
        else if (KeReadStateEvent(&Device->SurpriseRemoval))
        {
            // A stream error raced PnP. Leave reset and DMA cleanup to PnP.
            return;
        }
        else
        {
            virtio_device_reset(&Device->Vdev);
        }
    }
    ViosndFreeTransport(Device);
}

// Only a confirmed reset of this same instance can retire its old queues.
// Detach under the list lock, then clean up without touching the old BARs.
static VOID ViosndReclaimDeferredDevices(_Inout_ PVIOSND_DEVICE Device)
{
    PVIOSND_DEVICE retired = NULL;
    ExAcquireFastMutex(&ViosndDeferredLock);
    PVIOSND_DEVICE *link = &ViosndDeferredDevices;
    while (*link != NULL)
    {
        PVIOSND_DEVICE entry = *link;
        if (entry->InstanceIdSize != 0 && entry->InstanceIdSize == Device->InstanceIdSize &&
            RtlEqualMemory(entry->InstanceId, Device->InstanceId, entry->InstanceIdSize))
        {
            *link = entry->DeferredNext;
            entry->DeferredNext = retired;
            retired = entry;
        }
        else
        {
            link = &entry->DeferredNext;
        }
    }
    ExReleaseFastMutex(&ViosndDeferredLock);

    while (retired != NULL)
    {
        PVIOSND_DEVICE entry = retired;
        retired = entry->DeferredNext;
        KeWaitForSingleObject(&entry->Streams.Mutex, Executive, KernelMode, FALSE, NULL);
        ViosndFreeTransport(entry);
        KeReleaseMutex(&entry->Streams.Mutex, FALSE);
        ViosndDereferenceDevice(entry);
    }
}

BOOLEAN ViosndDestroyDevice(_In_opt_ PVIOSND_DEVICE Device, _In_ BOOLEAN SurpriseRemoved)
{
    if (Device == NULL)
    {
        return TRUE;
    }

    if (SurpriseRemoved)
    {
        // A control wait may hold Streams.Mutex. Wake it before waiting for the mutex.
        KIRQL irql;
        KeAcquireSpinLock(&Device->NotifyLock, &irql);
        KeSetEvent(&Device->SurpriseRemoval, IO_NO_INCREMENT, FALSE);
        KeReleaseSpinLock(&Device->NotifyLock, irql);
    }
    KeWaitForSingleObject(&Device->Streams.Mutex, Executive, KernelMode, FALSE, NULL);
    Device->Streams.Removed = TRUE;
    ViosndStopTransport(Device, SurpriseRemoved);
    KeReleaseMutex(&Device->Streams.Mutex, FALSE);

    for (ULONG i = 0; i < VIOSND_MAX_BARS; ++i)
    {
        if (Device->Bars[i].BaseVA != NULL)
        {
            MmUnmapIoSpace(Device->Bars[i].BaseVA, Device->Bars[i].Length);
            Device->Bars[i].BaseVA = NULL;
        }
    }

    if (Device->VirtioInitialized && SurpriseRemoved)
    {
        // Retry through the bus on REMOVE_DEVICE, after releasing the BARs.
        return FALSE;
    }

    if (Device->PciBusInterfaceValid && Device->PciBus.InterfaceDereference != NULL)
    {
        Device->PciBus.InterfaceDereference(Device->PciBus.Context);
    }

    if (Device->PhysicalDeviceObject != NULL)
    {
        ObDereferenceObject(Device->PhysicalDeviceObject);
    }

    if (Device->VirtioInitialized)
    {
        // Transfer the FDO's reference before PortCls deletes it. Unloading the
        // driver cannot stop DMA. Without a confirmed reset, these buffers may
        // have to stay pinned until reboot to prevent DMA into recycled memory.
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: DMA stop unconfirmed on removal\n");
        Device->DeviceObject = NULL;
        Device->PhysicalDeviceObject = NULL;
        Device->PciBusInterfaceValid = FALSE;
        ExAcquireFastMutex(&ViosndDeferredLock);
        Device->DeferredNext = ViosndDeferredDevices;
        ViosndDeferredDevices = Device;
        ExReleaseFastMutex(&ViosndDeferredLock);
        return TRUE;
    }

    // PortCls may still hold references to the stopped context.
    ViosndDereferenceDevice(Device);
    return TRUE;
}

NTSTATUS
ViosndInitializeDevice(_Inout_ PVIOSND_DEVICE Device)
{
    if (KeReadStateEvent(&Device->SurpriseRemoval))
    {
        return STATUS_DEVICE_REMOVED;
    }
    if (Device->VirtioInitialized)
    {
        return STATUS_SUCCESS;
    }
    NTSTATUS status = ViosndInitVirtio(Device);

    if (NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: config jacks=%u streams=%u chmaps=%u controls=%u\n",
                   Device->Config.jacks,
                   Device->Config.streams,
                   Device->Config.chmaps,
                   Device->Config.controls);
    }
    else
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: ViosndInitVirtio failed 0x%08x\n", status);
    }

    return status;
}

static BOOLEAN ViosndPcmInfoLooksEmpty(_In_reads_(InfoCount) const VIRTIO_SND_PCM_INFO *Info, _In_ ULONG InfoCount)
{
    for (ULONG i = 0; i < InfoCount; ++i)
    {
        if (Info[i].direction != 0 || Info[i].channels_min != 0 || Info[i].channels_max != 0 || Info[i].formats != 0 ||
            Info[i].rates != 0 || Info[i].features != 0)
        {
            return FALSE;
        }
    }
    return TRUE;
}

NTSTATUS
ViosndQueryPcmStreams(_Inout_ PVIOSND_DEVICE Device, _Out_ PVIOSND_STREAM_PAIR Pair)
{
    VIRTIO_SND_QUERY_INFO query;
    VIRTIO_SND_HDR *response;
    VIRTIO_SND_PCM_INFO info[VIOSND_MAX_PCM_STREAMS];
    ULONG streamCount;
    ULONG responseLength;
    NTSTATUS status;

    streamCount = min(Device->Config.streams, VIOSND_MAX_PCM_STREAMS);
    if (streamCount == 0)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: device reports zero PCM streams\n");
        return STATUS_NOT_FOUND;
    }

    responseLength = sizeof(VIRTIO_SND_HDR) + streamCount * sizeof(VIRTIO_SND_PCM_INFO);
    response = (VIRTIO_SND_HDR *)ExAllocatePoolUninitialized(NonPagedPoolNx, responseLength, VIOSND_POOL_TAG);
    if (response == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(&query, sizeof(query));
    query.hdr.code = VIRTIO_SND_R_PCM_INFO;
    query.start_id = 0;
    query.count = streamCount;
    query.size = sizeof(VIRTIO_SND_PCM_INFO);

    for (ULONG attempt = 0; attempt < VIOSND_PCM_INFO_RETRY_COUNT; ++attempt)
    {
        RtlZeroMemory(response, responseLength);
        RtlZeroMemory(info, sizeof(info));

        status = ViosndControlCommand(Device, &query, sizeof(query), response, responseLength);
        if (!NT_SUCCESS(status))
        {
            break;
        }

        // PCM_INFO follows a four-byte header. Copy to aligned storage on ARM64.
        RtlCopyMemory(info, response + 1, responseLength - sizeof(*response));
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: PCM_INFO status=0x%08x count=%u\n",
                   response->code,
                   streamCount);
        for (ULONG i = 0; i < streamCount; ++i)
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: stream[%u] dir=%u ch=%u-%u formats=0x%llx rates=0x%llx features=0x%x\n",
                       i,
                       info[i].direction,
                       info[i].channels_min,
                       info[i].channels_max,
                       info[i].formats,
                       info[i].rates,
                       info[i].features);
        }

        if (response->code == 0 || (response->code == VIRTIO_SND_S_OK && ViosndPcmInfoLooksEmpty(info, streamCount)))
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_WARNING_LEVEL,
                       "viosnd: PCM_INFO invalid/empty response attempt=%u status=0x%08x retrying\n",
                       attempt + 1,
                       response->code);

            if (attempt + 1 < VIOSND_PCM_INFO_RETRY_COUNT)
            {
                LARGE_INTEGER interval;

                interval.QuadPart = -(10LL * 1000LL * VIOSND_PCM_INFO_RETRY_DELAY_MS);
                KeDelayExecutionThread(KernelMode, FALSE, &interval);
                continue;
            }
        }

        status = response->code == VIRTIO_SND_S_OK ? ViosndFindStreamPair(info, streamCount, Pair)
                                                   : STATUS_NOT_SUPPORTED;
        if (NT_SUCCESS(status))
        {
            Device->RenderRates = Pair->HasRender ? info[Pair->RenderStreamId].rates : 0;
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: selected render=%u/%u capture=%u/%u\n",
                       Pair->HasRender,
                       Pair->RenderStreamId,
                       Pair->HasCapture,
                       Pair->CaptureStreamId);
        }
        break;
    }

    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: PCM_INFO command failed 0x%08x\n", status);
    }

    ExFreePoolWithTag(response, VIOSND_POOL_TAG);
    return status;
}

BOOLEAN
ViosndSupportsRenderRate(_In_ PVIOSND_DEVICE Device, _In_ ULONG RateIndex)
{
    return RateIndex < 64 && (Device->RenderRates & (1ULL << RateIndex)) != 0;
}

NTSTATUS
ViosndConfigurePcmFormat(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG StreamId, _In_ const VIOSND_PCM_FORMAT *Format)
{
    VIRTIO_SND_PCM_SET_PARAMS params;
    VIRTIO_SND_PCM_HDR command;
    NTSTATUS status;
    ULONG prepareResponse = 0;

    ViosndBuildSetParams(&params, StreamId, Format);

    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: configure stream=%u buffer=%u period=%u channels=%u format=%u rate=%u\n",
               StreamId,
               params.buffer_bytes,
               params.period_bytes,
               params.channels,
               params.format,
               params.rate);
    status = ViosndControlStatusCommand(Device, &params, sizeof(params));
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: SET_PARAMS failed stream=%u status=0x%08x\n",
                   StreamId,
                   status);
        return status;
    }

    RtlZeroMemory(&command, sizeof(command));
    command.hdr.code = VIRTIO_SND_R_PCM_PREPARE;
    command.stream_id = StreamId;
    status = ViosndControlStatusCommandEx(Device, &command, sizeof(command), &prepareResponse);
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: PREPARE failed stream=%u status=0x%08x response=0x%x\n",
                   StreamId,
                   status,
                   prepareResponse);
    }
    return status;
}

NTSTATUS
ViosndStartPcm(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG StreamId)
{
    return ViosndPcmCommand(Device, StreamId, VIRTIO_SND_R_PCM_START);
}

NTSTATUS
ViosndStopPcm(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG StreamId)
{
    return ViosndPcmCommand(Device, StreamId, VIRTIO_SND_R_PCM_STOP);
}

NTSTATUS
ViosndReleasePcm(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG StreamId)
{
    return ViosndPcmCommand(Device, StreamId, VIRTIO_SND_R_PCM_RELEASE);
}

NTSTATUS
ViosndAllocateWritePcmIo(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG MaxAudioLength, _Outptr_ PVIOSND_PCM_IO *Io)
{
    PVIOSND_PCM_IO io;

    *Io = NULL;
    io = (PVIOSND_PCM_IO)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(*io), VIOSND_POOL_TAG);
    if (io == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(io, sizeof(*io));

    io->RequestLength = sizeof(VIRTIO_SND_PCM_XFER) + MaxAudioLength;
    io->RequestVa = ViosndAllocControlBuffer(Device, io->RequestLength, &io->RequestPa);
    io->StatusVa = (VIRTIO_SND_PCM_STATUS *)ViosndAllocControlBuffer(Device, sizeof(*io->StatusVa), &io->StatusPa);
    if (io->RequestVa == NULL || io->StatusVa == NULL)
    {
        ViosndFreeControlBuffer(Device, io->RequestVa);
        ViosndFreeControlBuffer(Device, io->StatusVa);
        ExFreePoolWithTag(io, VIOSND_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *Io = io;
    return STATUS_SUCCESS;
}

VOID ViosndFreeWritePcmIo(_Inout_ PVIOSND_DEVICE Device, _In_opt_ PVIOSND_PCM_IO Io)
{
    if (Io == NULL)
    {
        return;
    }

    ViosndFreeControlBuffer(Device, Io->RequestVa);
    ViosndFreeControlBuffer(Device, Io->StatusVa);
    ExFreePoolWithTag(Io, VIOSND_POOL_TAG);
}

NTSTATUS
ViosndAllocateReadPcmIo(_Inout_ PVIOSND_DEVICE Device, _In_ ULONG MaxAudioLength, _Outptr_ PVIOSND_PCM_IO *Io)
{
    PVIOSND_PCM_IO io;

    *Io = NULL;
    io = (PVIOSND_PCM_IO)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(*io), VIOSND_POOL_TAG);
    if (io == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(io, sizeof(*io));

    io->RequestLength = sizeof(VIRTIO_SND_PCM_XFER);
    io->RequestVa = ViosndAllocControlBuffer(Device, io->RequestLength, &io->RequestPa);
    io->AudioVa = ViosndAllocControlBuffer(Device, MaxAudioLength + sizeof(VIRTIO_SND_PCM_STATUS), &io->AudioPa);
    if (io->RequestVa == NULL || io->AudioVa == NULL)
    {
        ViosndFreeControlBuffer(Device, io->RequestVa);
        ViosndFreeControlBuffer(Device, io->AudioVa);
        ExFreePoolWithTag(io, VIOSND_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    io->MaxAudioLength = MaxAudioLength;
    *Io = io;
    return STATUS_SUCCESS;
}

VOID ViosndFreeReadPcmIo(_Inout_ PVIOSND_DEVICE Device, _In_opt_ PVIOSND_PCM_IO Io)
{
    if (Io == NULL)
    {
        return;
    }

    ViosndFreeControlBuffer(Device, Io->RequestVa);
    ViosndFreeControlBuffer(Device, Io->AudioVa);
    ExFreePoolWithTag(Io, VIOSND_POOL_TAG);
}

NTSTATUS
ViosndSubmitPreparedWritePcm(_Inout_ PVIOSND_DEVICE Device,
                             _In_ ULONG StreamId,
                             _In_reads_bytes_(Length) const VOID *Buffer,
                             _In_ ULONG Length,
                             _In_ ULONG SourceLength,
                             _In_ ULONG PacketNumber,
                             _Inout_ PVIOSND_PCM_IO Io)
{
    VIRTIO_SND_PCM_XFER *header;
    VirtIOBufferDescriptor sg[2];
    ULONG requestLength;
    NTSTATUS status;

    if (Device->Queues[VIRTIO_SND_VQ_TX] == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Io == NULL || Io->RequestVa == NULL || Io->StatusVa == NULL ||
        Io->RequestLength < sizeof(VIRTIO_SND_PCM_XFER) + Length)
    {
        return STATUS_INVALID_PARAMETER;
    }

    requestLength = sizeof(VIRTIO_SND_PCM_XFER) + Length;
    RtlZeroMemory(Io->StatusVa, sizeof(*Io->StatusVa));
    header = (VIRTIO_SND_PCM_XFER *)Io->RequestVa;
    header->stream_id = StreamId;
    RtlCopyMemory((PUCHAR)Io->RequestVa + sizeof(*header), Buffer, Length);
    Io->AudioLength = Length;
    Io->SourceLength = SourceLength != 0 ? SourceLength : Length;
    Io->PacketNumber = PacketNumber;
    Io->StreamId = StreamId;
    KeMemoryBarrier();

    sg[0].physAddr = Io->RequestPa;
    sg[0].length = requestLength;
    sg[1].physAddr = Io->StatusPa;
    sg[1].length = sizeof(*Io->StatusVa);

    status = ViosndAcquireTxQueue(Device, "submit");
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (virtqueue_add_buf(Device->Queues[VIRTIO_SND_VQ_TX], sg, 1, 1, Io, NULL, 0) < 0)
    {
        KeReleaseMutex(&Device->TxQueueMutex, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    Device->PendingPcm[VIRTIO_SND_D_OUTPUT]++;
    KeReleaseMutex(&Device->TxQueueMutex, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
ViosndSubmitWritePcm(_Inout_ PVIOSND_DEVICE Device,
                     _In_ ULONG StreamId,
                     _In_reads_bytes_(Length) const VOID *Buffer,
                     _In_ ULONG Length)
{
    PVIOSND_PCM_IO io;
    NTSTATUS status;

    status = ViosndAllocateWritePcmIo(Device, Length, &io);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = ViosndSubmitPreparedWritePcm(Device, StreamId, Buffer, Length, Length, 0, io);
    if (!NT_SUCCESS(status))
    {
        ViosndFreeWritePcmIo(Device, io);
    }
    else
    {
        ViosndNotifyPcm(Device, FALSE, FALSE);
    }
    return status;
}

NTSTATUS
ViosndReclaimPreparedWritePcm(_Inout_ PVIOSND_DEVICE Device,
                              _Outptr_opt_result_maybenull_ PVIOSND_PCM_IO *Io,
                              _Out_opt_ PULONG BytesWritten,
                              _Out_opt_ PULONG LatencyBytes)
{
    unsigned int usedLength;
    PVIOSND_PCM_IO io;
    NTSTATUS status;
    ULONG pcmStatus;

    if (Io != NULL)
    {
        *Io = NULL;
    }
    if (BytesWritten != NULL)
    {
        *BytesWritten = 0;
    }
    if (LatencyBytes != NULL)
    {
        *LatencyBytes = 0;
    }

    if (Device->Queues[VIRTIO_SND_VQ_TX] == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    status = ViosndAcquireTxQueue(Device, "reclaim");
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    io = (PVIOSND_PCM_IO)virtqueue_get_buf(Device->Queues[VIRTIO_SND_VQ_TX], &usedLength);
    if (io != NULL)
    {
        Device->PendingPcm[VIRTIO_SND_D_OUTPUT]--;
    }
    KeReleaseMutex(&Device->TxQueueMutex, FALSE);
    if (io == NULL)
    {
        return STATUS_NOT_FOUND;
    }

    KeMemoryBarrier();
    pcmStatus = io->StatusVa->status;
    status = usedLength == sizeof(*io->StatusVa) && pcmStatus == VIRTIO_SND_S_OK ? STATUS_SUCCESS
                                                                                 : STATUS_IO_DEVICE_ERROR;
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: write failed stream=%u packet=%u used=%u pcmStatus=0x%x latency=%u length=%u\n",
                   io->StreamId,
                   io->PacketNumber,
                   usedLength,
                   pcmStatus,
                   io->StatusVa->latency_bytes,
                   io->AudioLength);
    }
    if (NT_SUCCESS(status) && LatencyBytes != NULL)
    {
        *LatencyBytes = io->StatusVa->latency_bytes;
    }
    if (NT_SUCCESS(status) && BytesWritten != NULL)
    {
        *BytesWritten = io->AudioLength;
    }
    if (Io != NULL)
    {
        *Io = io;
    }
    return status;
}

NTSTATUS
ViosndSubmitPreparedReadPcm(_Inout_ PVIOSND_DEVICE Device,
                            _In_ ULONG StreamId,
                            _In_ ULONG Length,
                            _In_ ULONG PacketNumber,
                            _Inout_ PVIOSND_PCM_IO Io)
{
    VIRTIO_SND_PCM_XFER *header;
    VirtIOBufferDescriptor sg[2];

    if (Device->Queues[VIRTIO_SND_VQ_RX] == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Io == NULL || Io->RequestVa == NULL || Io->AudioVa == NULL || Io->MaxAudioLength < Length)
    {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Io->AudioVa, Length + sizeof(VIRTIO_SND_PCM_STATUS));
    header = (VIRTIO_SND_PCM_XFER *)Io->RequestVa;
    header->stream_id = StreamId;
    Io->StreamId = StreamId;
    Io->AudioLength = Length;
    Io->PacketNumber = PacketNumber;
    KeMemoryBarrier();

    sg[0].physAddr = Io->RequestPa;
    sg[0].length = sizeof(*header);
    sg[1].physAddr = Io->AudioPa;
    sg[1].length = Length + sizeof(VIRTIO_SND_PCM_STATUS);

    KeWaitForSingleObject(&Device->RxQueueMutex, Executive, KernelMode, FALSE, NULL);

    if (virtqueue_add_buf(Device->Queues[VIRTIO_SND_VQ_RX], sg, 1, 1, Io, NULL, 0) < 0)
    {
        KeReleaseMutex(&Device->RxQueueMutex, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    Device->PendingPcm[VIRTIO_SND_D_INPUT]++;
    KeReleaseMutex(&Device->RxQueueMutex, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
ViosndReclaimPreparedReadPcm(_Inout_ PVIOSND_DEVICE Device,
                             _Outptr_opt_result_maybenull_ PVIOSND_PCM_IO *Io,
                             _Out_opt_ PULONG BytesRead,
                             _Out_opt_ PULONG LatencyBytes)
{
    unsigned int usedLength;
    PVIOSND_PCM_IO io;
    VIRTIO_SND_PCM_STATUS *statusVa;
    NTSTATUS status;

    if (Io != NULL)
    {
        *Io = NULL;
    }
    if (BytesRead != NULL)
    {
        *BytesRead = 0;
    }
    if (LatencyBytes != NULL)
    {
        *LatencyBytes = 0;
    }

    if (Device->Queues[VIRTIO_SND_VQ_RX] == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    KeWaitForSingleObject(&Device->RxQueueMutex, Executive, KernelMode, FALSE, NULL);
    io = (PVIOSND_PCM_IO)virtqueue_get_buf(Device->Queues[VIRTIO_SND_VQ_RX], &usedLength);
    if (io != NULL)
    {
        Device->PendingPcm[VIRTIO_SND_D_INPUT]--;
    }
    KeReleaseMutex(&Device->RxQueueMutex, FALSE);
    if (io == NULL)
    {
        return STATUS_NOT_FOUND;
    }

    KeMemoryBarrier();
    if (usedLength < sizeof(VIRTIO_SND_PCM_STATUS) || usedLength > io->AudioLength + sizeof(VIRTIO_SND_PCM_STATUS) ||
        (usedLength % (VIOSND_DEFAULT_CHANNELS * sizeof(SHORT))) != 0)
    {
        statusVa = NULL;
        status = STATUS_IO_DEVICE_ERROR;
    }
    else
    {
        statusVa = (VIRTIO_SND_PCM_STATUS *)((PUCHAR)io->AudioVa + usedLength - sizeof(VIRTIO_SND_PCM_STATUS));
        status = statusVa->status == VIRTIO_SND_S_OK ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    }
    if (LatencyBytes != NULL && statusVa != NULL)
    {
        *LatencyBytes = statusVa->latency_bytes;
    }
    if (NT_SUCCESS(status) && BytesRead != NULL)
    {
        *BytesRead = min(io->AudioLength, (ULONG)(usedLength - sizeof(VIRTIO_SND_PCM_STATUS)));
    }
    if (Io != NULL)
    {
        *Io = io;
    }
    return status;
}

// Each direction has one pin instance. Never pass a previous stream's
// late completion to the new stream, including after a failed RELEASE.
NTSTATUS
ViosndCheckPcmQueue(_Inout_ PVIOSND_DEVICE Device, _In_ BOOLEAN Capture)
{
    ULONG direction = Capture ? VIRTIO_SND_D_INPUT : VIRTIO_SND_D_OUTPUT;
    while (Device->PendingPcm[direction] != 0)
    {
        PVIOSND_PCM_IO io = NULL;
        if (Capture)
        {
            ViosndReclaimPreparedReadPcm(Device, &io, NULL, NULL);
            ViosndFreeReadPcmIo(Device, io);
        }
        else
        {
            ViosndReclaimPreparedWritePcm(Device, &io, NULL, NULL);
            ViosndFreeWritePcmIo(Device, io);
        }
        if (io == NULL)
        {
            return STATUS_DEVICE_BUSY;
        }
    }
    return STATUS_SUCCESS;
}

PVOID
ViosndGetPcmIoAudioBuffer(_In_ PVIOSND_PCM_IO Io)
{
    if (Io == NULL)
    {
        return NULL;
    }
    return Io->AudioVa != NULL ? Io->AudioVa : (PUCHAR)Io->RequestVa + sizeof(VIRTIO_SND_PCM_XFER);
}

ULONG
ViosndGetPcmIoPacketNumber(_In_ PVIOSND_PCM_IO Io)
{
    return Io != NULL ? Io->PacketNumber : 0;
}

ULONG
ViosndGetPcmIoSourceLength(_In_ PVIOSND_PCM_IO Io)
{
    return Io != NULL ? Io->SourceLength : 0;
}

NTSTATUS
ViosndReclaimWritePcm(_Inout_ PVIOSND_DEVICE Device, _Out_opt_ PULONG BytesWritten)
{
    PVIOSND_PCM_IO io;
    NTSTATUS status;

    status = ViosndReclaimPreparedWritePcm(Device, &io, BytesWritten, NULL);
    if (status != STATUS_NOT_FOUND)
    {
        ViosndFreeWritePcmIo(Device, io);
    }
    return status;
}
