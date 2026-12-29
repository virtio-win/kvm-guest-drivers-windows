/*
 * This file contains vioscsi StorPort miniport driver
 *
 * Copyright (c) 2012-2017 Red Hat, Inc.
 *
 * Author(s):
 *  Vadim Rozenfeld <vrozenfe@redhat.com>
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
#include "vioscsi.h"
#include "helper.h"
#include "vioscsidt.h"
#include "trace.h"

#if defined(EVENT_TRACING)
#include "vioscsi.tmh"
#endif

#define MS_SM_HBA_API
#include <hbapiwmi.h>

#include <hbaapi.h>
#include <ntddscsi.h>

#define VioScsiWmi_MofResourceName L"MofResource"

#include "resources.h"
#include "..\build\vendor.ver"

#define VIOSCSI_SETUP_GUID_INDEX             0
#define VIOSCSI_MS_ADAPTER_INFORM_GUID_INDEX 1
#define VIOSCSI_MS_PORT_INFORM_GUID_INDEX    2
#define VIOSCSI_DIAG_GUID_INDEX              3
#define VIOSCSI_TELEMETRY_GUID_INDEX         4

// Method ids for VIOSCSI_TELEMETRY_GUID_INDEX.
#define VIOSCSI_TELEMETRY_METHOD_GETCHUNK    1
#define VIOSCSI_TELEMETRY_METHOD_SETENABLED  2

BOOLEAN IsCrashDumpMode;
// Statically initialized so it sits in the image's .data with the magic already in place.
// clang-format off
VIOSCSI_TELEMETRY_DIRECTORY VioScsiTelemetryDirectory =
{
    VIOSCSI_TELEMETRY_DIRECTORY_MAGIC,          // Magic
    VIOSCSI_TELEMETRY_DIRECTORY_VERSION,        // Version
    sizeof(PVOID),                              // PointerSize
    VIOSCSI_MAX_TELEMETRY_ADAPTERS,             // MaxAdapters
    FIELD_OFFSET(ADAPTER_EXTENSION, Telemetry), // TelemetryOffset
    0,                                          // Reserved
    { NULL },                                   // Adapters
};
// clang-format on

sp_DRIVER_INITIALIZE DriverEntry;
HW_INITIALIZE VioScsiHwInitialize;
HW_BUILDIO VioScsiBuildIo;
HW_STARTIO VioScsiStartIo;
HW_FIND_ADAPTER VioScsiFindAdapter;
HW_RESET_BUS VioScsiResetBus;
HW_ADAPTER_CONTROL VioScsiAdapterControl;
HW_UNIT_CONTROL VioScsiUnitControl;
HW_INTERRUPT VioScsiInterrupt;
HW_DPC_ROUTINE VioScsiCompleteDpcRoutine;
HW_PASSIVE_INITIALIZE_ROUTINE VioScsiPassiveInitializeRoutine;
HW_MESSAGE_SIGNALED_INTERRUPT_ROUTINE VioScsiMSInterrupt;

#ifdef EVENT_TRACING
PVOID TraceContext = NULL;
VOID WppCleanupRoutine(PVOID arg1)
{
    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " WppCleanupRoutine\n");
    WPP_CLEANUP(NULL, TraceContext);
}
#endif

BOOLEAN
VioScsiHwInitialize(IN PVOID DeviceExtension);

BOOLEAN
VioScsiHwReinitialize(IN PVOID DeviceExtension);

BOOLEAN
VioScsiBuildIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb);

BOOLEAN
VioScsiStartIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb);

ULONG
VioScsiFindAdapter(IN PVOID DeviceExtension,
                   IN PVOID HwContext,
                   IN PVOID BusInformation,
                   IN PCHAR ArgumentString,
                   IN OUT PPORT_CONFIGURATION_INFORMATION ConfigInfo,
                   IN PBOOLEAN Again);

BOOLEAN
VioScsiResetBus(IN PVOID DeviceExtension, IN ULONG PathId);

SCSI_ADAPTER_CONTROL_STATUS
VioScsiAdapterControl(IN PVOID DeviceExtension, IN SCSI_ADAPTER_CONTROL_TYPE ControlType, IN PVOID Parameters);

SCSI_UNIT_CONTROL_STATUS
VioScsiUnitControl(IN PVOID DeviceExtension, IN SCSI_UNIT_CONTROL_TYPE ControlType, IN PVOID Parameters);

UCHAR
VioScsiProcessPnP(IN PVOID DeviceExtension, IN PSRB_TYPE Srb);

BOOLEAN
FORCEINLINE
PreProcessRequest(IN PVOID DeviceExtension, IN PSRB_TYPE Srb);

VOID FORCEINLINE PostProcessRequest(IN PVOID DeviceExtension, IN PSRB_TYPE Srb);

VOID FORCEINLINE DispatchQueue(IN PVOID DeviceExtension, IN ULONG MessageId);

BOOLEAN
VioScsiInterrupt(IN PVOID DeviceExtension);

VOID TransportReset(IN PVOID DeviceExtension, IN PVirtIOSCSIEvent evt);

VOID ParamChange(IN PVOID DeviceExtension, IN PVirtIOSCSIEvent evt);

BOOLEAN
VioScsiMSInterrupt(IN PVOID DeviceExtension, IN ULONG MessageID);

VOID VioScsiWmiInitialize(IN PVOID DeviceExtension);

VOID VioScsiWmiSrb(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb);

VOID VioScsiIoControl(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb);

BOOLEAN
VioScsiQueryWmiDataBlock(IN PVOID Context,
                         IN PSCSIWMI_REQUEST_CONTEXT RequestContext,
                         IN ULONG GuidIndex,
                         IN ULONG InstanceIndex,
                         IN ULONG InstanceCount,
                         IN OUT PULONG InstanceLengthArray,
                         IN ULONG OutBufferSize,
                         OUT PUCHAR Buffer);

UCHAR
VioScsiExecuteWmiMethod(IN PVOID Context,
                        IN PSCSIWMI_REQUEST_CONTEXT RequestContext,
                        IN ULONG GuidIndex,
                        IN ULONG InstanceIndex,
                        IN ULONG MethodId,
                        IN ULONG InBufferSize,
                        IN ULONG OutBufferSize,
                        IN OUT PUCHAR Buffer);

UCHAR
VioScsiQueryWmiRegInfo(IN PVOID Context, IN PSCSIWMI_REQUEST_CONTEXT RequestContext, OUT PWCHAR *MofResourceName);

VOID VioScsiReadExtendedData(IN PVOID Context, OUT PUCHAR Buffer);
VOID VioScsiReadDiagData(IN PVOID Context, OUT PUCHAR Buffer);

VOID VioScsiSaveInquiryData(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb);

VOID VioScsiPatchInquiryData(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb);

GUID VioScsiWmiExtendedInfoGuid = VioScsiWmi_ExtendedInfo_Guid;
GUID VioScsiWmiAdapterInformationQueryGuid = MS_SM_AdapterInformationQueryGuid;
GUID VioScsiWmiPortInformationMethodsGuid = MS_SM_PortInformationMethodsGuid;
GUID VioScsiWmiDiagGuid = VioScsiWmi_Diag_Guid;
GUID VioScsiWmiTelemetryGuid = VioScsiWmi_Telemetry_Guid;

// clang-format off
SCSIWMIGUIDREGINFO VioScsiGuidList[] =
{
   { &VioScsiWmiExtendedInfoGuid,            1, 0 },
   { &VioScsiWmiAdapterInformationQueryGuid, 1, 0 },
   { &VioScsiWmiPortInformationMethodsGuid,  1, 0 },
   { &VioScsiWmiDiagGuid,                    1, 0 },
   { &VioScsiWmiTelemetryGuid,               1, 0 },
};
// clang-format on

#define VioScsiGuidCount (sizeof(VioScsiGuidList) / sizeof(SCSIWMIGUIDREGINFO))

void CopyUnicodeString(void *_pDest, const void *_pSrc, size_t _maxlength)
{
    PUSHORT _pDestTemp = _pDest;
    USHORT _length = _maxlength - sizeof(USHORT);
    *_pDestTemp++ = _length;
    _length = (USHORT)min(wcslen(_pSrc) * sizeof(WCHAR), _length);
    memcpy(_pDestTemp, _pSrc, _length);
}

void CopyAnsiToUnicodeString(void *_pDest, const void *_pSrc, size_t _maxlength)
{
    PUSHORT _pDestTemp = _pDest;
    PWCHAR dst;
    PCHAR src = (PCHAR)_pSrc;
    USHORT _length = _maxlength - sizeof(USHORT);
    *_pDestTemp++ = _length;
    dst = (PWCHAR)_pDestTemp;
    _length = (USHORT)min(strlen((const char *)_pSrc) * sizeof(WCHAR), _length);
    _length /= sizeof(WCHAR);
    while (_length)
    {
        *dst++ = *src++;
        --_length;
    };
}

USHORT CopyBufferToAnsiString(void *_pDest, const void *_pSrc, const char delimiter, size_t _maxlength)
{
    PCHAR dst = (PCHAR)_pDest;
    PCHAR src = (PCHAR)_pSrc;
    USHORT _length = _maxlength;

    while (_length && (*src != delimiter))
    {
        *dst++ = *src++;
        --_length;
    };
    *dst = '\0';
    return _length;
}

BOOLEAN VioScsiReadRegistryParameter(IN PVOID DeviceExtension, IN PUCHAR ValueName, IN LONG offset)
{
    BOOLEAN Ret = FALSE;
    ULONG Len = sizeof(ULONG);
    UCHAR *pBuf = NULL;
    PADAPTER_EXTENSION adaptExt;

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    pBuf = StorPortAllocateRegistryBuffer(DeviceExtension, &Len);
    if (pBuf == NULL)
    {
        RhelDbgPrint(TRACE_LEVEL_FATAL, "StorPortAllocateRegistryBuffer failed to allocate buffer\n");
        return FALSE;
    }

    memset(pBuf, 0, sizeof(ULONG));

    Ret = StorPortRegistryRead(DeviceExtension, ValueName, 1, MINIPORT_REG_DWORD, pBuf, &Len);

    if ((Ret == FALSE) || (Len == 0))
    {
        RhelDbgPrint(TRACE_LEVEL_FATAL, "StorPortRegistryRead returned 0x%x, Len = %d\n", Ret, Len);
        StorPortFreeRegistryBuffer(DeviceExtension, pBuf);
        return FALSE;
    }

    StorPortCopyMemory((PVOID)((UINT_PTR)adaptExt + offset), (PVOID)pBuf, sizeof(ULONG));

    StorPortFreeRegistryBuffer(DeviceExtension, pBuf);

    return TRUE;
}

ULONG
DriverEntry(IN PVOID DriverObject, IN PVOID RegistryPath)
{

    HW_INITIALIZATION_DATA hwInitData;
    ULONG initResult;

#ifdef EVENT_TRACING
    STORAGE_TRACE_INIT_INFO initInfo;
#endif

    InitializeDebugPrints((PDRIVER_OBJECT)DriverObject, (PUNICODE_STRING)RegistryPath);

    IsCrashDumpMode = FALSE;
    RhelDbgPrint(TRACE_LEVEL_FATAL, " Vioscsi driver started...built on %s %s\n", __DATE__, __TIME__);
    if (RegistryPath == NULL)
    {
        IsCrashDumpMode = TRUE;
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Crash dump mode\n");
    }

    RtlZeroMemory(&hwInitData, sizeof(HW_INITIALIZATION_DATA));

    hwInitData.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);

    hwInitData.HwFindAdapter = VioScsiFindAdapter;
    hwInitData.HwInitialize = VioScsiHwInitialize;
    hwInitData.HwStartIo = VioScsiStartIo;
    hwInitData.HwInterrupt = VioScsiInterrupt;
    hwInitData.HwResetBus = VioScsiResetBus;
    hwInitData.HwAdapterControl = VioScsiAdapterControl;
    hwInitData.HwUnitControl = VioScsiUnitControl;
    hwInitData.HwBuildIo = VioScsiBuildIo;

    hwInitData.NeedPhysicalAddresses = TRUE;
    hwInitData.TaggedQueuing = TRUE;
    hwInitData.AutoRequestSense = TRUE;
    hwInitData.MultipleRequestPerLu = TRUE;

    hwInitData.DeviceExtensionSize = sizeof(ADAPTER_EXTENSION);
    hwInitData.SrbExtensionSize = sizeof(SRB_EXTENSION);

    hwInitData.AdapterInterfaceType = PCIBus;

    /* Virtio doesn't specify the number of BARs used by the device; it may
     * be one, it may be more. PCI_TYPE0_ADDRESSES, the theoretical maximum
     * on PCI, is a safe upper bound.
     */
    hwInitData.NumberOfAccessRanges = PCI_TYPE0_ADDRESSES;
    hwInitData.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;

    hwInitData.SrbTypeFlags = SRB_TYPE_FLAG_STORAGE_REQUEST_BLOCK;
    hwInitData.AddressTypeFlags = ADDRESS_TYPE_FLAG_BTL8;

    initResult = StorPortInitialize(DriverObject, RegistryPath, &hwInitData, NULL);

#ifdef EVENT_TRACING
    TraceContext = NULL;

    memset(&initInfo, 0, sizeof(STORAGE_TRACE_INIT_INFO));
    initInfo.Size = sizeof(STORAGE_TRACE_INIT_INFO);
    initInfo.DriverObject = DriverObject;
    initInfo.NumErrorLogRecords = 5;
    initInfo.TraceCleanupRoutine = WppCleanupRoutine;
    initInfo.TraceContext = NULL;

    WPP_INIT_TRACING(DriverObject, RegistryPath, &initInfo);

    if (initInfo.TraceContext != NULL)
    {
        TraceContext = initInfo.TraceContext;
    }
#endif

    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " Initialize returned 0x%x\n", initResult);

    return initResult;
}

