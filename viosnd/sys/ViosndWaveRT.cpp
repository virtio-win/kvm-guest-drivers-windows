#include <ntifs.h>
#include "precomp.h"

enum
{
    VIOSND_NODE_DAC_ADC = 0
};

#define VIOSND_RENDER_IO_POOL_SIZE        2u
#define VIOSND_CAPTURE_IO_POOL_SIZE       2u
#define VIOSND_FRAME_BYTES                (VIOSND_DEFAULT_CHANNELS * (VIOSND_DEFAULT_BITS_PER_SAMPLE / 8u))
#define VIOSND_MAX_BUFFER_BYTES           (1024u * 1024u)
#define VIOSND_CD_SAMPLE_RATE             44100u
#define VIOSND_COMPLETION_STALL_LOG_LOOPS 50u
#define VIOSND_POLL_INTERVAL_US           2000LL
#define VIOSND_CAPTURE_SOFTWARE_GAIN      1
#define VIOSND_CAPTURE_NOISE_GATE_PEAK    0u
#define VIOSND_PERIODIC_LOG_MASK          0x1ffu
#define VIOSND_FALLBACK_MONITOR_MS        2000LL
#define VIOSND_FALLBACK_TRIGGER_PERCENT   65u

static KSDATARANGE_AUDIO ViosndPinDataRangesStream[] = {{{sizeof(KSDATARANGE_AUDIO),
                                                          0,
                                                          0,
                                                          0,
                                                          STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
                                                          STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
                                                          STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)},
                                                         VIOSND_DEFAULT_CHANNELS,
                                                         VIOSND_DEFAULT_BITS_PER_SAMPLE,
                                                         VIOSND_DEFAULT_BITS_PER_SAMPLE,
                                                         VIOSND_DEFAULT_SAMPLE_RATE,
                                                         VIOSND_DEFAULT_SAMPLE_RATE},
                                                        {{sizeof(KSDATARANGE_AUDIO),
                                                          0,
                                                          0,
                                                          0,
                                                          STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
                                                          STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
                                                          STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)},
                                                         VIOSND_DEFAULT_CHANNELS,
                                                         VIOSND_DEFAULT_BITS_PER_SAMPLE,
                                                         VIOSND_DEFAULT_BITS_PER_SAMPLE,
                                                         VIOSND_CD_SAMPLE_RATE,
                                                         VIOSND_CD_SAMPLE_RATE}};

static PKSDATARANGE ViosndPinDataRangePointersStream[] = {PKSDATARANGE(&ViosndPinDataRangesStream[0]),
                                                          PKSDATARANGE(&ViosndPinDataRangesStream[1])};

static KSDATARANGE ViosndPinDataRangesBridge[] = {{sizeof(KSDATARANGE),
                                                   0,
                                                   0,
                                                   0,
                                                   STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
                                                   STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
                                                   STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)}};

static PKSDATARANGE ViosndPinDataRangePointersBridge[] = {&ViosndPinDataRangesBridge[0]};

static PCPIN_DESCRIPTOR ViosndRenderPins[] = {{1,
                                               1,
                                               0,
                                               NULL,
                                               {0,
                                                NULL,
                                                0,
                                                NULL,
                                                1,
                                                ViosndPinDataRangePointersStream,
                                                KSPIN_DATAFLOW_IN,
                                                KSPIN_COMMUNICATION_SINK,
                                                &KSCATEGORY_AUDIO,
                                                NULL,
                                                0}},
                                              {0,
                                               0,
                                               0,
                                               NULL,
                                               {0,
                                                NULL,
                                                0,
                                                NULL,
                                                SIZEOF_ARRAY(ViosndPinDataRangePointersBridge),
                                                ViosndPinDataRangePointersBridge,
                                                KSPIN_DATAFLOW_OUT,
                                                KSPIN_COMMUNICATION_NONE,
                                                &KSCATEGORY_AUDIO,
                                                NULL,
                                                0}}};

static PCNODE_DESCRIPTOR ViosndRenderNodes[] = {{0, NULL, &KSNODETYPE_DAC, NULL}};

static PCCONNECTION_DESCRIPTOR ViosndRenderConnections[] = {{PCFILTER_NODE, VIOSND_PIN_SYSTEM, VIOSND_NODE_DAC_ADC, 1},
                                                            {VIOSND_NODE_DAC_ADC, 0, PCFILTER_NODE, VIOSND_PIN_BRIDGE}};

static PCFILTER_DESCRIPTOR ViosndRenderFilterDescriptor = {0,
                                                           NULL,
                                                           sizeof(PCPIN_DESCRIPTOR),
                                                           SIZEOF_ARRAY(ViosndRenderPins),
                                                           ViosndRenderPins,
                                                           sizeof(PCNODE_DESCRIPTOR),
                                                           SIZEOF_ARRAY(ViosndRenderNodes),
                                                           ViosndRenderNodes,
                                                           SIZEOF_ARRAY(ViosndRenderConnections),
                                                           ViosndRenderConnections,
                                                           0,
                                                           NULL};

static PCPIN_DESCRIPTOR ViosndCapturePins[] = {{1,
                                                1,
                                                0,
                                                NULL,
                                                {0,
                                                 NULL,
                                                 0,
                                                 NULL,
                                                 1,
                                                 ViosndPinDataRangePointersStream,
                                                 KSPIN_DATAFLOW_OUT,
                                                 KSPIN_COMMUNICATION_SINK,
                                                 &KSCATEGORY_AUDIO,
                                                 NULL,
                                                 0}},
                                               {0,
                                                0,
                                                0,
                                                NULL,
                                                {0,
                                                 NULL,
                                                 0,
                                                 NULL,
                                                 SIZEOF_ARRAY(ViosndPinDataRangePointersBridge),
                                                 ViosndPinDataRangePointersBridge,
                                                 KSPIN_DATAFLOW_IN,
                                                 KSPIN_COMMUNICATION_NONE,
                                                 &KSCATEGORY_AUDIO,
                                                 NULL,
                                                 0}}};

static PCNODE_DESCRIPTOR ViosndCaptureNodes[] = {{0, NULL, &KSNODETYPE_ADC, NULL}};

static PCCONNECTION_DESCRIPTOR ViosndCaptureConnections[] = {{PCFILTER_NODE, VIOSND_PIN_BRIDGE, VIOSND_NODE_DAC_ADC, 1},
                                                             {VIOSND_NODE_DAC_ADC,
                                                              0,
                                                              PCFILTER_NODE,
                                                              VIOSND_PIN_SYSTEM}};

static PCFILTER_DESCRIPTOR ViosndCaptureFilterDescriptor = {0,
                                                            NULL,
                                                            sizeof(PCPIN_DESCRIPTOR),
                                                            SIZEOF_ARRAY(ViosndCapturePins),
                                                            ViosndCapturePins,
                                                            sizeof(PCNODE_DESCRIPTOR),
                                                            SIZEOF_ARRAY(ViosndCaptureNodes),
                                                            ViosndCaptureNodes,
                                                            SIZEOF_ARRAY(ViosndCaptureConnections),
                                                            ViosndCaptureConnections,
                                                            0,
                                                            NULL};

static BOOLEAN ViosndSupportsRate(_In_ PVIOSND_DEVICE Device, _In_ BOOLEAN Capture, _In_ ULONG Rate)
{
    return Rate == VIOSND_DEFAULT_SAMPLE_RATE ||
           (!Capture && Rate == VIOSND_CD_SAMPLE_RATE && ViosndSupportsRenderRate(Device, VIRTIO_SND_PCM_RATE_44100));
}

static VOID ViosndBuildFormat(_In_ ULONG Rate, _Out_ PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Format)
{
    RtlZeroMemory(Format, sizeof(*Format));
    Format->DataFormat.FormatSize = sizeof(*Format);
    Format->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Format->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    Format->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    Format->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Format->WaveFormatExt.Format.nChannels = VIOSND_DEFAULT_CHANNELS;
    Format->WaveFormatExt.Format.nSamplesPerSec = Rate;
    Format->WaveFormatExt.Format.wBitsPerSample = VIOSND_DEFAULT_BITS_PER_SAMPLE;
    Format->WaveFormatExt.Format.nBlockAlign = (VIOSND_DEFAULT_CHANNELS * VIOSND_DEFAULT_BITS_PER_SAMPLE) / 8;
    Format->DataFormat.SampleSize = Format->WaveFormatExt.Format.nBlockAlign;
    Format->WaveFormatExt.Format.nAvgBytesPerSec = Format->WaveFormatExt.Format.nSamplesPerSec *
                                                   Format->WaveFormatExt.Format.nBlockAlign;
    Format->WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    Format->WaveFormatExt.Samples.wValidBitsPerSample = VIOSND_DEFAULT_BITS_PER_SAMPLE;
    Format->WaveFormatExt.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    Format->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
}

static BOOLEAN ViosndIsSupportedFormat(_In_ PVIOSND_DEVICE Device,
                                       _In_ BOOLEAN Capture,
                                       _In_opt_ PKSDATAFORMAT DataFormat)
{
    PWAVEFORMATEX waveFormat;
    ULONG blockAlign = (VIOSND_DEFAULT_CHANNELS * VIOSND_DEFAULT_BITS_PER_SAMPLE) / 8;

    if (DataFormat == NULL || !IsEqualGUIDAligned(DataFormat->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !IsEqualGUIDAligned(DataFormat->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
        !IsEqualGUIDAligned(DataFormat->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) ||
        DataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX))
    {
        return FALSE;
    }

    waveFormat = &((PKSDATAFORMAT_WAVEFORMATEX)DataFormat)->WaveFormatEx;
    if (waveFormat->nChannels != VIOSND_DEFAULT_CHANNELS ||
        !ViosndSupportsRate(Device, Capture, waveFormat->nSamplesPerSec) ||
        waveFormat->wBitsPerSample != VIOSND_DEFAULT_BITS_PER_SAMPLE || waveFormat->nBlockAlign != blockAlign ||
        waveFormat->nAvgBytesPerSec != waveFormat->nSamplesPerSec * blockAlign)
    {
        return FALSE;
    }

    if (waveFormat->wFormatTag == WAVE_FORMAT_PCM)
    {
        return TRUE;
    }

    if (waveFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        waveFormat->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) &&
        DataFormat->FormatSize >= sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE))
    {
        PKSDATAFORMAT_WAVEFORMATEXTENSIBLE extensible = (PKSDATAFORMAT_WAVEFORMATEXTENSIBLE)DataFormat;

        return (extensible->WaveFormatExt.dwChannelMask == 0 ||
                extensible->WaveFormatExt.dwChannelMask == KSAUDIO_SPEAKER_STEREO) && extensible->WaveFormatExt.Samples.wValidBitsPerSample == VIOSND_DEFAULT_BITS_PER_SAMPLE && IsEqualGUIDAligned(extensible->WaveFormatExt.SubFormat, KSDATAFORMAT_SUBTYPE_PCM)
                                                                                                                   ? TRUE
                                                                                                                   : FALSE;
    }

    return FALSE;
}

