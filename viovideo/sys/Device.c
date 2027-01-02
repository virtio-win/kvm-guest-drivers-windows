/*
 * This file contains PnP, power and interrupt routines of the virtio video driver
 *
 * Copyright (c) 2022 Red Hat, Inc.
 * Copyright (c) 2026 Alibaba Cloud Computing Ltd.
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
#include "Device.tmh"
#endif

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, VioVideoDeviceAdd)
#pragma alloc_text(PAGE, VioVideoEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, VioVideoEvtDeviceReleaseHardware)
#pragma alloc_text(PAGE, VioVideoEvtDeviceD0Entry)
#pragma alloc_text(PAGE, VioVideoEvtDeviceD0Exit)
#endif // ALLOC_PRAGMA

NTSTATUS
VioVideoDeviceAdd(IN WDFDRIVER Driver, IN PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDFDEVICE device;
    PDEVICE_CONTEXT devCtx;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_WORKITEM_CONFIG workConfig;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDevicePrepareHardware = VioVideoEvtDevicePrepareHardware;
    pnpPowerCallbacks.EvtDeviceReleaseHardware = VioVideoEvtDeviceReleaseHardware;
    pnpPowerCallbacks.EvtDeviceD0Entry = VioVideoEvtDeviceD0Entry;
    pnpPowerCallbacks.EvtDeviceD0ExitPreInterruptsDisabled = VioVideoD0ExitPreInterruptsDisabled;
    pnpPowerCallbacks.EvtDeviceSurpriseRemoval = VioVideoSurpriseRemoval;
    pnpPowerCallbacks.EvtDeviceD0Exit = VioVideoEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

    /* Streams are owned by the file object that created them */
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, NULL, NULL, VioVideoEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, VIOVIDEO_FILE);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileConfig, &attributes);
    /* The event channel belongs to the sole open session. */
    WdfDeviceInitSetExclusive(DeviceInit, TRUE);
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, VioVideoInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DEVICE_CONTEXT);
    /* The device lock is taken while the virtqueues are set up and common buffers are allocated */
    attributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfDeviceCreate failed with status 0x%08x\n", status);
        return status;
    }
    devCtx = GetDeviceContext(device);
    devCtx->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &devCtx->CmdQueueLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfSpinLockCreate failed 0x%x\n", status);
        return status;
    }
    status = WdfSpinLockCreate(&attributes, &devCtx->EventQueueLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfSpinLockCreate failed 0x%x\n", status);
        return status;
    }
    WDF_WORKITEM_CONFIG_INIT(&workConfig, VioVideoCompleteWork);
    workConfig.AutomaticSerialization = FALSE;
    status = WdfWorkItemCreate(&workConfig, &attributes, &devCtx->CompletionWork);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    {
        WDF_WORKITEM_CONFIG exitConfig;
        WDF_WORKITEM_CONFIG_INIT(&exitConfig, VioVideoOwnerExitWork);
        exitConfig.AutomaticSerialization = FALSE;
        status = WdfWorkItemCreate(&exitConfig, &attributes, &devCtx->ExitWork);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
    }
    status = WdfWaitLockCreate(&attributes, &devCtx->StreamLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfWaitLockCreate failed 0x%x\n", status);
        return status;
    }

    InitializeListHead(&devCtx->CmdFreeList);
    InitializeListHead(&devCtx->CmdPendingList);
    InitializeListHead(&devCtx->CmdDoneList);
    devCtx->EventRingHead = 0;
    devCtx->EventRingCount = 0;
    devCtx->EventBuffers = NULL;
    devCtx->NextResourceId = 1;

    /* Both virtqueues share a single interrupt */
    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, VioVideoInterruptIsr, VioVideoInterruptDpc);
    status = WdfInterruptCreate(device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->Interrupt);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfInterruptCreate failed 0x%08x\n", status);
        return status;
    }

    status = VioVideoQueueInitialize(device);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VioVideoQueueInitialize failed 0x%08x\n", status);
        return status;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- %s\n", __FUNCTION__);
    return status;
}