ULONG
VioScsiFindAdapter(IN PVOID DeviceExtension,
                   IN PVOID HwContext,
                   IN PVOID BusInformation,
                   IN PCHAR ArgumentString,
                   IN OUT PPORT_CONFIGURATION_INFORMATION ConfigInfo,
                   IN PBOOLEAN Again)
{
    PADAPTER_EXTENSION adaptExt;
    PVOID uncachedExtensionVa;
    USHORT queueLength = 0;
    ULONG Size;
    ULONG HeapSize;
    ULONG extensionSize;
    ULONG index;
    ULONG num_cpus;
    ULONG max_cpus;
    ULONG max_queues;
    ULONG maxTargets;
    ULONG budgetTargets;
    UCHAR max_channels;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(Again);

    ENTER_FN();

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    RtlZeroMemory(adaptExt, sizeof(ADAPTER_EXTENSION));

    adaptExt->dump_mode = IsCrashDumpMode;
    adaptExt->hba_id = HBA_ID;
    ConfigInfo->Master = TRUE;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->DmaWidth = Width32Bits;
    ConfigInfo->Dma32BitAddresses = TRUE;
    ConfigInfo->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;
    ConfigInfo->WmiDataProvider = TRUE;
    ConfigInfo->AlignmentMask = 0x3;
    ConfigInfo->MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->HwMSInterruptRoutine = VioScsiMSInterrupt;
    ConfigInfo->InterruptSynchronizationMode = InterruptSynchronizePerMessage;

    VioScsiWmiInitialize(DeviceExtension);

    if (!InitHW(DeviceExtension, ConfigInfo))
    {
        RhelDbgPrint(TRACE_LEVEL_FATAL, " Cannot initialize HardWare\n");
        return SP_RETURN_NOT_FOUND;
    }

    /* Initialize the following variables to temporary values to keep
     * Static Driver Verification happy. These values will be immediately
     * reconfigured within GetScsiConfig below, which will retrieve the runtime
     * values advertised by the underlying device.
     */
    adaptExt->scsi_config.num_queues = 1;
    adaptExt->scsi_config.seg_max = SCSI_MINIMUM_PHYSICAL_BREAKS;
    adaptExt->indirect = FALSE;
    adaptExt->max_physical_breaks = SCSI_MINIMUM_PHYSICAL_BREAKS;
    GetScsiConfig(DeviceExtension);
    SetGuestFeatures(DeviceExtension);

    /* The following *NumberOf* PORT_CONFIGURATION_INFORMATION members are set by values with a zero-based index,
     * so add one (1) to each: NumberOfBuses, MaximumNumberOfTargets and MaximumNumberOfLogicalUnits.
     * -----------------------------------------------------------------------------------------------------------
     **  NumberOfBuses:
     **  Most hypervisors will report the max_channel value as zero (0) per the VirtIO standard.
     **  The supported limit of virtio-scsi is VIRTIO_SCSI_MAX_BUSES_PER_HBA (1). The Storport limit
     **  is SCSI_MAXIMUM_BUSES_PER_ADAPTER (255). To retain similar logic to max_target and max_lun
     **  as shown below, and provide for additional channels should the VIrtIO standard ever accommodate
     **  more buses per adapter, we define max_channels as the lesser of SCSI_MAXIMUM_BUSES_PER_ADAPTER
     **  and VIRTIO_SCSI_MAX_BUSES_PER_HBA. We then use max_channels and scsi_config.max_channel + 1 as
     **  limits. To avoid an integer wrap-around following scsi_config.max_channel + 1, we also initially
     **  cast max_channel as ULONG.
     **
     **  MaximumNumberOfTargets:
     **  Most hypervisors will report the max_target value as 255 per the VirtIO standard,
     **  and whilst SCSI port used SCSI_MAXIMUM_TARGETS_PER_BUS (128), in Storport the limit is 255.
     **  To avoid an integer wrap-around following scsi_config.max_target + 1, we also initially cast
     **  max_target as ULONG.
     **
     **  MaximumNumberOfLogicalUnits:
     **  Most hypervisors will report the max_lun value as 16383 per the VirtIO standard,
     **  but the Storport limit is SCSI_MAXIMUM_LUNS_PER_TARGET (255). We also need to cast to UCHAR
     **  as MaximumNumberOfLogicalUnits is UCHAR but max_lun is ULONG. To avoid an integer wrap-around
     **  following scsi_config.max_lun + 1, we also initially cast max_lun as ULONGLONG.
     */
    max_channels = (UCHAR)min(VIRTIO_SCSI_MAX_BUSES_PER_HBA, SCSI_MAXIMUM_BUSES_PER_ADAPTER);
    ConfigInfo->NumberOfBuses = (UCHAR)min((ULONG)adaptExt->scsi_config.max_channel + 1, max_channels);
    ConfigInfo->MaximumNumberOfTargets = (UCHAR)min((ULONG)adaptExt->scsi_config.max_target + 1, 255);
    ConfigInfo->MaximumNumberOfLogicalUnits = (UCHAR)min((ULONGLONG)adaptExt->scsi_config.max_lun + 1,
                                                         SCSI_MAXIMUM_LUNS_PER_TARGET);

    ConfigInfo->MaximumTransferLength = SP_UNINITIALIZED_VALUE;  // Unlimited
    ConfigInfo->NumberOfPhysicalBreaks = SP_UNINITIALIZED_VALUE; // Unlimited

    if (!adaptExt->dump_mode)
    {
        adaptExt->max_physical_breaks = adaptExt->indirect ? MAX_PHYS_SEGMENTS : PHYS_SEGMENTS;

        /* Allow user to override max_physical_breaks via reg key
         * [HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\vioscsi\Parameters\Device]
         * "PhysicalBreaks"={dword value here}
         */
        VioScsiReadRegistryParameter(DeviceExtension,
                                     REGISTRY_MAX_PH_BREAKS,
                                     FIELD_OFFSET(ADAPTER_EXTENSION, max_physical_breaks));
        adaptExt->max_physical_breaks = min(max(SCSI_MINIMUM_PHYSICAL_BREAKS, adaptExt->max_physical_breaks),
                                            MAX_PHYS_SEGMENTS);

        if (adaptExt->scsi_config.max_sectors > 0 && adaptExt->scsi_config.max_sectors != 0xFFFF &&
            adaptExt->max_physical_breaks * PAGE_SIZE > adaptExt->scsi_config.max_sectors * SECTOR_SIZE)
        {
            adaptExt->max_physical_breaks = adaptExt->scsi_config.max_sectors * SECTOR_SIZE / PAGE_SIZE;
        }
    }
    ConfigInfo->NumberOfPhysicalBreaks = adaptExt->max_physical_breaks + 1;
    ConfigInfo->MaximumTransferLength = adaptExt->max_physical_breaks * PAGE_SIZE;

    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " NumberOfPhysicalBreaks %d\n", ConfigInfo->NumberOfPhysicalBreaks);
    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " MaximumTransferLength %d\n", ConfigInfo->MaximumTransferLength);

    num_cpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    max_cpus = KeQueryMaximumProcessorCountEx(ALL_PROCESSOR_GROUPS);
    /* Set num_cpus and max_cpus to some sane values, to keep "Static Driver Verification" happy */
    num_cpus = max(1, num_cpus);
    max_cpus = max(1, max_cpus);

    adaptExt->num_queues = adaptExt->scsi_config.num_queues;
    if (adaptExt->dump_mode || !adaptExt->msix_enabled)
    {
        adaptExt->num_queues = 1;
    }
    else
    {
        adaptExt->num_queues = min(adaptExt->num_queues, (USHORT)num_cpus);
    }

    adaptExt->action_on_reset = VioscsiResetCompleteRequests;
    VioScsiReadRegistryParameter(DeviceExtension,
                                 REGISTRY_ACTION_ON_RESET,
                                 FIELD_OFFSET(ADAPTER_EXTENSION, action_on_reset));

    // Boot default; the WMI SetEnabled method can flip telemetry_live at run time.
    adaptExt->telemetry_live = 1;
    VioScsiReadRegistryParameter(DeviceExtension,
                                 REGISTRY_TELEMETRY_ENABLED,
                                 FIELD_OFFSET(ADAPTER_EXTENSION, telemetry_live));

    adaptExt->resp_time = 0;
    VioScsiReadRegistryParameter(DeviceExtension, REGISTRY_RESP_TIME_LIMIT, FIELD_OFFSET(ADAPTER_EXTENSION, resp_time));

    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Queues %d CPUs %d\n", adaptExt->num_queues, num_cpus);

    /* Figure out the maximum number of queues we will ever need to set up. Note that this may
     * be higher than adaptExt->num_queues, because the driver may be reinitialized by calling
     * VioScsiFindAdapter again with more CPUs enabled. Unfortunately StorPortGetUncachedExtension
     * only allocates when called for the first time so we need to always use this upper bound.
     */
    if (adaptExt->dump_mode)
    {
        max_queues = adaptExt->num_queues;
    }
    else
    {
        max_queues = min(max_cpus, adaptExt->scsi_config.num_queues);
        if (adaptExt->num_queues > max_queues)
        {
            RhelDbgPrint(TRACE_LEVEL_WARNING, " Multiqueue can only use at most one queue per cpu.");
            adaptExt->num_queues = max_queues;
        }
    }

    /* This function is our only chance to allocate memory for the driver; allocations are not
     * possible later on. Even worse, the only allocation mechanism guaranteed to work in all
     * cases is StorPortGetUncachedExtension, which gives us one block of physically contiguous
     * pages.
     *
     * Allocations that need to be page-aligned will be satisfied from this one block starting
     * at the first page-aligned offset, up to adaptExt->pageAllocationSize computed below. Other
     * allocations will be cache-line-aligned, of total size adaptExt->poolAllocationSize, also
     * computed below.
     */
    adaptExt->pageAllocationSize = 0;
    adaptExt->poolAllocationSize = 0;
    adaptExt->pageOffset = 0;
    adaptExt->poolOffset = 0;
    Size = 0;
    for (index = VIRTIO_SCSI_CONTROL_QUEUE; index < max_queues + VIRTIO_SCSI_REQUEST_QUEUE_0; ++index)
    {
        virtio_query_queue_allocation(&adaptExt->vdev, index, &queueLength, &Size, &HeapSize);
        if (Size == 0)
        {
            LogError(DeviceExtension, SP_INTERNAL_ADAPTER_ERROR, __LINE__);

            RhelDbgPrint(TRACE_LEVEL_FATAL, " Virtual queue %d config failed.\n", index);
            return SP_RETURN_ERROR;
        }
        adaptExt->pageAllocationSize += ROUND_TO_PAGES(Size);
        adaptExt->poolAllocationSize += ROUND_TO_CACHE_LINES(HeapSize);
    }
    if (!adaptExt->dump_mode)
    {
        adaptExt->poolAllocationSize += ROUND_TO_CACHE_LINES(sizeof(SRB_EXTENSION));
        adaptExt->poolAllocationSize += ROUND_TO_CACHE_LINES(sizeof(VirtIOSCSIEventNode) * 8);
        adaptExt->poolAllocationSize += ROUND_TO_CACHE_LINES(sizeof(STOR_DPC) * max_queues);
        // Carved last in VioScsiHwInitialize, once. Only the normal instance gets telemetry, the
        // crash dump one has no use for it. The block is always allocated so SetEnabled can turn
        // per-I/O updates on and off at run time without a reload.
        // Shard per-target counters for the device's real target IDs, within both the
        // QueueTargetsMax count limit and the total byte budget over all queue slots. IDs at
        // or above the resulting count keep the live shared accounting; target 0 is always sharded.
        maxTargets = min((ULONG)adaptExt->scsi_config.max_target + 1, (ULONG)STOR_TELEMETRY_MAX_TARGETS);
        budgetTargets = (max_queues != 0) ? (STOR_TELEMETRY_QUEUE_TARGET_BUDGET /
                                             (max_queues * (ULONG)sizeof(TARGET_TELEMETRY)))
                                          : 1;
        adaptExt->telemetry_queue_target_count =
            min(maxTargets, min((ULONG)STOR_TELEMETRY_QUEUE_TARGETS_MAX, max(1u, budgetTargets)));
        adaptExt->telemetry_queue_capacity = max_queues;
        adaptExt->poolAllocationSize +=
            ROUND_TO_CACHE_LINES(STOR_TELEMETRY_SIZE(max_queues, adaptExt->telemetry_queue_target_count));
        adaptExt->poolAllocationSize += ROUND_TO_CACHE_LINES(sizeof(TELEMETRY_SCAN_SCRATCH));
    }
    if (max_queues + VIRTIO_SCSI_REQUEST_QUEUE_0 > MAX_QUEUES_PER_DEVICE_DEFAULT)
    {
        adaptExt->poolAllocationSize += ROUND_TO_CACHE_LINES(((ULONGLONG)max_queues + VIRTIO_SCSI_REQUEST_QUEUE_0) *
                                                             virtio_get_queue_descriptor_size());
    }

    if (adaptExt->indirect)
    {
        adaptExt->queue_depth = queueLength;
    }
    else
    {
        adaptExt->queue_depth = queueLength / ConfigInfo->NumberOfPhysicalBreaks - 1;
    }
    ConfigInfo->MaxIOsPerLun = adaptExt->queue_depth * adaptExt->num_queues;
    ConfigInfo->InitialLunQueueDepth = ConfigInfo->MaxIOsPerLun;
    ConfigInfo->MaxNumberOfIO = ConfigInfo->MaxIOsPerLun;

    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                 " breaks_number = %x  queue_depth = %x\n",
                 ConfigInfo->NumberOfPhysicalBreaks,
                 adaptExt->queue_depth);

    extensionSize = PAGE_SIZE + adaptExt->pageAllocationSize + adaptExt->poolAllocationSize;
    uncachedExtensionVa = StorPortGetUncachedExtension(DeviceExtension, ConfigInfo, extensionSize);
    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                 " StorPortGetUncachedExtension uncachedExtensionVa = %p allocation size = %d\n",
                 uncachedExtensionVa,
                 extensionSize);
    if (!uncachedExtensionVa)
    {
        LogError(DeviceExtension, SP_INTERNAL_ADAPTER_ERROR, __LINE__);

        RhelDbgPrint(TRACE_LEVEL_FATAL, " Can't get uncached extension allocation size = %d\n", extensionSize);
        return SP_RETURN_ERROR;
    }

    /* At this point we have all the memory we're going to need. We lay it out as follows.
     * Note that StorPortGetUncachedExtension tends to return page-aligned memory so the
     * padding1 region will typically be empty and the size of padding2 equal to PAGE_SIZE.
     *
     * uncachedExtensionVa    pageAllocationVa         poolAllocationVa
     * +----------------------+------------------------+--------------------------+----------------------+
     * | \ \ \ \ \ \ \ \ \ \  |<= pageAllocationSize =>|<=  poolAllocationSize  =>| \ \ \ \ \ \ \ \ \ \  |
     * |  \ \  padding1 \ \ \ |                        |                          |  \ \  padding2 \ \ \ |
     * | \ \ \ \ \ \ \ \ \ \  |    page-aligned area   | pool area for cache-line | \ \ \ \ \ \ \ \ \ \  |
     * |  \ \ \ \ \ \ \ \ \ \ |                        | aligned allocations      |  \ \ \ \ \ \ \ \ \ \ |
     * +----------------------+------------------------+--------------------------+----------------------+
     * |<=====================================  extensionSize  =========================================>|
     */
    adaptExt->pageAllocationVa = (PVOID)(((ULONG_PTR)(uncachedExtensionVa) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
    if (adaptExt->poolAllocationSize > 0)
    {
        adaptExt->poolAllocationVa = (PVOID)((ULONG_PTR)adaptExt->pageAllocationVa + adaptExt->pageAllocationSize);
    }
    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                 " Page-aligned area at %p, size = %d\n",
                 adaptExt->pageAllocationVa,
                 adaptExt->pageAllocationSize);
    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                 " Pool area at %p, size = %d\n",
                 adaptExt->poolAllocationVa,
                 adaptExt->poolAllocationSize);

    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " pmsg_affinity = %p\n", adaptExt->pmsg_affinity);
    if (!adaptExt->dump_mode && (adaptExt->num_queues > 1) && (adaptExt->pmsg_affinity == NULL))
    {
        adaptExt->num_affinity = adaptExt->num_queues + 3;
        ULONG Status = StorPortAllocatePool(DeviceExtension,
                                            sizeof(GROUP_AFFINITY) * (ULONGLONG)adaptExt->num_affinity,
                                            VIOSCSI_POOL_TAG,
                                            (PVOID *)&adaptExt->pmsg_affinity);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " pmsg_affinity = %p Status = %lu\n", adaptExt->pmsg_affinity, Status);
    }
    adaptExt->fw_ver = '0';

    EXIT_FN();
    return SP_RETURN_FOUND;
}

BOOLEAN
VioScsiPassiveInitializeRoutine(IN PVOID DeviceExtension)
{
    ULONG index;
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    ENTER_FN();

    for (index = 0; index < adaptExt->num_queues; ++index)
    {
        StorPortInitializeDpc(DeviceExtension, &adaptExt->dpc[index], VioScsiCompleteDpcRoutine);
    }
    adaptExt->dpc_ok = TRUE;
    EXIT_FN();
    return TRUE;
}

static BOOLEAN InitializeVirtualQueues(PADAPTER_EXTENSION adaptExt, ULONG numQueues)
{
    NTSTATUS status;

    status = virtio_find_queues(&adaptExt->vdev, numQueues, adaptExt->vq);
    if (!NT_SUCCESS(status))
    {
        RhelDbgPrint(TRACE_LEVEL_FATAL, " FAILED with status 0x%x\n", status);
        return FALSE;
    }

    return TRUE;
}

PVOID
VioScsiPoolAlloc(IN PVOID DeviceExtension, IN SIZE_T size)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    PVOID ptr = (PVOID)((ULONG_PTR)adaptExt->poolAllocationVa + adaptExt->poolOffset);

    if ((adaptExt->poolOffset + size) <= adaptExt->poolAllocationSize)
    {
        size = ROUND_TO_CACHE_LINES(size);
        adaptExt->poolOffset += (ULONG)size;
        RtlZeroMemory(ptr, size);
        return ptr;
    }
    RhelDbgPrint(TRACE_LEVEL_FATAL, " Out of memory %Id \n", size);
    return NULL;
}

// clang-format off
const UCHAR StorTelemetryStatusCodes[STOR_TELEMETRY_STATUS_SLOTS] = {
    SRB_STATUS_SUCCESS,
    SRB_STATUS_PENDING,
    SRB_STATUS_ABORTED,
    SRB_STATUS_ERROR,
    SRB_STATUS_BUSY,
    SRB_STATUS_INVALID_REQUEST,
    SRB_STATUS_NO_DEVICE,
    SRB_STATUS_TIMEOUT,
    SRB_STATUS_SELECTION_TIMEOUT,
    SRB_STATUS_COMMAND_TIMEOUT,
    SRB_STATUS_BUS_RESET,
    SRB_STATUS_DATA_OVERRUN,
    SRB_STATUS_BAD_SRB_BLOCK_LENGTH,
    SRB_STATUS_INVALID_LUN,
    SRB_STATUS_INVALID_TARGET_ID,
    STOR_TELEMETRY_STATUS_OTHER,
};
// clang-format on
C_ASSERT(RTL_NUMBER_OF(StorTelemetryStatusCodes) == STOR_TELEMETRY_STATUS_SLOTS);

// Carves and initializes the telemetry block from the adapter's pool. Call once, after the
// other one-time carves (see VioScsiHwInitialize). Leaves Telemetry NULL if there is no room.
static VOID TelemetryInit(IN PADAPTER_EXTENSION adaptExt)
{
    PSTOR_TELEMETRY telemetry;
    ULONG capacity = adaptExt->telemetry_queue_capacity;
    ULONG queueTargetCount = adaptExt->telemetry_queue_target_count;
    ULONG index;

    // The scan scratch first: without it a read could not refresh the per-target view, so a
    // failure here leaves telemetry off entirely rather than half working.
    adaptExt->TelemetryScanScratch = (PTELEMETRY_SCAN_SCRATCH)VioScsiPoolAlloc(adaptExt,
                                                                               sizeof(TELEMETRY_SCAN_SCRATCH));
    if (adaptExt->TelemetryScanScratch == NULL)
    {
        RhelDbgPrint(TRACE_LEVEL_ERROR,
                     " Telemetry unavailable, cannot allocate %lu bytes of scan scratch\n",
                     (ULONG)sizeof(TELEMETRY_SCAN_SCRATCH));
        return;
    }

    telemetry = (PSTOR_TELEMETRY)VioScsiPoolAlloc(adaptExt, STOR_TELEMETRY_SIZE(capacity, queueTargetCount));
    if (telemetry == NULL)
    {
        RhelDbgPrint(TRACE_LEVEL_ERROR,
                     " Telemetry unavailable, cannot allocate %lu bytes\n",
                     STOR_TELEMETRY_SIZE(capacity, queueTargetCount));
        return;
    }

    // VioScsiPoolAlloc zeroed the block.
    telemetry->Magic = STOR_TELEMETRY_MAGIC;
    telemetry->Version = STOR_TELEMETRY_VERSION;
    telemetry->HeaderSize = (ULONG)FIELD_OFFSET(STOR_TELEMETRY, Queues);
    telemetry->QueueSize = (ULONG)sizeof(QUEUE_TELEMETRY);
    telemetry->QueueCapacity = capacity;
    telemetry->TargetSize = (ULONG)sizeof(TARGET_TELEMETRY);
    telemetry->TargetCount = STOR_TELEMETRY_MAX_TARGETS;
    telemetry->TargetsOffset = STOR_TELEMETRY_TARGETS_OFFSET(capacity, queueTargetCount);
    telemetry->LatencyBuckets = STOR_TELEMETRY_HISTOGRAM_BUCKETS;
    telemetry->StatusSlots = STOR_TELEMETRY_STATUS_SLOTS;
    telemetry->QueueTargetSize = (ULONG)sizeof(QUEUE_TARGET_TELEMETRY);
    telemetry->QueueTargetCount = queueTargetCount;
    telemetry->QueueTargetsOffset = STOR_TELEMETRY_QUEUE_TARGETS_OFFSET(capacity);
    telemetry->Reserved2 = 0;
    RtlCopyMemory(telemetry->StatusCodes, StorTelemetryStatusCodes, sizeof(telemetry->StatusCodes));
    ASSERT(telemetry->TargetsOffset % sizeof(ULONG64) == 0);
    ASSERT(telemetry->QueueTargetsOffset % sizeof(ULONG64) == 0);
    for (index = 0; index < STOR_TELEMETRY_MAX_TARGETS; ++index)
    {
        StorPerfTarget(telemetry, index)->TargetId = index;
    }
    // Each entry's TargetId is its index within the queue's shard, so a dump reader can identify
    // entries without knowing the table geometry.
    for (index = 0; index < capacity * queueTargetCount; ++index)
    {
        ((PQUEUE_TARGET_TELEMETRY)((PUCHAR)telemetry + telemetry->QueueTargetsOffset))[index].TargetId =
            index % queueTargetCount;
    }
    adaptExt->Telemetry = telemetry;
}

static VOID TelemetryRegisterAdapter(IN PADAPTER_EXTENSION adaptExt)
{
    ULONG i;

    if (adaptExt->dump_mode || adaptExt->Telemetry == NULL)
    {
        return;
    }
    for (i = 0; i < VIOSCSI_MAX_TELEMETRY_ADAPTERS; ++i)
    {
        if (VioScsiTelemetryDirectory.Adapters[i] == adaptExt)
        {
            return;
        }
    }
    for (i = 0; i < VIOSCSI_MAX_TELEMETRY_ADAPTERS; ++i)
    {
        if (InterlockedCompareExchangePointer((PVOID volatile *)&VioScsiTelemetryDirectory.Adapters[i],
                                              adaptExt,
                                              NULL) == NULL)
        {
            return;
        }
    }
    RhelDbgPrint(TRACE_LEVEL_WARNING, " No free telemetry slot for adapter 0x%p\n", adaptExt);
}

static VOID TelemetryDeregisterAdapter(IN PADAPTER_EXTENSION adaptExt)
{
    ULONG i;

    for (i = 0; i < VIOSCSI_MAX_TELEMETRY_ADAPTERS; ++i)
    {
        InterlockedCompareExchangePointer((PVOID volatile *)&VioScsiTelemetryDirectory.Adapters[i], NULL, adaptExt);
    }
}