static BOOLEAN ViosndPacketNumberLessOrEqual(_In_ ULONG Left, _In_ ULONG Right)
{
    return (LONG)(Left - Right) <= 0;
}

// The WaveRT packet boundary and the VirtIO period must describe the same frames.
static NTSTATUS ViosndBufferLayout(_In_ ULONG Rate,
                                   _In_ ULONG RequestedSize,
                                   _In_ ULONG Notifications,
                                   _Out_ PULONG PacketSize,
                                   _Out_ PULONG PacketCount)
{
    if (RequestedSize == 0 || RequestedSize > VIOSND_MAX_BUFFER_BYTES || Notifications > 2)
    {
        return STATUS_INVALID_BUFFER_SIZE;
    }

    const ULONG period = Rate / 100 * VIOSND_FRAME_BYTES;
    if (Notifications == 0)
    {
        // Leave space for the client to write while two periods are in flight.
        // With only one period queued, a 15.6 ms scheduler tick starves playback.
        const ULONG size = max(2u * PAGE_SIZE, (RequestedSize + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
        const ULONG fallbackAligned = 384u * VIOSND_FRAME_BYTES;
        *PacketSize = size % fallbackAligned == 0 ? fallbackAligned : VIOSND_DEFAULT_PERIOD_BYTES;
        *PacketCount = size / *PacketSize;
    }
    else
    {
        ULONG alignment = Notifications * VIOSND_FRAME_BYTES;
        *PacketSize = max(period, ((RequestedSize + alignment - 1) / alignment) * VIOSND_FRAME_BYTES);
        *PacketCount = Notifications;
    }
    return *PacketSize * *PacketCount <= VIOSND_MAX_BUFFER_BYTES ? STATUS_SUCCESS : STATUS_INVALID_BUFFER_SIZE;
}

static ULONGLONG ViosndRenderBytesFromQpc(_In_ ULONG Rate, _In_ LONGLONG QpcDelta, _In_ LONGLONG QpcFrequency)
{
    const ULONGLONG bytesPerSecond = (ULONGLONG)Rate * VIOSND_FRAME_BYTES;
    const ULONGLONG blockAlign = VIOSND_DEFAULT_CHANNELS * (VIOSND_DEFAULT_BITS_PER_SAMPLE / 8u);
    ULONGLONG bytes;

    if (QpcDelta <= 0 || QpcFrequency <= 0)
    {
        return 0;
    }

    bytes = (QpcDelta / QpcFrequency) * bytesPerSecond + ((QpcDelta % QpcFrequency) * bytesPerSecond) / QpcFrequency;
    return bytes - (bytes % blockAlign);
}

static ULONG ViosndPcmPeak16(_In_reads_bytes_(Length) const VOID *Buffer, _In_ ULONG Length)
{
    const SHORT *samples = (const SHORT *)Buffer;
    ULONG sampleCount = Length / sizeof(SHORT);
    ULONG peak = 0;

    for (ULONG i = 0; i < sampleCount; ++i)
    {
        LONG sample = samples[i];
        ULONG magnitude = sample < 0 ? (ULONG)-sample : (ULONG)sample;

        if (magnitude > peak)
        {
            peak = magnitude;
        }
    }

    return peak;
}

static ULONG ViosndPcmCopyGain16(_Out_writes_bytes_(Length) VOID *Destination,
                                 _In_reads_bytes_(Length) const VOID *Source,
                                 _In_ ULONG Length,
                                 _In_ LONG Gain)
{
    SHORT *destination = (SHORT *)Destination;
    const SHORT *source = (const SHORT *)Source;
    ULONG sampleCount = Length / sizeof(SHORT);
    ULONG peak = 0;

    for (ULONG i = 0; i < sampleCount; ++i)
    {
        LONG sample = (LONG)source[i] * Gain;

        if (sample > 32767)
        {
            sample = 32767;
        }
        else if (sample < -32768)
        {
            sample = -32768;
        }

        destination[i] = (SHORT)sample;

        ULONG magnitude = sample < 0 ? (ULONG)-sample : (ULONG)sample;
        if (magnitude > peak)
        {
            peak = magnitude;
        }
    }

    if ((Length & 1u) != 0)
    {
        ((PUCHAR)Destination)[Length - 1] = ((const UCHAR *)Source)[Length - 1];
    }

    return peak;
}

static ULONG ViosndDownsampleStereo16(_Out_writes_bytes_(DestinationLength) VOID *Destination,
                                      _In_ ULONG DestinationLength,
                                      _In_reads_bytes_(SourceLength) const VOID *Source,
                                      _In_ ULONG SourceLength,
                                      _In_ ULONG DestinationSampleRate,
                                      _Inout_ PULONG Phase)
{
    SHORT *destination = (SHORT *)Destination;
    const SHORT *source = (const SHORT *)Source;
    ULONG sourceFrames = SourceLength / (VIOSND_DEFAULT_CHANNELS * sizeof(SHORT));
    ULONG maxDestinationFrames = DestinationLength / (VIOSND_DEFAULT_CHANNELS * sizeof(SHORT));
    ULONG outputFrames = 0;
    ULONG phase = *Phase;

    if (DestinationSampleRate == 0 || DestinationSampleRate >= VIOSND_DEFAULT_SAMPLE_RATE)
    {
        return 0;
    }

    for (ULONG frame = 0; frame < sourceFrames && outputFrames < maxDestinationFrames; ++frame)
    {
        phase += DestinationSampleRate;
        if (phase >= VIOSND_DEFAULT_SAMPLE_RATE)
        {
            phase -= VIOSND_DEFAULT_SAMPLE_RATE;
            destination[(outputFrames * 2u)] = source[(frame * 2u)];
            destination[(outputFrames * 2u) + 1u] = source[(frame * 2u) + 1u];
            outputFrames++;
        }
    }

    *Phase = phase;
    return outputFrames * VIOSND_DEFAULT_CHANNELS * sizeof(SHORT);
}

static VOID ViosndRenderThread(_In_ PVOID Context);

class CViosndMiniportWaveRT;

class CViosndMiniportWaveRTStream : public IMiniportWaveRTStreamNotification,
                                    public IMiniportWaveRTInputStream,
                                    public IMiniportWaveRTOutputStream
{
    friend VOID ViosndRenderThread(_In_ PVOID Context);
    friend VOID ViosndQuiesceStreams(_Inout_ VIOSND_STREAMS *Streams);

  public:
    CViosndMiniportWaveRTStream(_In_ CViosndMiniportWaveRT *Miniport,
                                _In_ PVIOSND_DEVICE Device,
                                _In_ ULONG StreamId,
                                _In_ BOOLEAN Capture,
                                _In_ ULONG SampleRate);

    IMP_IMiniportWaveRTStream;
    IMP_IMiniportWaveRTStreamNotification;
    IMP_IMiniportWaveRTInputStream;
    IMP_IMiniportWaveRTOutputStream;

    STDMETHODIMP_(NTSTATUS) QueryInterface(_In_ REFIID InterfaceId, _COM_Outptr_ PVOID *Interface);
    STDMETHODIMP_(ULONG) AddRef();
    STDMETHODIMP_(ULONG) Release();

  private:
    LONG m_RefCount;
    CViosndMiniportWaveRT *m_Miniport;
    PVIOSND_DEVICE m_Device;
    ULONG m_StreamId;
    BOOLEAN m_Capture;
    ULONG m_SampleRate;
    volatile KSSTATE m_State;
    KSPIN_LOCK m_PacketLock;
    BOOLEAN m_WritePacketSeen;
    BOOLEAN m_EosSet;
    BOOLEAN m_Prepared;
    BOOLEAN m_Started;
    volatile NTSTATUS m_StreamStatus;
    ULONGLONG m_CaptureQpc[2];
    PMDL m_Mdl;
    PVOID m_Buffer;
    ULONG m_BufferSize;
    ULONG m_NotificationCount;
    ULONG m_PacketSize;
    ULONG m_PacketNumber;
    ULONG m_LastOsWritePacket;
    ULONG m_NextSubmitPacket;
    ULONG m_NextReadPacket;
    ULONG m_EosPacketNumber;
    ULONG m_EosPacketLength;
    ULONG m_OutstandingWrites;
    ULONG m_CaptureInFlight;
    ULONG m_CaptureOverflows;
    ULONG m_CaptureStallLoops;
    ULONG m_RenderPositionQueries;
    ULONG m_CapturePositionQueries;
    ULONG m_CaptureReadPackets;
    PVIOSND_PCM_IO m_RenderIoPool[VIOSND_RENDER_IO_POOL_SIZE];
    ULONG m_RenderIoFreeCount;
    PVOID m_RenderFallbackBuffer;
    PVIOSND_PCM_IO m_CaptureIoPool[VIOSND_CAPTURE_IO_POOL_SIZE];
    ULONG m_CaptureIoFreeCount;
    ULONGLONG m_Position;
    ULONGLONG m_RunStartPosition;
    LONGLONG m_RunStartQpc;
    LONGLONG m_QpcFrequency;
    ULONGLONG m_FallbackMonitorStartPosition;
    LONGLONG m_FallbackMonitorStartQpc;
    struct Notification
    {
        LIST_ENTRY Link;
        PKEVENT Event;
    };
    LIST_ENTRY m_Notifications;
    Notification *FindNotification(_In_ PKEVENT Event);
    KEVENT m_StopEvent;
    KEVENT m_KickEvent;
    HANDLE m_ThreadHandle;
    BOOLEAN m_RenderFallbackActive;
    BOOLEAN m_RenderFallbackAttempted;

    NTSTATUS AllocateBuffer(_In_ ULONG Notifications,
                            _In_ ULONG RequestedSize,
                            _Out_ PMDL *AudioBufferMdl,
                            _Out_ ULONG *ActualSize,
                            _Out_ ULONG *OffsetFromFirstPage,
                            _Out_ MEMORY_CACHING_TYPE *CacheType);
    NTSTATUS SetStateLocked(_In_ KSSTATE State);
    VOID ResetStream();
    NTSTATUS ConfigurePcm();
    NTSTATUS StopPcm();
    NTSTATUS QueueRenderPackets(_In_ BOOLEAN AllowSilence);
    NTSTATUS SubmitRenderPacket(_In_ ULONG PacketNumber, _In_ ULONG PacketLength);
    VOID ReclaimRenderPackets();
    VOID SignalNotification();
    NTSTATUS QueueCapturePackets();
    NTSTATUS AllocateRenderIoPool();
    VOID FreeRenderIoPool();
    NTSTATUS AllocateCaptureIoPool();
    VOID FreeCaptureIoPool();
    NTSTATUS SubmitCapturePacket();
    VOID ReclaimCapturePackets();
    NTSTATUS StartRenderWorker();
    VOID StopRenderWorker();
    ULONGLONG GetRenderClockPosition();
    VOID MaybeSwitchRenderFallback();
    NTSTATUS SwitchRenderToFallback();
    VOID RenderWorkerLoop();
};

class CViosndMiniportWaveRT : public IMiniportWaveRT
{
  public:
    CViosndMiniportWaveRT(_In_ PVIOSND_DEVICE Device, _In_ ULONG StreamId, _In_ BOOLEAN Capture);

    IMP_IMiniportWaveRT;

    STDMETHODIMP_(NTSTATUS) QueryInterface(_In_ REFIID InterfaceId, _COM_Outptr_ PVOID *Interface);
    STDMETHODIMP_(ULONG) AddRef();
    STDMETHODIMP_(ULONG) Release();

    BOOLEAN IsCapture() const
    {
        return m_Capture;
    }

  private:
    LONG m_RefCount;
    PVIOSND_DEVICE m_Device;
    ULONG m_StreamId;
    BOOLEAN m_Capture;
    PPORTWAVERT m_Port;
    PCFILTER_DESCRIPTOR m_Descriptor;
    PCPIN_DESCRIPTOR m_RenderPins[SIZEOF_ARRAY(ViosndRenderPins)];
};

CViosndMiniportWaveRTStream::CViosndMiniportWaveRTStream(_In_ CViosndMiniportWaveRT *Miniport,
                                                         _In_ PVIOSND_DEVICE Device,
                                                         _In_ ULONG StreamId,
                                                         _In_ BOOLEAN Capture,
                                                         _In_ ULONG SampleRate)
    : m_RefCount(1), m_Miniport(Miniport), m_Device(Device), m_StreamId(StreamId), m_Capture(Capture),
      m_SampleRate(SampleRate), m_State(KSSTATE_STOP), m_WritePacketSeen(FALSE), m_EosSet(FALSE), m_Prepared(FALSE),
      m_Started(FALSE), m_StreamStatus(STATUS_SUCCESS), m_CaptureQpc{}, m_Mdl(NULL), m_Buffer(NULL), m_BufferSize(0),
      m_NotificationCount(0), m_PacketSize(0), m_PacketNumber(0), m_LastOsWritePacket(MAXULONG), m_NextSubmitPacket(0),
      m_NextReadPacket(0), m_EosPacketNumber(MAXULONG), m_EosPacketLength(0), m_OutstandingWrites(0),
      m_CaptureInFlight(0), m_CaptureOverflows(0), m_CaptureStallLoops(0), m_RenderPositionQueries(0),
      m_CapturePositionQueries(0), m_CaptureReadPackets(0), m_RenderIoFreeCount(0), m_RenderFallbackBuffer(NULL),
      m_CaptureIoFreeCount(0), m_Position(0), m_RunStartPosition(0), m_RunStartQpc(0), m_QpcFrequency(0),
      m_FallbackMonitorStartPosition(0), m_FallbackMonitorStartQpc(0), m_ThreadHandle(NULL),
      m_RenderFallbackActive(FALSE), m_RenderFallbackAttempted(FALSE)
{
    InitializeListHead(&m_Notifications);
    KeInitializeSpinLock(&m_PacketLock);
    KeInitializeEvent(&m_StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&m_KickEvent, SynchronizationEvent, FALSE);
    RtlZeroMemory(m_RenderIoPool, sizeof(m_RenderIoPool));
    RtlZeroMemory(m_CaptureIoPool, sizeof(m_CaptureIoPool));
    m_Miniport->AddRef();
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::QueryInterface(_In_ REFIID InterfaceId, _COM_Outptr_ PVOID *Interface)
{
    if (Interface == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Interface = NULL;
    if (IsEqualGUIDAligned(InterfaceId, IID_IUnknown) || IsEqualGUIDAligned(InterfaceId, IID_IMiniportWaveRTStream) ||
        IsEqualGUIDAligned(InterfaceId, IID_IMiniportWaveRTStreamNotification))
    {
        *Interface = (IMiniportWaveRTStreamNotification *)this;
    }
    else if (m_Capture && IsEqualGUIDAligned(InterfaceId, IID_IMiniportWaveRTInputStream))
    {
        *Interface = (IMiniportWaveRTInputStream *)this;
    }
    else if (!m_Capture && IsEqualGUIDAligned(InterfaceId, IID_IMiniportWaveRTOutputStream))
    {
        *Interface = (IMiniportWaveRTOutputStream *)this;
    }

    if (*Interface == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(ULONG)
CViosndMiniportWaveRTStream::AddRef()
{
    return (ULONG)InterlockedIncrement(&m_RefCount);
}

STDMETHODIMP_(ULONG)
CViosndMiniportWaveRTStream::Release()
{
    LONG count = InterlockedDecrement(&m_RefCount);
    if (count == 0)
    {
        if (m_Mdl != NULL)
        {
            FreeAudioBuffer(m_Mdl, m_BufferSize);
        }
        while (!IsListEmpty(&m_Notifications))
        {
            PLIST_ENTRY entry = RemoveHeadList(&m_Notifications);
            ExFreePoolWithTag(CONTAINING_RECORD(entry, Notification, Link), VIOSND_POOL_TAG);
        }
        m_Miniport->Release();
        this->~CViosndMiniportWaveRTStream();
        ExFreePoolWithTag(this, VIOSND_POOL_TAG);
    }
    return (ULONG)count;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::SetFormat(_In_ PKSDATAFORMAT DataFormat)
{
    if (m_State != KSSTATE_STOP || m_Mdl != NULL)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!ViosndIsSupportedFormat(m_Device, m_Capture, DataFormat))
    {
        return STATUS_NO_MATCH;
    }
    m_SampleRate = ((PKSDATAFORMAT_WAVEFORMATEX)DataFormat)->WaveFormatEx.nSamplesPerSec;
    return STATUS_SUCCESS;
}

VOID CViosndMiniportWaveRTStream::SignalNotification()
{
    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    for (PLIST_ENTRY entry = m_Notifications.Flink; entry != &m_Notifications; entry = entry->Flink)
    {
        KeSetEvent(CONTAINING_RECORD(entry, Notification, Link)->Event, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&m_PacketLock, irql);
}

NTSTATUS
CViosndMiniportWaveRTStream::QueueRenderPackets(_In_ BOOLEAN AllowSilence)
{
    const ULONG limit = min(m_NotificationCount, VIOSND_RENDER_IO_POOL_SIZE);
    ULONG before = m_OutstandingWrites;
    NTSTATUS status = STATUS_SUCCESS;
    while (m_OutstandingWrites < limit)
    {
        // Only cyclic buffers have more than two periods. They have no
        // SetWritePacket fence. A fast TX completion can otherwise make us
        // copy samples from the previous lap before the mixer replaces them.
        if (m_NotificationCount > 2 && m_Started)
        {
            const LONGLONG ticks = KeQueryPerformanceCounter(NULL).QuadPart - m_RunStartQpc;
            const ULONGLONG elapsed = ViosndRenderBytesFromQpc(m_SampleRate, ticks, m_QpcFrequency);
            const ULONGLONG end = m_Position + (m_OutstandingWrites + 1) * m_PacketSize;
            if (end > m_RunStartPosition + elapsed)
            {
                break;
            }
        }

        KIRQL irql;
        KeAcquireSpinLock(&m_PacketLock, &irql);
        ULONG packet = m_NextSubmitPacket;
        ULONG length = m_PacketSize;
        if (m_WritePacketSeen && !ViosndPacketNumberLessOrEqual(packet, m_LastOsWritePacket))
        {
            if (m_EosSet || m_OutstandingWrites != 0 || !AllowSilence)
            {
                KeReleaseSpinLock(&m_PacketLock, irql);
                break;
            }
            // Preserve the notification cadence on underrun without replaying old PCM.
            length = 0;
            m_FallbackMonitorStartQpc = 0;
        }
        else if (m_EosSet && m_EosPacketNumber == packet)
        {
            length = m_EosPacketLength;
        }
        else if (!m_WritePacketSeen &&
                 (!m_Started || (m_OutstandingWrites != 0 && m_OutstandingWrites + 1 >= m_NotificationCount)))
        {
            KeReleaseSpinLock(&m_PacketLock, irql);
            break;
        }
        m_NextSubmitPacket++;
        KeReleaseSpinLock(&m_PacketLock, irql);

        status = SubmitRenderPacket(packet, length);
        if (!NT_SUCCESS(status))
        {
            KeAcquireSpinLock(&m_PacketLock, &irql);
            m_NextSubmitPacket--;
            KeReleaseSpinLock(&m_PacketLock, irql);
            break;
        }
    }
    if (m_OutstandingWrites != before)
    {
        ViosndNotifyPcm(m_Device, FALSE, FALSE);
    }
    return status;
}

NTSTATUS
CViosndMiniportWaveRTStream::SubmitRenderPacket(_In_ ULONG PacketNumber, _In_ ULONG PacketLength)
{
    ULONG offset;
    PUCHAR packet;
    const VOID *submitPacket;
    ULONG submitLength;
    NTSTATUS status;
    PVIOSND_PCM_IO io;

    if (m_Capture || m_Buffer == NULL || m_PacketSize == 0)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (m_RenderIoFreeCount == 0)
    {
        return STATUS_DEVICE_BUSY;
    }

    offset = (PacketNumber % m_NotificationCount) * m_PacketSize;
    packet = (PUCHAR)m_Buffer + offset;
    KeMemoryBarrier();
    submitPacket = packet;
    submitLength = m_PacketSize;
    if (PacketLength < m_PacketSize)
    {
        // Pad only the private copy. The WaveRT mapping belongs to the client.
        RtlCopyMemory(m_RenderFallbackBuffer, packet, PacketLength);
        RtlZeroMemory((PUCHAR)m_RenderFallbackBuffer + PacketLength, m_PacketSize - PacketLength);
        submitPacket = m_RenderFallbackBuffer;
    }
    if (m_RenderFallbackActive)
    {
        // Each 48 kHz source period maps to one equal-duration 16 kHz period.
        ULONG phase = VIOSND_DEFAULT_SAMPLE_RATE - VIOSND_FALLBACK_SAMPLE_RATE;
        submitLength = ViosndDownsampleStereo16(m_RenderFallbackBuffer,
                                                m_PacketSize / 3,
                                                submitPacket,
                                                m_PacketSize,
                                                VIOSND_FALLBACK_SAMPLE_RATE,
                                                &phase);
        submitPacket = m_RenderFallbackBuffer;
    }

    io = m_RenderIoPool[--m_RenderIoFreeCount];
    m_RenderIoPool[m_RenderIoFreeCount] = NULL;

    if ((PacketNumber & VIOSND_PERIODIC_LOG_MASK) == 0 || PacketLength < m_PacketSize)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: stream %u render submit begin packet=%u length=%u requested=%u offset=%u outstanding=%u "
                   "free=%u last=%u\n",
                   m_StreamId,
                   PacketNumber,
                   submitLength,
                   PacketLength,
                   offset,
                   m_OutstandingWrites,
                   m_RenderIoFreeCount,
                   m_LastOsWritePacket);
    }

    status = ViosndSubmitPreparedWritePcm(m_Device,
                                          m_StreamId,
                                          submitPacket,
                                          submitLength,
                                          m_PacketSize,
                                          PacketNumber,
                                          io);
    if (NT_SUCCESS(status))
    {
        m_OutstandingWrites++;
        if ((PacketNumber & VIOSND_PERIODIC_LOG_MASK) == 0 || PacketLength < m_PacketSize)
        {
            ULONG peak = ViosndPcmPeak16(submitPacket, submitLength);
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: stream %u render submit packet=%u length=%u requested=%u peak=%u offset=%u "
                       "outstanding=%u last=%u eos=%u/%u fallback=%u\n",
                       m_StreamId,
                       PacketNumber,
                       submitLength,
                       PacketLength,
                       peak,
                       offset,
                       m_OutstandingWrites,
                       m_LastOsWritePacket,
                       m_EosPacketNumber,
                       m_EosPacketLength,
                       m_RenderFallbackActive);
        }
    }
    else
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: stream %u submit render packet=%u length=%u failed 0x%08x\n",
                   m_StreamId,
                   PacketNumber,
                   submitLength,
                   status);
        m_RenderIoPool[m_RenderIoFreeCount++] = io;
    }

    return status;
}

VOID CViosndMiniportWaveRTStream::ReclaimRenderPackets()
{
    for (;;)
    {
        ULONG bytesWritten = 0;
        ULONG latencyBytes = 0;
        PVIOSND_PCM_IO io = NULL;
        NTSTATUS status = ViosndReclaimPreparedWritePcm(m_Device, &io, &bytesWritten, &latencyBytes);

        if (status == STATUS_NOT_FOUND)
        {
            return;
        }

        if (io == NULL)
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: stream %u reclaim render returned 0x%08x without io outstanding=%u next=%u\n",
                       m_StreamId,
                       status,
                       m_OutstandingWrites,
                       m_NextSubmitPacket);
            return;
        }

        KIRQL irql;
        KeAcquireSpinLock(&m_PacketLock, &irql);
        if (m_OutstandingWrites != 0)
        {
            m_OutstandingWrites--;
        }
        if (m_Started && NT_SUCCESS(m_StreamStatus))
        {
            if (NT_SUCCESS(status))
            {
                m_Position += ViosndGetPcmIoSourceLength(io);
                m_PacketNumber++;
            }
            else
            {
                m_StreamStatus = status;
            }
        }
        KeReleaseSpinLock(&m_PacketLock, irql);
        if (m_Started)
        {
            SignalNotification();
        }

        if (io != NULL && m_RenderIoFreeCount < VIOSND_RENDER_IO_POOL_SIZE)
        {
            m_RenderIoPool[m_RenderIoFreeCount++] = io;
        }
        else
        {
            ViosndFreeWritePcmIo(m_Device, io);
        }
    }
}

