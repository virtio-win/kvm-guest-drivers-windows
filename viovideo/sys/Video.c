/*
 * This file implements the virtio-video command and event virtqueue handling
 *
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
#include "Video.tmh"
#endif

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, VioVideoInitialize)
#pragma alloc_text(PAGE, VioVideoTerminate)
#endif

#define VIOVIDEO_QUEUE_COUNT 2

NTSTATUS VioVideoInitialize(IN WDFDEVICE Device)
{
    NTSTATUS status = STATUS_SUCCESS;
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    ULONGLONG hostFeatures, guestFeatures = 0;
    VIRTIO_WDF_QUEUE_PARAM params[VIOVIDEO_QUEUE_COUNT];
    PVIOQUEUE vqs[VIOVIDEO_QUEUE_COUNT] = {0};

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);

    WdfObjectAcquireLock(Device);

    hostFeatures = VirtIOWdfGetDeviceFeatures(&devCtx->VDevice);
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "%s host features 0x%llx\n", __FUNCTION__, hostFeatures);
    /* The driver registers its own contiguous memory as guest pages for the device */
    if (!virtio_is_feature_enabled(hostFeatures, VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES))
    {
        TraceEvents(TRACE_LEVEL_ERROR,
                    DBG_PNP,
                    "%s device does not offer VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES\n",
                    __FUNCTION__);
        status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }
    virtio_feature_enable(guestFeatures, VIRTIO_VIDEO_F_RESOURCE_GUEST_PAGES);

    status = VirtIOWdfSetDriverFeatures(&devCtx->VDevice, guestFeatures, 0);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VirtIOWdfSetDriverFeatures failed with %x\n", status);
        goto Exit;
    }

    /* Queue 0 carries commands, queue 1 carries events; both share the interrupt */
    params[0].Interrupt = devCtx->Interrupt;
    params[1].Interrupt = devCtx->Interrupt;
    status = VirtIOWdfInitQueues(&devCtx->VDevice, VIOVIDEO_QUEUE_COUNT, vqs, params);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "VirtIOWdfInitQueues failed with %x\n", status);
        VirtIOWdfSetDriverFailed(&devCtx->VDevice);
        goto Exit;
    }
    devCtx->CmdVirtQueue = vqs[0];
    devCtx->EventVirtQueue = vqs[1];
    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "%s queues %p %p ready, features 0x%llx\n",
                __FUNCTION__,
                vqs[0],
                vqs[1],
                devCtx->VDevice.uFeatures);

    /* The response sizes determine the size of the command pool blocks */
    VirtIOWdfDeviceGet(&devCtx->VDevice, 0, &devCtx->Config, sizeof(devCtx->Config));
    if (devCtx->Config.version != 0 || devCtx->VDevice.VIODevice.info[0].num < 6)
    {
        /* At least one input, one output and one control chain are needed. */
        status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_PNP,
                "%s version %u max_caps_length %u max_resp_length %u device '%.32s'\n",
                __FUNCTION__,
                devCtx->Config.version,
                devCtx->Config.max_caps_length,
                devCtx->Config.max_resp_length,
                devCtx->Config.device_name);
    devCtx->CapsSize = min(max(devCtx->Config.max_caps_length, VIOVIDEO_MIN_RESP_SIZE), VIOVIDEO_MAX_RESP_SIZE);
    devCtx->RespSize = min(max(devCtx->Config.max_resp_length, devCtx->CapsSize), VIOVIDEO_MAX_RESP_SIZE);

    VirtIOWdfSetDriverOK(&devCtx->VDevice);
    devCtx->Failed = FALSE;
    devCtx->Ready = TRUE;

Exit:
    WdfObjectReleaseLock(Device);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "<-- %s failed 0x%08x\n", __FUNCTION__, status);
    }
    return status;
}

VOID VioVideoTerminate(IN WDFDEVICE Device)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "--> %s\n", __FUNCTION__);

    /* KMDF has stopped the power-managed queue and disabled interrupts. */
    WdfWaitLockAcquire(devCtx->StreamLock, NULL);
    devCtx->Ready = FALSE;

    WdfObjectAcquireLock(Device);
    VirtIOWdfDestroyQueues(&devCtx->VDevice);
    WdfObjectReleaseLock(Device);
    devCtx->CmdVirtQueue = NULL;
    devCtx->EventVirtQueue = NULL;

    WdfWaitLockRelease(devCtx->StreamLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "<-- %s\n", __FUNCTION__);
}
