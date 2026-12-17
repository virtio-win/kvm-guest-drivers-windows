#  Measure-BootTime.ps1
#  Reports Windows boot timing from the event logs. Uses the detailed
#  Diagnostics-Performance data (Event 100) for boots that have it and falls
#  back to events in the System log otherwise (always on Windows Server, and
#  on client before Windows has logged Event 100 for the current boot).
#
#  WindowsReady: on every run the script installs (if missing) a small
#  "At startup" scheduled task named VirtioWinBootTiming. At each boot it
#  records when the user shell started (or, if nobody logs on, the logon
#  screen) in an Application log event (source VirtioWinBootTiming, ID 900),
#  then exits. WindowsReady_ms is the time from kernel start (Kernel-General
#  Event 12) to that moment. It works on client, Server and
#  Server Core, with or without user logon. The first run on a machine cannot
#  measure the boot that already happened. Use -Uninstall to delete the
#  scheduled task and its files.
#
#  Minimum supported OS: Windows 10 / Windows Server 2016 (32-bit and 64-bit)
#  Requires: Administrator privileges, PowerShell 5.1+
#
#  Usage:
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-BootTime.ps1
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-BootTime.ps1 -Count 5
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-BootTime.ps1 -Json
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-BootTime.ps1 -Uninstall

#  Copyright (c) 2026 Red Hat, Inc. and/or its affiliates. All rights reserved.

#  Redistribution and use in source and binary forms, with or without
#  modification, are permitted provided that the following conditions
#  are met:
#  1. Redistributions of source code must retain the above copyright
#     notice, this list of conditions and the following disclaimer.
#  2. Redistributions in binary form must reproduce the above copyright
#     notice, this list of conditions and the following disclaimer in the
#     documentation and/or other materials provided with the distribution.
#  3. Neither the names of the copyright holders nor the names of their contributors
#     may be used to endorse or promote products derived from this software
#     without specific prior written permission.
#  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
#  ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
#  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
#  ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
#  FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
#  DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
#  OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
#  HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
#  LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
#  OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
#  SUCH DAMAGE.

#Requires -RunAsAdministrator

param(
    [ValidateRange(1, 50)]
    [int]$Count = 1,

    [switch]$Json,

    [switch]$Uninstall,

    [switch]$Help
)

if ($Help) {
    Write-Host @"
Measure-BootTime.ps1 - Windows boot time diagnostics

Reports boot timing from the Windows event logs. Detailed boot metrics are
shown for boots that have a Diagnostics-Performance Event ID 100. Otherwise,
the script reports the time from kernel start until the Event Log service
starts. Windows logs Event 100 a while after boot, so right after a boot the
current boot may be reported from the System log; run again later for the
detailed metrics.

WindowsReady_ms is reported on all editions (client, Server, Server Core). It
is the time from kernel start until the user shell (Explorer, or the shell
configured on Server Core) starts. If nobody logs on, the logon screen is used
instead. To record it, the script installs a
scheduled task named VirtioWinBootTiming that runs briefly at each boot and
writes one Application log event. The first run cannot measure the boot that
already happened; reboot and run the script again.

Parameters:
  -Count <int>   Number of recent boots to display (default: 1, max: 50)
  -Json          Output results as JSON (for automation)
  -Uninstall     Deletes the VirtioWinBootTiming scheduled task (and its files)
                 that this script installs to measure WindowsReady
  -Help          Show this help message

Examples:
  .\Measure-BootTime.ps1              # Last boot
  .\Measure-BootTime.ps1 -Count 5     # Last 5 boots
  .\Measure-BootTime.ps1 -Json        # JSON output for scripting
  .\Measure-BootTime.ps1 -Uninstall   # Delete the WindowsReady scheduled task
"@
    exit 0
}

function Get-EventDataMap {
    param($Event)

    [xml]$xml = $Event.ToXml()
    $map = @{}

    foreach ($d in $xml.Event.EventData.Data) {
        if ($d.Name) {
            $map[$d.Name] = $d.'#text'
        }
    }

    return $map
}