NTSTATUS
CViosndMiniportWaveRTStream::AllocateRenderIoPool()
{
    if (m_Capture || m_RenderIoFreeCount != 0)
    {
        return STATUS_SUCCESS;
    }

    if (m_PacketSize == 0)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    if (m_RenderFallbackBuffer == NULL)
    {
        m_RenderFallbackBuffer = ExAllocatePoolUninitialized(NonPagedPoolNx, m_PacketSize, VIOSND_POOL_TAG);
        if (m_RenderFallbackBuffer == NULL)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    for (ULONG i = 0; i < VIOSND_RENDER_IO_POOL_SIZE; ++i)
    {
        PVIOSND_PCM_IO io = NULL;
        NTSTATUS status = ViosndAllocateWritePcmIo(m_Device, m_PacketSize, &io);

        if (!NT_SUCCESS(status))
        {
            FreeRenderIoPool();
            return status;
        }
        m_RenderIoPool[m_RenderIoFreeCount++] = io;
    }

    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: stream %u render preallocated tx buffers=%u packet=%u\n",
               m_StreamId,
               m_RenderIoFreeCount,
               m_PacketSize);
    return STATUS_SUCCESS;
}

VOID CViosndMiniportWaveRTStream::FreeRenderIoPool()
{
    if (m_Capture)
    {
        return;
    }

    while (m_RenderIoFreeCount != 0)
    {
        PVIOSND_PCM_IO io = m_RenderIoPool[--m_RenderIoFreeCount];

        m_RenderIoPool[m_RenderIoFreeCount] = NULL;
        ViosndFreeWritePcmIo(m_Device, io);
    }

    if (m_RenderFallbackBuffer != NULL)
    {
        ExFreePoolWithTag(m_RenderFallbackBuffer, VIOSND_POOL_TAG);
        m_RenderFallbackBuffer = NULL;
    }
}