NTSTATUS
VioVideoEvtDevicePrepareHardware(IN WDFDEVICE Device, IN WDFCMRESLIST ResourcesRaw, IN WDFCMRESLIST ResourcesTranslated)
{
    NTSTATUS status = STATUS_SUCCESS;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    WDF_INTERRUPT_INFO interruptInfo;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);
    PAGED_CODE();

    status = VirtIOWdfInitialize(&devCtx->VDevice, Device, ResourcesTranslated, NULL, VIOVIDEO_POOL_TAG);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VirtIOWdfInitialize failed with %x\n", status);
        return status;
    }

    /* Register once, even if the PnP manager rebalances resources. The
     * two PCI functions may be present together and have different ABIs
     * for the contents of the input and output buffers. */
    if (!devCtx->InterfaceRegistered)
    {
        PBUS_INTERFACE_STANDARD bus = &devCtx->VDevice.PCIBus;
        USHORT id = 0;

        if (bus->GetBusData(bus->Context,
                            PCI_WHICHSPACE_CONFIG,
                            &id,
                            FIELD_OFFSET(PCI_COMMON_CONFIG, DeviceID),
                            sizeof(id)) != sizeof(id) ||
            (id != 0x105e && id != 0x105f))
        {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        devCtx->Encoder = (id == 0x105e);
        status = WdfDeviceCreateDeviceInterface(Device,
                                                devCtx->Encoder ? &GUID_DEVINTERFACE_VIOVIDEO_ENCODER
                                                                : &GUID_DEVINTERFACE_VIOVIDEO,
                                                NULL);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        devCtx->InterfaceRegistered = TRUE;
    }

    /* The interrupt has been connected by now, so its type is known */
    WDF_INTERRUPT_INFO_INIT(&interruptInfo);
    WdfInterruptGetInfo(devCtx->Interrupt, &interruptInfo);
    devCtx->MessageSignaled = interruptInfo.MessageSignaled;
    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "%s interrupts %u msi %u message signaled %d\n",
                __FUNCTION__,
                devCtx->VDevice.nInterrupts,
                devCtx->VDevice.nMSIInterrupts,
                devCtx->MessageSignaled);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- %s\n", __FUNCTION__);
    return status;
}

NTSTATUS
VioVideoEvtDeviceReleaseHardware(IN WDFDEVICE Device, IN WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);
    PAGED_CODE();

    WdfObjectAcquireLock(Device);
    VirtIOWdfShutdown(&devCtx->VDevice);
    WdfObjectReleaseLock(Device);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- %s\n", __FUNCTION__);
    return STATUS_SUCCESS;
}

NTSTATUS
VioVideoEvtDeviceD0Entry(IN WDFDEVICE Device, IN WDF_POWER_DEVICE_STATE PreviousState)
{
    NTSTATUS status;
    UNREFERENCED_PARAMETER(PreviousState);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "--> %s\n", __FUNCTION__);
    PAGED_CODE();

    WdfWaitLockAcquire(GetDeviceContext(Device)->StreamLock, NULL);
    status = VioVideoInitialize(Device);
    WdfWaitLockRelease(GetDeviceContext(Device)->StreamLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VioVideoInitialize failed with status 0x%08x\n", status);
        VioVideoTerminate(Device);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "<-- %s\n", __FUNCTION__);
    return status;
}

/* File cleanup does not run on the power-managed queue. Finish any
 * synchronous close while the interrupt can still deliver its reply. */
static VOID VioVideoStopCommands(WDFDEVICE Device)
{
    PDEVICE_CONTEXT dev = GetDeviceContext(Device);
    WdfWaitLockAcquire(dev->StreamLock, NULL);
    dev->Stopping = TRUE;
    WdfWaitLockRelease(dev->StreamLock);
}

NTSTATUS VioVideoD0ExitPreInterruptsDisabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);
    VioVideoStopCommands(Device);
    return STATUS_SUCCESS;
}

VOID VioVideoSurpriseRemoval(WDFDEVICE Device)
{
    VioVideoStopCommands(Device);
}

NTSTATUS
VioVideoEvtDeviceD0Exit(IN WDFDEVICE Device, IN WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "--> %s\n", __FUNCTION__);
    PAGED_CODE();

    VioVideoTerminate(Device);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "<-- %s\n", __FUNCTION__);
    return STATUS_SUCCESS;
}

BOOLEAN
VioVideoInterruptIsr(IN WDFINTERRUPT WdfInterrupt, IN ULONG MessageID)
{
    PDEVICE_CONTEXT devCtx;
    WDFDEVICE Device;

    UNREFERENCED_PARAMETER(MessageID);

    Device = WdfInterruptGetDevice(WdfInterrupt);
    devCtx = GetDeviceContext(Device);

    if (devCtx->MessageSignaled || VirtIOWdfGetISRStatus(&devCtx->VDevice) > 0)
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_INTERRUPT, "%s queueing DPC\n", __FUNCTION__);
        WdfInterruptQueueDpcForIsr(WdfInterrupt);
        return TRUE;
    }
    return FALSE;
}

VOID VioVideoInterruptDpc(IN WDFINTERRUPT WdfInterrupt, IN WDFOBJECT WdfDevice)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(WdfDevice);

    UNREFERENCED_PARAMETER(WdfInterrupt);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_DPC, "--> %s\n", __FUNCTION__);
    if (ExAcquireRundownProtection(&devCtx->DpcRundown))
    {
        VioVideoProcessVirtQueues(devCtx);
        ExReleaseRundownProtection(&devCtx->DpcRundown);
    }
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_DPC, "<-- %s\n", __FUNCTION__);
}