function ConvertTo-UtcEventTime {
    param(
        [string]$Value,
        $Fallback
    )

    if (-not [string]::IsNullOrWhiteSpace($Value)) {
        try {
            return ([datetimeoffset]::Parse(
                $Value,
                [Globalization.CultureInfo]::InvariantCulture,
                [Globalization.DateTimeStyles]::AssumeUniversal
            )).UtcDateTime
        } catch {
            # Use the event record timestamp when the payload is malformed.
        }
    }

    if ($null -ne $Fallback) {
        return $Fallback.ToUniversalTime()
    }

    return $null
}

function Format-EventTime {
    # Local time with offset, matching what Event Viewer shows.
    param($Time)

    if ($null -eq $Time) {
        return $null
    }

    return ([datetimeoffset]$Time).ToLocalTime().ToString("o")
}

# ---------------------------------------------------------------------------
# WindowsReady marker (shared with Measure-RebootCycle.ps1)
# ---------------------------------------------------------------------------

$WindowsReadyTaskName = "VirtioWinBootTiming"
$WindowsReadyEventSource = "VirtioWinBootTiming"
$WindowsReadyEventId = 900
$WindowsReadyTimeoutEventId = 901
$WindowsReadyDir = Join-Path $env:ProgramData "VirtioWinBootTiming"
$WindowsReadyWatcherPath = Join-Path $WindowsReadyDir "WindowsReadyWatcher.ps1"

$WindowsReadyWatcherScript = @'
# Installed by the virtio-win Measure-BootTime.ps1 / Measure-RebootCycle.ps1
# scripts. Started at boot by the VirtioWinBootTiming scheduled task.
# Finds when the user shell (or, without logon, the logon screen) started in
# this boot, writes that time to one Application log event, then exits.
# Remove with: Measure-BootTime.ps1 -Uninstall (or Measure-RebootCycle.ps1 -Uninstall)
param(
    [string]$Source = 'VirtioWinBootTiming'
)

# Explorer and whatever Winlogon starts as the user shell
# (cmd.exe / PowerShell / sconfig on Server Core).
$shellNames = @{ 'explorer' = $true }
$winlogonKey = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
$shellCommands = @()
$shellValue = (Get-ItemProperty -Path $winlogonKey -Name Shell -ErrorAction SilentlyContinue).Shell
if ($shellValue) {
    $shellCommands += $shellValue
}
$alternateShells = Get-ItemProperty -Path "$winlogonKey\AlternateShells\AvailableShells" -ErrorAction SilentlyContinue
if ($alternateShells) {
    foreach ($property in $alternateShells.PSObject.Properties) {
        if ($property.Name -notlike 'PS*' -and $property.Value -is [string]) {
            $shellCommands += $property.Value
        }
    }
}
foreach ($command in $shellCommands) {
    if ($command -match '^\s*"([^"]+)"' -or $command -match '^\s*(\S+)') {
        $file = $Matches[1]
        $extension = [IO.Path]::GetExtension($file).ToLowerInvariant()
        if ($extension -eq '.cmd' -or $extension -eq '.bat') {
            $shellNames['cmd'] = $true
        } else {
            $shellNames[[IO.Path]::GetFileNameWithoutExtension($file).ToLowerInvariant()] = $true
        }
    }
}
$logonScreenNames = @{ 'logonui' = $true }

function Get-FirstStartTime {
    # Earliest start time of a matching process in an interactive session.
    param([hashtable]$Names, $Current)

    $first = $Current
    foreach ($process in [System.Diagnostics.Process]::GetProcesses()) {
        if ($process.SessionId -lt 1 -or -not $Names.ContainsKey($process.ProcessName.ToLowerInvariant())) {
            continue
        }
        try {
            $startTime = $process.StartTime.ToUniversalTime()
        } catch {
            continue
        }
        if ($null -eq $first -or $startTime -lt $first) {
            $first = $startTime
        }
    }
    return $first
}