NTSTATUS
CViosndMiniportWaveRTStream::AllocateCaptureIoPool()
{
    if (!m_Capture || m_CaptureIoFreeCount != 0)
    {
        return STATUS_SUCCESS;
    }

    if (m_PacketSize == 0)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    for (ULONG i = 0; i < VIOSND_CAPTURE_IO_POOL_SIZE; ++i)
    {
        PVIOSND_PCM_IO io = NULL;
        NTSTATUS status = ViosndAllocateReadPcmIo(m_Device, m_PacketSize, &io);

        if (!NT_SUCCESS(status))
        {
            FreeCaptureIoPool();
            return status;
        }
        m_CaptureIoPool[m_CaptureIoFreeCount++] = io;
    }

    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: stream %u capture preallocated rx buffers=%u packet=%u\n",
               m_StreamId,
               m_CaptureIoFreeCount,
               m_PacketSize);
    return STATUS_SUCCESS;
}

VOID CViosndMiniportWaveRTStream::FreeCaptureIoPool()
{
    if (!m_Capture)
    {
        return;
    }

    while (m_CaptureIoFreeCount != 0)
    {
        PVIOSND_PCM_IO io = m_CaptureIoPool[--m_CaptureIoFreeCount];

        m_CaptureIoPool[m_CaptureIoFreeCount] = NULL;
        ViosndFreeReadPcmIo(m_Device, io);
    }
}

NTSTATUS
CViosndMiniportWaveRTStream::SubmitCapturePacket()
{
    PVIOSND_PCM_IO io;
    NTSTATUS status;

    if (!m_Capture || m_Buffer == NULL || m_PacketSize == 0 || m_NotificationCount == 0)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (m_CaptureIoFreeCount == 0)
    {
        return STATUS_DEVICE_BUSY;
    }

    if (m_CaptureInFlight >= m_NotificationCount)
    {
        return STATUS_DEVICE_BUSY;
    }

    io = m_CaptureIoPool[--m_CaptureIoFreeCount];
    m_CaptureIoPool[m_CaptureIoFreeCount] = NULL;

    status = ViosndSubmitPreparedReadPcm(m_Device, m_StreamId, m_PacketSize, m_NextSubmitPacket, io);
    if (NT_SUCCESS(status))
    {
        m_NextSubmitPacket++;
        m_CaptureInFlight++;
    }
    else
    {
        m_CaptureIoPool[m_CaptureIoFreeCount++] = io;
    }

    return status;
}