BOOLEAN
VioScsiHwInitialize(IN PVOID DeviceExtension)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    ULONG i;
    ULONG index;

    PERF_CONFIGURATION_DATA perfData = {0};
    ULONG status = STOR_STATUS_SUCCESS;
    MESSAGE_INTERRUPT_INFORMATION msi_info = {0};
    PREQUEST_LIST element;
    ENTER_FN();

    adaptExt->msix_vectors = 0;
    adaptExt->pageOffset = 0;
    adaptExt->poolOffset = 0;

    while (StorPortGetMSIInfo(DeviceExtension, adaptExt->msix_vectors, &msi_info) == STOR_STATUS_SUCCESS)
    {
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " MessageId = %x\n", msi_info.MessageId);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " MessageData = %x\n", msi_info.MessageData);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " InterruptVector = %x\n", msi_info.InterruptVector);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " InterruptLevel = %x\n", msi_info.InterruptLevel);
        RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                     " InterruptMode = %s\n",
                     msi_info.InterruptMode == LevelSensitive ? "LevelSensitive" : "Latched");
        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " MessageAddress = %I64x\n\n", msi_info.MessageAddress.QuadPart);
        ++adaptExt->msix_vectors;
    }

    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Queues %d msix_vectors %d\n", adaptExt->num_queues, adaptExt->msix_vectors);
    if (adaptExt->num_queues > 1 && ((adaptExt->num_queues + 3) > adaptExt->msix_vectors))
    {
        adaptExt->num_queues = (USHORT)adaptExt->msix_vectors;
    }

    if (!adaptExt->dump_mode && adaptExt->msix_vectors > 0)
    {
        if (adaptExt->msix_vectors >= adaptExt->num_queues + 3)
        {
            /* initialize queues with a MSI vector per queue */
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Using a unique MSI vector per queue\n");
            adaptExt->msix_one_vector = FALSE;
        }
        else
        {
            /* if we don't have enough vectors, use one for all queues */
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Using one MSI vector for all queues\n");
            adaptExt->msix_one_vector = TRUE;
        }
        if (!InitializeVirtualQueues(adaptExt, adaptExt->num_queues + VIRTIO_SCSI_REQUEST_QUEUE_0))
        {
            return FALSE;
        }
    }
    else
    {
        /* initialize queues with no MSI interrupts */
        adaptExt->msix_enabled = FALSE;
        if (!InitializeVirtualQueues(adaptExt, adaptExt->num_queues + VIRTIO_SCSI_REQUEST_QUEUE_0))
        {
            return FALSE;
        }
    }

    for (index = 0; index < adaptExt->num_queues; ++index)
    {
        element = &adaptExt->processing_srbs[index];
        InitializeListHead(&element->srb_list);
        element->srb_cnt = 0;
    }

    if (!adaptExt->dump_mode)
    {
        /* we don't get another chance to call StorPortEnablePassiveInitialization and initialize
         * DPCs if the adapter is being restarted, so leave our datastructures alone on restart
         */
        if (adaptExt->dpc == NULL)
        {
            adaptExt->tmf_cmd.SrbExtension = (PSRB_EXTENSION)VioScsiPoolAlloc(DeviceExtension, sizeof(SRB_EXTENSION));
            adaptExt->events = (PVirtIOSCSIEventNode)VioScsiPoolAlloc(DeviceExtension, sizeof(VirtIOSCSIEventNode) * 8);
            adaptExt->dpc = (PSTOR_DPC)VioScsiPoolAlloc(DeviceExtension, sizeof(STOR_DPC) * adaptExt->num_queues);
            // Carved after everything above and only here: the virtqueue heaps are re-carved from
            // poolOffset 0 on every HwInitialize, so this block must sit past them, and being
            // allocated once its counters survive ScsiRestartAdapter.
            TelemetryInit(adaptExt);
        }
    }

    // num_queues is final here (FindAdapter's value may have been adjusted to the granted MSI-X
    // vectors above), and HwInitialize also runs on restart, so publish it to telemetry now.
    // The table may hold fewer queues than num_queues, hence the min().
    if (adaptExt->Telemetry != NULL)
    {
        adaptExt->Telemetry->QueueCount = min((ULONG)adaptExt->num_queues, adaptExt->Telemetry->QueueCapacity);
        for (index = 0; index < adaptExt->Telemetry->QueueCount; ++index)
        {
            StorPerfSyncInFlight(StorPerfQueue(adaptExt->Telemetry, index), &adaptExt->processing_srbs[index]);
        }
        // The lists were just emptied, so no request is in flight for any target either.
        for (index = 0; index < STOR_TELEMETRY_MAX_TARGETS; ++index)
        {
            PTARGET_TELEMETRY target = StorPerfTarget(adaptExt->Telemetry, index);

            target->InFlightCount = 0;
            target->OldestInFlightTime = 0;
        }
        // Same for the per-queue shards. Only the in-flight state is cleared: the cumulative
        // counters survive an adapter restart by design.
        {
            PQUEUE_TARGET_TELEMETRY queueTargets =
                (PQUEUE_TARGET_TELEMETRY)((PUCHAR)adaptExt->Telemetry + adaptExt->Telemetry->QueueTargetsOffset);
            ULONG queueTargetEntries =
                adaptExt->Telemetry->QueueCapacity * adaptExt->Telemetry->QueueTargetCount;

            for (index = 0; index < queueTargetEntries; ++index)
            {
                queueTargets[index].InFlightCount = 0;
            }
        }
    }

    if (!adaptExt->dump_mode && CHECKBIT(adaptExt->features, VIRTIO_SCSI_F_HOTPLUG))
    {
        PVirtIOSCSIEventNode events = adaptExt->events;
        for (i = 0; i < 8; i++)
        {
            if (!KickEvent(DeviceExtension, (PVOID)(&events[i])))
            {
                RhelDbgPrint(TRACE_LEVEL_FATAL, " Cannot add event %d\n", i);
            }
        }
    }
    if (!adaptExt->dump_mode)
    {
        if ((adaptExt->num_queues > 1) && (adaptExt->perfFlags == 0))
        {
            perfData.Version = STOR_PERF_VERSION;
            perfData.Size = sizeof(PERF_CONFIGURATION_DATA);

            status = StorPortInitializePerfOpts(DeviceExtension, TRUE, &perfData);

            RhelDbgPrint(TRACE_LEVEL_FATAL,
                         " Current PerfOpts Version = 0x%x, Flags = 0x%x, ConcurrentChannels = %d, "
                         "FirstRedirectionMessageNumber = %d,LastRedirectionMessageNumber = %d\n",
                         perfData.Version,
                         perfData.Flags,
                         perfData.ConcurrentChannels,
                         perfData.FirstRedirectionMessageNumber,
                         perfData.LastRedirectionMessageNumber);
            if ((status == STOR_STATUS_SUCCESS) && (CHECKFLAG(perfData.Flags, STOR_PERF_DPC_REDIRECTION)))
            {
                adaptExt->perfFlags = STOR_PERF_DPC_REDIRECTION;
                if (CHECKFLAG(perfData.Flags, STOR_PERF_INTERRUPT_MESSAGE_RANGES))
                {
                    adaptExt->perfFlags |= STOR_PERF_INTERRUPT_MESSAGE_RANGES;
                    perfData.FirstRedirectionMessageNumber = 3;
                    perfData.LastRedirectionMessageNumber = perfData.FirstRedirectionMessageNumber +
                                                            adaptExt->num_queues - 1;
                    ASSERT(perfData.LastRedirectionMessageNumber < adaptExt->num_affinity);
                    if ((adaptExt->pmsg_affinity != NULL) && CHECKFLAG(perfData.Flags, STOR_PERF_ADV_CONFIG_LOCALITY))
                    {
                        RtlZeroMemory((PCHAR)adaptExt->pmsg_affinity,
                                      sizeof(GROUP_AFFINITY) * ((ULONGLONG)adaptExt->num_queues + 3));
                        adaptExt->perfFlags |= STOR_PERF_ADV_CONFIG_LOCALITY;
                        perfData.MessageTargets = adaptExt->pmsg_affinity;
                        if (CHECKFLAG(perfData.Flags, STOR_PERF_CONCURRENT_CHANNELS))
                        {
                            adaptExt->perfFlags |= STOR_PERF_CONCURRENT_CHANNELS;
                            perfData.ConcurrentChannels = adaptExt->num_queues;
                        }
                    }
                }
                if (CHECKFLAG(perfData.Flags, STOR_PERF_DPC_REDIRECTION_CURRENT_CPU))
                {
                    //                    adaptExt->perfFlags |= STOR_PERF_DPC_REDIRECTION_CURRENT_CPU;
                }
                if (CHECKFLAG(perfData.Flags, STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO))
                {
                    //                    adaptExt->perfFlags |= STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO;
                }
                perfData.Flags = adaptExt->perfFlags;
                RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                             "Applied PerfOpts Version = 0x%x, Flags = 0x%x, ConcurrentChannels = %d, "
                             "FirstRedirectionMessageNumber = %d,LastRedirectionMessageNumber = %d\n",
                             perfData.Version,
                             perfData.Flags,
                             perfData.ConcurrentChannels,
                             perfData.FirstRedirectionMessageNumber,
                             perfData.LastRedirectionMessageNumber);
                status = StorPortInitializePerfOpts(DeviceExtension, FALSE, &perfData);
                if (status != STOR_STATUS_SUCCESS)
                {
                    adaptExt->perfFlags = 0;
                    RhelDbgPrint(TRACE_LEVEL_ERROR,
                                 " StorPortInitializePerfOpts set failed with status = 0x%x\n",
                                 status);
                }
            }
            else
            {
                RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                             " StorPortInitializePerfOpts get failed with status = 0x%x\n",
                             status);
            }
        }
        if (!adaptExt->dpc_ok && !StorPortEnablePassiveInitialization(DeviceExtension, VioScsiPassiveInitializeRoutine))
        {
            RhelDbgPrint(TRACE_LEVEL_FATAL, " StorPortEnablePassiveInitialization FAILED\n");
            return FALSE;
        }
    }

    // Registered here rather than in FindAdapter: HwInitialize runs on both initial start
    // and ScsiRestartAdapter, and only after FindAdapter succeeded, so a failed FindAdapter
    // never leaves a dangling entry. ScsiStopAdapter removes it again.
    TelemetryRegisterAdapter(adaptExt);

    virtio_device_ready(&adaptExt->vdev);
    EXIT_FN();
    return TRUE;
}

BOOLEAN
VioScsiHwReinitialize(IN PVOID DeviceExtension)
{
    /* The adapter is being restarted and we need to bring it back up without
     * running any passive-level code. Note that VioScsiFindAdapter is *not*
     * called on restart.
     */
    if (!InitVirtIODevice(DeviceExtension))
    {
        return FALSE;
    }
    SetGuestFeatures(DeviceExtension);
    return VioScsiHwInitialize(DeviceExtension);
}

BOOLEAN
VioScsiStartIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb)
{
    ENTER_FN_SRB();
    if (PreProcessRequest(DeviceExtension, (PSRB_TYPE)Srb))
    {
        CompleteRequest(DeviceExtension, (PSRB_TYPE)Srb);
    }
    else
    {
        SendSRB(DeviceExtension, (PSRB_TYPE)Srb);
    }
    EXIT_FN_SRB();
    return TRUE;
}

VOID HandleResponse(IN PVOID DeviceExtension, IN PVirtIOSCSICmd cmd)
{
    PSRB_TYPE Srb = (PSRB_TYPE)(cmd->srb);
    PSRB_EXTENSION srbExt = SRB_EXTENSION(Srb);
    VirtIOSCSICmdResp *resp = &cmd->resp.cmd;
    UCHAR senseInfoBufferLength = 0;
    PVOID senseInfoBuffer = NULL;
    UCHAR srbStatus = SRB_STATUS_SUCCESS;
    ULONG srbDataTransferLen = SRB_DATA_TRANSFER_LENGTH(Srb);
    BOOLEAN preserveLength = FALSE;

    ENTER_FN();

    LOG_SRB_INFO();

    switch (resp->response)
    {
        case VIRTIO_SCSI_S_OK:
            SRB_SET_SCSI_STATUS(Srb, resp->status);
            srbStatus = (resp->status == SCSISTAT_GOOD) ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
            preserveLength = (resp->status == SCSISTAT_BUSY) || (resp->status == SCSISTAT_QUEUE_FULL);
            break;
        case VIRTIO_SCSI_S_UNDERRUN:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_UNDERRUN\n");
            srbStatus = SRB_STATUS_DATA_OVERRUN;
            break;
        case VIRTIO_SCSI_S_ABORTED:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_ABORTED\n");
            srbStatus = SRB_STATUS_ABORTED;
            break;
        case VIRTIO_SCSI_S_BAD_TARGET:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_BAD_TARGET\n");
            srbStatus = SRB_STATUS_INVALID_TARGET_ID;
            break;
        case VIRTIO_SCSI_S_RESET:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_RESET\n");
            srbStatus = SRB_STATUS_BUS_RESET;
            break;
        case VIRTIO_SCSI_S_BUSY:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_BUSY\n");
            srbStatus = SRB_STATUS_BUSY;
            preserveLength = TRUE;
            break;
        case VIRTIO_SCSI_S_TRANSPORT_FAILURE:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_TRANSPORT_FAILURE\n");
            srbStatus = SRB_STATUS_ERROR;
            break;
        case VIRTIO_SCSI_S_TARGET_FAILURE:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_TARGET_FAILURE\n");
            srbStatus = SRB_STATUS_ERROR;
            break;
        case VIRTIO_SCSI_S_NEXUS_FAILURE:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_NEXUS_FAILURE\n");
            srbStatus = SRB_STATUS_ERROR;
            break;
        case VIRTIO_SCSI_S_FAILURE:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " VIRTIO_SCSI_S_FAILURE\n");
            srbStatus = SRB_STATUS_ERROR;
            break;
        default:
            srbStatus = SRB_STATUS_ERROR;
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Unknown response %d\n", resp->response);
            break;
    }
    if (srbStatus == SRB_STATUS_SUCCESS && resp->resid && srbDataTransferLen > resp->resid)
    {
        SRB_SET_DATA_TRANSFER_LENGTH(Srb, srbDataTransferLen - resp->resid);
        srbStatus = SRB_STATUS_DATA_OVERRUN;
    }
    else if (srbStatus != SRB_STATUS_SUCCESS)
    {
        SRB_GET_SENSE_INFO(Srb, senseInfoBuffer, senseInfoBufferLength);
        if (senseInfoBufferLength >= FIELD_OFFSET(SENSE_DATA, CommandSpecificInformation))
        {
            RtlCopyMemory(senseInfoBuffer, resp->sense, min(resp->sense_len, senseInfoBufferLength));
            if (srbStatus == SRB_STATUS_ERROR)
            {
                srbStatus |= SRB_STATUS_AUTOSENSE_VALID;
            }
        }
        if (srbStatus == SRB_STATUS_DATA_OVERRUN)
        {
            /* The residual is relative to the payload buffers supplied to the backend.*/
            ULONG transferLength = srbExt ? min(srbDataTransferLen, srbExt->Xfer) : srbDataTransferLen;
            SRB_SET_DATA_TRANSFER_LENGTH(Srb, transferLength > resp->resid ? transferLength - resp->resid : 0);
        }
        /* Storport can reissue BUSY and QUEUE FULL requests without restoring
           DataTransferLength. Preserve it so retries retain their payload mappings.
         */
        else if (!preserveLength)
        {
            SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
        }
    }
    else if (srbExt && srbExt->Xfer && srbDataTransferLen > srbExt->Xfer)
    {
        SRB_SET_DATA_TRANSFER_LENGTH(Srb, srbExt->Xfer);
        srbStatus = SRB_STATUS_DATA_OVERRUN;
    }
    SRB_SET_SRB_STATUS(Srb, srbStatus);
    CompleteRequest(DeviceExtension, Srb);

    EXIT_FN();
}

BOOLEAN
VioScsiInterrupt(IN PVOID DeviceExtension)
{
    PVirtIOSCSICmd cmd = NULL;
    PVirtIOSCSIEventNode evtNode = NULL;
    unsigned int len = 0;
    PADAPTER_EXTENSION adaptExt = NULL;
    BOOLEAN isInterruptServiced = FALSE;
    PSRB_TYPE Srb = NULL;
    ULONG intReason = 0;

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (adaptExt->bRemoved)
    {
        return FALSE;
    }

    // NOTE : SDV banned function
    // RhelDbgPrint(TRACE_LEVEL_VERBOSE, " IRQL (%d)\n", KeGetCurrentIrql());

    intReason = virtio_read_isr_status(&adaptExt->vdev);

    if (intReason == 1 || adaptExt->dump_mode)
    {
        isInterruptServiced = TRUE;

        if (adaptExt->tmf_infly)
        {
            while ((cmd = (PVirtIOSCSICmd)virtqueue_get_buf(adaptExt->vq[VIRTIO_SCSI_CONTROL_QUEUE], &len)) != NULL)
            {
                VirtIOSCSICtrlTMFResp *resp;
                Srb = (PSRB_TYPE)cmd->srb;
                ASSERT(Srb == (PSRB_TYPE)&adaptExt->tmf_cmd.Srb);
                resp = &cmd->resp.tmf;
                switch (resp->response)
                {
                    case VIRTIO_SCSI_S_OK:
                    case VIRTIO_SCSI_S_FUNCTION_SUCCEEDED:
                        break;
                    default:
                        RhelDbgPrint(TRACE_LEVEL_ERROR, " unknown response %d\n", resp->response);
                        ASSERT(0);
                        break;
                }
                StorPortResume(DeviceExtension);
            }
            adaptExt->tmf_infly = FALSE;
        }
        while ((evtNode = (PVirtIOSCSIEventNode)virtqueue_get_buf(adaptExt->vq[VIRTIO_SCSI_EVENTS_QUEUE], &len)) !=
               NULL)
        {
            PVirtIOSCSIEvent evt = &evtNode->event;
            if (evt->event & VIRTIO_SCSI_T_EVENTS_MISSED)
            {
                StorPortNotification(BusChangeDetected, DeviceExtension, 0);
            }
            switch (evt->event & ~VIRTIO_SCSI_T_EVENTS_MISSED)
            {
                case VIRTIO_SCSI_T_NO_EVENT:
                    break;
                case VIRTIO_SCSI_T_TRANSPORT_RESET:
                    TransportReset(DeviceExtension, evt);
                    break;
                case VIRTIO_SCSI_T_PARAM_CHANGE:
                    ParamChange(DeviceExtension, evt);
                    break;
                default:
                    RhelDbgPrint(TRACE_LEVEL_ERROR, " Unsupport virtio scsi event %x\n", evt->event);
                    break;
            }
            SynchronizedKickEventRoutine(DeviceExtension, evtNode);
        }

        if (!adaptExt->dump_mode && adaptExt->dpc_ok)
        {
            StorPortIssueDpc(DeviceExtension,
                             &adaptExt->dpc[0],
                             ULongToPtr(QUEUE_TO_MESSAGE(VIRTIO_SCSI_REQUEST_QUEUE_0)),
                             ULongToPtr(QUEUE_TO_MESSAGE(VIRTIO_SCSI_REQUEST_QUEUE_0)));
        }
        else
        {
            ProcessQueue(DeviceExtension, QUEUE_TO_MESSAGE(VIRTIO_SCSI_REQUEST_QUEUE_0), TRUE);
        }
    }

    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " isInterruptServiced = %d\n", isInterruptServiced);
    return isInterruptServiced;
}

static BOOLEAN VioScsiMSInterruptWorker(IN PVOID DeviceExtension, IN ULONG MessageID)
{
    PVirtIOSCSICmd cmd;
    PVirtIOSCSIEventNode evtNode;
    unsigned int len;
    PADAPTER_EXTENSION adaptExt;
    PSRB_TYPE Srb = NULL;
    ULONG intReason = 0;

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " MessageID 0x%x\n", MessageID);

    if (MessageID >= QUEUE_TO_MESSAGE(VIRTIO_SCSI_REQUEST_QUEUE_0))
    {
        DispatchQueue(DeviceExtension, MessageID);
        return TRUE;
    }
    if (MessageID == 0)
    {
        return TRUE;
    }
    if (MessageID == QUEUE_TO_MESSAGE(VIRTIO_SCSI_CONTROL_QUEUE))
    {
        if (adaptExt->tmf_infly)
        {
            while ((cmd = (PVirtIOSCSICmd)virtqueue_get_buf(adaptExt->vq[VIRTIO_SCSI_CONTROL_QUEUE], &len)) != NULL)
            {
                VirtIOSCSICtrlTMFResp *resp;
                Srb = (PSRB_TYPE)(cmd->srb);
                ASSERT(Srb == (PSRB_TYPE)&adaptExt->tmf_cmd.Srb);
                resp = &cmd->resp.tmf;
                switch (resp->response)
                {
                    case VIRTIO_SCSI_S_OK:
                    case VIRTIO_SCSI_S_FUNCTION_SUCCEEDED:
                        break;
                    default:
                        RhelDbgPrint(TRACE_LEVEL_ERROR, " Unknown response %d\n", resp->response);
                        ASSERT(0);
                        break;
                }
                StorPortResume(DeviceExtension);
            }
            adaptExt->tmf_infly = FALSE;
        }
        return TRUE;
    }
    if (MessageID == QUEUE_TO_MESSAGE(VIRTIO_SCSI_EVENTS_QUEUE))
    {
        while ((evtNode = (PVirtIOSCSIEventNode)virtqueue_get_buf(adaptExt->vq[VIRTIO_SCSI_EVENTS_QUEUE], &len)) !=
               NULL)
        {
            PVirtIOSCSIEvent evt = &evtNode->event;
            if (evt->event & VIRTIO_SCSI_T_EVENTS_MISSED)
            {
                StorPortNotification(BusChangeDetected, DeviceExtension, 0);
            }
            switch (evt->event & ~VIRTIO_SCSI_T_EVENTS_MISSED)
            {
                case VIRTIO_SCSI_T_NO_EVENT:
                    break;
                case VIRTIO_SCSI_T_TRANSPORT_RESET:
                    TransportReset(DeviceExtension, evt);
                    break;
                case VIRTIO_SCSI_T_PARAM_CHANGE:
                    ParamChange(DeviceExtension, evt);
                    break;
                default:
                    RhelDbgPrint(TRACE_LEVEL_ERROR, " Unsupport virtio scsi event %x\n", evt->event);
                    break;
            }
            SynchronizedKickEventRoutine(DeviceExtension, evtNode);
        }
        return TRUE;
    }
    return FALSE;
}

