#include "precomp.h"

extern "C" DRIVER_INITIALIZE DriverEntry;

static DRIVER_DISPATCH ViosndDispatchPnp;

static NTSTATUS ViosndDispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UCHAR minor = IoGetCurrentIrpStackLocation(Irp)->MinorFunction;
    if (minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL || minor == IRP_MN_REMOVE_DEVICE)
    {
        PVIOSND_DEVICE_EXTENSION extension = (PVIOSND_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
        if (ViosndDestroyDevice(extension->Device, minor == IRP_MN_SURPRISE_REMOVAL))
        {
            extension->Device = NULL;
        }
    }
    return PcDispatchIrp(DeviceObject, Irp);
}

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    ViosndInitializeDeferredDevices();

    status = PcInitializeAdapterDriver(DriverObject, RegistryPath, XcbVirtioAudioAddDevice);

    if (NT_SUCCESS(status))
    {
        DriverObject->MajorFunction[IRP_MJ_PNP] = ViosndDispatchPnp;
    }
    return status;
}

extern "C" NTSTATUS XcbVirtioAudioAddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    return PcAddAdapterDevice(DriverObject,
                              PhysicalDeviceObject,
                              XcbVirtioAudioStartDevice,
                              VIOSND_MAX_SUBDEVICES,
                              sizeof(VIOSND_DEVICE_EXTENSION));
}
