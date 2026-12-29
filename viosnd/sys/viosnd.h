#pragma once

#define VIOSND_POOL_TAG       'dnSV'
#define VIOSND_MAX_SUBDEVICES 4

typedef struct _VIOSND_DEVICE_EXTENSION
{
    UCHAR PortCls[PORT_CLASS_DEVICE_EXTENSION_SIZE];
    struct _VIOSND_DEVICE *Device;
} VIOSND_DEVICE_EXTENSION, *PVIOSND_DEVICE_EXTENSION;

extern "C" DRIVER_ADD_DEVICE XcbVirtioAudioAddDevice;

extern "C" NTSTATUS XcbVirtioAudioStartDevice(_In_ PDEVICE_OBJECT DeviceObject,
                                              _In_ PIRP Irp,
                                              _In_ PRESOURCELIST ResourceList);