BOOLEAN
VioScsiMSInterrupt(IN PVOID DeviceExtension, IN ULONG MessageID)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    BOOLEAN isInterruptServiced = FALSE;
    ULONG i;

    if (adaptExt->bRemoved)
    {
        return FALSE;
    }

    if (!adaptExt->msix_one_vector)
    {
        /* Each queue has its own vector, this is the fast and common case */
        return VioScsiMSInterruptWorker(DeviceExtension, MessageID);
    }

    /* Fall back to checking all queues */
    for (i = 0; i < adaptExt->num_queues + VIRTIO_SCSI_REQUEST_QUEUE_0; i++)
    {
        if (virtqueue_has_buf(adaptExt->vq[i]))
        {
            isInterruptServiced |= VioScsiMSInterruptWorker(DeviceExtension, i + 1);
        }
    }
    return isInterruptServiced;
}

BOOLEAN
VioScsiResetBus(IN PVOID DeviceExtension, IN ULONG PathId)
{
    UNREFERENCED_PARAMETER(PathId);

    return DeviceReset(DeviceExtension);
}

SCSI_ADAPTER_CONTROL_STATUS
VioScsiAdapterControl(IN PVOID DeviceExtension, IN SCSI_ADAPTER_CONTROL_TYPE ControlType, IN PVOID Parameters)
{
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST ControlTypeList;
    ULONG AdjustedMaxControlType;
    ULONG Index;
    PADAPTER_EXTENSION adaptExt;
    SCSI_ADAPTER_CONTROL_STATUS status = ScsiAdapterControlUnsuccessful;
    BOOLEAN SupportedControlTypes[ScsiAdapterControlMax] = {FALSE};

    ENTER_FN();
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    SupportedControlTypes[ScsiQuerySupportedControlTypes] = TRUE;
    SupportedControlTypes[ScsiStopAdapter] = TRUE;
    SupportedControlTypes[ScsiRestartAdapter] = TRUE;
    SupportedControlTypes[ScsiAdapterSurpriseRemoval] = TRUE;

    switch (ControlType)
    {

        case ScsiQuerySupportedControlTypes:
            {
                RhelDbgPrint(TRACE_LEVEL_VERBOSE, " ScsiQuerySupportedControlTypes\n");
                ControlTypeList = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
                AdjustedMaxControlType = (ControlTypeList->MaxControlType < ScsiAdapterControlMax) ? ControlTypeList->MaxControlType
                                                                                                   : ScsiAdapterControlMax;
                for (Index = 0; Index < AdjustedMaxControlType; Index++)
                {
                    ControlTypeList->SupportedTypeList[Index] = SupportedControlTypes[Index];
                }
                status = ScsiAdapterControlSuccess;
                break;
            }
        case ScsiStopAdapter:
            {
                RhelDbgPrint(TRACE_LEVEL_VERBOSE, " ScsiStopAdapter\n");
                TelemetryDeregisterAdapter(adaptExt);
                ShutDown(DeviceExtension);
                if (adaptExt->pmsg_affinity != NULL)
                {
                    StorPortFreePool(DeviceExtension, (PVOID)adaptExt->pmsg_affinity);
                    adaptExt->pmsg_affinity = NULL;
                }
                adaptExt->perfFlags = 0;
                status = ScsiAdapterControlSuccess;
                break;
            }
        case ScsiRestartAdapter:
            {
                RhelDbgPrint(TRACE_LEVEL_FATAL, " ScsiRestartAdapter\n");
                ShutDown(DeviceExtension);
                if (!VioScsiHwReinitialize(DeviceExtension))
                {
                    RhelDbgPrint(TRACE_LEVEL_FATAL, " Cannot reinitialize HW\n");
                    /* There are no virtqueues now, so make SendSRB() fail new requests */
                    adaptExt->bRemoved = TRUE;
                    break;
                }
                adaptExt->bRemoved = FALSE;
                status = ScsiAdapterControlSuccess;
                break;
            }
        case ScsiAdapterSurpriseRemoval:
            {
                RhelDbgPrint(TRACE_LEVEL_FATAL, " ScsiAdapterSurpriseRemoval\n");
                adaptExt->bRemoved = TRUE;
                status = ScsiAdapterControlSuccess;
                break;
            }
        default:
            RhelDbgPrint(TRACE_LEVEL_ERROR, " Unsupported ControlType %d\n", ControlType);
            break;
    }

    EXIT_FN();
    return status;
}

SCSI_UNIT_CONTROL_STATUS
VioScsiUnitControl(IN PVOID DeviceExtension, IN SCSI_UNIT_CONTROL_TYPE ControlType, IN PVOID Parameters)
{
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST ControlTypeList;
    ULONG AdjustedMaxControlType;
    ULONG index;
    PADAPTER_EXTENSION adaptExt;
    SCSI_UNIT_CONTROL_STATUS Status = ScsiUnitControlUnsuccessful;
    BOOLEAN SupportedControlTypes[ScsiUnitControlMax] = {FALSE};
    BOOLEAN telemetryActive;

    ENTER_FN();
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    SupportedControlTypes[ScsiQuerySupportedControlTypes] = TRUE;
    SupportedControlTypes[ScsiUnitStart] = TRUE;
    SupportedControlTypes[ScsiUnitRemove] = TRUE;
    SupportedControlTypes[ScsiUnitSurpriseRemoval] = TRUE;

    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Unit Control Type %d\n", ControlType);
    switch (ControlType)
    {
        case ScsiQuerySupportedUnitControlTypes:
            ControlTypeList = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
            AdjustedMaxControlType = (ControlTypeList->MaxControlType < ScsiUnitControlMax) ? ControlTypeList->MaxControlType
                                                                                            : ScsiUnitControlMax;
            for (index = 0; index < AdjustedMaxControlType; index++)
            {
                ControlTypeList->SupportedTypeList[index] = SupportedControlTypes[index];
            }
            Status = ScsiUnitControlSuccess;
            break;
        case ScsiUnitStart:
            Status = ScsiUnitControlSuccess;
            break;
        case ScsiUnitRemove:
        case ScsiUnitSurpriseRemoval:
            ULONG QueuNum;
            ULONG MsgId;
            STOR_LOCK_HANDLE LockHandle = {0};
            PSTOR_ADDR_BTL8 stor_addr = (PSTOR_ADDR_BTL8)Parameters;

            for (index = 0; index < adaptExt->num_queues; index++)
            {
                PREQUEST_LIST element = &adaptExt->processing_srbs[index];
                QueuNum = index + VIRTIO_SCSI_REQUEST_QUEUE_0;
                MsgId = QUEUE_TO_MESSAGE(QueuNum);
                VioScsiVQLock(DeviceExtension, MsgId, &LockHandle, FALSE);
                // Snapshot under the queue lock so this matches TelemetryResyncInFlight.
                telemetryActive = TelemetryActive(adaptExt);
                if (!IsListEmpty(&element->srb_list))
                {
                    PLIST_ENTRY entry = element->srb_list.Flink;
                    while (entry != &element->srb_list)
                    {
                        PSRB_EXTENSION currSrbExt = CONTAINING_RECORD(entry, SRB_EXTENSION, list_entry);
                        PSCSI_REQUEST_BLOCK currSrb = currSrbExt->Srb;
                        PLIST_ENTRY next = entry->Flink;
                        if (SRB_PATH_ID(currSrb) == stor_addr->Path && SRB_TARGET_ID(currSrb) == stor_addr->Target &&
                            SRB_LUN(currSrb) == stor_addr->Lun)
                        {
                            SRB_SET_SRB_STATUS(currSrb, SRB_STATUS_NO_DEVICE);
                            SRB_SET_DATA_TRANSFER_LENGTH(currSrb, 0);
                            currSrbExt->SubmitTime = 0; // not a device completion, keep it out of latency stats
                            StorPerfTargetRemoved(adaptExt->Telemetry,
                                                  currSrbExt->QueueIndex,
                                                  currSrbExt); // before the SRB is handed back
                            CompleteRequest(DeviceExtension, (PSRB_TYPE)currSrb);
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                                         " Complete pending I/Os on Path %d Target %d Lun %d \n",
                                         SRB_PATH_ID(currSrb),
                                         SRB_TARGET_ID(currSrb),
                                         SRB_LUN(currSrb));
                            RemoveEntryList(entry);
                            element->srb_cnt--;
                            if (telemetryActive)
                            {
                                StorPerfSyncInFlight(StorPerfQueue(adaptExt->Telemetry, index), element);
                            }
                        }
                        entry = next;
                    }
                }
                VioScsiVQUnlock(DeviceExtension, MsgId, &LockHandle, FALSE);
            }
            Status = ScsiUnitControlSuccess;
            break;
        default:
            RhelDbgPrint(TRACE_LEVEL_ERROR, " Unsupported Unit ControlType %d\n", ControlType);
            break;
    }

    EXIT_FN();
    return Status;
}

BOOLEAN
VioScsiBuildIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb)
{
    PCDB cdb;
    ULONG i;
    ULONG fragLen;
    ULONG sgElement;
    ULONG sgMaxElements;
    PADAPTER_EXTENSION adaptExt;
    PSRB_EXTENSION srbExt;
    PSTOR_SCATTER_GATHER_LIST sgList;
    VirtIOSCSICmd *cmd;
    UCHAR Channel;
    UCHAR Target;
    UCHAR Lun;
    BOOLEAN telemetryActive;

    ENTER_FN_SRB();
    cdb = SRB_CDB(Srb);
    srbExt = SRB_EXTENSION(Srb);
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    // Not under a queue lock: a concurrent SetEnabled is inherently approximate for this SRB.
    telemetryActive = TelemetryActive(adaptExt);
    Channel = SRB_PATH_ID(Srb);
    Target = SRB_TARGET_ID(Srb);
    Lun = SRB_LUN(Srb);

    if ((Channel >= VIRTIO_SCSI_MAX_BUSES_PER_HBA) || (Target > adaptExt->scsi_config.max_target) ||
        (Lun > adaptExt->scsi_config.max_lun) || adaptExt->bRemoved)
    {
        if (adaptExt->bRemoved)
        {
            RhelDbgPrint(TRACE_LEVEL_ERROR,
                         " Storport attempted to build an I/O request but the adapter is no longer present.\n");
        }
        else
        {
            RhelDbgPrint(TRACE_LEVEL_ERROR,
                         " Storport attempted to build an I/O request for a device that is not present."
                         " The BTL8 address is %d:%d:%d.\n",
                         Channel,
                         Target,
                         Lun);
        }

        // These never reach the SRB extension or CompleteRequest, so count them here (only I/O:
        // other SRB functions don't address a target). A target ID the device doesn't have goes in
        // an adapter-wide counter since it isn't a real target; anything else is a refusal for a
        // target that exists.
        if (SRB_FUNCTION(Srb) == SRB_FUNCTION_EXECUTE_SCSI && telemetryActive)
        {
            if (Target > adaptExt->scsi_config.max_target)
            {
                InterlockedIncrement64((PLONG64)&adaptExt->Telemetry->OutOfRangeTargetCount);
            }
            else
            {
                // No queue is assigned yet at BuildIo time, so shard this on queue 0.
                PTARGET_TELEMETRY target = StorPerfTargetForIo(adaptExt->Telemetry, 0, Target);

                if (target != NULL)
                {
                    InterlockedIncrement64((PLONG64)&target->NoDeviceCount);
                }
            }
        }
        SRB_SET_SRB_STATUS(Srb, SRB_STATUS_NO_DEVICE);
        SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return FALSE;
    }

    LOG_SRB_INFO();

    RtlZeroMemory(srbExt, sizeof(*srbExt));
    srbExt->Srb = Srb;
    srbExt->TargetId = Target;
    srbExt->psgl = srbExt->vio_sg;
    srbExt->pdesc = srbExt->desc_alias;

    cmd = &srbExt->cmd;
    cmd->srb = (PVOID)Srb;
    cmd->req.cmd.lun[0] = 1;
    cmd->req.cmd.lun[1] = Target;
    cmd->req.cmd.lun[2] = 0;
    cmd->req.cmd.lun[3] = Lun;
    cmd->req.cmd.tag = (ULONG_PTR)(Srb);
    cmd->req.cmd.task_attr = VIRTIO_SCSI_S_SIMPLE;
    cmd->req.cmd.prio = 0;
    cmd->req.cmd.crn = 0;
    if (cdb != NULL)
    {
        RtlCopyMemory(cmd->req.cmd.cdb, cdb, min(VIRTIO_SCSI_CDB_SIZE, SRB_CDB_LENGTH(Srb)));
    }

    sgElement = 0;
    srbExt->psgl[sgElement].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &cmd->req.cmd, &fragLen);
    srbExt->psgl[sgElement].length = sizeof(cmd->req.cmd);
    sgElement++;

    sgList = StorPortGetScatterGatherList(DeviceExtension, Srb);
    if (sgList)
    {
        sgMaxElements = min((adaptExt->max_physical_breaks + 1), sgList->NumberOfElements);

        if ((SRB_FLAGS(Srb) & SRB_FLAGS_DATA_OUT) == SRB_FLAGS_DATA_OUT)
        {
            for (i = 0; i < sgMaxElements; i++, sgElement++)
            {
                srbExt->psgl[sgElement].physAddr = sgList->List[i].PhysicalAddress;
                srbExt->psgl[sgElement].length = sgList->List[i].Length;
                srbExt->Xfer += sgList->List[i].Length;
            }
        }
    }

    srbExt->out = sgElement;
    srbExt->psgl[sgElement].physAddr = StorPortGetPhysicalAddress(DeviceExtension, NULL, &cmd->resp.cmd, &fragLen);
    srbExt->psgl[sgElement].length = sizeof(cmd->resp.cmd);
    sgElement++;
    if (sgList)
    {
        sgMaxElements = min((adaptExt->max_physical_breaks + 1), sgList->NumberOfElements);

        if ((SRB_FLAGS(Srb) & SRB_FLAGS_DATA_OUT) != SRB_FLAGS_DATA_OUT)
        {
            for (i = 0; i < sgMaxElements; i++, sgElement++)
            {
                srbExt->psgl[sgElement].physAddr = sgList->List[i].PhysicalAddress;
                srbExt->psgl[sgElement].length = sgList->List[i].Length;
                srbExt->Xfer += sgList->List[i].Length;
            }
        }
    }
    srbExt->in = sgElement - srbExt->out;

    // The SRB extension is reused: clear what a previous request left so a request that never
    // reaches the virtqueue isn't treated as submitted (see RecordIoCompletionStats).
    srbExt->time = 0;
    srbExt->SubmitTime = 0;
    // Only stamped when someone uses it, to keep the QPC call off the path while telemetry is off.
    // So a request built while telemetry is off and resp_time is unset completes without
    // RecordIoCompletionStats even if SetEnabled(1) ran in between (no read/write or status counts
    // for it), and one built while telemetry is on is not counted if it completes after
    // SetEnabled(0). In-flight accounting is still repaired by TelemetryResyncInFlight. The gap is
    // limited to requests straddling an enable or disable.
    if (telemetryActive || adaptExt->resp_time)
    {
        LARGE_INTEGER counter = {0};
        ULONG status = STOR_STATUS_SUCCESS;
        status = StorPortQueryPerformanceCounter(DeviceExtension, NULL, &counter);
        if (status == STOR_STATUS_SUCCESS)
        {
            srbExt->time = counter.QuadPart;
        }
        else
        {
            RhelDbgPrint(TRACE_LEVEL_ERROR,
                         "SRB 0x%p StorPortQueryPerformanceCounter failed with status  0x%lx\n",
                         Srb,
                         status);
        }
    }

    EXIT_FN_SRB();
    return TRUE;
}

VOID FORCEINLINE DispatchQueue(IN PVOID DeviceExtension, IN ULONG MessageId)
{
    PADAPTER_EXTENSION adaptExt;
    ENTER_FN();

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (!adaptExt->dump_mode && adaptExt->dpc_ok)
    {
        NT_ASSERT(MessageId >= QUEUE_TO_MESSAGE(VIRTIO_SCSI_REQUEST_QUEUE_0));
        StorPortIssueDpc(DeviceExtension,
                         &adaptExt->dpc[MessageId - QUEUE_TO_MESSAGE(VIRTIO_SCSI_REQUEST_QUEUE_0)],
                         ULongToPtr(MessageId),
                         ULongToPtr(MessageId));
        EXIT_FN();
        return;
    }
    ProcessQueue(DeviceExtension, MessageId, TRUE);
    EXIT_FN();
}

VOID ProcessQueue(IN PVOID DeviceExtension, IN ULONG MessageID, IN BOOLEAN isr)
{
    ULONG_PTR srbId;
    unsigned int len;
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    ULONG index = MESSAGE_TO_QUEUE(MessageID);
    STOR_LOCK_HANDLE queueLock = {0};
    struct virtqueue *vq;
    PSRB_EXTENSION srbExt = NULL;
    BOOLEAN telemetryActive;

    ENTER_FN();

    if (index >= (adaptExt->num_queues + VIRTIO_SCSI_REQUEST_QUEUE_0))
    {
        index %= adaptExt->num_queues;
    }

    PREQUEST_LIST element = &adaptExt->processing_srbs[index - VIRTIO_SCSI_REQUEST_QUEUE_0];
    vq = adaptExt->vq[index];

    VioScsiVQLock(DeviceExtension, MessageID, &queueLock, isr);

    // Snapshot under the queue lock so this matches the state TelemetryResyncInFlight sees.
    telemetryActive = TelemetryActive(adaptExt);

    do
    {
        virtqueue_disable_cb(vq);
        while ((srbId = (ULONG_PTR)virtqueue_get_buf(vq, &len)) != 0)
        {
            PLIST_ENTRY le = NULL;
            BOOLEAN bFound = FALSE;

            for (le = element->srb_list.Flink; le != &element->srb_list && !bFound; le = le->Flink)
            {
                srbExt = CONTAINING_RECORD(le, SRB_EXTENSION, list_entry);
                if (srbExt->id == srbId)
                {
                    RemoveEntryList(le);
                    bFound = TRUE;
                    element->srb_cnt--;
                    if (telemetryActive)
                    {
                        StorPerfSyncInFlight(StorPerfQueue(adaptExt->Telemetry, index - VIRTIO_SCSI_REQUEST_QUEUE_0),
                                             element);
                    }
                    StorPerfTargetRemoved(adaptExt->Telemetry, srbExt->QueueIndex, srbExt);
                    break;
                }
            }

            if (!bFound)
            {
                InterlockedIncrement(&adaptExt->diagCounters.unmatched_completions);
                RhelDbgPrint(TRACE_LEVEL_WARNING, " No SRB found for ID 0x%p\n", (void *)srbId);
            }

            if (bFound)
            {
                InterlockedIncrement64(&adaptExt->diagCounters.srbs_completed);
                HandleResponse(DeviceExtension, &srbExt->cmd);
            }
        }
    } while (!virtqueue_enable_cb(vq));

    VioScsiVQUnlock(DeviceExtension, MessageID, &queueLock, isr);

    EXIT_FN();
}

VOID VioScsiCompleteDpcRoutine(IN PSTOR_DPC Dpc, IN PVOID Context, IN PVOID SystemArgument1, IN PVOID SystemArgument2)
{
    ULONG MessageId;

    ENTER_FN();
    MessageId = PtrToUlong(SystemArgument1);
    ProcessQueue(Context, MessageId, FALSE);
    EXIT_FN();
}