NTSTATUS
CViosndMiniportWaveRTStream::QueueCapturePackets()
{
    ULONG before = m_CaptureInFlight;
    NTSTATUS status = STATUS_SUCCESS;
    while (m_CaptureInFlight < min(m_NotificationCount, VIOSND_CAPTURE_IO_POOL_SIZE))
    {
        status = SubmitCapturePacket();
        if (!NT_SUCCESS(status))
        {
            break;
        }
    }
    if (m_CaptureInFlight != before)
    {
        ViosndNotifyPcm(m_Device, TRUE, FALSE);
    }
    return status;
}

VOID CViosndMiniportWaveRTStream::ReclaimCapturePackets()
{
    for (;;)
    {
        PVIOSND_PCM_IO io = NULL;
        ULONG bytesRead = 0;
        ULONG latencyBytes = 0;
        NTSTATUS status = ViosndReclaimPreparedReadPcm(m_Device, &io, &bytesRead, &latencyBytes);

        if (status == STATUS_NOT_FOUND || io == NULL)
        {
            return;
        }

        if (m_CaptureInFlight != 0)
        {
            m_CaptureInFlight--;
        }

        if (m_Started && NT_SUCCESS(m_StreamStatus) && NT_SUCCESS(status) && bytesRead != 0)
        {
            ULONG packetNumber = ViosndGetPcmIoPacketNumber(io);
            ULONG offset = (packetNumber % m_NotificationCount) * m_PacketSize;
            PVOID source = ViosndGetPcmIoAudioBuffer(io);
            PUCHAR destination = (PUCHAR)m_Buffer + offset;
            ULONG copyLength = min(bytesRead, m_PacketSize);
#if VIOSND_CAPTURE_NOISE_GATE_PEAK != 0 || VIOSND_ENABLE_LOG
            ULONG inputPeak = ViosndPcmPeak16(source, copyLength);
#endif
            ULONG outputPeak;

#if VIOSND_CAPTURE_NOISE_GATE_PEAK != 0
            if (inputPeak < VIOSND_CAPTURE_NOISE_GATE_PEAK)
            {
                RtlZeroMemory(destination, copyLength);
                outputPeak = 0;
            }
            else
            {
                outputPeak = ViosndPcmCopyGain16(destination, source, copyLength, VIOSND_CAPTURE_SOFTWARE_GAIN);
            }
#elif VIOSND_CAPTURE_SOFTWARE_GAIN == 1 && !VIOSND_ENABLE_LOG
            RtlCopyMemory(destination, source, copyLength);
            outputPeak = 0;
#else
            outputPeak = ViosndPcmCopyGain16(destination, source, copyLength, VIOSND_CAPTURE_SOFTWARE_GAIN);
#endif

            if (bytesRead < m_PacketSize)
            {
                RtlZeroMemory(destination + bytesRead, m_PacketSize - bytesRead);
            }

            KIRQL irql;
            LARGE_INTEGER frequency;
            LARGE_INTEGER now = KeQueryPerformanceCounter(&frequency);
            // Estimate the first sample time at completion, not at GetReadPacket.
            ULONGLONG duration = (ULONGLONG)bytesRead * frequency.QuadPart / (m_SampleRate * VIOSND_FRAME_BYTES);
            KeAcquireSpinLock(&m_PacketLock, &irql);
            if (m_NotificationCount <= SIZEOF_ARRAY(m_CaptureQpc))
            {
                m_CaptureQpc[packetNumber % m_NotificationCount] = now.QuadPart - duration;
            }
            m_PacketNumber = packetNumber + 1;
            m_Position += m_PacketSize;
            m_OutstandingWrites = m_PacketNumber - m_NextReadPacket;
            if (m_OutstandingWrites > m_NotificationCount)
            {
                ULONG droppedPackets = m_OutstandingWrites - m_NotificationCount;

                m_NextReadPacket += droppedPackets;
                m_OutstandingWrites = m_NotificationCount;
                m_CaptureOverflows += droppedPackets;
            }
            KeReleaseSpinLock(&m_PacketLock, irql);

            if ((packetNumber & 0x7f) == 0 || bytesRead == 0 || latencyBytes > m_PacketSize * 4)
            {
                VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                           DPFLTR_ERROR_LEVEL,
                           "viosnd: stream %u capture complete packet=%u bytes=%u peak=%u/%u gain=%u gate=%u pos=%llu "
                           "latency=%u inFlight=%u ready=%u nextRead=%u overflow=%u\n",
                           m_StreamId,
                           packetNumber,
                           bytesRead,
                           inputPeak,
                           outputPeak,
                           VIOSND_CAPTURE_SOFTWARE_GAIN,
                           VIOSND_CAPTURE_NOISE_GATE_PEAK,
                           m_Position,
                           latencyBytes,
                           m_CaptureInFlight,
                           m_OutstandingWrites,
                           m_NextReadPacket,
                           m_CaptureOverflows);
            }

            SignalNotification();
        }
        else if (m_Started)
        {
            m_StreamStatus = STATUS_IO_DEVICE_ERROR;
            SignalNotification();
        }

        if (io != NULL && m_CaptureIoFreeCount < VIOSND_CAPTURE_IO_POOL_SIZE)
        {
            m_CaptureIoPool[m_CaptureIoFreeCount++] = io;
        }
        else
        {
            ViosndFreeReadPcmIo(m_Device, io);
        }
    }
}

NTSTATUS
CViosndMiniportWaveRTStream::StartRenderWorker()
{
    KeClearEvent(&m_StopEvent);
    KeClearEvent(&m_KickEvent);
    return PsCreateSystemThread(&m_ThreadHandle, SYNCHRONIZE, NULL, NULL, NULL, ViosndRenderThread, this);
}

VOID CViosndMiniportWaveRTStream::StopRenderWorker()
{
    if (m_ThreadHandle != NULL)
    {
        KeSetEvent(&m_StopEvent, IO_NO_INCREMENT, FALSE);
        // The stream owns this kernel handle. Join before touching either pool.
        ZwWaitForSingleObject(m_ThreadHandle, FALSE, NULL);
        ZwClose(m_ThreadHandle);
        m_ThreadHandle = NULL;
    }
}

ULONGLONG
CViosndMiniportWaveRTStream::GetRenderClockPosition()
{
    LARGE_INTEGER qpc;

    if (m_Capture || m_RunStartQpc == 0 || m_QpcFrequency <= 0)
    {
        return m_Position;
    }

    qpc = KeQueryPerformanceCounter(NULL);
    ULONGLONG clock = m_RunStartPosition +
                      ViosndRenderBytesFromQpc(m_SampleRate, qpc.QuadPart - m_RunStartQpc, m_QpcFrequency);
    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    ULONGLONG limit = m_Position + (m_OutstandingWrites != 0 ? m_PacketSize : 0);
    KeReleaseSpinLock(&m_PacketLock, irql);
    return min(clock, limit);
}

VOID CViosndMiniportWaveRTStream::MaybeSwitchRenderFallback()
{
    LARGE_INTEGER qpc;
    LONGLONG elapsedQpc;
    ULONGLONG elapsedMs;
    ULONGLONG completedBytes;
    ULONGLONG expectedBytes;
    const ULONGLONG bytesPerSecond = (ULONGLONG)VIOSND_DEFAULT_SAMPLE_RATE * VIOSND_DEFAULT_CHANNELS *
                                     (VIOSND_DEFAULT_BITS_PER_SAMPLE / 8u);

    if (m_Capture || m_RenderFallbackAttempted || m_EosSet || m_SampleRate != VIOSND_DEFAULT_SAMPLE_RATE ||
        m_PacketSize % (3 * VIOSND_FRAME_BYTES) != 0 ||
        !ViosndSupportsRenderRate(m_Device, VIRTIO_SND_PCM_RATE_16000) || m_State != KSSTATE_RUN || m_QpcFrequency <= 0)
    {
        return;
    }

    qpc = KeQueryPerformanceCounter(NULL);
    if (m_FallbackMonitorStartQpc == 0)
    {
        m_FallbackMonitorStartQpc = qpc.QuadPart;
        m_FallbackMonitorStartPosition = m_Position;
        return;
    }

    elapsedQpc = qpc.QuadPart - m_FallbackMonitorStartQpc;
    if (elapsedQpc <= 0)
    {
        return;
    }

    elapsedMs = ((ULONGLONG)elapsedQpc * 1000u) / (ULONGLONG)m_QpcFrequency;
    if (elapsedMs < VIOSND_FALLBACK_MONITOR_MS)
    {
        return;
    }

    completedBytes = m_Position - m_FallbackMonitorStartPosition;
    expectedBytes = ((ULONGLONG)elapsedQpc * bytesPerSecond) / (ULONGLONG)m_QpcFrequency;
    if (expectedBytes == 0)
    {
        return;
    }

    m_RenderFallbackAttempted = TRUE;
    if (m_OutstandingWrites != 0 && completedBytes * 100u < expectedBytes * VIOSND_FALLBACK_TRIGGER_PERCENT)
    {
        m_StreamStatus = SwitchRenderToFallback();
    }
}

NTSTATUS
CViosndMiniportWaveRTStream::ConfigurePcm()
{
    NTSTATUS status = ViosndCheckPcmQueue(m_Device, m_Capture);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    VIOSND_PCM_FORMAT format;
    ViosndGetDefaultPcmFormat(&format);
    format.SampleRate = m_RenderFallbackActive ? VIOSND_FALLBACK_SAMPLE_RATE : m_SampleRate;
    format.PeriodBytes = m_RenderFallbackActive ? m_PacketSize / 3 : m_PacketSize;
    format.BufferBytes = format.PeriodBytes * m_NotificationCount;
    status = ViosndConfigurePcmFormat(m_Device, m_StreamId, &format);
    if (NT_SUCCESS(status))
    {
        m_Prepared = TRUE;
        status = m_Capture ? QueueCapturePackets() : QueueRenderPackets(FALSE);
    }
    if (NT_SUCCESS(status))
    {
        status = ViosndStartPcm(m_Device, m_StreamId);
    }
    if (NT_SUCCESS(status))
    {
        m_Started = TRUE;
        LARGE_INTEGER frequency;
        m_RunStartPosition = m_Position;
        m_RunStartQpc = KeQueryPerformanceCounter(&frequency).QuadPart;
        m_QpcFrequency = frequency.QuadPart;
    }
    else if (m_Prepared && status != STATUS_IO_TIMEOUT)
    {
        NTSTATUS cleanup = StopPcm();
        if (!NT_SUCCESS(cleanup))
        {
            return cleanup;
        }
    }
    return status;
}