function Format-Time {
    param($Time)
    if ($null -eq $Time) { return '' }
    return $Time.ToString('o')
}

function Write-ReadyEvent {
    param([string]$ReadySource, [datetime]$ReadyTime, $ShellStart, $LogonScreenStart)

    $message = "WindowsReady Source=$ReadySource ReadyTime=$(Format-Time $ReadyTime) " +
        "ShellStartTime=$(Format-Time $ShellStart) LogonScreenStartTime=$(Format-Time $LogonScreenStart)"
    [Diagnostics.EventLog]::WriteEntry($Source, $message, [Diagnostics.EventLogEntryType]::Information, 900)
}

# Process start times come from the kernel, so it does not matter how late
# this watcher starts or how often it polls.
$shellWait = [TimeSpan]::FromMinutes(2)
$timeout = [TimeSpan]::FromMinutes(10)
$elapsed = [Diagnostics.Stopwatch]::StartNew()
$shellStart = $null
$logonScreenStart = $null
$logonScreenSeenAt = $null
while ($true) {
    $shellStart = Get-FirstStartTime -Names $shellNames -Current $shellStart
    $logonScreenStart = Get-FirstStartTime -Names $logonScreenNames -Current $logonScreenStart

    if ($null -ne $shellStart) {
        Write-ReadyEvent -ReadySource 'Shell' -ReadyTime $shellStart `
            -ShellStart $shellStart -LogonScreenStart $logonScreenStart
        exit 0
    }

    if ($null -ne $logonScreenStart) {
        if ($null -eq $logonScreenSeenAt) {
            $logonScreenSeenAt = $elapsed.Elapsed
        }
        # Autologon starts the shell within seconds of the logon screen. If no
        # shell appears, nobody is logging on: use the logon screen.
        if ($elapsed.Elapsed - $logonScreenSeenAt -ge $shellWait) {
            Write-ReadyEvent -ReadySource 'LogonScreen' -ReadyTime $logonScreenStart `
                -ShellStart $null -LogonScreenStart $logonScreenStart
            exit 0
        }
    }

    if ($elapsed.Elapsed -ge $timeout) {
        [Diagnostics.EventLog]::WriteEntry(
            $Source,
            'WindowsReady timeout: no logon screen or user shell found',
            [Diagnostics.EventLogEntryType]::Warning,
            901)
        exit 1
    }

    Start-Sleep -Seconds 1
}
'@