VOID CompletePendingRequestsOnReset(IN PVOID DeviceExtension)
{
    PADAPTER_EXTENSION adaptExt;
    ULONG QueueNum;
    ULONG MsgId;
    BOOLEAN telemetryActive;

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (!adaptExt->reset_in_progress)
    {
        adaptExt->reset_in_progress = TRUE;
        InterlockedIncrement(&adaptExt->diagCounters.reset_count);
        StorPortPause(DeviceExtension, 10);
        DeviceReset(DeviceExtension);

        for (ULONG index = 0; index < adaptExt->num_queues; index++)
        {
            PREQUEST_LIST element = &adaptExt->processing_srbs[index];
            STOR_LOCK_HANDLE LockHandle = {0};
            RhelDbgPrint(TRACE_LEVEL_FATAL, " queue %d cnt %d\n", index, element->srb_cnt);
            QueueNum = index + VIRTIO_SCSI_REQUEST_QUEUE_0;
            MsgId = QUEUE_TO_MESSAGE(QueueNum);
            VioScsiVQLock(DeviceExtension, MsgId, &LockHandle, FALSE);
            // Snapshot under the queue lock so this matches TelemetryResyncInFlight.
            telemetryActive = TelemetryActive(adaptExt);
            while (!IsListEmpty(&element->srb_list))
            {
                PLIST_ENTRY entry = RemoveHeadList(&element->srb_list);
                if (entry)
                {
                    PSRB_EXTENSION currSrbExt = CONTAINING_RECORD(entry, SRB_EXTENSION, list_entry);
                    PSCSI_REQUEST_BLOCK currSrb = currSrbExt->Srb;
                    StorPerfTargetRemoved(adaptExt->Telemetry, currSrbExt->QueueIndex, currSrbExt);
                    if (currSrb)
                    {
                        SRB_SET_SRB_STATUS(currSrb, SRB_STATUS_BUS_RESET);
                        SRB_SET_DATA_TRANSFER_LENGTH(currSrb, 0);
                        currSrbExt->SubmitTime = 0; // not a device completion, keep it out of latency stats
                        CompleteRequest(DeviceExtension, (PSRB_TYPE)currSrb);
                        element->srb_cnt--;
                        InterlockedIncrement64(&adaptExt->diagCounters.srbs_completed_on_reset);
                    }
                }
            }
            if (element->srb_cnt)
            {
                element->srb_cnt = 0;
            }
            if (telemetryActive)
            {
                StorPerfSyncInFlight(StorPerfQueue(adaptExt->Telemetry, index), element);
            }
            VioScsiVQUnlock(DeviceExtension, MsgId, &LockHandle, FALSE);
        }
        StorPortResume(DeviceExtension);
    }
    else
    {
        RhelDbgPrint(TRACE_LEVEL_FATAL, " Reset is already in progress, doing nothing.\n");
    }
    adaptExt->reset_in_progress = FALSE;
}

UCHAR
VioScsiProcessPnP(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    PADAPTER_EXTENSION adaptExt;
    PSCSI_PNP_REQUEST_BLOCK pnpBlock;
    ULONG SrbPnPFlags;
    ULONG PnPAction;
    UCHAR SrbStatus;

    ENTER_FN();
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    pnpBlock = (PSCSI_PNP_REQUEST_BLOCK)Srb;
    SrbStatus = SRB_STATUS_SUCCESS;
    SRB_GET_PNP_INFO(Srb, SrbPnPFlags, PnPAction);
    switch (PnPAction)
    {
        case StorQueryCapabilities:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                         " StorQueryCapabilities on %d::%d::%d\n",
                         SRB_PATH_ID(Srb),
                         SRB_TARGET_ID(Srb),
                         SRB_LUN(Srb));
            if (((SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) == 0) ||
                (SRB_DATA_TRANSFER_LENGTH(Srb) >= sizeof(STOR_DEVICE_CAPABILITIES)))
            {
                PSTOR_DEVICE_CAPABILITIES devCap = (PSTOR_DEVICE_CAPABILITIES)SRB_DATA_BUFFER(Srb);
                RtlZeroMemory(devCap, sizeof(*devCap));
                devCap->Removable = 1;
                devCap->SurpriseRemovalOK = 1;
            }
            break;
        case StorRemoveDevice:
        case StorSurpriseRemoval:
            RhelDbgPrint(TRACE_LEVEL_FATAL,
                         " Adapter Removal happens on %d::%d::%d\n",
                         SRB_PATH_ID(Srb),
                         SRB_TARGET_ID(Srb),
                         SRB_LUN(Srb));
            adaptExt->bRemoved = TRUE;
            break;
        case StorStopDevice:
            /*
             * Let storport disconnect the MSI-X interrupts and call
             * ScsiStopAdapter. Failing this request makes storport skip
             * both steps, so the next START connects a new set of
             * interrupt objects while the old set stays in the IDT.
             */
            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                         " StorStopDevice on %d::%d::%d\n",
                         SRB_PATH_ID(Srb),
                         SRB_TARGET_ID(Srb),
                         SRB_LUN(Srb));
            break;
        default:
            RhelDbgPrint(TRACE_LEVEL_FATAL,
                         " Unsupported PnPAction SrbPnPFlags = %d, PnPAction = %d\n",
                         SrbPnPFlags,
                         PnPAction);
            SrbStatus = SRB_STATUS_INVALID_REQUEST;
            break;
    }
    EXIT_FN();
    return SrbStatus;
}

// Attributes a device/LUN reset to the target it was addressed to. Bus resets have no target.
static VOID RecordTargetReset(IN PADAPTER_EXTENSION adaptExt, IN PSRB_TYPE Srb, IN BOOLEAN LogicalUnit)
{
    PTARGET_TELEMETRY target = StorPerfTarget(adaptExt->Telemetry, SRB_TARGET_ID(Srb));

    if (target == NULL)
    {
        return;
    }
    InterlockedIncrement64((PLONG64)(LogicalUnit ? &target->LogicalUnitResetCount : &target->DeviceResetCount));
    InterlockedExchange64((PLONG64)&target->LastResetTime, (LONG64)StorPerfInterruptTime(adaptExt));
}

BOOLEAN
FORCEINLINE
PreProcessRequest(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    PADAPTER_EXTENSION adaptExt;
    BOOLEAN telemetryActive;

    ENTER_FN_SRB();
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    // Not under a queue lock: a concurrent SetEnabled is inherently approximate here.
    telemetryActive = TelemetryActive(adaptExt);

    switch (SRB_FUNCTION(Srb))
    {
        case SRB_FUNCTION_PNP:
            SRB_SET_SRB_STATUS(Srb, VioScsiProcessPnP(DeviceExtension, Srb));
            return TRUE;

        case SRB_FUNCTION_POWER:
            SRB_SET_SRB_STATUS(Srb, SRB_STATUS_SUCCESS);
            return TRUE;

        case SRB_FUNCTION_RESET_BUS:
        case SRB_FUNCTION_RESET_DEVICE:
        case SRB_FUNCTION_RESET_LOGICAL_UNIT:
            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                         " <--> SRB_FUNCTION_RESET_LOGICAL_UNIT Target (%d::%d::%d), SRB 0x%p\n",
                         SRB_PATH_ID(Srb),
                         SRB_TARGET_ID(Srb),
                         SRB_LUN(Srb),
                         Srb);

            if (telemetryActive)
            {
                switch (SRB_FUNCTION(Srb))
                {
                    case SRB_FUNCTION_RESET_BUS:
                        InterlockedIncrement64((PLONG64)&adaptExt->Telemetry->BusResetCount);
                        break;
                    case SRB_FUNCTION_RESET_DEVICE:
                        InterlockedIncrement64((PLONG64)&adaptExt->Telemetry->DeviceResetCount);
                        RecordTargetReset(adaptExt, Srb, FALSE);
                        break;
                    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
                        InterlockedIncrement64((PLONG64)&adaptExt->Telemetry->LogicalUnitResetCount);
                        RecordTargetReset(adaptExt, Srb, TRUE);
                        break;
                }
                InterlockedExchange64((PLONG64)&adaptExt->Telemetry->LastResetTime,
                                      (LONG64)StorPerfInterruptTime(adaptExt));
            }

            switch (adaptExt->action_on_reset)
            {
                case VioscsiResetCompleteRequests:
                {
                    LARGE_INTEGER resetStart = {0};
                    LARGE_INTEGER resetEnd = {0};
                    LARGE_INTEGER freq = {0};
                    ULONG qpcStatus;
                    ULONG qpcEndStatus;

                    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Completing all pending SRBs\n");
                    qpcStatus = StorPortQueryPerformanceCounter(DeviceExtension, &freq, &resetStart);
                    if (qpcStatus != STOR_STATUS_SUCCESS)
                    {
                        RhelDbgPrint(TRACE_LEVEL_ERROR,
                                     "StorPortQueryPerformanceCounter failed with status 0x%lx, reset duration will not be recorded\n",
                                     qpcStatus);
                    }
                    CompletePendingRequestsOnReset(DeviceExtension);
                    if (qpcStatus == STOR_STATUS_SUCCESS && freq.QuadPart != 0)
                    {
                        qpcEndStatus = StorPortQueryPerformanceCounter(DeviceExtension, NULL, &resetEnd);
                        if (qpcEndStatus == STOR_STATUS_SUCCESS)
                        {
                            ULONG64 durationUs =
                                (ULONG64)(((resetEnd.QuadPart - resetStart.QuadPart) * 1000000) / freq.QuadPart);
                            if (telemetryActive)
                            {
                                adaptExt->Telemetry->LastResetDurationUs = durationUs;
                                StorPerfUpdateMax(&adaptExt->Telemetry->MaxResetDurationUs, durationUs);
                            }
                        }
                        else
                        {
                            RhelDbgPrint(TRACE_LEVEL_ERROR,
                                         "StorPortQueryPerformanceCounter failed with status 0x%lx, reset duration will not "
                                         "be recorded\n",
                                         qpcEndStatus);
                        }
                    }
                    SRB_SET_SRB_STATUS(Srb, SRB_STATUS_SUCCESS);
                    return TRUE;
                }
                case VioscsiResetDoNothing:
                    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Doing nothing with all pending SRBs\n");
                    SRB_SET_SRB_STATUS(Srb, SRB_STATUS_SUCCESS);
                    return TRUE;
                case VioscsiResetBugCheck:
                    RhelDbgPrint(TRACE_LEVEL_INFORMATION, " Let's bugcheck due to this reset event\n");
                    KeBugCheckEx(0xDEADDEAD, (ULONG_PTR)Srb, SRB_PATH_ID(Srb), SRB_TARGET_ID(Srb), SRB_LUN(Srb));
                    return TRUE;
            }
        case SRB_FUNCTION_WMI:
            VioScsiWmiSrb(DeviceExtension, Srb);
            return TRUE;
        case SRB_FUNCTION_IO_CONTROL:
            VioScsiIoControl(DeviceExtension, Srb);
            return TRUE;
    }
    EXIT_FN_SRB();
    return FALSE;
}

VOID PostProcessRequest(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    PCDB cdb = NULL;
    PADAPTER_EXTENSION adaptExt = NULL;
    PSRB_EXTENSION srbExt = NULL;
    ENTER_FN_SRB();
    if (SRB_FUNCTION(Srb) != SRB_FUNCTION_EXECUTE_SCSI)
    {
        return;
    }
    cdb = SRB_CDB(Srb);
    if (!cdb)
    {
        return;
    }

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    switch (cdb->CDB6GENERIC.OperationCode)
    {
        case SCSIOP_READ_CAPACITY:
        case SCSIOP_READ_CAPACITY16:
            break;
        case SCSIOP_INQUIRY:
            /* On busy/error completions, the length does not describe valid inquiry data. */
            if (SRB_STATUS(Srb->SrbStatus) != SRB_STATUS_SUCCESS &&
                SRB_STATUS(Srb->SrbStatus) != SRB_STATUS_DATA_OVERRUN)
            {
                break;
            }
            VioScsiSaveInquiryData(DeviceExtension, Srb);
            VioScsiPatchInquiryData(DeviceExtension, Srb);
            if (!StorPortSetDeviceQueueDepth(DeviceExtension,
                                             SRB_PATH_ID(Srb),
                                             SRB_TARGET_ID(Srb),
                                             SRB_LUN(Srb),
                                             adaptExt->queue_depth))
            {
                RhelDbgPrint(TRACE_LEVEL_ERROR,
                             " StorPortSetDeviceQueueDepth(%p, %x) failed.\n",
                             DeviceExtension,
                             adaptExt->queue_depth);
            }
            break;
        default:
            break;
    }
    EXIT_FN_SRB();
}

// Per-target counterpart of the queue accounting in RecordIoCompletionStats, which calls it once
// the SRB is known to be an I/O request. The same SubmitTime rule applies: only requests that
// were actually queued to the device feed latency, slow-request and last-completion state.
static VOID RecordTargetCompletionStats(IN PADAPTER_EXTENSION adaptExt,
                                        IN PSRB_TYPE Srb,
                                        IN PSRB_EXTENSION srbExt,
                                        IN UCHAR SrbStatus,
                                        IN ULONGLONG ElapsedUs)
{
    PTARGET_TELEMETRY target =
        StorPerfTargetForIo(adaptExt->Telemetry, srbExt->QueueIndex, srbExt->TargetId);
    PCDB cdb;
    ULONG dataLen;

    if (target == NULL)
    {
        return;
    }

    if (srbExt->SubmitTime != 0)
    {
        ULONGLONG now = StorPerfInterruptTime(adaptExt);

        InterlockedIncrement64((PLONG64)&target->LatencyCount);
        InterlockedExchangeAdd64((PLONG64)&target->LatencySumUs, (LONG64)ElapsedUs);
        if (StorPerfUpdateMax(&target->MaxLatencyUs, ElapsedUs))
        {
            InterlockedExchange64((PLONG64)&target->MaxLatencyTime, (LONG64)now);
        }
        InterlockedExchange64((PLONG64)&target->LastCompletionTime, (LONG64)now);
        if (ElapsedUs > STOR_TELEMETRY_SLOW_1S_US)
        {
            InterlockedIncrement64((PLONG64)&target->Slow1sCount);
            if (ElapsedUs > STOR_TELEMETRY_SLOW_5S_US)
            {
                InterlockedIncrement64((PLONG64)&target->Slow5sCount);
                if (ElapsedUs > STOR_TELEMETRY_SLOW_30S_US)
                {
                    InterlockedIncrement64((PLONG64)&target->Slow30sCount);
                }
            }
        }
    }

    switch (SrbStatus)
    {
        case SRB_STATUS_BUSY:
            InterlockedIncrement64((PLONG64)&target->BusyCount);
            break;
        case SRB_STATUS_ABORTED:
        case SRB_STATUS_BUS_RESET:
            InterlockedIncrement64((PLONG64)&target->AbortedCount);
            break;
        case SRB_STATUS_NO_DEVICE:
            InterlockedIncrement64((PLONG64)&target->NoDeviceCount);
            break;
        case SRB_STATUS_INVALID_TARGET_ID:
            InterlockedIncrement64((PLONG64)&target->InvalidTargetCount);
            break;
        case SRB_STATUS_ERROR:
            InterlockedIncrement64((PLONG64)&target->ErrorCount);
            break;
        default:
            break;
    }

    dataLen = SRB_DATA_TRANSFER_LENGTH(Srb);
    cdb = SRB_CDB(Srb);
    if (!cdb)
    {
        InterlockedIncrement64((PLONG64)&target->OtherCount);
        return;
    }

    switch (cdb->CDB6GENERIC.OperationCode)
    {
        case SCSIOP_READ6:
        case SCSIOP_READ:
        case SCSIOP_READ12:
        case SCSIOP_READ16:
            InterlockedIncrement64((PLONG64)&target->ReadCount);
            InterlockedExchangeAdd64((PLONG64)&target->ReadBytes, dataLen);
            break;
        case SCSIOP_WRITE6:
        case SCSIOP_WRITE:
        case SCSIOP_WRITE12:
        case SCSIOP_WRITE16:
        case SCSIOP_WRITE_VERIFY:
        case SCSIOP_WRITE_VERIFY12:
        case SCSIOP_WRITE_VERIFY16:
            InterlockedIncrement64((PLONG64)&target->WriteCount);
            InterlockedExchangeAdd64((PLONG64)&target->WriteBytes, dataLen);
            break;
        default:
            InterlockedIncrement64((PLONG64)&target->OtherCount);
            break;
    }
}

VOID
FORCEINLINE
RecordIoCompletionStats(IN PADAPTER_EXTENSION adaptExt, IN PSRB_TYPE Srb, IN PSRB_EXTENSION srbExt, IN ULONGLONG ElapsedUs)
{
    PQUEUE_TELEMETRY queueStats;
    PCDB cdb;
    ULONG dataLen;
    UCHAR maskedStatus;
    ULONG bucket;
    ULONGLONG now;

    if (SRB_FUNCTION(Srb) != SRB_FUNCTION_EXECUTE_SCSI || srbExt->QueueIndex >= adaptExt->num_queues)
    {
        return;
    }

    maskedStatus = SrbGetSrbStatus(Srb) & ~(SRB_STATUS_QUEUE_FROZEN | SRB_STATUS_AUTOSENSE_VALID);
    queueStats = StorPerfQueue(adaptExt->Telemetry, srbExt->QueueIndex);
    if (queueStats == NULL)
    {
        // A queue past QueueCapacity has no row, but an unsharded target's shared entry still
        // takes the completion (RecordTargetCompletionStats skips sharded IDs here).
        RecordTargetCompletionStats(adaptExt, Srb, srbExt, maskedStatus, ElapsedUs);
        return;
    }
    dataLen = SRB_DATA_TRANSFER_LENGTH(Srb);

    // Latency, slow-request and last-completion state describe the device, so only requests that
    // were actually queued to the virtqueue (SubmitTime set by SendSRB) feed them. Completions
    // made without the device (queue full -> BUSY, bRemoved, reset, surprise removal) would
    // otherwise refresh LastCompletionTime and hide a real stall. The read/write counters and
    // status histogram below still count every completion: they record what the initiator was
    // told, and the BUSY/BUS_RESET/NO_DEVICE slots are useful there.
    // The latency clock (srbExt->time, stamped in BuildIo) starts earlier than SubmitTime
    // (stamped after virtqueue_add_buf), so an oldest-in-flight age can be slightly smaller
    // than the latency of a slow request.
    if (srbExt->SubmitTime != 0)
    {
        bucket = StorPerfLatencyBucket(ElapsedUs);
        InterlockedIncrement64((PLONG64)&queueStats->Latency.Buckets[bucket]);
        InterlockedIncrement64((PLONG64)&queueStats->Latency.Count);
        InterlockedExchangeAdd64((PLONG64)&queueStats->Latency.SumUs, (LONG64)ElapsedUs);
        StorPerfUpdateMin(&queueStats->Latency.MinUs, ElapsedUs);
        now = StorPerfInterruptTime(adaptExt);
        if (StorPerfUpdateMax(&queueStats->Latency.MaxUs, ElapsedUs))
        {
            InterlockedExchange64((PLONG64)&queueStats->MaxLatencyTime, (LONG64)now);
        }
        InterlockedExchange64((PLONG64)&queueStats->LastCompletionTime, (LONG64)now);
        if (ElapsedUs > STOR_TELEMETRY_SLOW_1S_US)
        {
            InterlockedIncrement64((PLONG64)&queueStats->Slow1sCount);
            if (ElapsedUs > STOR_TELEMETRY_SLOW_5S_US)
            {
                InterlockedIncrement64((PLONG64)&queueStats->Slow5sCount);
                if (ElapsedUs > STOR_TELEMETRY_SLOW_30S_US)
                {
                    InterlockedIncrement64((PLONG64)&queueStats->Slow30sCount);
                }
            }
        }
    }

    InterlockedIncrement64((PLONG64)&queueStats->StatusHistogram[StorPerfStatusSlot(maskedStatus)]);
    RecordTargetCompletionStats(adaptExt, Srb, srbExt, maskedStatus, ElapsedUs);

    cdb = SRB_CDB(Srb);
    if (!cdb)
    {
        InterlockedIncrement64((PLONG64)&queueStats->OtherCount);
        return;
    }

    switch (cdb->CDB6GENERIC.OperationCode)
    {
        case SCSIOP_READ6:
        case SCSIOP_READ:
        case SCSIOP_READ12:
        case SCSIOP_READ16:
            InterlockedIncrement64((PLONG64)&queueStats->ReadCount);
            InterlockedExchangeAdd64((PLONG64)&queueStats->ReadBytes, dataLen);
            break;
        case SCSIOP_WRITE6:
        case SCSIOP_WRITE:
        case SCSIOP_WRITE12:
        case SCSIOP_WRITE16:
        case SCSIOP_WRITE_VERIFY:
        case SCSIOP_WRITE_VERIFY12:
        case SCSIOP_WRITE_VERIFY16:
            InterlockedIncrement64((PLONG64)&queueStats->WriteCount);
            InterlockedExchangeAdd64((PLONG64)&queueStats->WriteBytes, dataLen);
            break;
        case SCSIOP_SYNCHRONIZE_CACHE:
        case SCSIOP_SYNCHRONIZE_CACHE16:
            InterlockedIncrement64((PLONG64)&queueStats->FlushCount);
            break;
        case SCSIOP_UNMAP:
            InterlockedIncrement64((PLONG64)&queueStats->UnmapCount);
            break;
        default:
            InterlockedIncrement64((PLONG64)&queueStats->OtherCount);
            break;
    }
}

