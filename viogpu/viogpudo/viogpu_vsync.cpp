/*
 * Copyright (C) 2026 Zededa, Inc.
 *
 * Written By: Mikhail Malyshev <mike.malyshev@gmail.com>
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

#include "helper.h"
#include "driver.h"
#include "viogpudo.h"
#include "viogpu_vsync.h"

#if !DBG
#include "viogpu_vsync.tmh"
#endif

// A refresh period of a rate in Hz, in 100 ns units of the interrupt time; a rate of 0 counts as VIOGPU_REFRESH_RATE.
static LONG64 RefreshPeriod(ULONG Rate)
{
    return 10000000LL / (Rate != 0 ? Rate : VIOGPU_REFRESH_RATE);
}
// The vertical blank: the first tenth of a period, from the VSync.
#define VIOGPU_VSYNC_BLANK(Period) ((Period) / 10)
// The lines GetScanLine counts on a target without a path.
#define VIOGPU_NOMINAL_LINES       1080
// A VSync this late is logged: the guest stalled, and Windows may reset the adapter (TdrDodVSyncDelay, 2 s).
#define VIOGPU_VSYNC_STALL         (10000000LL)

// Non-paged: Tick calls it at DISPATCH_LEVEL.
static LONG64 InterruptTime(void)
{
    ULONG64 Qpc;
    return (LONG64)KeQueryInterruptTimePrecise(&Qpc);
}

// The first VSync after Time on a grid of Period. The VSyncs fall on the whole multiples of the period, counted in
// interrupt time from boot: the phase is the same whenever the timer runs, as a display keeps scanning while its
// interrupt is off.
static LONG64 NextVSync(LONG64 Time, LONG64 Period)
{
    return (Time / Period + 1) * Period;
}

PAGED_CODE_SEG_BEGIN
VioGpuVSync::VioGpuVSync(void)
{
    PAGED_CODE();

    m_pAdapter = NULL;
    m_Enabled = FALSE;
    m_Open = FALSE;
    m_Unreported = 0;
    for (UINT TargetId = 0; TargetId < MAX_CHILDREN; ++TargetId)
    {
        Target *pTarget = &m_Targets[TargetId];
        pTarget->pVSync = this;
        pTarget->TargetId = TargetId;
        pTarget->pTimer = NULL;
        pTarget->Source = D3DDDI_ID_UNINITIALIZED;
        pTarget->Lines = 0;
        pTarget->Period = 0;
        pTarget->Running = FALSE;
        pTarget->Due = 0;
    }
}

// Makes a timer per scanout the driver presents, before the device first opens: a driver that reports VSync has to
// report it, and a start fails without them. The controller, which starts before, knows the scanouts.
NTSTATUS VioGpuVSync::Start(void)
{
    PAGED_CODE();

    UINT Count = m_pAdapter->GetController()->GetScanoutCount();
    for (UINT TargetId = 0; TargetId < Count && TargetId < MAX_CHILDREN; ++TargetId)
    {
        Target *pTarget = &m_Targets[TargetId];
        pTarget->pTimer = ExAllocateTimer(Tick, pTarget, EX_TIMER_HIGH_RESOLUTION);
        if (pTarget->pTimer == NULL)
        {
            DbgPrint(TRACE_LEVEL_FATAL, ("<--- %s: no timer for target %u\n", __FUNCTION__, TargetId));
            Stop();
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return STATUS_SUCCESS;
}

// Deletes the timers once a callback that is running has returned: nothing reaches the adapter through them
// afterwards. A callback that sets its timer again meanwhile does nothing (ExSetTimer on a timer being deleted).
void VioGpuVSync::Stop(void)
{
    PAGED_CODE();

    for (UINT TargetId = 0; TargetId < MAX_CHILDREN; ++TargetId)
    {
        Target *pTarget = &m_Targets[TargetId];
        pTarget->Running = FALSE;
        if (pTarget->pTimer != NULL)
        {
            ExDeleteTimer(pTarget->pTimer, TRUE, TRUE, NULL);
            pTarget->pTimer = NULL;
        }
    }
}

// The device opened: VSync runs from here on while Windows has it enabled.
void VioGpuVSync::Open(void)
{
    PAGED_CODE();

    m_Open = TRUE;
    Update();
}

// The device is about to close.
void VioGpuVSync::Close(void)
{
    PAGED_CODE();

    m_Open = FALSE;
    Update();
}

// DxgkDdiControlInterrupt for VSync. Windows turns it off after a few idle periods and on again with the next present.
// Enabled on a closed device, after a D0 that did not open it, VSync is never reported, and Windows resets the adapter
// after TdrDodVSyncDelay: that is logged.
void VioGpuVSync::Control(BOOLEAN Enable)
{
    PAGED_CODE();

    m_Enabled = Enable;
    if (Enable && !m_Open)
    {
        DbgPrint(TRACE_LEVEL_WARNING,
                 ("<--> %s VSync enabled while the device is closed: none is reported\n", __FUNCTION__));
    }
    Update();
}

// A commit moved a source's path from OldScanoutId to NewScanoutId, D3DDDI_ID_UNINITIALIZED for none: the VSync goes to
// the targets with a path, with the lines and the refresh rate of their source's mode, and a target's timer runs only
// while it has a path. The target a source left keeps another source that took it in the same commit. The lines are
// the height of the source's frame buffer, which has the target mode's size, as the driver does not scale and a rotated
// path keeps the unrotated size; after a commit that could not make the frame buffer, the height of the last one made,
// or 768 before any. A running timer takes a new rate from its next VSync on.
void VioGpuVSync::SourceCommitted(UINT SourceId, UINT OldScanoutId, UINT NewScanoutId)
{
    PAGED_CODE();

    if (OldScanoutId < MAX_CHILDREN && OldScanoutId != NewScanoutId && m_Targets[OldScanoutId].Source == SourceId)
    {
        Target *pOld = &m_Targets[OldScanoutId];
        pOld->Source = D3DDDI_ID_UNINITIALIZED;
        InterlockedExchange(&pOld->Lines, 0);
        InterlockedExchange64(&pOld->Period, 0);
    }
    if (NewScanoutId < MAX_CHILDREN)
    {
        Target *pNew = &m_Targets[NewScanoutId];
        VIOGPU_SOURCE_VIEW View;
        m_pAdapter->GetController()->GetSource(SourceId, &View);
        pNew->Source = SourceId;
        InterlockedExchange64(&pNew->Period, RefreshPeriod(View.RefreshRate));
        InterlockedExchange(&pNew->Lines, (LONG)View.Height);
        DbgPrint(TRACE_LEVEL_INFORMATION,
                 ("<--> %s target %u: VSync at %u Hz\n", __FUNCTION__, NewScanoutId, View.RefreshRate));
    }
    Update();
}

// Runs each target's timer while Windows has VSync enabled, the device is open and the target has a path; it is set for
// the target's next VSync. A callback of a stopped timer returns at once, unless it was past its check of Running: then
// it sets the timer once more. If Update started the timer again meanwhile, that set may replace Update's, and the
// callback it brings runs on as the timer's: ExSetTimer replaces a pending expiration, so one is pending at most, and
// both pick a VSync of the same grid. Otherwise the callback it brings returns at once. None of them reports a VSync
// once the adapter's interrupts are off (Notify); Stop cancels the pending one and waits for a running one.
void VioGpuVSync::Update(void)
{
    PAGED_CODE();

    BOOLEAN AnyRunning = FALSE;
    for (UINT TargetId = 0; TargetId < MAX_CHILDREN; ++TargetId)
    {
        Target *pTarget = &m_Targets[TargetId];
        BOOLEAN Run = m_Enabled && m_Open && pTarget->Source != D3DDDI_ID_UNINITIALIZED && pTarget->pTimer != NULL;
        AnyRunning = AnyRunning || Run;
        if (Run == pTarget->Running)
        {
            continue;
        }
        pTarget->Running = Run;
        if (Run)
        {
            LONG64 Period = pTarget->Period != 0 ? pTarget->Period : RefreshPeriod(VIOGPU_REFRESH_RATE);
            LONG64 Now = InterruptTime();
            pTarget->Due = NextVSync(Now, Period);
            ExSetTimer(pTarget->pTimer, Now - pTarget->Due, 0, NULL);
        }
        else
        {
            ExCancelTimer(pTarget->pTimer, NULL);
        }
        DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s target %u VSync %s\n", __FUNCTION__, TargetId, Run ? "on" : "off"));
    }
    if (!AnyRunning)
    {
        ULONG Unreported = (ULONG)InterlockedExchange(&m_Unreported, 0);
        if (Unreported != 0)
        {
            DbgPrint(TRACE_LEVEL_INFORMATION,
                     ("<--> %s VSync stopped after %u unreported\n", __FUNCTION__, Unreported));
        }
    }
}

// The scan line of a target, from the time since the last VSync of its grid, which goes on while the timer is stopped.
// A VSync starts the vertical blank, as a retrace raises it on hardware; the lines are scanned out over the rest of the
// period. A target without a path counts VIOGPU_NOMINAL_LINES at VIOGPU_REFRESH_RATE, so that its scan line still runs
// through a frame. VioGpuDod::GetScanLine checks the target against the scanouts the driver presents.
NTSTATUS VioGpuVSync::GetScanLine(_Inout_ DXGKARG_GETSCANLINE *pGetScanLine)
{
    PAGED_CODE();

    if (pGetScanLine->VidPnTargetId >= MAX_CHILDREN)
    {
        return STATUS_INVALID_PARAMETER;
    }
    Target *pTarget = &m_Targets[pGetScanLine->VidPnTargetId];
    LONG64 Lines = InterlockedCompareExchange(&pTarget->Lines, 0, 0);
    LONG64 Period = InterlockedCompareExchange64(&pTarget->Period, 0, 0);
    if (Lines <= 0 || Period <= 0)
    {
        Lines = VIOGPU_NOMINAL_LINES;
        Period = RefreshPeriod(VIOGPU_REFRESH_RATE);
    }
    LONG64 Blank = VIOGPU_VSYNC_BLANK(Period);
    LONG64 Phase = InterruptTime() % Period;
    pGetScanLine->InVerticalBlank = Phase < Blank;
    pGetScanLine->ScanLine = Phase < Blank ? 0 : (UINT)(Lines * (Phase - Blank) / (Period - Blank));
    return STATUS_SUCCESS;
}
PAGED_CODE_SEG_END

// Non-paged from here: Tick runs at DISPATCH_LEVEL, Notify at the device's interrupt level.
//
// A target's timer callback. dxgkrnl takes DxgkCbNotifyInterrupt at the device's interrupt level only, from the message
// it was told about: the VSync is reported under that message's interrupt lock, as the ISR would. VSyncs that cannot be
// reported are counted: the first is logged, and the count when one is reported again or the timers stop.
//
// The timer is set for one VSync at a time, on the target's grid (NextVSync), and fires up to about a millisecond late;
// the next is the first of the grid at least half a period away, so two never come closer than that. A periodic timer,
// measured, ran at 59 Hz of 60, as if each period counted from when it fired. VSyncs the callback is too late for are
// skipped, as on a display; a run of them a second long is logged.
VOID VioGpuVSync::Tick(_In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    Target *pTarget = reinterpret_cast<Target *>(Context);
    VioGpuVSync *pThis = pTarget->pVSync;
    PDXGKRNL_INTERFACE pDxgkInterface = pThis->m_pAdapter->GetDxgkInterface();
    BOOLEAN Ret = FALSE;

    if (!pTarget->Running)
    {
        return;
    }
    // A commit that changed the target's rate since the timer was set: the next VSync is on the new grid.
    LONG64 Period = pTarget->Period;
    if (Period == 0)
    {
        Period = RefreshPeriod(VIOGPU_REFRESH_RATE);
    }
    LONG64 Now = InterruptTime();
    LONG64 Late = Now - pTarget->Due;
    if (Late >= VIOGPU_VSYNC_STALL)
    {
        DbgPrint(TRACE_LEVEL_WARNING,
                 ("<--> %s target %u VSync %I64d ms late, %I64d skipped\n",
                  __FUNCTION__,
                  pTarget->TargetId,
                  Late / 10000,
                  Late / Period));
    }
    pTarget->Due = NextVSync(Now + Period / 2, Period);
    ExSetTimer(Timer, Now - pTarget->Due, 0, NULL);

    NTSTATUS Status = pDxgkInterface->DxgkCbSynchronizeExecution(pDxgkInterface->DeviceHandle,
                                                                 Notify,
                                                                 pTarget,
                                                                 pThis->m_pAdapter->GetNotifyMessage(),
                                                                 &Ret);
    // Notify reports nothing while the adapter's interrupts are off: a device reset that left the timer running. A
    // callback the stop came too late for may find the target without a path, which is no failure.
    if (!NT_SUCCESS(Status) || (!Ret && pTarget->Running && !pThis->m_pAdapter->AreInterruptsOn()))
    {
        if (InterlockedIncrement(&pThis->m_Unreported) == 1)
        {
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("<--> %s target %u VSync not reported (0x%x, %d)\n",
                      __FUNCTION__,
                      pTarget->TargetId,
                      Status,
                      Ret));
        }
    }
    else if (pThis->m_Unreported != 0)
    {
        ULONG Unreported = (ULONG)InterlockedExchange(&pThis->m_Unreported, 0);
        DbgPrint(TRACE_LEVEL_INFORMATION,
                 ("<--> %s VSync reported again after %u unreported\n", __FUNCTION__, Unreported));
    }
}

// Under the interrupt lock. While the adapter's interrupts are off its device is closed and its ISR silent, and no
// VSync is reported either.
BOOLEAN VioGpuVSync::Notify(_In_opt_ PVOID Context)
{
    Target *pTarget = reinterpret_cast<Target *>(Context);
    VioGpuAdapter *pAdapter = pTarget->pVSync->m_pAdapter;
    if (!pAdapter->AreInterruptsOn() || pTarget->Lines == 0)
    {
        return FALSE;
    }

    PDXGKRNL_INTERFACE pDxgkInterface = pAdapter->GetDxgkInterface();
    DXGKARGCB_NOTIFY_INTERRUPT_DATA NotifyInterrupt = {};
    NotifyInterrupt.InterruptType = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
    NotifyInterrupt.DisplayOnlyVsync.VidPnTargetId = pTarget->TargetId;
    pDxgkInterface->DxgkCbNotifyInterrupt(pDxgkInterface->DeviceHandle, &NotifyInterrupt);
    // DxgkCbNotifyDpc from the DPC completes the notification (VioGpuDod::DpcRoutine).
    pDxgkInterface->DxgkCbQueueDpc(pDxgkInterface->DeviceHandle);
    return TRUE;
}
