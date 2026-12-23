#pragma once

#define VIOSND_WAVEOUT_NAME L"XCBVirtioAudioWaveOut"
#define VIOSND_WAVEIN_NAME  L"XCBVirtioAudioWaveIn"

enum
{
    VIOSND_PIN_SYSTEM = 0,
    VIOSND_PIN_BRIDGE = 1
};

class CViosndMiniportWaveRTStream;

// One pin instance per direction. The mutex serializes state changes, buffer
// release and PnP teardown. Streaming workers never take it.
struct VIOSND_STREAMS
{
    KMUTEX Mutex;
    BOOLEAN Removed;
    CViosndMiniportWaveRTStream *Active[2];
};

VIOSND_STREAMS *ViosndGetStreams(_In_ PVIOSND_DEVICE Device);
VOID ViosndQuiesceStreams(_Inout_ VIOSND_STREAMS *Streams);

NTSTATUS
ViosndCreateWaveRTMiniport(_In_ PVIOSND_DEVICE Device,
                           _In_ ULONG StreamId,
                           _In_ BOOLEAN Capture,
                           _Outptr_ PMINIPORT *Miniport);