VOID CompleteRequest(IN PVOID DeviceExtension, IN PSRB_TYPE Srb)
{
    PADAPTER_EXTENSION adaptExt = NULL;
    PSRB_EXTENSION srbExt = NULL;

    ENTER_FN_SRB();
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    PostProcessRequest(DeviceExtension, Srb);

    srbExt = SRB_EXTENSION(Srb);
    if (srbExt->time != 0)
    {
        LARGE_INTEGER counter = {0};
        LARGE_INTEGER freq = {0};
        ULONG status = StorPortQueryPerformanceCounter(DeviceExtension, &freq, &counter);

        if (status == STOR_STATUS_SUCCESS && freq.QuadPart != 0)
        {
            ULONGLONG elapsed_us = ((counter.QuadPart - srbExt->time) * 1000000) / freq.QuadPart;
            ULONGLONG time_msec = elapsed_us / 1000;

            if (TelemetryActive(adaptExt))
            {
                RecordIoCompletionStats(adaptExt, Srb, srbExt, elapsed_us);
            }

            if (adaptExt->resp_time)
            {
                RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                             "time_msec %I64d Start %llu End %llu Freq %llu\n",
                             time_msec,
                             srbExt->time,
                             counter.QuadPart,
                             freq.QuadPart);
                if (time_msec >= adaptExt->resp_time)
                {
                    InterlockedIncrement(&adaptExt->diagCounters.slow_responses);
                    PCDB cdb = SRB_CDB(Srb);
                    if (cdb)
                    { // Check for SDV compliance
                        UCHAR OpCode = cdb->CDB6GENERIC.OperationCode;
                        RhelDbgPrint(TRACE_LEVEL_WARNING,
                                     "Response Time SRB 0x%p : time %I64d (%lu) : length %d : OpCode 0x%x (%s)\n",
                                     Srb,
                                     time_msec,
                                     SRB_GET_TIMEOUTVALUE(Srb) * 1000,
                                     SRB_DATA_TRANSFER_LENGTH(Srb),
                                     OpCode,
                                     DbgGetScsiOpStr(OpCode));
                        DbgPrint("Response Time SRB 0x%p : time %I64d (%lu) : length %d : OpCode 0x%x (%s)\n",
                                 Srb,
                                 time_msec,
                                 SRB_GET_TIMEOUTVALUE(Srb) * 1000,
                                 SRB_DATA_TRANSFER_LENGTH(Srb),
                                 OpCode,
                                 DbgGetScsiOpStr(OpCode));
                    }
                }
            }
        }
        else
        {
            RhelDbgPrint(TRACE_LEVEL_ERROR,
                         "SRB 0x%p StorPortQueryPerformanceCounter failed with status  0x%lx\n",
                         Srb,
                         status);
        }
    }
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    EXIT_FN_SRB();
}

VOID LogError(IN PVOID DeviceExtension, IN ULONG ErrorCode, IN ULONG UniqueId)
{
    STOR_LOG_EVENT_DETAILS logEvent;
    ULONG sz = 0;
    RtlZeroMemory(&logEvent, sizeof(logEvent));
    logEvent.InterfaceRevision = STOR_CURRENT_LOG_INTERFACE_REVISION;
    logEvent.Size = sizeof(logEvent);
    logEvent.EventAssociation = StorEventAdapterAssociation;
    logEvent.StorportSpecificErrorCode = TRUE;
    logEvent.ErrorCode = ErrorCode;
    logEvent.DumpDataSize = sizeof(UniqueId);
    logEvent.DumpData = &UniqueId;
    StorPortLogSystemEvent(DeviceExtension, &logEvent, &sz);
}

VOID TransportReset(IN PVOID DeviceExtension, IN PVirtIOSCSIEvent evt)
{
    UCHAR TargetId = evt->lun[1];
    UCHAR Lun = (evt->lun[2] << 8) | evt->lun[3];
    ENTER_FN();

    switch (evt->reason)
    {
        case VIRTIO_SCSI_EVT_RESET_RESCAN:
            StorPortNotification(BusChangeDetected, DeviceExtension, 0);
            break;
        case VIRTIO_SCSI_EVT_RESET_REMOVED:
            StorPortNotification(BusChangeDetected, DeviceExtension, 0);
            break;
        default:
            RhelDbgPrint(TRACE_LEVEL_VERBOSE, " <--> Unsupport virtio scsi event reason 0x%x\n", evt->reason);
    }
    EXIT_FN();
}

VOID ParamChange(IN PVOID DeviceExtension, IN PVirtIOSCSIEvent evt)
{
    UCHAR TargetId = evt->lun[1];
    UCHAR Lun = (evt->lun[2] << 8) | evt->lun[3];
    UCHAR AdditionalSenseCode = (UCHAR)(evt->reason & 255);
    UCHAR AdditionalSenseCodeQualifier = (UCHAR)(evt->reason >> 8);
    ENTER_FN();

    if (AdditionalSenseCode == SCSI_ADSENSE_PARAMETERS_CHANGED &&
        (AdditionalSenseCodeQualifier == SPC3_SCSI_SENSEQ_PARAMETERS_CHANGED ||
         AdditionalSenseCodeQualifier == SPC3_SCSI_SENSEQ_MODE_PARAMETERS_CHANGED ||
         AdditionalSenseCodeQualifier == SPC3_SCSI_SENSEQ_CAPACITY_DATA_HAS_CHANGED))
    {
        StorPortNotification(BusChangeDetected, DeviceExtension, 0);
    }
    EXIT_FN();
}

VOID VioScsiWmiInitialize(IN PVOID DeviceExtension)
{
    PADAPTER_EXTENSION adaptExt;
    PSCSI_WMILIB_CONTEXT WmiLibContext;
    ENTER_FN();

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    WmiLibContext = (PSCSI_WMILIB_CONTEXT)(&(adaptExt->WmiLibContext));

    WmiLibContext->GuidList = VioScsiGuidList;
    WmiLibContext->GuidCount = VioScsiGuidCount;
    WmiLibContext->QueryWmiRegInfo = VioScsiQueryWmiRegInfo;
    WmiLibContext->QueryWmiDataBlock = VioScsiQueryWmiDataBlock;
    WmiLibContext->SetWmiDataItem = NULL;
    WmiLibContext->SetWmiDataBlock = NULL;
    WmiLibContext->ExecuteWmiMethod = VioScsiExecuteWmiMethod;
    WmiLibContext->WmiFunctionControl = NULL;
    EXIT_FN();
}

VOID VioScsiWmiSrb(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb)
{
    UCHAR status;
    SCSIWMI_REQUEST_CONTEXT requestContext = {0};
    ULONG retSize;
    PADAPTER_EXTENSION adaptExt;
    PSRB_WMI_DATA pSrbWmi = SRB_WMI_DATA(Srb);

    ENTER_FN_SRB();
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    ASSERT(SRB_FUNCTION(Srb) == SRB_FUNCTION_WMI);
    ASSERT(SRB_LENGTH(Srb) == sizeof(SCSI_WMI_REQUEST_BLOCK));
    ASSERT(SRB_DATA_TRANSFER_LENGTH(Srb) >= sizeof(ULONG));
    ASSERT(SRB_DATA_BUFFER(Srb));

    if (!pSrbWmi)
    {
        return;
    }
    if (!(pSrbWmi->WMIFlags & SRB_WMI_FLAGS_ADAPTER_REQUEST))
    {
        SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
        SRB_SET_SRB_STATUS(Srb, SRB_STATUS_SUCCESS);
    }
    else
    {
        requestContext.UserContext = Srb;
        (VOID) ScsiPortWmiDispatchFunction(&adaptExt->WmiLibContext,
                                           pSrbWmi->WMISubFunction,
                                           DeviceExtension,
                                           &requestContext,
                                           pSrbWmi->DataPath,
                                           SRB_DATA_TRANSFER_LENGTH(Srb),
                                           SRB_DATA_BUFFER(Srb));

        retSize = ScsiPortWmiGetReturnSize(&requestContext);
        status = ScsiPortWmiGetReturnStatus(&requestContext);

        SRB_SET_DATA_TRANSFER_LENGTH(Srb, retSize);
        SRB_SET_SRB_STATUS(Srb, status);
    }

    EXIT_FN_SRB();
}

// Rebuilds the in-flight counters after SetEnabled turns per-I/O telemetry back on. Requests
// submitted while it was off were not counted, yet their removal must pair with a count
// (TelemetryCounted), so recount from the request lists. Each queue is recounted under its own
// lock, the one the I/O path holds when it changes the list, so the counts are exact and
// concurrent resyncs serialize per queue. Cumulative counters are not touched.
//
// Unsharded target IDs have no per-queue row to reset, so their shared live count is only topped
// up with requests not counted yet (TelemetryCounted == 0).
static VOID TelemetryResyncInFlight(IN PADAPTER_EXTENSION adaptExt)
{
    PSTOR_TELEMETRY telemetry = adaptExt->Telemetry;
    ULONG queueCount;
    ULONG queueTargetCount;
    ULONG index;
    ULONG target;

    if (telemetry == NULL)
    {
        return;
    }
    queueCount = min((ULONG)adaptExt->num_queues, telemetry->QueueCapacity);
    queueTargetCount = telemetry->QueueTargetCount;

    // Retired queue rows: no I/O can touch these, so they need no lock.
    for (index = queueCount; index < telemetry->QueueCapacity; index++)
    {
        PQUEUE_TARGET_TELEMETRY queueTargets =
            (PQUEUE_TARGET_TELEMETRY)((PUCHAR)telemetry + telemetry->QueueTargetsOffset) +
            index * queueTargetCount;

        for (target = 0; target < queueTargetCount; target++)
        {
            queueTargets[target].InFlightCount = 0;
        }
    }

    for (index = 0; index < adaptExt->num_queues; index++)
    {
        PREQUEST_LIST element = &adaptExt->processing_srbs[index];
        STOR_LOCK_HANDLE lockHandle = {0};
        ULONG msgId = QUEUE_TO_MESSAGE(index + VIRTIO_SCSI_REQUEST_QUEUE_0);
        PLIST_ENTRY entry;

        VioScsiVQLock(adaptExt, msgId, &lockHandle, FALSE);

        for (target = 0; target < queueTargetCount; target++)
        {
            PQUEUE_TARGET_TELEMETRY queueTarget = StorPerfQueueTarget(telemetry, index, target);

            if (queueTarget != NULL)
            {
                queueTarget->InFlightCount = 0;
            }
        }
        for (entry = element->srb_list.Flink; entry != &element->srb_list; entry = entry->Flink)
        {
            PSRB_EXTENSION srbExt = CONTAINING_RECORD(entry, SRB_EXTENSION, list_entry);

            if (srbExt->TargetId < queueTargetCount)
            {
                PQUEUE_TARGET_TELEMETRY queueTarget = StorPerfQueueTarget(telemetry, index, srbExt->TargetId);

                if (queueTarget != NULL)
                {
                    srbExt->TelemetryCounted = 1;
                    InterlockedIncrement((PLONG)&queueTarget->InFlightCount);
                }
            }
            else if (srbExt->TelemetryCounted == 0)
            {
                PTARGET_TELEMETRY sharedTarget = StorPerfTarget(telemetry, srbExt->TargetId);

                if (sharedTarget != NULL)
                {
                    srbExt->TelemetryCounted = 1;
                    InterlockedIncrement((PLONG)&sharedTarget->InFlightCount);
                }
            }
        }
        StorPerfSyncInFlight(StorPerfQueue(telemetry, index), element);
        VioScsiVQUnlock(adaptExt, msgId, &lockHandle, FALSE);
    }
}

// Refreshes the per-target view at the start of a telemetry read (the WMI GetChunk method with
// Offset 0).
//
// A target's requests are spread over all queues, so its oldest request and exact in-flight count
// need a cross-queue view that the I/O path cannot keep without a lock shared by all queues. They
// are computed here instead, walking each queue's list under that queue's lock. Results are
// gathered in scratch and published at the end: accumulating in place would need a reset first,
// and a concurrent reader could then see 0 in flight for a target that has requests.
//
// Sharded counters are summed from the per-queue rows without their locks, so the sums are an
// approximate snapshot, which is fine for cumulative statistics; the list-walk values are exact as
// of the walk. TargetScanTime is written last, so it marks a complete refresh.
static VOID TelemetryScanTargets(IN PADAPTER_EXTENSION adaptExt)
{
    PSTOR_TELEMETRY telemetry = adaptExt->Telemetry;
    PTELEMETRY_SCAN_SCRATCH scratch = adaptExt->TelemetryScanScratch;
    ULONGLONG *oldest;
    ULONG *inFlight;
    ULONG queueTargetCount;
    ULONG queueIndex;
    ULONG index;

    if (telemetry == NULL || scratch == NULL)
    {
        return;
    }
    // A concurrent read (concurrent channels) waits rather than skips, so every read starts from a
    // fresh scan. Spinning is safe because the only caller runs at DISPATCH_LEVEL (HwStartIo), so
    // the owner cannot be preempted on this CPU, and a waiter holds no queue lock the owner needs.
    while (InterlockedCompareExchange(&adaptExt->telemetry_scan_busy, 1, 0) != 0)
    {
        YieldProcessor();
    }
    RtlZeroMemory(scratch, sizeof(*scratch));
    oldest = scratch->Oldest;
    inFlight = scratch->InFlight;
    queueTargetCount = telemetry->QueueTargetCount;

    // Every active queue, including any past QueueCapacity (see StorPerfQueue): those have no
    // telemetry rows, but a request stuck on one must still show in the per-target values.
    for (index = 0; index < adaptExt->num_queues; index++)
    {
        PREQUEST_LIST element = &adaptExt->processing_srbs[index];
        STOR_LOCK_HANDLE lockHandle = {0};
        ULONG msgId = QUEUE_TO_MESSAGE(index + VIRTIO_SCSI_REQUEST_QUEUE_0);
        PLIST_ENTRY entry;

        VioScsiVQLock(adaptExt, msgId, &lockHandle, FALSE);
        for (entry = element->srb_list.Flink; entry != &element->srb_list; entry = entry->Flink)
        {
            PSRB_EXTENSION srbExt = CONTAINING_RECORD(entry, SRB_EXTENSION, list_entry);

            if (srbExt->TargetId < STOR_TELEMETRY_MAX_TARGETS)
            {
                inFlight[srbExt->TargetId]++;
                if (srbExt->SubmitTime != 0 &&
                    (oldest[srbExt->TargetId] == 0 || srbExt->SubmitTime < oldest[srbExt->TargetId]))
                {
                    oldest[srbExt->TargetId] = srbExt->SubmitTime;
                }
            }
        }
        // Republish this queue's in-flight state from the list while still holding its lock. A
        // read must keep working (and stay exact) while per-I/O updates are disabled.
        StorPerfSyncInFlight(StorPerfQueue(telemetry, index), element);
        VioScsiVQUnlock(adaptExt, msgId, &lockHandle, FALSE);
    }

    // Aggregate the per-queue target shards into the shared table.
    for (index = 0; index < queueTargetCount && index < STOR_TELEMETRY_MAX_TARGETS; index++)
    {
        PTARGET_TELEMETRY target = StorPerfTarget(telemetry, index);
        ULONG64 readCount = 0;
        ULONG64 writeCount = 0;
        ULONG64 otherCount = 0;
        ULONG64 readBytes = 0;
        ULONG64 writeBytes = 0;
        ULONG64 latencyCount = 0;
        ULONG64 latencySumUs = 0;
        ULONG64 maxLatencyUs = 0;
        ULONG64 maxLatencyTime = 0;
        ULONG64 lastCompletionTime = 0;
        ULONG64 slow1sCount = 0;
        ULONG64 slow5sCount = 0;
        ULONG64 slow30sCount = 0;
        ULONG64 busyCount = 0;
        ULONG64 abortedCount = 0;
        ULONG64 noDeviceCount = 0;
        ULONG64 errorCount = 0;
        ULONG64 invalidTargetCount = 0;

        if (target == NULL)
        {
            continue;
        }
        // All QueueCapacity rows, not just the active queues: a restart that lowers num_queues
        // leaves the cumulative counters of the retired queues in memory, and they must stay in
        // the published view. Rows that never carried I/O are zero.
        for (queueIndex = 0; queueIndex < telemetry->QueueCapacity; queueIndex++)
        {
            PQUEUE_TARGET_TELEMETRY queueTarget = StorPerfQueueTarget(telemetry, queueIndex, index);

            if (queueTarget == NULL)
            {
                continue;
            }
            readCount += queueTarget->ReadCount;
            writeCount += queueTarget->WriteCount;
            otherCount += queueTarget->OtherCount;
            readBytes += queueTarget->ReadBytes;
            writeBytes += queueTarget->WriteBytes;
            latencyCount += queueTarget->LatencyCount;
            latencySumUs += queueTarget->LatencySumUs;
            slow1sCount += queueTarget->Slow1sCount;
            slow5sCount += queueTarget->Slow5sCount;
            slow30sCount += queueTarget->Slow30sCount;
            busyCount += queueTarget->BusyCount;
            abortedCount += queueTarget->AbortedCount;
            noDeviceCount += queueTarget->NoDeviceCount;
            errorCount += queueTarget->ErrorCount;
            invalidTargetCount += queueTarget->InvalidTargetCount;
            if (queueTarget->LastCompletionTime > lastCompletionTime)
            {
                lastCompletionTime = queueTarget->LastCompletionTime;
            }
            // The max latency time belongs to the queue shard holding the overall max.
            if (queueTarget->MaxLatencyUs > maxLatencyUs)
            {
                maxLatencyUs = queueTarget->MaxLatencyUs;
                maxLatencyTime = queueTarget->MaxLatencyTime;
            }
        }

        InterlockedExchange64((PLONG64)&target->ReadCount, (LONG64)readCount);
        InterlockedExchange64((PLONG64)&target->WriteCount, (LONG64)writeCount);
        InterlockedExchange64((PLONG64)&target->OtherCount, (LONG64)otherCount);
        InterlockedExchange64((PLONG64)&target->ReadBytes, (LONG64)readBytes);
        InterlockedExchange64((PLONG64)&target->WriteBytes, (LONG64)writeBytes);
        InterlockedExchange64((PLONG64)&target->LastCompletionTime, (LONG64)lastCompletionTime);
        InterlockedExchange64((PLONG64)&target->LatencyCount, (LONG64)latencyCount);
        InterlockedExchange64((PLONG64)&target->LatencySumUs, (LONG64)latencySumUs);
        InterlockedExchange64((PLONG64)&target->MaxLatencyUs, (LONG64)maxLatencyUs);
        InterlockedExchange64((PLONG64)&target->MaxLatencyTime, (LONG64)maxLatencyTime);
        InterlockedExchange64((PLONG64)&target->Slow1sCount, (LONG64)slow1sCount);
        InterlockedExchange64((PLONG64)&target->Slow5sCount, (LONG64)slow5sCount);
        InterlockedExchange64((PLONG64)&target->Slow30sCount, (LONG64)slow30sCount);
        InterlockedExchange64((PLONG64)&target->BusyCount, (LONG64)busyCount);
        InterlockedExchange64((PLONG64)&target->AbortedCount, (LONG64)abortedCount);
        InterlockedExchange64((PLONG64)&target->NoDeviceCount, (LONG64)noDeviceCount);
        InterlockedExchange64((PLONG64)&target->ErrorCount, (LONG64)errorCount);
        InterlockedExchange64((PLONG64)&target->InvalidTargetCount, (LONG64)invalidTargetCount);
    }

    // OldestInFlightTime comes from the list walk for every ID, sharded or not. InFlightCount is
    // only published for sharded IDs, whose shared entry is not touched by the I/O path. For an
    // unsharded ID the shared InFlightCount is the live counter itself: the walk above dropped each
    // queue's lock before this point, so overwriting it would lose any submission or removal made
    // in between, and a later removal could then wrap it below zero.
    for (index = 0; index < STOR_TELEMETRY_MAX_TARGETS; index++)
    {
        PTARGET_TELEMETRY target = StorPerfTarget(telemetry, index);

        InterlockedExchange64((PLONG64)&target->OldestInFlightTime, (LONG64)oldest[index]);
        if (index < queueTargetCount)
        {
            InterlockedExchange((PLONG)&target->InFlightCount, (LONG)inFlight[index]);
        }
    }
    InterlockedExchange64((PLONG64)&telemetry->TargetScanTime, (LONG64)StorPerfInterruptTime(adaptExt));
    InterlockedExchange(&adaptExt->telemetry_scan_busy, 0);
}