NTSTATUS
CViosndMiniportWaveRTStream::StopPcm()
{
    NTSTATUS status;
    if (m_Started)
    {
        // Count completed playback before the device starts flushing on STOP.
        if (!m_Capture && m_OutstandingWrites != 0)
        {
            ReclaimRenderPackets();
        }
        status = ViosndStopPcm(m_Device, m_StreamId);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        m_Started = FALSE;
    }
    if (m_Prepared)
    {
        status = ViosndReleasePcm(m_Device, m_StreamId);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        m_Prepared = FALSE;
    }

    // RELEASE flushes unplayed TX and empty RX. Recycle only returned buffers,
    // without reporting the flush as newly played or captured samples.
    if (m_Capture)
    {
        ReclaimCapturePackets();
    }
    else
    {
        ReclaimRenderPackets();
    }
    if (m_Capture ? m_CaptureInFlight != 0 : m_OutstandingWrites != 0)
    {
        return STATUS_DEVICE_BUSY;
    }
    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    m_NextSubmitPacket = m_PacketNumber;
    KeReleaseSpinLock(&m_PacketLock, irql);
    m_RunStartQpc = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
CViosndMiniportWaveRTStream::SwitchRenderToFallback()
{
    NTSTATUS status = StopPcm();
    if (!NT_SUCCESS(status) || KeReadStateEvent(&m_StopEvent))
    {
        return status;
    }
    m_RenderFallbackActive = TRUE;
    status = ConfigurePcm();
    if (status == STATUS_NOT_SUPPORTED && !m_Prepared)
    {
        m_RenderFallbackActive = FALSE;
        status = ConfigurePcm();
    }
    return status;
}

VOID CViosndMiniportWaveRTStream::RenderWorkerLoop()
{
    LARGE_INTEGER interval;
    ULONG lastCompletedPackets = m_PacketNumber;
    ULONGLONG lastProgress = KeQueryInterruptTime();
    const ULONGLONG retryAfter = 3ULL * m_PacketSize * 10000000 / (m_SampleRate * VIOSND_FRAME_BYTES);
    PVOID waitObjects[3];

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    interval.QuadPart = -(10LL * VIOSND_POLL_INTERVAL_US);
    waitObjects[0] = &m_StopEvent;
    waitObjects[1] = &m_KickEvent;

    // A normal timeout can round up to a full system tick, missing the
    // next cyclic render period or a single-packet event deadline.
    PEX_TIMER timer = (!m_Capture || m_NotificationCount <= 2) ? ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION)
                                                               : NULL;
    if (timer != NULL)
    {
        waitObjects[2] = timer;
        ExSetTimer(timer, interval.QuadPart, -interval.QuadPart, NULL);
    }

    for (;;)
    {
        NTSTATUS waitStatus;

        waitStatus = KeWaitForMultipleObjects(timer != NULL ? 3 : 2,
                                              waitObjects,
                                              WaitAny,
                                              Executive,
                                              KernelMode,
                                              FALSE,
                                              timer != NULL ? NULL : &interval,
                                              NULL);
        if (waitStatus == STATUS_WAIT_0)
        {
            break;
        }

        if (m_Capture)
        {
            ReclaimCapturePackets();
        }
        else if (m_OutstandingWrites != 0)
        {
            ReclaimRenderPackets();
        }
        if (!NT_SUCCESS(m_StreamStatus))
        {
            break;
        }
        ULONGLONG now = KeQueryInterruptTime();
        BOOLEAN progressed = m_PacketNumber != lastCompletedPackets;
        if (progressed || (!m_Capture && m_OutstandingWrites == 0))
        {
            lastCompletedPackets = m_PacketNumber;
            lastProgress = now;
            m_CaptureStallLoops = 0;
            ViosndPollEvents(m_Device);
        }
        else if (!m_Capture && now - lastProgress >= retryAfter)
        {
            ViosndNotifyPcm(m_Device, FALSE, TRUE);
            lastProgress = now;
        }
        else if (m_Capture && m_CaptureInFlight != 0)
        {
            m_CaptureStallLoops++;
            if ((m_CaptureStallLoops % VIOSND_COMPLETION_STALL_LOG_LOOPS) == 0)
            {
                VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                           DPFLTR_ERROR_LEVEL,
                           "viosnd: stream %u capture no completion loops=%u inFlight=%u next=%u pos=%llu\n",
                           m_StreamId,
                           m_CaptureStallLoops,
                           m_CaptureInFlight,
                           m_NextSubmitPacket,
                           m_Position);
            }
        }

        if (KeReadStateEvent(&m_StopEvent))
        {
            break;
        }
        if (m_Capture)
        {
            m_StreamStatus = QueueCapturePackets();
        }
        else
        {
            // Give the OS a chance to refill a single-packet buffer after notification.
            BOOLEAN poll = waitStatus == STATUS_TIMEOUT || waitStatus == STATUS_WAIT_0 + 2;
            m_StreamStatus = QueueRenderPackets(!progressed && poll);
            if (NT_SUCCESS(m_StreamStatus))
            {
                MaybeSwitchRenderFallback();
            }
        }
        if (!NT_SUCCESS(m_StreamStatus))
        {
            SignalNotification();
            break;
        }
        if (m_EosSet && m_OutstandingWrites == 0)
        {
            break;
        }
    }
    if (timer != NULL)
    {
        ExDeleteTimer(timer, TRUE, TRUE, NULL);
    }
}

