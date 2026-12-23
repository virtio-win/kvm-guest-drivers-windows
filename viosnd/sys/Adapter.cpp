#include "precomp.h"

#define VIOSND_ENDPOINT_ROLE_RENDER  0u
#define VIOSND_ENDPOINT_ROLE_CAPTURE 1u
#define VIOSND_ENDPOINT_ROLE_BOTH    2u

typedef struct _VIOSND_SUBDEVICE
{
    PPORT Port;
    PMINIPORT Miniport;
} VIOSND_SUBDEVICE, *PVIOSND_SUBDEVICE;

static VOID ViosndReleaseSubdevice(_Inout_ PVIOSND_SUBDEVICE Subdevice)
{
    if (Subdevice->Miniport != NULL)
    {
        Subdevice->Miniport->Release();
        Subdevice->Miniport = NULL;
    }
    if (Subdevice->Port != NULL)
    {
        Subdevice->Port->Release();
        Subdevice->Port = NULL;
    }
}

static ULONG ViosndReadDeviceDword(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                                   _In_z_ PCWSTR ValueName,
                                   _In_ ULONG DefaultValue)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING valueName;
    ULONG resultLength;
    ULONG value = DefaultValue;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION information;

    status = IoOpenDeviceRegistryKey(PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE, KEY_READ, &key);
    if (!NT_SUCCESS(status))
    {
        return DefaultValue;
    }

    RtlInitUnicodeString(&valueName, ValueName);
    information = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    RtlZeroMemory(buffer, sizeof(buffer));

    status = ZwQueryValueKey(key, &valueName, KeyValuePartialInformation, information, sizeof(buffer), &resultLength);
    if (NT_SUCCESS(status) && information->Type == REG_DWORD && information->DataLength >= sizeof(ULONG))
    {
        value = *((PULONG)information->Data);
    }

    ZwClose(key);
    return value;
}

static VOID ViosndWriteDeviceInitDiag(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                                      _In_z_ PCWSTR Stage,
                                      _In_ NTSTATUS Status)
{
    HANDLE key = NULL;
    NTSTATUS openStatus;
    UNICODE_STRING valueName;
    UNICODE_STRING value;

    openStatus = IoOpenDeviceRegistryKey(PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(openStatus))
    {
        return;
    }

    RtlInitUnicodeString(&valueName, L"LastInitStage");
    RtlInitUnicodeString(&value, Stage);
    (VOID) ZwSetValueKey(key, &valueName, 0, REG_SZ, value.Buffer, value.Length + sizeof(WCHAR));

    RtlInitUnicodeString(&valueName, L"LastInitStatus");
    (VOID) ZwSetValueKey(key, &valueName, 0, REG_DWORD, &Status, sizeof(Status));

    ZwClose(key);
}

static NTSTATUS ViosndCreateAndRegisterWaveRTSubdevice(_In_ PDEVICE_OBJECT DeviceObject,
                                                       _In_ PIRP Irp,
                                                       _In_ PRESOURCELIST ResourceList,
                                                       _In_ PVIOSND_DEVICE Device,
                                                       _In_ ULONG StreamId,
                                                       _In_ BOOLEAN Capture,
                                                       _In_ PWSTR Name,
                                                       _Out_ PVIOSND_SUBDEVICE Subdevice)
{
    NTSTATUS status;

    RtlZeroMemory(Subdevice, sizeof(*Subdevice));

    status = PcNewPort(&Subdevice->Port, CLSID_PortWaveRT);
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: PcNewPort(WaveRT %ws) failed 0x%08x\n",
                   Name,
                   status);
        return status;
    }

    status = ViosndCreateWaveRTMiniport(Device, StreamId, Capture, &Subdevice->Miniport);
    if (NT_SUCCESS(status))
    {
        status = Subdevice->Port->Init(DeviceObject, Irp, Subdevice->Miniport, NULL, ResourceList);
    }
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: WaveRT Init %ws failed 0x%08x\n", Name, status);
    }

    if (NT_SUCCESS(status))
    {
        status = PcRegisterSubdevice(DeviceObject, Name, Subdevice->Port);
        if (!NT_SUCCESS(status))
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: PcRegisterSubdevice(WaveRT %ws) failed 0x%08x\n",
                       Name,
                       status);
        }
    }

    if (!NT_SUCCESS(status))
    {
        ViosndReleaseSubdevice(Subdevice);
    }
    return status;
}