VOID VioScsiIoControl(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb)
{
    PSRB_IO_CONTROL srbControl;
    PVOID srbDataBuffer = SRB_DATA_BUFFER(Srb);
    PADAPTER_EXTENSION adaptExt;

    ENTER_FN_SRB();

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    srbControl = (PSRB_IO_CONTROL)srbDataBuffer;

    switch (srbControl->ControlCode)
    {
        case IOCTL_SCSI_MINIPORT_NOT_QUORUM_CAPABLE:
            SRB_SET_SRB_STATUS(Srb, SRB_STATUS_ERROR);
            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                         " <--> Signature = %02x %02x %02x %02x %02x %02x %02x %02x\n",
                         srbControl->Signature[0],
                         srbControl->Signature[1],
                         srbControl->Signature[2],
                         srbControl->Signature[3],
                         srbControl->Signature[4],
                         srbControl->Signature[5],
                         srbControl->Signature[6],
                         srbControl->Signature[7]);
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " <--> IOCTL_SCSI_MINIPORT_NOT_QUORUM_CAPABLE\n");
            break;
        case IOCTL_SCSI_MINIPORT_FIRMWARE:
            FirmwareRequest(DeviceExtension, Srb);
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " <--> IOCTL_SCSI_MINIPORT_FIRMWARE\n");
            break;
        default:
            SRB_SET_SRB_STATUS(Srb, SRB_STATUS_INVALID_REQUEST);
            SRB_SET_DATA_TRANSFER_LENGTH(Srb, 0);
            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " <--> Unsupport control code 0x%x\n", srbControl->ControlCode);
            break;
    }
    EXIT_FN_SRB();
}

USHORT
ParseIdentificationDescr(IN PVOID DeviceExtension,
                         IN PVPD_IDENTIFICATION_DESCRIPTOR IdentificationDescr,
                         IN USHORT PageLength)
{
    PADAPTER_EXTENSION adaptExt;
    UCHAR CodeSet = 0;
    UCHAR IdentifierType = 0;
    UCHAR Association = 0;
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    ENTER_FN();
    if (IdentificationDescr)
    {
        CodeSet = IdentificationDescr->CodeSet;               //(UCHAR)(((PCHAR)IdentificationDescr)[0]);
        IdentifierType = IdentificationDescr->IdentifierType; //(UCHAR)(((PCHAR)IdentificationDescr)[1]);
        Association = IdentificationDescr->Association;
        if (PageLength < sizeof(VPD_IDENTIFICATION_DESCRIPTOR) + IdentificationDescr->IdentifierLength)
        {
            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                         " Skipping VPD identifier's descriptor as its length"
                         "(0x%02x) is bigger than the remaining data buffer length (0x%02x), therefore"
                         "the descriptor is unreliable.\n",
                         IdentificationDescr->IdentifierLength,
                         PageLength);
            return PageLength;
        }
        switch (IdentifierType)
        {
            case VioscsiVpdIdentifierTypeVendorSpecific:
                {
                    if (CodeSet == VioscsiVpdCodeSetAscii)
                    {
                        if (IdentificationDescr->IdentifierLength > 0 && adaptExt->ser_num == NULL)
                        {
                            int ln = min(64, IdentificationDescr->IdentifierLength);
                            ULONG Status = StorPortAllocatePool(DeviceExtension,
                                                                ln + 1,
                                                                VIOSCSI_POOL_TAG,
                                                                (PVOID *)&adaptExt->ser_num);
                            if (NT_SUCCESS(Status))
                            {
                                StorPortMoveMemory(adaptExt->ser_num, IdentificationDescr->Identifier, ln);
                                adaptExt->ser_num[ln] = '\0';
                                RhelDbgPrint(TRACE_LEVEL_INFORMATION, " serial number %s\n", adaptExt->ser_num);
                            }
                        }
                    }
                }
                break;
            case VioscsiVpdIdentifierTypeFCPHName:
                {
                    // NAA identifier: Association tells us whether it names the logical unit or the target port.
                    if ((CodeSet == VioscsiVpdCodeSetBinary) &&
                        (IdentificationDescr->IdentifierLength == sizeof(ULONGLONG)))
                    {
                        if (Association == VioscsiVpdAssociationLogicalUnit)
                        {
                            REVERSE_BYTES_QUAD(&adaptExt->wwn, IdentificationDescr->Identifier);
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " wwn %llu\n", (ULONGLONG)adaptExt->wwn);
                        }
                        else if (Association == VioscsiVpdAssociationTargetPort)
                        {
                            REVERSE_BYTES_QUAD(&adaptExt->port_wwn, IdentificationDescr->Identifier);
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " port wwn %llu\n", (ULONGLONG)adaptExt->port_wwn);
                        }
                    }
                }
                break;
            case VioscsiVpdIdentifierTypeFCTargetPortRelativeTargetPort:
                {
                    if ((CodeSet == VioscsiVpdCodeSetBinary) &&
                        (IdentificationDescr->IdentifierLength == sizeof(ULONG)))
                    {
                        REVERSE_BYTES(&adaptExt->port_idx, IdentificationDescr->Identifier);
                        RhelDbgPrint(TRACE_LEVEL_INFORMATION, " port index %lu\n", (ULONG)adaptExt->port_idx);
                    }
                }
                break;
            default:
                RhelDbgPrint(TRACE_LEVEL_ERROR, " Unsupported IdentifierType = %x!\n", IdentifierType);
                break;
        }
        return IdentificationDescr->IdentifierLength;
    }
    EXIT_FN();
    return 0;
}

VOID VioScsiSaveInquiryData(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb)
{
    PVOID dataBuffer;
    PADAPTER_EXTENSION adaptExt;
    PCDB cdb;
    ULONG dataLen;
    UCHAR SrbStatus = SRB_STATUS_SUCCESS;
    ENTER_FN_SRB();

    if (!Srb || !DeviceExtension)
    {
        return;
    }

    cdb = SRB_CDB(Srb);
    dataBuffer = SRB_DATA_BUFFER(Srb);
    dataLen = SRB_DATA_TRANSFER_LENGTH(Srb);
    // Validate cdb structure. Do not touch invalid data at all.
    if (!cdb || !dataBuffer || dataLen == 0)
    {
        return;
    }
    // A VPD (EVPD=1) INQUIRY is commonly probed first with a short allocation length (per SPC,
    // as little as the 4-byte page header, a well-known two-step VPD read pattern used by e.g.
    // sg_vpd/Linux sd.c) before a follow-up INQUIRY fetches the full page, so dataLen can
    // legitimately be much smaller than INQUIRYDATABUFFERSIZE in that case. Only require the
    // full standard INQUIRY size (36 bytes) when EVPD is 0. For EVPD=1, still require at least
    // the smallest VPD page header this driver inspects - VPD_SERIAL_NUMBER_PAGE and
    // VPD_IDENTIFICATION_PAGE are both exactly this size - so it is always safe to read a page's
    // PageLength field here, regardless of which (if any) of the per-page fixes are merged. Each
    // VPD branch below additionally validates the exact length it needs for its own payload
    // against dataLen.
    if (cdb->CDB6INQUIRY3.EnableVitalProductData == 0)
    {
        if (dataLen < INQUIRYDATABUFFERSIZE)
        {
            return;
        }
    }
    else if (dataLen < sizeof(VPD_SERIAL_NUMBER_PAGE))
    {
        return;
    }
    SRB_GET_SCSI_STATUS(Srb, SrbStatus);
    if (SrbStatus == SRB_STATUS_ERROR)
    {
        return;
    }
    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;

    if (cdb->CDB6INQUIRY3.EnableVitalProductData == 1)
    {
        switch (cdb->CDB6INQUIRY3.PageCode)
        {
            case VPD_SERIAL_NUMBER:
                {
                    PVPD_SERIAL_NUMBER_PAGE SerialPage;
                    SerialPage = (PVPD_SERIAL_NUMBER_PAGE)dataBuffer;
                    RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                                 " VPD_SERIAL_NUMBER PageLength = %d\n",
                                 SerialPage->PageLength);
                    if (SerialPage->PageLength > 0 && adaptExt->ser_num == NULL &&
                        dataLen > (ULONG)FIELD_OFFSET(VPD_SERIAL_NUMBER_PAGE, SerialNumber))
                    {
                        /* Only copy serial bytes present in the completed transfer. */
                        ULONG available = dataLen - (ULONG)FIELD_OFFSET(VPD_SERIAL_NUMBER_PAGE, SerialNumber);
                        ULONG ln = min(64UL, (ULONG)SerialPage->PageLength);

                        if (available < ln)
                        {
                            break; /* Not enough transferred data for the cached serial. */
                        }

                        ULONG Status = StorPortAllocatePool(DeviceExtension,
                                                            ln + 1,
                                                            VIOSCSI_POOL_TAG,
                                                            (PVOID *)&adaptExt->ser_num);
                        if (NT_SUCCESS(Status))
                        {
                            StorPortMoveMemory(adaptExt->ser_num, SerialPage->SerialNumber, ln);
                            adaptExt->ser_num[ln] = '\0';
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " serial number %s\n", adaptExt->ser_num);
                        }
                    }
                }
                break;
            case VPD_DEVICE_IDENTIFIERS:
                {
                    PVPD_IDENTIFICATION_PAGE IdentificationPage;
                    PVPD_IDENTIFICATION_DESCRIPTOR IdentificationDescr;
                    USHORT PageLength = 0;
                    IdentificationPage = (PVPD_IDENTIFICATION_PAGE)dataBuffer;
                    RhelDbgPrint(TRACE_LEVEL_VERBOSE, " SRB's DataTransferLength: 0x%x\n", dataLen);
                    if (dataLen >= sizeof(VPD_IDENTIFICATION_PAGE))
                    {
                        size_t available = dataLen - sizeof(VPD_IDENTIFICATION_PAGE);
                        // IdentificationPage->PageLength is a UCHAR, so the result is always <= 255 and fits USHORT.
                        PageLength = (USHORT)min(available, IdentificationPage->PageLength);
                        RhelDbgPrint(TRACE_LEVEL_VERBOSE,
                                     " Identification page's length: 0x%x\n",
                                     IdentificationPage->PageLength);
                        RhelDbgPrint(TRACE_LEVEL_VERBOSE, " Total PageLength: 0x%x\n", PageLength);
                        if (PageLength >= sizeof(VPD_IDENTIFICATION_DESCRIPTOR))
                        {
                            USHORT IdentifierLength = 0;
                            IdentificationDescr = (PVPD_IDENTIFICATION_DESCRIPTOR)IdentificationPage->Descriptors;
                            do
                            {
                                USHORT offset = 0;
                                IdentifierLength = ParseIdentificationDescr(DeviceExtension,
                                                                            IdentificationDescr,
                                                                            PageLength);
                                offset = (USHORT)sizeof(VPD_IDENTIFICATION_DESCRIPTOR) + IdentifierLength;
                                PageLength -= min(PageLength, offset);
                                IdentificationDescr = (PVPD_IDENTIFICATION_DESCRIPTOR)((ULONG_PTR)IdentificationDescr +
                                                                                       offset);
                                RhelDbgPrint(TRACE_LEVEL_VERBOSE, " Remaining PageLength: 0x%x\n", PageLength);
                            } while (PageLength >= sizeof(VPD_IDENTIFICATION_DESCRIPTOR));
                        }
                    }
                }
                break;
        }
    }
    else if (cdb->CDB6INQUIRY3.PageCode == VPD_SUPPORTED_PAGES)
    {
        // Process Standard INQUIRY response (EVPD == 0, PageCode == 0).
        // Extracts basic device identity strings: Vendor ID (8B), Product ID (16B), and Revision Level (4B).
        // Memory bounds are validated using FIELD_OFFSET to ensure dataLen reaches at least the end of
        // ProductRevisionLevel (36 bytes total), preventing out-of-bounds reads on probe responses
        PINQUIRYDATA InquiryData = (PINQUIRYDATA)dataBuffer;
        if (InquiryData &&
            dataLen >= FIELD_OFFSET(INQUIRYDATA, ProductRevisionLevel) + sizeof(InquiryData->ProductRevisionLevel))
        {
            CopyBufferToAnsiString(adaptExt->ven_id, InquiryData->VendorId, ' ', sizeof(InquiryData->VendorId));
            CopyBufferToAnsiString(adaptExt->prod_id, InquiryData->ProductId, ' ', sizeof(InquiryData->ProductId));
            CopyBufferToAnsiString(adaptExt->rev_id,
                                   InquiryData->ProductRevisionLevel,
                                   ' ',
                                   sizeof(InquiryData->ProductRevisionLevel));
        }
    }
    EXIT_FN_SRB();
}

VOID VioScsiPatchInquiryData(IN PVOID DeviceExtension, IN OUT PSRB_TYPE Srb)
{
    PVOID dataBuffer;
    PADAPTER_EXTENSION adaptExt;
    PCDB cdb;
    ULONG dataLen;
    UCHAR SrbStatus = SRB_STATUS_SUCCESS;
    ENTER_FN_SRB();

    if (!Srb)
    {
        return;
    }

    cdb = SRB_CDB(Srb);

    if (!cdb)
    {
        return;
    }

    SRB_GET_SCSI_STATUS(Srb, SrbStatus);
    if (SrbStatus == SRB_STATUS_ERROR)
    {
        return;
    }

    adaptExt = (PADAPTER_EXTENSION)DeviceExtension;
    dataBuffer = SRB_DATA_BUFFER(Srb);
    dataLen = SRB_DATA_TRANSFER_LENGTH(Srb);

    if (cdb->CDB6INQUIRY3.EnableVitalProductData == 1)
    {
        switch (cdb->CDB6INQUIRY3.PageCode)
        {
            case VPD_DEVICE_IDENTIFIERS:
                {
                    PVPD_IDENTIFICATION_PAGE IdentificationPage;
                    PVPD_IDENTIFICATION_DESCRIPTOR IdentificationDescr;
                    UCHAR PageLength = 0;
                    IdentificationPage = (PVPD_IDENTIFICATION_PAGE)dataBuffer;
                    PageLength = IdentificationPage->PageLength;
                    if (dataLen >= (sizeof(VPD_IDENTIFICATION_DESCRIPTOR) + sizeof(VPD_IDENTIFICATION_PAGE) + 8) &&
                        PageLength <= sizeof(VPD_IDENTIFICATION_PAGE))
                    {
                        UCHAR IdentifierLength = 0;
                        IdentificationDescr = (PVPD_IDENTIFICATION_DESCRIPTOR)IdentificationPage->Descriptors;
                        if (IdentificationDescr->IdentifierLength == 0)
                        {
                            IdentificationDescr->CodeSet = VpdCodeSetBinary;
                            IdentificationDescr->IdentifierType = VpdIdentifierTypeEUI64;
                            IdentificationDescr->IdentifierLength = 8;
                            IdentificationDescr->Identifier[0] = (adaptExt->system_io_bus_number >> 12) & 0xF;
                            IdentificationDescr->Identifier[1] = (adaptExt->system_io_bus_number >> 8) & 0xF;
                            IdentificationDescr->Identifier[2] = (adaptExt->system_io_bus_number >> 4) & 0xF;
                            IdentificationDescr->Identifier[3] = adaptExt->system_io_bus_number & 0xF;
                            IdentificationDescr->Identifier[4] = (adaptExt->slot_number >> 12) & 0xF;
                            IdentificationDescr->Identifier[5] = (adaptExt->slot_number >> 8) & 0xF;
                            IdentificationDescr->Identifier[6] = (adaptExt->slot_number >> 4) & 0xF;
                            IdentificationDescr->Identifier[7] = adaptExt->slot_number & 0xF;
                            IdentificationPage->PageLength = sizeof(VPD_IDENTIFICATION_DESCRIPTOR) +
                                                             IdentificationDescr->IdentifierLength;
                            SRB_SET_DATA_TRANSFER_LENGTH(Srb,
                                                         (sizeof(VPD_IDENTIFICATION_PAGE) +
                                                          IdentificationPage->PageLength));
                        }
                    }
                }
                break;
        }
    }
    EXIT_FN_SRB();
}

