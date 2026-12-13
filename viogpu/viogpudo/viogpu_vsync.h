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

#pragma once

#include "viogpu_component.h"
#include "viogpu_display.h"

class VioGpuAdapter;

// The VSync. virtio-gpu has no vertical blank, and a display-only driver that does not report VSync must leave its
// modes' refresh rate unspecified: dxgkrnl then makes up VSync itself, at 64 Hz in a QEMU guest (measured). So the
// driver makes one up, at the refresh rate of each target's committed mode (VIOGPU_SOURCE_VIEW.RefreshRate): while
// Windows has VSync enabled and the device is open, each target with a committed path has a timer that reports
// DXGK_INTERRUPT_DISPLAYONLY_VSYNC on it, as the ISR would; GetScanLine derives the scan line from the time since the
// last VSync of the grid the target's timer follows, whether or not it was reported. The modes' signal has no blanking
// (BuildVideoSignalInfo), the scan line has: without one, a caller waiting for the blank would wait forever.
//
// A component: the timers live from Start to Stop, and run only between Open and Close. A listener of the display
// controller: each commit tells it which targets have a path, their lines and their refresh rate.
class VioGpuVSync : public VioGpuComponent, public VioGpuDisplayListener
{
  public:
    VioGpuVSync(void);
    void Init(_In_ VioGpuAdapter *pAdapter)
    {
        m_pAdapter = pAdapter;
    }
    NTSTATUS Start(void) override;
    void Open(void) override;
    void Close(void) override;
    void Stop(void) override;
    void SourceCommitted(UINT SourceId, UINT OldScanoutId, UINT NewScanoutId) override;
    void Control(BOOLEAN Enable);
    NTSTATUS GetScanLine(_Inout_ DXGKARG_GETSCANLINE *pGetScanLine);

  private:
    // One target's VSync.
    struct Target
    {
        VioGpuVSync *pVSync;
        UINT TargetId;
        // Made when the adapter starts its components, for each scanout the driver presents, and deleted when it
        // stops them; NULL for the others.
        PEX_TIMER pTimer;
        // The source whose committed path drives the target, D3DDDI_ID_UNINITIALIZED for none, the height of that
        // source's frame buffer, 0 for none, and its mode's refresh period in 100 ns units of the interrupt time, 0 for
        // none. Tick, Notify and GetScanLine, which may run during a commit, read the lines and the period.
        UINT Source;
        volatile LONG Lines;
        volatile LONG64 Period;
        // The timer runs (Update, Stop). Tick reads it.
        volatile BOOLEAN Running;
        // The VSync the timer is set for (Update, Tick); Tick logs a long delay from it, and nothing else reads it.
        LONG64 Due;
    };

    void Update(void);
    static EXT_CALLBACK Tick;
    static KSYNCHRONIZE_ROUTINE Notify;

    VioGpuAdapter *m_pAdapter;
    // Windows has VSync enabled (Control), the device is open (Open, Close). They change, as the targets' paths do
    // (SourceCommitted) and the timers run (Update, Stop), only in DDIs dxgkrnl serializes: DxgkDdiControlInterrupt and
    // DxgkDdiCommitVidPn are level 2 DDIs, and the device opens and closes in level 3 ones, which run alone.
    BOOLEAN m_Enabled;
    BOOLEAN m_Open;
    // VSyncs Tick could not report since the last one it did, on any target: DxgkCbSynchronizeExecution failed, or the
    // adapter's interrupts were off (Notify).
    volatile LONG m_Unreported;
    Target m_Targets[MAX_CHILDREN];
};