static NTSTATUS ViosndCreateAndRegisterTopologySubdevice(_In_ PDEVICE_OBJECT DeviceObject,
                                                         _In_ PIRP Irp,
                                                         _In_ PRESOURCELIST ResourceList,
                                                         _In_ BOOLEAN Capture,
                                                         _In_ PWSTR Name,
                                                         _Out_ PVIOSND_SUBDEVICE Subdevice)
{
    NTSTATUS status;

    RtlZeroMemory(Subdevice, sizeof(*Subdevice));

    status = PcNewPort(&Subdevice->Port, CLSID_PortTopology);
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: PcNewPort(Topology %ws) failed 0x%08x\n",
                   Name,
                   status);
        return status;
    }

    status = ViosndCreateTopologyMiniport(Capture, &Subdevice->Miniport);
    if (NT_SUCCESS(status))
    {
        status = Subdevice->Port->Init(DeviceObject, Irp, Subdevice->Miniport, NULL, ResourceList);
    }
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: Topology Init %ws failed 0x%08x\n", Name, status);
    }

    if (NT_SUCCESS(status))
    {
        status = PcRegisterSubdevice(DeviceObject, Name, Subdevice->Port);
        if (!NT_SUCCESS(status))
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: PcRegisterSubdevice(Topology %ws) failed 0x%08x\n",
                       Name,
                       status);
        }
    }

    if (!NT_SUCCESS(status))
    {
        ViosndReleaseSubdevice(Subdevice);
    }
    return status;
}

static NTSTATUS ViosndRegisterAudioEndpoint(_In_ PDEVICE_OBJECT DeviceObject,
                                            _In_ PIRP Irp,
                                            _In_ PRESOURCELIST ResourceList,
                                            _In_ PVIOSND_DEVICE Device,
                                            _In_ ULONG StreamId,
                                            _In_ BOOLEAN Capture,
                                            _In_ PWSTR TopologyName,
                                            _In_ PWSTR WaveName)
{
    NTSTATUS status;
    VIOSND_SUBDEVICE topology;
    VIOSND_SUBDEVICE wave;

    RtlZeroMemory(&topology, sizeof(topology));
    RtlZeroMemory(&wave, sizeof(wave));

    status = ViosndCreateAndRegisterTopologySubdevice(DeviceObject,
                                                      Irp,
                                                      ResourceList,
                                                      Capture,
                                                      TopologyName,
                                                      &topology);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = ViosndCreateAndRegisterWaveRTSubdevice(DeviceObject,
                                                    Irp,
                                                    ResourceList,
                                                    Device,
                                                    StreamId,
                                                    Capture,
                                                    WaveName,
                                                    &wave);
    if (NT_SUCCESS(status))
    {
        if (Capture)
        {
            status = PcRegisterPhysicalConnection(DeviceObject,
                                                  topology.Port,
                                                  VIOSND_TOPO_PIN_BRIDGE,
                                                  wave.Port,
                                                  VIOSND_PIN_BRIDGE);
        }
        else
        {
            status = PcRegisterPhysicalConnection(DeviceObject,
                                                  wave.Port,
                                                  VIOSND_PIN_BRIDGE,
                                                  topology.Port,
                                                  VIOSND_TOPO_PIN_SOURCE);
        }
        if (!NT_SUCCESS(status))
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: PcRegisterPhysicalConnection %ws/%ws failed 0x%08x\n",
                       WaveName,
                       TopologyName,
                       status);
        }
    }

    ViosndReleaseSubdevice(&wave);
    ViosndReleaseSubdevice(&topology);
    return status;
}