BOOLEAN
VioScsiQueryWmiDataBlock(IN PVOID Context,
                         IN PSCSIWMI_REQUEST_CONTEXT RequestContext,
                         IN ULONG GuidIndex,
                         IN ULONG InstanceIndex,
                         IN ULONG InstanceCount,
                         IN OUT PULONG InstanceLengthArray,
                         IN ULONG OutBufferSize,
                         OUT PUCHAR Buffer)
{
    ULONG size = 0;
    UCHAR status = SRB_STATUS_SUCCESS;
    PADAPTER_EXTENSION adaptExt;

    ENTER_FN();
    adaptExt = (PADAPTER_EXTENSION)Context;

    UNREFERENCED_PARAMETER(InstanceIndex);

    switch (GuidIndex)
    {
        case VIOSCSI_SETUP_GUID_INDEX:
            {
                size = VioScsiExtendedInfo_SIZE;
                if (OutBufferSize < size)
                {
                    status = SRB_STATUS_DATA_OVERRUN;
                    break;
                }

                VioScsiReadExtendedData(Context, Buffer);
                *InstanceLengthArray = size;
                status = SRB_STATUS_SUCCESS;
            }
            break;
        case VIOSCSI_MS_ADAPTER_INFORM_GUID_INDEX:
            {
                PMS_SM_AdapterInformationQuery pOutBfr = (PMS_SM_AdapterInformationQuery)Buffer;
                RhelDbgPrint(TRACE_LEVEL_FATAL, " --> VIOSCSI_MS_ADAPTER_INFORM_GUID_INDEX\n");
                size = sizeof(MS_SM_AdapterInformationQuery);
                if (OutBufferSize < size)
                {
                    status = SRB_STATUS_DATA_OVERRUN;
                    break;
                }

                RtlZeroMemory(pOutBfr, size);
                pOutBfr->UniqueAdapterId = adaptExt->hba_id;
                pOutBfr->HBAStatus = HBA_STATUS_OK;
                pOutBfr->NumberOfPorts = 1;
                pOutBfr->VendorSpecificID = VENDORID | (PRODUCTID << 16);
                CopyUnicodeString(pOutBfr->Manufacturer, MANUFACTURER, sizeof(pOutBfr->Manufacturer));
                if (adaptExt->ser_num)
                {
                    CopyAnsiToUnicodeString(pOutBfr->SerialNumber, adaptExt->ser_num, sizeof(pOutBfr->SerialNumber));
                }
                else
                {
                    CopyUnicodeString(pOutBfr->SerialNumber, SERIALNUMBER, sizeof(pOutBfr->SerialNumber));
                }
                CopyUnicodeString(pOutBfr->Model, MODEL, sizeof(pOutBfr->Model));
                CopyUnicodeString(pOutBfr->ModelDescription, MODELDESCRIPTION, sizeof(pOutBfr->ModelDescription));
                CopyUnicodeString(pOutBfr->HardwareVersion, HARDWAREVERSION, sizeof(pOutBfr->ModelDescription));
                CopyUnicodeString(pOutBfr->DriverVersion, DRIVERVERSION, sizeof(pOutBfr->DriverVersion));
                CopyUnicodeString(pOutBfr->OptionROMVersion, OPTIONROMVERSION, sizeof(pOutBfr->OptionROMVersion));
                CopyAnsiToUnicodeString(pOutBfr->FirmwareVersion, adaptExt->rev_id, sizeof(pOutBfr->FirmwareVersion));
                CopyUnicodeString(pOutBfr->DriverName, DRIVERNAME, sizeof(pOutBfr->DriverName));
                CopyUnicodeString(pOutBfr->HBASymbolicName, HBASYMBOLICNAME, sizeof(pOutBfr->HBASymbolicName));
                CopyUnicodeString(pOutBfr->RedundantFirmwareVersion,
                                  REDUNDANTFIRMWAREVERSION,
                                  sizeof(pOutBfr->RedundantFirmwareVersion));
                CopyUnicodeString(pOutBfr->RedundantOptionROMVersion,
                                  REDUNDANTOPTIONROMVERSION,
                                  sizeof(pOutBfr->RedundantOptionROMVersion));
                CopyUnicodeString(pOutBfr->MfgDomain, MFRDOMAIN, sizeof(pOutBfr->MfgDomain));

                *InstanceLengthArray = size;
                status = SRB_STATUS_SUCCESS;
            }
            break;
        case VIOSCSI_MS_PORT_INFORM_GUID_INDEX:
            {
                size = sizeof(ULONG);
                if (OutBufferSize < size)
                {
                    status = SRB_STATUS_DATA_OVERRUN;
                    RhelDbgPrint(TRACE_LEVEL_WARNING,
                                 " --> VIOSCSI_MS_PORT_INFORM_GUID_INDEX out buffer too small %d %d\n",
                                 OutBufferSize,
                                 size);
                    break;
                }
                *InstanceLengthArray = size;
                status = SRB_STATUS_SUCCESS;
            }
            break;
        case VIOSCSI_DIAG_GUID_INDEX:
            {
                size = VioScsiDiag_SIZE;
                if (OutBufferSize < size)
                {
                    status = SRB_STATUS_DATA_OVERRUN;
                    break;
                }

                VioScsiReadDiagData(Context, Buffer);
                *InstanceLengthArray = size;
                status = SRB_STATUS_SUCCESS;
            }
            break;
        case VIOSCSI_TELEMETRY_GUID_INDEX:
            {
                // Method-only class: the data block carries nothing beyond the InstanceName/Active
                // keys the WMI infrastructure itself provides, but WMI still queries it to
                // enumerate the instances (Get-CimInstance) that GetChunk is then invoked on.
                size = 0;
                *InstanceLengthArray = size;
                status = SRB_STATUS_SUCCESS;
            }
            break;
        default:
            {
                status = SRB_STATUS_ERROR;
            }
    }

    ScsiPortWmiPostProcess(RequestContext, status, size);

    EXIT_FN();
    return TRUE;
}

UCHAR
VioScsiExecuteWmiMethod(IN PVOID Context,
                        IN PSCSIWMI_REQUEST_CONTEXT RequestContext,
                        IN ULONG GuidIndex,
                        IN ULONG InstanceIndex,
                        IN ULONG MethodId,
                        IN ULONG InBufferSize,
                        IN ULONG OutBufferSize,
                        IN OUT PUCHAR Buffer)
{
    PADAPTER_EXTENSION adaptExt = (PADAPTER_EXTENSION)Context;
    ULONG size = 0;
    UCHAR status = SRB_STATUS_SUCCESS;
    UNREFERENCED_PARAMETER(InstanceIndex);

    ENTER_FN();
    switch (GuidIndex)
    {
        case VIOSCSI_SETUP_GUID_INDEX:
            {
                RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> VIOSCSI_SETUP_GUID_INDEX ERROR\n");
            }
            break;
        case VIOSCSI_MS_ADAPTER_INFORM_GUID_INDEX:
            {
                PMS_SM_AdapterInformationQuery pOutBfr = (PMS_SM_AdapterInformationQuery)Buffer;
                pOutBfr;
                RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> VIOSCSI_MS_ADAPTER_INFORM_GUID_INDEX ERROR\n");
            }
            break;
        case VIOSCSI_MS_PORT_INFORM_GUID_INDEX:
            {
                switch (MethodId)
                {
                    case SM_GetPortType:
                        {
                            PSM_GetPortType_IN pInBfr = (PSM_GetPortType_IN)Buffer;
                            PSM_GetPortType_OUT pOutBfr = (PSM_GetPortType_OUT)Buffer;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetPortType\n");
                            size = SM_GetPortType_OUT_SIZE;
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetPortType_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            pOutBfr->HBAStatus = HBA_STATUS_OK;
                            pOutBfr->PortType = HBA_PORTTYPE_SASDEVICE;
                        }
                        break;
                    case SM_GetAdapterPortAttributes:
                        {
                            PSM_GetAdapterPortAttributes_IN pInBfr = (PSM_GetAdapterPortAttributes_IN)Buffer;
                            PSM_GetAdapterPortAttributes_OUT pOutBfr = (PSM_GetAdapterPortAttributes_OUT)Buffer;
                            PMS_SMHBA_FC_Port pPortSpecificAttributes = NULL;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetAdapterPortAttributes\n");
                            size = FIELD_OFFSET(SM_GetAdapterPortAttributes_OUT, PortAttributes) +
                                   FIELD_OFFSET(MS_SMHBA_PORTATTRIBUTES, PortSpecificAttributes) +
                                   sizeof(MS_SMHBA_FC_Port);
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetAdapterPortAttributes_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            pOutBfr->HBAStatus = HBA_STATUS_OK;
                            CopyUnicodeString(pOutBfr->PortAttributes.OSDeviceName,
                                              MODEL,
                                              sizeof(pOutBfr->PortAttributes.OSDeviceName));
                            pOutBfr->PortAttributes.PortState = HBA_PORTSTATE_ONLINE;
                            pOutBfr->PortAttributes.PortType = HBA_PORTTYPE_SASDEVICE;
                            pOutBfr->PortAttributes.PortSpecificAttributesSize = sizeof(MS_SMHBA_FC_Port);
                            pPortSpecificAttributes = (PMS_SMHBA_FC_Port)pOutBfr->PortAttributes.PortSpecificAttributes;
                            RtlZeroMemory(pPortSpecificAttributes, sizeof(MS_SMHBA_FC_Port));
                            RtlMoveMemory(pPortSpecificAttributes->NodeWWN,
                                          &adaptExt->wwn,
                                          sizeof(pPortSpecificAttributes->NodeWWN));
                            RtlMoveMemory(pPortSpecificAttributes->PortWWN,
                                          &adaptExt->port_wwn,
                                          sizeof(pPortSpecificAttributes->PortWWN));
                            pPortSpecificAttributes->FcId = 0;
                            pPortSpecificAttributes->PortSupportedClassofService = 0;
                            // FIXME report PortSupportedFc4Types PortActiveFc4Types FabricName;
                            pPortSpecificAttributes->NumberofDiscoveredPorts = 1;
                            pPortSpecificAttributes->NumberofPhys = 1;
                            CopyUnicodeString(pPortSpecificAttributes->PortSymbolicName,
                                              PORTSYMBOLICNAME,
                                              sizeof(pPortSpecificAttributes->PortSymbolicName));
                        }
                        break;
                    case SM_GetDiscoveredPortAttributes:
                        {
                            PSM_GetDiscoveredPortAttributes_IN pInBfr = (PSM_GetDiscoveredPortAttributes_IN)Buffer;
                            PSM_GetDiscoveredPortAttributes_OUT pOutBfr = (PSM_GetDiscoveredPortAttributes_OUT)Buffer;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetDiscoveredPortAttributes\n");
                            size = SM_GetDiscoveredPortAttributes_OUT_SIZE;
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetDiscoveredPortAttributes_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            pOutBfr->HBAStatus = HBA_STATUS_OK;
                            CopyUnicodeString(pOutBfr->PortAttributes.OSDeviceName,
                                              MODEL,
                                              sizeof(pOutBfr->PortAttributes.OSDeviceName));
                            pOutBfr->PortAttributes.PortState = HBA_PORTSTATE_ONLINE;
                            pOutBfr->PortAttributes.PortType = HBA_PORTTYPE_SASDEVICE;
                        }
                        break;
                    case SM_GetPortAttributesByWWN:
                        {
                            PSM_GetPortAttributesByWWN_IN pInBfr = (PSM_GetPortAttributesByWWN_IN)Buffer;
                            PSM_GetPortAttributesByWWN_OUT pOutBfr = (PSM_GetPortAttributesByWWN_OUT)Buffer;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetPortAttributesByWWN\n");
                            size = SM_GetPortAttributesByWWN_OUT_SIZE;
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetPortAttributesByWWN_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            pOutBfr->HBAStatus = HBA_STATUS_OK;
                            CopyUnicodeString(pOutBfr->PortAttributes.OSDeviceName,
                                              MODEL,
                                              sizeof(pOutBfr->PortAttributes.OSDeviceName));
                            pOutBfr->PortAttributes.PortState = HBA_PORTSTATE_ONLINE;
                            pOutBfr->PortAttributes.PortType = HBA_PORTTYPE_SASDEVICE;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION,
                                         " --> SM_GetPortAttributesByWWN Not Implemented Yet\n");
                        }
                        break;
                    case SM_GetProtocolStatistics:
                        {
                            PSM_GetProtocolStatistics_IN pInBfr = (PSM_GetProtocolStatistics_IN)Buffer;
                            PSM_GetProtocolStatistics_OUT pOutBfr = (PSM_GetProtocolStatistics_OUT)Buffer;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetProtocolStatistics\n");
                            size = SM_GetProtocolStatistics_OUT_SIZE;
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetProtocolStatistics_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                        }
                        break;
                    case SM_GetPhyStatistics:
                        {
                            PSM_GetPhyStatistics_IN pInBfr = (PSM_GetPhyStatistics_IN)Buffer;
                            PSM_GetPhyStatistics_OUT pOutBfr = (PSM_GetPhyStatistics_OUT)Buffer;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetPhyStatistics\n");
                            size = FIELD_OFFSET(SM_GetPhyStatistics_OUT, PhyCounter) + sizeof(LONGLONG);
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetPhyStatistics_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                        }
                        break;
                    case SM_GetFCPhyAttributes:
                        {
                            PSM_GetFCPhyAttributes_IN pInBfr = (PSM_GetFCPhyAttributes_IN)Buffer;
                            PSM_GetFCPhyAttributes_OUT pOutBfr = (PSM_GetFCPhyAttributes_OUT)Buffer;

                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetFCPhyAttributes\n");
                            size = SM_GetFCPhyAttributes_OUT_SIZE;

                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }

                            if (InBufferSize < SM_GetFCPhyAttributes_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                        }
                        break;
                    case SM_GetSASPhyAttributes:
                        {
                            PSM_GetSASPhyAttributes_IN pInBfr = (PSM_GetSASPhyAttributes_IN)Buffer;
                            PSM_GetSASPhyAttributes_OUT pOutBfr = (PSM_GetSASPhyAttributes_OUT)Buffer;
                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> SM_GetSASPhyAttributes\n");
                            size = SM_GetSASPhyAttributes_OUT_SIZE;
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }
                            if (InBufferSize < SM_GetSASPhyAttributes_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                        }
                        break;
                    case SM_RefreshInformation:
                        {
                        }
                        break;
                    default:
                        status = SRB_STATUS_INVALID_REQUEST;
                        RhelDbgPrint(TRACE_LEVEL_ERROR, " --> ERROR Unknown MethodId = %lu\n", MethodId);
                        break;
                }
            }
            break;
        case VIOSCSI_TELEMETRY_GUID_INDEX:
            {
                switch (MethodId)
                {
                    case VIOSCSI_TELEMETRY_METHOD_GETCHUNK:
                        {
                            PVioScsiTelemetryChunk_IN pInBfr = (PVioScsiTelemetryChunk_IN)Buffer;
                            PVioScsiTelemetryChunk_OUT pOutBfr = (PVioScsiTelemetryChunk_OUT)Buffer;
                            ULONG totalSize;
                            ULONG offset;
                            ULONG length;

                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> VioScsiTelemetry GetChunk\n");
                            if (adaptExt->Telemetry == NULL)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            totalSize =
                                STOR_TELEMETRY_SIZE(adaptExt->Telemetry->QueueCapacity,
                                                    adaptExt->Telemetry->QueueTargetCount);
                            if (InBufferSize < VioScsiTelemetryChunk_IN_SIZE)
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            // The IN and OUT structs share one buffer: TotalSize overlaps Offset and
                            // ChunkLength overlaps Length, so capture both inputs before writing any
                            // output.
                            offset = pInBfr->Offset;
                            length = (offset >= totalSize) ? 0 : pInBfr->Length;
                            length = min(length, VIOSCSI_TELEMETRY_MAX_CHUNK);
                            length = min(length, totalSize - offset);

                            // OutBufferSize must cover everything written, not just the fixed
                            // header: Data can carry up to VIOSCSI_TELEMETRY_MAX_CHUNK bytes.
                            // The MOF sizes Data[] with WmiSizeIs only (no Max), so WMI may
                            // first offer less than one maximum-size chunk. Reporting the exact
                            // required size with DATA_OVERRUN is what lets it retry, per
                            // ScsiPortWmiPostProcess; a short final chunk then succeeds with
                            // BufferUsed = the bytes actually written.
                            size = VioScsiTelemetryChunk_OUT_SIZE(length);
                            if (OutBufferSize < size)
                            {
                                status = SRB_STATUS_DATA_OVERRUN;
                                break;
                            }

                            // A read starts at Offset 0: scan the request lists and aggregate the
                            // per-queue target shards, then refresh SnapshotTime, so a chunked
                            // read starts from freshly scanned state (and a dump taken during it
                            // keeps the SnapshotTime semantics).
                            if (offset == 0)
                            {
                                TelemetryScanTargets(adaptExt);
                                InterlockedExchange64((PLONG64)&adaptExt->Telemetry->SnapshotTime,
                                                      (LONG64)StorPerfInterruptTime(adaptExt));
                            }

                            pOutBfr->TotalSize = totalSize;
                            pOutBfr->ChunkLength = length;

                            // No lock for the counters: they are updated with interlocked
                            // operations, so a chunked read is not a consistent point-in-time view
                            // across fields (and on 32-bit builds an individual 64-bit counter can
                            // tear), which is fine for statistics. QueueCount and the layout only
                            // change at HwInitialize time (an adapter restart), so the header a
                            // chunk carries stays valid for the whole read.
                            if (length != 0)
                            {
                                RtlCopyMemory(pOutBfr->Data, (PUCHAR)adaptExt->Telemetry + offset, length);
                            }
                        }
                        break;
                    case VIOSCSI_TELEMETRY_METHOD_SETENABLED:
                        {
                            ULONG enable;

                            RhelDbgPrint(TRACE_LEVEL_INFORMATION, " --> VioScsiTelemetry SetEnabled\n");
                            if (adaptExt->Telemetry == NULL || InBufferSize < sizeof(ULONG))
                            {
                                status = SRB_STATUS_ERROR;
                                break;
                            }
                            enable = *(PULONG)Buffer;
                            // A 32-bit interlocked write; the I/O path reads it with TelemetryActive.
                            InterlockedExchange(&adaptExt->telemetry_live, enable ? 1 : 0);
                            // On disable the cumulative counters simply stop changing. On enable,
                            // recount the request lists so in-flight counts stay paired with the
                            // removals of requests that were queued while telemetry was off.
                            if (enable)
                            {
                                TelemetryResyncInFlight(adaptExt);
                            }
                            size = 0;
                            status = SRB_STATUS_SUCCESS;
                        }
                        break;
                    default:
                        status = SRB_STATUS_INVALID_REQUEST;
                        RhelDbgPrint(TRACE_LEVEL_ERROR, " --> ERROR Unknown Telemetry MethodId = %lu\n", MethodId);
                        break;
                }
            }
            break;
        default:
            status = SRB_STATUS_INVALID_REQUEST;
            RhelDbgPrint(TRACE_LEVEL_ERROR, " --> VioScsiExecuteWmiMethod Unsupported GuidIndex = %lu\n", GuidIndex);
            break;
    }
    ScsiPortWmiPostProcess(RequestContext, status, size);

    EXIT_FN();
    return SRB_STATUS_SUCCESS;
}

UCHAR
VioScsiQueryWmiRegInfo(IN PVOID Context, IN PSCSIWMI_REQUEST_CONTEXT RequestContext, OUT PWCHAR *MofResourceName)
{
    ENTER_FN();
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(RequestContext);

    *MofResourceName = VioScsiWmi_MofResourceName;
    return SRB_STATUS_SUCCESS;
}

VOID VioScsiReadExtendedData(IN PVOID Context, OUT PUCHAR Buffer)
{
    UCHAR numberOfBytes = sizeof(VioScsiExtendedInfo) - 1;
    PADAPTER_EXTENSION adaptExt;
    PVioScsiExtendedInfo extInfo;

    ENTER_FN();

    adaptExt = (PADAPTER_EXTENSION)Context;
    extInfo = (PVioScsiExtendedInfo)Buffer;

    RtlZeroMemory(Buffer, numberOfBytes);

    extInfo->QueueDepth = (ULONG)adaptExt->queue_depth;
    extInfo->QueuesCount = (UCHAR)adaptExt->num_queues;
    extInfo->Indirect = CHECKBIT(adaptExt->features, VIRTIO_RING_F_INDIRECT_DESC);
    extInfo->EventIndex = CHECKBIT(adaptExt->features, VIRTIO_RING_F_EVENT_IDX);
    extInfo->RingPacked = CHECKBIT(adaptExt->features, VIRTIO_F_RING_PACKED);
    extInfo->DpcRedirection = CHECKFLAG(adaptExt->perfFlags, STOR_PERF_DPC_REDIRECTION);
    extInfo->ConcurrentChannels = CHECKFLAG(adaptExt->perfFlags, STOR_PERF_CONCURRENT_CHANNELS);
    extInfo->InterruptMsgRanges = CHECKFLAG(adaptExt->perfFlags, STOR_PERF_INTERRUPT_MESSAGE_RANGES);
    extInfo->CompletionDuringStartIo = CHECKFLAG(adaptExt->perfFlags, STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO);
    extInfo->PhysicalBreaks = adaptExt->max_physical_breaks;
    extInfo->ResponseTime = adaptExt->resp_time;
    EXIT_FN();
}

VOID VioScsiReadDiagData(IN PVOID Context, OUT PUCHAR Buffer)
{
    PADAPTER_EXTENSION adaptExt;
    PVioScsiDiag diagInfo;

    ENTER_FN();

    adaptExt = (PADAPTER_EXTENSION)Context;
    diagInfo = (PVioScsiDiag)Buffer;

    RtlZeroMemory(Buffer, VioScsiDiag_SIZE);

    diagInfo->SrbsSent = (ULONGLONG)InterlockedCompareExchange64(&adaptExt->diagCounters.srbs_sent, 0, 0);
    diagInfo->SrbsCompleted = (ULONGLONG)InterlockedCompareExchange64(&adaptExt->diagCounters.srbs_completed, 0, 0);
    diagInfo->QueueFull = adaptExt->diagCounters.queue_full;
    diagInfo->ResetCount = adaptExt->diagCounters.reset_count;
    diagInfo->SrbsCompletedOnReset = (ULONGLONG)InterlockedCompareExchange64(&adaptExt->diagCounters.srbs_completed_on_reset,
                                                                             0,
                                                                             0);
    diagInfo->SlowResponses = adaptExt->diagCounters.slow_responses;
    diagInfo->UnmatchedCompletions = adaptExt->diagCounters.unmatched_completions;
    EXIT_FN();
}