function Install-WindowsReadyMarker {
    # Returns $true when the scheduled task was created by this call.

    if (-not (Test-Path -LiteralPath $WindowsReadyDir)) {
        $null = New-Item -ItemType Directory -Path $WindowsReadyDir -Force
    }

    # The task runs the watcher as SYSTEM: only SYSTEM and Administrators may
    # modify it.
    $null = icacls.exe $WindowsReadyDir /setowner "*S-1-5-32-544" 2>&1
    $null = icacls.exe $WindowsReadyDir /inheritance:r `
        /grant:r "*S-1-5-18:(OI)(CI)F" "*S-1-5-32-544:(OI)(CI)F" "*S-1-5-32-545:(OI)(CI)RX" 2>&1

    $currentWatcher = $null
    if (Test-Path -LiteralPath $WindowsReadyWatcherPath) {
        $currentWatcher = [IO.File]::ReadAllText($WindowsReadyWatcherPath)
    }
    if ($currentWatcher -ne $WindowsReadyWatcherScript) {
        [IO.File]::WriteAllText($WindowsReadyWatcherPath, $WindowsReadyWatcherScript)
    }

    if (-not [Diagnostics.EventLog]::SourceExists($WindowsReadyEventSource)) {
        [Diagnostics.EventLog]::CreateEventSource($WindowsReadyEventSource, "Application")
    }

    $powershell = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    $arguments = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden ' +
        ('-File "{0}"' -f $WindowsReadyWatcherPath)

    $existingTask = Get-ScheduledTask -TaskName $WindowsReadyTaskName -ErrorAction SilentlyContinue
    if ($existingTask -and $existingTask.Actions.Count -eq 1 -and
        $existingTask.Actions[0].Execute -eq $powershell -and
        $existingTask.Actions[0].Arguments -eq $arguments) {
        return $false
    }

    $action = New-ScheduledTaskAction -Execute $powershell -Argument $arguments
    $trigger = New-ScheduledTaskTrigger -AtStartup
    $principal = New-ScheduledTaskPrincipal -UserId "SYSTEM" -LogonType ServiceAccount -RunLevel Highest
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
        -ExecutionTimeLimit (New-TimeSpan -Minutes 15) -MultipleInstances IgnoreNew -Priority 4
    $null = Register-ScheduledTask -TaskName $WindowsReadyTaskName -Action $action -Trigger $trigger `
        -Principal $principal -Settings $settings -Force -ErrorAction Stop `
        -Description "virtio-win boot timing: writes a WindowsReady event at boot. Remove with Measure-BootTime.ps1 -Uninstall or Measure-RebootCycle.ps1 -Uninstall."

    # An updated task from an older version of this script still measured
    # this boot; only a brand new task means nothing was recorded.
    return ($null -eq $existingTask)
}

function Uninstall-WindowsReadyMarker {
    if (Get-ScheduledTask -TaskName $WindowsReadyTaskName -ErrorAction SilentlyContinue) {
        Stop-ScheduledTask -TaskName $WindowsReadyTaskName -ErrorAction SilentlyContinue
        Unregister-ScheduledTask -TaskName $WindowsReadyTaskName -Confirm:$false -ErrorAction Stop
    }
    if (Test-Path -LiteralPath $WindowsReadyDir) {
        Remove-Item -LiteralPath $WindowsReadyDir -Recurse -Force -ErrorAction Stop
    }
}

function Get-WindowsReadyEvent {
    param([datetime]$Since)

    return @(Get-WinEvent -FilterHashtable @{
        LogName      = "Application"
        ProviderName = $WindowsReadyEventSource
        Id           = @($WindowsReadyEventId, $WindowsReadyTimeoutEventId)
        StartTime    = $Since
    } -ErrorAction SilentlyContinue)
}

function Get-WindowsReadyResult {
    # Finds the marker written during the boot [KernelStartUtc, NextKernelStartUtc).
    param(
        $Events,
        [datetime]$KernelStartUtc,
        $NextKernelStartUtc
    )

    $result = [ordered]@{
        WindowsReadyTime = $null
        WindowsReady_ms  = $null
    }

    $marker = @($Events) |
        Where-Object { $null -ne $_ -and $_.Id -eq $WindowsReadyEventId } |
        Where-Object {
            $markerTime = $_.TimeCreated.ToUniversalTime()
            $markerTime -ge $KernelStartUtc -and
            (-not $NextKernelStartUtc -or $markerTime -lt $NextKernelStartUtc)
        } |
        Sort-Object TimeCreated |
        Select-Object -First 1

    if (-not $marker) {
        return $result
    }

    $message = [string]$marker.Properties[0].Value
    if ($message -match "ReadyTime=(\S+)") {
        $readyTime = ConvertTo-UtcEventTime $Matches[1] $null
        if ($readyTime -and $readyTime -ge $KernelStartUtc) {
            $result.WindowsReadyTime = Format-EventTime $readyTime
            $result.WindowsReady_ms = [long][math]::Round(($readyTime - $KernelStartUtc).TotalMilliseconds)
        }
    }

    return $result
}

function Get-CurrentBootWindowsReady {
    # Like Get-WindowsReadyResult for the running boot, but first waits (up to
    # WaitSeconds) for a watcher that is still running.
    param(
        [datetime]$KernelStartUtc,
        [int]$WaitSeconds = 180
    )

    $watch = [Diagnostics.Stopwatch]::StartNew()
    $task = Get-ScheduledTask -TaskName $WindowsReadyTaskName -ErrorAction SilentlyContinue
    while ($task -and $task.State -eq "Running" -and $watch.Elapsed.TotalSeconds -lt $WaitSeconds) {
        Start-Sleep -Seconds 1
        $task = Get-ScheduledTask -TaskName $WindowsReadyTaskName -ErrorAction SilentlyContinue
    }

    return Get-WindowsReadyResult -Events (Get-WindowsReadyEvent -Since $KernelStartUtc.ToLocalTime()) `
        -KernelStartUtc $KernelStartUtc -NextKernelStartUtc $null
}