static VOID ViosndRenderThread(_In_ PVOID Context)
{
    CViosndMiniportWaveRTStream *stream = (CViosndMiniportWaveRTStream *)Context;

    stream->RenderWorkerLoop();
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID ViosndQuiesceStreams(_Inout_ VIOSND_STREAMS *Streams)
{
    for (auto stream : Streams->Active)
    {
        if (stream != NULL)
        {
            KeSetEvent(&stream->m_StopEvent, IO_NO_INCREMENT, FALSE);
        }
    }
    for (auto &stream : Streams->Active)
    {
        if (stream == NULL)
        {
            continue;
        }
        stream->StopRenderWorker();
        // Only free unused pool entries here. Reset returns the in-flight I/O.
        stream->FreeRenderIoPool();
        stream->FreeCaptureIoPool();
        stream->ResetStream();
        stream->m_StreamStatus = Streams->Removed ? STATUS_DEVICE_REMOVED : STATUS_DEVICE_NOT_READY;
        stream->SignalNotification();
        stream = NULL;
    }
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::SetState(_In_ KSSTATE State)
{
    VIOSND_STREAMS *streams = ViosndGetStreams(m_Device);
    KeWaitForSingleObject(&streams->Mutex, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = streams->Removed ? STATUS_DEVICE_REMOVED : SetStateLocked(State);
    if (status == STATUS_IO_TIMEOUT)
    {
        // START may complete after a timeout. Reset before any stream can reuse the queues.
        ViosndStopTransport(m_Device, FALSE);
    }
    KeReleaseMutex(&streams->Mutex, FALSE);
    return status;
}

NTSTATUS CViosndMiniportWaveRTStream::SetStateLocked(_In_ KSSTATE State)
{
    NTSTATUS status;
    if (State == KSSTATE_RUN)
    {
        if (m_ThreadHandle != NULL)
        {
            return m_StreamStatus;
        }
        if (m_Buffer == NULL || m_PacketSize == 0 || m_Prepared || m_CaptureInFlight != 0 ||
            (!m_Capture && m_OutstandingWrites != 0))
        {
            return STATUS_INVALID_DEVICE_STATE;
        }

        auto &owner = ViosndGetStreams(m_Device)->Active[m_Capture ? VIRTIO_SND_D_INPUT : VIRTIO_SND_D_OUTPUT];
        if (owner != NULL && owner != this)
        {
            return STATUS_DEVICE_BUSY;
        }
        // Rebuild the transport on the first RUN after error recovery.
        status = ViosndInitializeDevice(m_Device);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        owner = this;
        status = m_Capture ? AllocateCaptureIoPool() : AllocateRenderIoPool();
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        m_StreamStatus = STATUS_SUCCESS;
        m_FallbackMonitorStartQpc = 0;
        status = ConfigurePcm();
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        KSSTATE oldState = m_State;
        m_State = State;
        status = StartRenderWorker();
        if (!NT_SUCCESS(status))
        {
            NTSTATUS cleanup = StopPcm();
            m_State = oldState;
            return NT_SUCCESS(cleanup) ? status : cleanup;
        }
        KeSetEvent(&m_KickEvent, IO_NO_INCREMENT, FALSE);
        return STATUS_SUCCESS;
    }

    // Stop submissions before STOP, then RELEASE to return all queued buffers.
    StopRenderWorker();
    if (m_StreamStatus == STATUS_IO_TIMEOUT)
    {
        // The worker can also time out while switching render formats.
        return STATUS_IO_TIMEOUT;
    }
    if (m_Prepared || m_CaptureInFlight != 0 || (!m_Capture && m_OutstandingWrites != 0))
    {
        status = StopPcm();
        if (!NT_SUCCESS(status))
        {
            m_StreamStatus = status;
            return status;
        }
    }

    m_State = State;
    if (State == KSSTATE_STOP)
    {
        ResetStream();
    }
    return STATUS_SUCCESS;
}

VOID CViosndMiniportWaveRTStream::ResetStream()
{
    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    m_State = KSSTATE_STOP;
    m_Started = FALSE;
    m_Prepared = FALSE;
    m_CaptureInFlight = 0;
    m_PacketNumber = 0;
    m_LastOsWritePacket = MAXULONG;
    m_WritePacketSeen = FALSE;
    m_EosSet = FALSE;
    m_NextSubmitPacket = 0;
    m_NextReadPacket = 0;
    m_EosPacketNumber = MAXULONG;
    m_EosPacketLength = 0;
    m_OutstandingWrites = 0;
    m_RenderFallbackActive = FALSE;
    m_RenderFallbackAttempted = FALSE;
    m_StreamStatus = STATUS_SUCCESS;
    m_Position = 0;
    m_RunStartQpc = 0;
    KeReleaseSpinLock(&m_PacketLock, irql);
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::GetPosition(_Out_ PKSAUDIO_POSITION Position)
{
    ULONGLONG currentPosition;
    ULONGLONG playOffset;
    ULONGLONG writeLead;

    if (m_BufferSize == 0)
    {
        Position->PlayOffset = 0;
        Position->WriteOffset = 0;
        return STATUS_SUCCESS;
    }

    if (m_Capture)
    {
        ULONGLONG recordOffset;

        recordOffset = m_Position % m_BufferSize;
        Position->PlayOffset = recordOffset;
        Position->WriteOffset = recordOffset;
        m_CapturePositionQueries++;
        if (m_CapturePositionQueries <= 8 || (m_CapturePositionQueries & 0x7f) == 0)
        {
            VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                       DPFLTR_ERROR_LEVEL,
                       "viosnd: stream %u capture GetPosition count=%u posOffset=%llu pos=%llu inFlight=%u "
                       "nextSubmit=%u\n",
                       m_StreamId,
                       m_CapturePositionQueries,
                       recordOffset,
                       m_Position,
                       m_CaptureInFlight,
                       m_NextSubmitPacket);
        }
        return STATUS_SUCCESS;
    }

    currentPosition = GetRenderClockPosition();
    playOffset = currentPosition % m_BufferSize;
    writeLead = m_NotificationCount > 1 ? m_PacketSize : 0;
    Position->PlayOffset = playOffset;
    Position->WriteOffset = (playOffset + writeLead) % m_BufferSize;
    m_RenderPositionQueries++;
    if (m_RenderPositionQueries <= 8 || (m_RenderPositionQueries & 0x7f) == 0)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: stream %u render GetPosition count=%u play=%llu write=%llu qpcPos=%llu donePos=%llu "
                   "next=%u outstanding=%u last=%u state=%u\n",
                   m_StreamId,
                   m_RenderPositionQueries,
                   Position->PlayOffset,
                   Position->WriteOffset,
                   currentPosition,
                   m_Position,
                   m_NextSubmitPacket,
                   m_OutstandingWrites,
                   m_LastOsWritePacket,
                   m_State);
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::AllocateAudioBuffer(_In_ ULONG RequestedSize,
                                                 _Out_ PMDL *AudioBufferMdl,
                                                 _Out_ ULONG *ActualSize,
                                                 _Out_ ULONG *OffsetFromFirstPage,
                                                 _Out_ MEMORY_CACHING_TYPE *CacheType)
{
    return AllocateBuffer(0, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

NTSTATUS
CViosndMiniportWaveRTStream::AllocateBuffer(_In_ ULONG Notifications,
                                            _In_ ULONG RequestedSize,
                                            _Out_ PMDL *AudioBufferMdl,
                                            _Out_ ULONG *ActualSize,
                                            _Out_ ULONG *OffsetFromFirstPage,
                                            _Out_ MEMORY_CACHING_TYPE *CacheType)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    ULONG allocationSize;

    low.QuadPart = 0;
    high.QuadPart = MAXLONGLONG;
    skip.QuadPart = 0;
    if (m_Mdl != NULL || m_Prepared)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ULONG packetSize, packetCount;
    NTSTATUS status = ViosndBufferLayout(m_SampleRate, RequestedSize, Notifications, &packetSize, &packetCount);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    allocationSize = packetSize * packetCount;
    m_Mdl = MmAllocatePagesForMdlEx(low, high, skip, allocationSize, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (m_Mdl == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    m_Buffer = MmGetSystemAddressForMdlSafe(m_Mdl, NormalPagePriority | MdlMappingNoExecute);
    if (m_Buffer == NULL)
    {
        FreeAudioBuffer(m_Mdl, allocationSize);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ULONG allocatedSize = MmGetMdlByteCount(m_Mdl);
    RtlZeroMemory(m_Buffer, allocatedSize);
    m_BufferSize = allocationSize;
    m_NotificationCount = packetCount;
    m_PacketSize = packetSize;
    *AudioBufferMdl = m_Mdl;
    *ActualSize = m_BufferSize;
    *OffsetFromFirstPage = 0;
    *CacheType = MmCached;
    VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
               DPFLTR_ERROR_LEVEL,
               "viosnd: stream %u %s AllocateAudioBuffer requested=%u allocated=%u actual=%u packet=%u notif=%u\n",
               m_StreamId,
               m_Capture ? "capture" : "render",
               RequestedSize,
               allocatedSize,
               m_BufferSize,
               m_PacketSize,
               m_NotificationCount);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID)
CViosndMiniportWaveRTStream::FreeAudioBuffer(_In_opt_ PMDL AudioBufferMdl, _In_ ULONG BufferSize)
{
    UNREFERENCED_PARAMETER(BufferSize);

    if (AudioBufferMdl == m_Mdl)
    {
        VIOSND_STREAMS *streams = ViosndGetStreams(m_Device);
        KeWaitForSingleObject(&streams->Mutex, Executive, KernelMode, FALSE, NULL);
        auto &owner = streams->Active[m_Capture ? VIRTIO_SND_D_INPUT : VIRTIO_SND_D_OUTPUT];
        if (owner == this)
        {
            if (!NT_SUCCESS(SetStateLocked(KSSTATE_STOP)))
            {
                // FreeAudioBuffer cannot report a failed STOP/RELEASE. Revoke DMA
                // ownership before letting the last stream reference go.
                ViosndStopTransport(m_Device, FALSE);
            }
            FreeRenderIoPool();
            FreeCaptureIoPool();
            owner = NULL;
        }
        m_Mdl = NULL;
        m_Buffer = NULL;
        m_BufferSize = 0;
        m_NotificationCount = 0;
        m_PacketSize = 0;
        KeReleaseMutex(&streams->Mutex, FALSE);
    }

    if (AudioBufferMdl != NULL)
    {
        MmFreePagesFromMdl(AudioBufferMdl);
        ExFreePool(AudioBufferMdl);
    }
}

STDMETHODIMP_(VOID)
CViosndMiniportWaveRTStream::GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY *Latency)
{
    // There is no hardware FIFO independent of the WaveRT and VirtIO buffers.
    RtlZeroMemory(Latency, sizeof(*Latency));
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER *Register)
{
    RtlZeroMemory(Register, sizeof(*Register));
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER *Register)
{
    RtlZeroMemory(Register, sizeof(*Register));
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::AllocateBufferWithNotification(_In_ ULONG NotificationCount,
                                                            _In_ ULONG RequestedSize,
                                                            _Out_ PMDL *AudioBufferMdl,
                                                            _Out_ ULONG *ActualSize,
                                                            _Out_ ULONG *OffsetFromFirstPage,
                                                            _Out_ MEMORY_CACHING_TYPE *CacheType)
{
    if (NotificationCount != 1 && NotificationCount != 2)
    {
        return STATUS_INVALID_PARAMETER;
    }
    return AllocateBuffer(NotificationCount, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID)
CViosndMiniportWaveRTStream::FreeBufferWithNotification(_In_ PMDL AudioBufferMdl, _In_ ULONG BufferSize)
{
    FreeAudioBuffer(AudioBufferMdl, BufferSize);
}

// Caller holds m_PacketLock, also used while signaling to serialize unregistration.
CViosndMiniportWaveRTStream::Notification *CViosndMiniportWaveRTStream::FindNotification(_In_ PKEVENT Event)
{
    for (PLIST_ENTRY entry = m_Notifications.Flink; entry != &m_Notifications; entry = entry->Flink)
    {
        Notification *item = CONTAINING_RECORD(entry, Notification, Link);
        if (item->Event == Event)
        {
            return item;
        }
    }
    return NULL;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::RegisterNotificationEvent(_In_ PKEVENT NotificationEvent)
{
    if (NotificationEvent == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }
    Notification *item = (Notification *)ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(*item), VIOSND_POOL_TAG);
    if (item == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    item->Event = NotificationEvent;

    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    if (FindNotification(NotificationEvent) != NULL)
    {
        KeReleaseSpinLock(&m_PacketLock, irql);
        ExFreePoolWithTag(item, VIOSND_POOL_TAG);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    InsertTailList(&m_Notifications, &item->Link);
    KeReleaseSpinLock(&m_PacketLock, irql);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRTStream::UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent)
{
    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    Notification *item = FindNotification(NotificationEvent);
    if (item != NULL)
    {
        RemoveEntryList(&item->Link);
    }
    KeReleaseSpinLock(&m_PacketLock, irql);
    if (item == NULL)
    {
        return STATUS_NOT_FOUND;
    }
    ExFreePoolWithTag(item, VIOSND_POOL_TAG);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL) STDMETHODIMP_(NTSTATUS) CViosndMiniportWaveRTStream::GetReadPacket(
                                                                                                    _Out_ ULONG *PacketNumber,
                                                                                                    _Out_ DWORD *Flags,
                                                                                                    _Out_ ULONG64 *PerformanceCounterValue,
                                                                                                    _Out_ BOOL *MoreData)
{
    if (!m_Capture || m_Buffer == NULL || m_PacketSize == 0 || m_NotificationCount > SIZEOF_ARRAY(m_CaptureQpc))
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (!NT_SUCCESS(m_StreamStatus))
    {
        return m_StreamStatus;
    }

    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    if (m_State != KSSTATE_RUN || m_OutstandingWrites == 0)
    {
        KeReleaseSpinLock(&m_PacketLock, irql);
        return STATUS_DEVICE_NOT_READY;
    }

    *PacketNumber = m_NextReadPacket++;
    *Flags = 0;
    *PerformanceCounterValue = m_CaptureQpc[*PacketNumber % m_NotificationCount];
    m_OutstandingWrites--;
    *MoreData = m_OutstandingWrites != 0 ? TRUE : FALSE;
    m_CaptureReadPackets++;
    KeReleaseSpinLock(&m_PacketLock, irql);
    if (m_CaptureReadPackets <= 16 || ((*PacketNumber) & 0x7f) == 0)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: stream %u capture GetReadPacket count=%u packet=%u ready=%u more=%u qpc=%llu\n",
                   m_StreamId,
                   m_CaptureReadPackets,
                   *PacketNumber,
                   m_OutstandingWrites,
                   *MoreData,
                   *PerformanceCounterValue);
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL) STDMETHODIMP_(NTSTATUS) CViosndMiniportWaveRTStream::SetWritePacket(
                                                                                                    _In_ ULONG PacketNumber,
                                                                                                    _In_ DWORD Flags,
                                                                                                    _In_ ULONG EosPacketLength)
{
    if (m_Capture || m_Buffer == NULL || m_PacketSize == 0)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (!NT_SUCCESS(m_StreamStatus))
    {
        return m_StreamStatus;
    }
    if ((Flags & ~KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0 || (Flags != 0 && EosPacketLength > m_PacketSize))
    {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL irql;
    KeAcquireSpinLock(&m_PacketLock, &irql);
    NTSTATUS status = STATUS_SUCCESS;
    if (m_EosSet)
    {
        status = STATUS_INVALID_DEVICE_STATE;
    }
    else if ((LONG)(PacketNumber - m_NextSubmitPacket) < 0)
    {
        status = STATUS_DATA_LATE_ERROR;
    }
    else if (PacketNumber - m_PacketNumber >= m_NotificationCount)
    {
        status = STATUS_DATA_OVERRUN;
    }
    else
    {
        m_WritePacketSeen = TRUE;
        m_LastOsWritePacket = PacketNumber;
        if ((Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0)
        {
            m_EosSet = TRUE;
            m_EosPacketNumber = PacketNumber;
            m_EosPacketLength = EosPacketLength;
        }
    }
    KeReleaseSpinLock(&m_PacketLock, irql);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if ((PacketNumber & VIOSND_PERIODIC_LOG_MASK) == 0 || m_OutstandingWrites == 0)
    {
        VIOSND_LOG(DPFLTR_IHVDRIVER_ID,
                   DPFLTR_ERROR_LEVEL,
                   "viosnd: stream %u render SetWritePacket packet=%u flags=0x%x last=%u next=%u outstanding=%u "
                   "state=%u\n",
                   m_StreamId,
                   PacketNumber,
                   Flags,
                   m_LastOsWritePacket,
                   m_NextSubmitPacket,
                   m_OutstandingWrites,
                   m_State);
    }

    KeSetEvent(&m_KickEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL) STDMETHODIMP_(NTSTATUS) CViosndMiniportWaveRTStream::GetOutputStreamPresentationPosition(
                                                                                                    _Out_ KSAUDIO_PRESENTATION_POSITION *PresentationPosition)
{
    ULONGLONG currentPosition = m_Capture ? m_Position : GetRenderClockPosition();

    PresentationPosition->u64PositionInBlocks = currentPosition /
                                                ((VIOSND_DEFAULT_CHANNELS * VIOSND_DEFAULT_BITS_PER_SAMPLE) / 8);
    PresentationPosition->u64QPCPosition = KeQueryPerformanceCounter(NULL).QuadPart;
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL) STDMETHODIMP_(NTSTATUS) CViosndMiniportWaveRTStream::GetPacketCount(
                                                                                                    _Out_ ULONG *PacketCount)
{
    *PacketCount = m_PacketNumber;
    return m_StreamStatus;
}

CViosndMiniportWaveRT::CViosndMiniportWaveRT(_In_ PVIOSND_DEVICE Device, _In_ ULONG StreamId, _In_ BOOLEAN Capture)
    : m_RefCount(1), m_Device(Device), m_StreamId(StreamId), m_Capture(Capture), m_Port(NULL), m_RenderPins{}
{
    ViosndReferenceDevice(m_Device);
    m_Descriptor = Capture ? ViosndCaptureFilterDescriptor : ViosndRenderFilterDescriptor;
    if (ViosndSupportsRate(Device, Capture, VIOSND_CD_SAMPLE_RATE))
    {
        RtlCopyMemory(m_RenderPins, ViosndRenderPins, sizeof(m_RenderPins));
        m_RenderPins[VIOSND_PIN_SYSTEM].KsPinDescriptor.DataRangesCount = SIZEOF_ARRAY(ViosndPinDataRangePointersStream);
        m_Descriptor.Pins = m_RenderPins;
    }
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRT::QueryInterface(_In_ REFIID InterfaceId, _COM_Outptr_ PVOID *Interface)
{
    if (Interface == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Interface = NULL;
    if (IsEqualGUIDAligned(InterfaceId, IID_IUnknown) || IsEqualGUIDAligned(InterfaceId, IID_IMiniport) ||
        IsEqualGUIDAligned(InterfaceId, IID_IMiniportWaveRT))
    {
        *Interface = (IMiniportWaveRT *)this;
    }

    if (*Interface == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(ULONG)
CViosndMiniportWaveRT::AddRef()
{
    return (ULONG)InterlockedIncrement(&m_RefCount);
}

STDMETHODIMP_(ULONG)
CViosndMiniportWaveRT::Release()
{
    LONG count = InterlockedDecrement(&m_RefCount);
    if (count == 0)
    {
        ViosndDereferenceDevice(m_Device);
        this->~CViosndMiniportWaveRT();
        ExFreePoolWithTag(this, VIOSND_POOL_TAG);
    }
    return (ULONG)count;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRT::GetDescription(_Out_ PPCFILTER_DESCRIPTOR *Description)
{
    *Description = &m_Descriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRT::DataRangeIntersection(_In_ ULONG PinId,
                                             _In_ PKSDATARANGE DataRange,
                                             _In_ PKSDATARANGE MatchingDataRange,
                                             _In_ ULONG OutputBufferLength,
                                             _Out_writes_bytes_to_opt_(OutputBufferLength,
                                                                       *ResultantFormatLength) PVOID ResultantFormat,
                                             _Out_ PULONG ResultantFormatLength)
{
    if (PinId != VIOSND_PIN_SYSTEM || MatchingDataRange->FormatSize < sizeof(KSDATARANGE_AUDIO))
    {
        return STATUS_NOT_IMPLEMENTED;
    }
    if (DataRange->FormatSize < sizeof(KSDATARANGE_AUDIO))
    {
        return STATUS_NOT_IMPLEMENTED;
    }

    const KSDATARANGE_AUDIO *client = (PKSDATARANGE_AUDIO)DataRange;
    const KSDATARANGE_AUDIO *match = (PKSDATARANGE_AUDIO)MatchingDataRange;
    const ULONG rate = match->MinimumSampleFrequency;
    if (!ViosndSupportsRate(m_Device, m_Capture, rate) || client->MaximumChannels < VIOSND_DEFAULT_CHANNELS ||
        client->MinimumBitsPerSample > VIOSND_DEFAULT_BITS_PER_SAMPLE ||
        client->MaximumBitsPerSample < VIOSND_DEFAULT_BITS_PER_SAMPLE || client->MinimumSampleFrequency > rate ||
        client->MaximumSampleFrequency < rate)
    {
        return STATUS_NO_MATCH;
    }

    *ResultantFormatLength = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    if (OutputBufferLength == 0)
    {
        return STATUS_BUFFER_OVERFLOW;
    }
    if (OutputBufferLength < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (ResultantFormat == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    ViosndBuildFormat(rate, (PKSDATAFORMAT_WAVEFORMATEXTENSIBLE)ResultantFormat);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRT::Init(_In_ PUNKNOWN UnknownAdapter, _In_ PRESOURCELIST ResourceList, _In_ PPORTWAVERT Port)
{
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    m_Port = Port;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRT::NewStream(_Out_ PMINIPORTWAVERTSTREAM *Stream,
                                 _In_ PPORTWAVERTSTREAM PortStream,
                                 _In_ ULONG Pin,
                                 _In_ BOOLEAN Capture,
                                 _In_ PKSDATAFORMAT DataFormat)
{
    UNREFERENCED_PARAMETER(PortStream);

    if (Stream == NULL || Pin != VIOSND_PIN_SYSTEM || Capture != m_Capture ||
        !ViosndIsSupportedFormat(m_Device, m_Capture, DataFormat))
    {
        return STATUS_INVALID_PARAMETER;
    }

    PVOID memory = ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(CViosndMiniportWaveRTStream), VIOSND_POOL_TAG);
    if (memory == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ULONG rate = ((PKSDATAFORMAT_WAVEFORMATEX)DataFormat)->WaveFormatEx.nSamplesPerSec;
    *Stream = new (memory) CViosndMiniportWaveRTStream(this, m_Device, m_StreamId, m_Capture, rate);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CViosndMiniportWaveRT::GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION DeviceDescription)
{
    RtlZeroMemory(DeviceDescription, sizeof(*DeviceDescription));
    DeviceDescription->Version = DEVICE_DESCRIPTION_VERSION;
    DeviceDescription->Master = TRUE;
    DeviceDescription->ScatterGather = TRUE;
    DeviceDescription->Dma32BitAddresses = FALSE;
    DeviceDescription->InterfaceType = PCIBus;
    DeviceDescription->DmaWidth = Width32Bits;
    DeviceDescription->DmaSpeed = Compatible;
    DeviceDescription->MaximumLength = VIOSND_MAX_BUFFER_BYTES;
    return STATUS_SUCCESS;
}

NTSTATUS
ViosndCreateWaveRTMiniport(_In_ PVIOSND_DEVICE Device,
                           _In_ ULONG StreamId,
                           _In_ BOOLEAN Capture,
                           _Outptr_ PMINIPORT *Miniport)
{
    PVOID memory;

    *Miniport = NULL;
    memory = ExAllocatePoolUninitialized(NonPagedPoolNx, sizeof(CViosndMiniportWaveRT), VIOSND_POOL_TAG);
    if (memory == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *Miniport = new (memory) CViosndMiniportWaveRT(Device, StreamId, Capture);
    return STATUS_SUCCESS;
}