extern "C" NTSTATUS XcbVirtioAudioStartDevice(_In_ PDEVICE_OBJECT DeviceObject,
                                              _In_ PIRP Irp,
                                              _In_ PRESOURCELIST ResourceList)
{
    NTSTATUS status;
    PVIOSND_DEVICE device;
    PDEVICE_OBJECT physicalDeviceObject;
    VIOSND_STREAM_PAIR streams;
    ULONG endpointRole;
    BOOLEAN enableRender;
    BOOLEAN enableCapture;

    PVIOSND_DEVICE_EXTENSION extension = (PVIOSND_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (extension->Device != NULL)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    status = PcGetPhysicalDeviceObject(DeviceObject, &physicalDeviceObject);
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: PcGetPhysicalDeviceObject failed 0x%08x\n",
                   status);
        return status;
    }
    ViosndWriteDeviceInitDiag(physicalDeviceObject, L"Start", STATUS_PENDING);

    endpointRole = ViosndReadDeviceDword(physicalDeviceObject, L"EndpointRole", VIOSND_ENDPOINT_ROLE_BOTH);
    enableRender = endpointRole != VIOSND_ENDPOINT_ROLE_CAPTURE;
    enableCapture = endpointRole != VIOSND_ENDPOINT_ROLE_RENDER;

    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: endpoint role=%u render=%u capture=%u\n",
               endpointRole,
               enableRender,
               enableCapture);

    status = ViosndCreateDevice(DeviceObject, physicalDeviceObject, ResourceList, &device);
    ViosndWriteDeviceInitDiag(physicalDeviceObject, L"CreateDevice", status);
    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: ViosndCreateDevice failed 0x%08x\n", status);
        return status;
    }

    status = ViosndInitializeDevice(device);
    ViosndWriteDeviceInitDiag(physicalDeviceObject, L"InitializeDevice", status);
    if (NT_SUCCESS(status))
    {
        status = ViosndQueryPcmStreams(device, &streams);
        ViosndWriteDeviceInitDiag(physicalDeviceObject, L"QueryPcmStreams", status);
    }

    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: init/query streams failed 0x%08x\n", status);
        ViosndDestroyDevice(device);
        return status;
    }

    // BOTH exposes every supported direction. Only an explicit role requires a particular stream.
    if (endpointRole == VIOSND_ENDPOINT_ROLE_RENDER && !streams.HasRender)
    {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        ViosndWriteDeviceInitDiag(physicalDeviceObject, L"MissingRenderStream", status);
    }

    if (endpointRole == VIOSND_ENDPOINT_ROLE_CAPTURE && !streams.HasCapture)
    {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        ViosndWriteDeviceInitDiag(physicalDeviceObject, L"MissingCaptureStream", status);
    }

    if (NT_SUCCESS(status))
    {
        ViosndWriteDeviceInitDiag(physicalDeviceObject, L"PcmConfigureDeferred", status);
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: defer PCM configure render=%u/%u capture=%u/%u\n",
                   streams.HasRender,
                   streams.RenderStreamId,
                   streams.HasCapture,
                   streams.CaptureStreamId);
    }

    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: configure PCM failed 0x%08x render=%u/%u capture=%u/%u\n",
                   status,
                   streams.HasRender,
                   streams.RenderStreamId,
                   streams.HasCapture,
                   streams.CaptureStreamId);
        ViosndDestroyDevice(device);
        return status;
    }

    if (enableRender && streams.HasRender)
    {
        status = ViosndRegisterAudioEndpoint(DeviceObject,
                                             Irp,
                                             ResourceList,
                                             device,
                                             streams.RenderStreamId,
                                             FALSE,
                                             VIOSND_TOPOOUT_NAME,
                                             VIOSND_WAVEOUT_NAME);
        ViosndWriteDeviceInitDiag(physicalDeviceObject, L"RegisterRender", status);
    }

    if (NT_SUCCESS(status) && enableCapture && streams.HasCapture)
    {
        status = ViosndRegisterAudioEndpoint(DeviceObject,
                                             Irp,
                                             ResourceList,
                                             device,
                                             streams.CaptureStreamId,
                                             TRUE,
                                             VIOSND_TOPOIN_NAME,
                                             VIOSND_WAVEIN_NAME);
        ViosndWriteDeviceInitDiag(physicalDeviceObject, L"RegisterCapture", status);
    }

    if (!NT_SUCCESS(status))
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "viosnd: register audio endpoint failed 0x%08x\n", status);
        ViosndDestroyDevice(device);
        return status;
    }

    extension->Device = device;
    ViosndWriteDeviceInitDiag(physicalDeviceObject, L"Started", status);
    return status;
}