$WindowsReadyFirstRunNote = "WindowsReady: the VirtioWinBootTiming scheduled task was installed by this run. " +
    "Reboot and run the script again to measure WindowsReady."

# ---------------------------------------------------------------------------

if ($Uninstall) {
    try {
        Uninstall-WindowsReadyMarker
    } catch {
        Write-Output "FAIL: could not fully remove the WindowsReady scheduled task and its files: $($_.Exception.Message)"
        exit 1
    }
    Write-Output "PASS: WindowsReady scheduled task removed"
    exit 0
}

$markerNewlyInstalled = $false
try {
    $markerNewlyInstalled = Install-WindowsReadyMarker
} catch {
    Write-Warning "Could not install the WindowsReady scheduled task: $($_.Exception.Message)"
}

$DiagLog = "Microsoft-Windows-Diagnostics-Performance/Operational"
$SystemLog = "System"

$diagLogEnabled = $false
try {
    $logConfig = Get-WinEvent -ListLog $DiagLog -ErrorAction Stop
    $diagLogEnabled = $logConfig.IsEnabled
} catch {
    # This channel is not present on Windows Server. Use the System log below.
}

$bootEvents = @()
if ($diagLogEnabled) {
    $bootEvents = @(Get-WinEvent -FilterHashtable @{
        LogName = $DiagLog
        Id      = 100
    } -MaxEvents $Count -ErrorAction SilentlyContinue)
}

# Kernel start of every recent boot, newest first.
$kernelStartEvents = @(Get-WinEvent -FilterHashtable @{
    LogName      = $SystemLog
    ProviderName = "Microsoft-Windows-Kernel-General"
    Id           = 12
} -MaxEvents $Count -ErrorAction SilentlyContinue)

if ($kernelStartEvents.Count -eq 0) {
    Write-Warning "No kernel start events (System log, Kernel-General Event ID 12) found."
    exit 0
}

$kernelStarts = @(foreach ($kernelStart in $kernelStartEvents) {
    $kernelStartData = Get-EventDataMap $kernelStart
    ConvertTo-UtcEventTime -Value $kernelStartData["StartTime"] -Fallback $kernelStart.TimeCreated
})

$windowsReadyEvents = Get-WindowsReadyEvent `
    -Since ($kernelStartEvents[$kernelStartEvents.Count - 1].TimeCreated.AddMinutes(-1))

function Get-BootWindowsReady {
    param([int]$KernelIndex)

    $kernelStartUtc = $kernelStarts[$KernelIndex]
    if ($KernelIndex -eq 0) {
        return Get-CurrentBootWindowsReady -KernelStartUtc $kernelStartUtc
    }

    return Get-WindowsReadyResult -Events $windowsReadyEvents -KernelStartUtc $kernelStartUtc `
        -NextKernelStartUtc $kernelStarts[$KernelIndex - 1]
}

$serviceStartEvents = @(Get-WinEvent -FilterHashtable @{
    LogName      = $SystemLog
    ProviderName = "EventLog"
    Id           = 6005
} -MaxEvents ([math]::Max($Count * 4, 50)) -ErrorAction SilentlyContinue)

# One row per boot, newest first. Event 100 is logged a while after boot (and
# not for every boot), so a boot without its own Event 100 is reported from
# the System log instead of showing an older boot's Event 100.
$bootCount = [math]::Min($Count, $kernelStarts.Count)
$results = @(for ($i = 0; $i -lt $bootCount; $i++) {
    $kernelStartTime = $kernelStarts[$i]
    $nextKernelStartTime = $null
    if ($i -gt 0) {
        $nextKernelStartTime = $kernelStarts[$i - 1]
    }

    $diagEvent = $null
    $eventData = $null
    foreach ($event in $bootEvents) {
        $candidateData = Get-EventDataMap $event
        $diagBootEnd = ConvertTo-UtcEventTime $candidateData["BootEndTime"] $event.TimeCreated
        if ($diagBootEnd -ge $kernelStartTime -and
            (-not $nextKernelStartTime -or $diagBootEnd -lt $nextKernelStartTime)) {
            $diagEvent = $event
            $eventData = $candidateData
            break
        }
    }

    $windowsReady = Get-BootWindowsReady $i

    if ($diagEvent) {
        [PSCustomObject]@{
            MeasurementSource                 = "DiagnosticsPerformance"
            MeasurementScope                  = "WindowsBootPerformance"
            BootEventTime                     = Format-EventTime $diagEvent.TimeCreated
            KernelStartTime                   = Format-EventTime $kernelStartTime
            DiagBootStartTime                 = Format-EventTime (ConvertTo-UtcEventTime $eventData["BootStartTime"] $null)
            EventLogReadyTime                 = $null
            BootTime_ms                       = [int]$eventData["BootTime"]
            MainPathBootTime_ms               = [int]$eventData["MainPathBootTime"]
            BootPostBootTime_ms               = [int]$eventData["BootPostBootTime"]
            KernelStartToEventLogReady_ms     = $null
            WindowsReadyTime                  = $windowsReady.WindowsReadyTime
            WindowsReady_ms                   = $windowsReady.WindowsReady_ms
            SystemBootInstance                = [int]$eventData["SystemBootInstance"]
            IsDegradation                     = $eventData["BootIsDegradation"]
        }
        continue
    }

    $eventLogReady = $serviceStartEvents |
        Where-Object {
            $readyTime = $_.TimeCreated.ToUniversalTime()
            $readyTime -ge $kernelStartTime -and
            (-not $nextKernelStartTime -or $readyTime -lt $nextKernelStartTime)
        } |
        Sort-Object TimeCreated |
        Select-Object -First 1

    $startupDuration = $null
    $eventLogReadyTime = $null
    if ($eventLogReady) {
        $startupDuration = [long][math]::Round(
            ($eventLogReady.TimeCreated.ToUniversalTime() - $kernelStartTime).TotalMilliseconds
        )
        $eventLogReadyTime = Format-EventTime $eventLogReady.TimeCreated
    }

    $measurementScope = "KernelStartToEventLogReady"
    if ($null -ne $windowsReady.WindowsReady_ms) {
        $measurementScope = "KernelStartToWindowsReady"
    }

    [PSCustomObject]@{
        MeasurementSource                 = "SystemEventLog"
        MeasurementScope                  = $measurementScope
        BootEventTime                     = Format-EventTime $kernelStartTime
        KernelStartTime                   = Format-EventTime $kernelStartTime
        DiagBootStartTime                 = $null
        EventLogReadyTime                 = $eventLogReadyTime
        BootTime_ms                       = $null
        MainPathBootTime_ms               = $null
        BootPostBootTime_ms               = $null
        KernelStartToEventLogReady_ms     = $startupDuration
        WindowsReadyTime                  = $windowsReady.WindowsReadyTime
        WindowsReady_ms                   = $windowsReady.WindowsReady_ms
        SystemBootInstance                = $null
        IsDegradation                     = $null
    }
})

if ($Json) {
    ConvertTo-Json -InputObject $results -Depth 3
} else {
    $results | Format-List
    if ($markerNewlyInstalled) {
        Write-Host $WindowsReadyFirstRunNote
    }
}
