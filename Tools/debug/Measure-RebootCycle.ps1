#  Measure-RebootCycle.ps1
#  Reports the timing of the most recent Windows reboot cycle by reading
#  shutdown and boot events from the event logs. Uses detailed
#  Diagnostics-Performance data when available and falls back to the System
#  log on Windows Server. Optionally triggers a reboot so you can measure a
#  fresh cycle.
#
#  WindowsReady: on every run the script installs (if missing) a small
#  "At startup" scheduled task named VirtioWinBootTiming. At each boot it
#  records when the user shell started (or, if nobody logs on, the logon
#  screen) in an Application log event (source VirtioWinBootTiming, ID 900),
#  then exits. Boot.WindowsReady_ms is the time from kernel start (Kernel-General
#  Event 12) to that moment. It works on client, Server and
#  Server Core, with or without user logon. -Reboot installs the task before
#  restarting. Use -Uninstall to delete the scheduled task and its files.
#
#  Minimum supported OS: Windows 10 / Windows Server 2016 (32-bit and 64-bit)
#  Requires: Administrator privileges, PowerShell 5.1+
#
#  Usage:
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-RebootCycle.ps1
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-RebootCycle.ps1 -Json
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-RebootCycle.ps1 -Reboot
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-RebootCycle.ps1 -Reboot -Force
#    powershell.exe -ExecutionPolicy Bypass -File .\Measure-RebootCycle.ps1 -Uninstall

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
    [switch]$Reboot,
    [switch]$Force,
    [switch]$Json,
    [switch]$Uninstall,
    [switch]$Help
)

$DiagLog = "Microsoft-Windows-Diagnostics-Performance/Operational"
$SystemLog = "System"
$RebootComment = "virtio-win reboot timing measurement"

if ($Help) {
    Write-Host @"
Measure-RebootCycle.ps1 - Reboot cycle timing for Windows VMs

Reports shutdown and boot timing from the most recent reboot cycle. On systems
without the Diagnostics-Performance log, timing is derived from standard System
log events and ends when the Event Log service starts.

Boot.WindowsReady_ms is reported on all editions (client, Server, Server
Core). It is the time from kernel start until the user shell (Explorer, or the
shell configured on Server Core) starts. If nobody logs on, the logon screen
is used instead. To record it, the script
installs a scheduled task named VirtioWinBootTiming that runs briefly at each
boot and writes one Application log event. -Reboot installs it before
restarting, so the next report includes WindowsReady.

Parameters:
  (none)         Show the last reboot cycle report
  -Json          Output as JSON
  -Reboot        Trigger a reboot (run the script again after boot to see results)
  -Reboot -Force Skip the confirmation prompt before rebooting
  -Uninstall     Deletes the VirtioWinBootTiming scheduled task (and its files)
                 that this script installs to measure WindowsReady
  -Help          Show this help message

Examples:
  .\Measure-RebootCycle.ps1              # Report last reboot timing
  .\Measure-RebootCycle.ps1 -Reboot      # Reboot, then run again to see timing
  .\Measure-RebootCycle.ps1 -Json        # JSON output for automation
  .\Measure-RebootCycle.ps1 -Uninstall   # Delete the WindowsReady scheduled task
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

if ($Reboot) {
    if (-not $Force) {
        $answer = Read-Host "This will REBOOT the machine immediately. Continue? (y/N)"
        if ($answer -ne 'y' -and $answer -ne 'Y') {
            Write-Host "Cancelled."
            exit 0
        }
    }

    if (-not (Get-ScheduledTask -TaskName $WindowsReadyTaskName -ErrorAction SilentlyContinue)) {
        Write-Warning "The WindowsReady scheduled task is not installed; WindowsReady will not be measured."
    }
    Write-Host "Rebooting now... Run this script again after boot to see the report."
    shutdown.exe /r /t 0 /c $RebootComment
    exit
}

$diagLogEnabled = $false
try {
    $logConfig = Get-WinEvent -ListLog $DiagLog -ErrorAction Stop
    $diagLogEnabled = $logConfig.IsEnabled
} catch {
    # This channel is not present on Windows Server. Use the System log below.
}

$diagBootEvents = @()
if ($diagLogEnabled) {
    $diagBootEvents = @(Get-WinEvent -FilterHashtable @{
        LogName = $DiagLog
        Id      = 100
    } -MaxEvents 2 -ErrorAction SilentlyContinue)
}

$kernelStartEvents = @(Get-WinEvent -FilterHashtable @{
    LogName      = $SystemLog
    ProviderName = "Microsoft-Windows-Kernel-General"
    Id           = 12
} -MaxEvents 2 -ErrorAction SilentlyContinue)

if ($kernelStartEvents.Count -eq 0) {
    Write-Warning "No kernel start events (System log, Kernel-General Event ID 12) found."
    exit 1
}

$latestKernelEvent = $kernelStartEvents[0]
$latestKernelData = Get-EventDataMap $latestKernelEvent
$latestKernelStart = ConvertTo-UtcEventTime `
    -Value $latestKernelData["StartTime"] -Fallback $latestKernelEvent.TimeCreated
$previousKernelStart = $null
if ($kernelStartEvents.Count -gt 1) {
    $previousKernelData = Get-EventDataMap $kernelStartEvents[1]
    $previousKernelStart = ConvertTo-UtcEventTime `
        -Value $previousKernelData["StartTime"] -Fallback $kernelStartEvents[1].TimeCreated
}

$windowsReady = Get-CurrentBootWindowsReady -KernelStartUtc $latestKernelStart

$matchingDiagEvent = $null
$matchingDiagData = $null
$matchingDiagEndTime = $null
foreach ($event in $diagBootEvents) {
    $eventData = Get-EventDataMap $event
    $eventEndTime = ConvertTo-UtcEventTime $eventData["BootEndTime"] $null
    if ($eventEndTime -and $eventEndTime -ge $latestKernelStart) {
        $matchingDiagEvent = $event
        $matchingDiagData = $eventData
        $matchingDiagEndTime = $eventEndTime
        break
    }
}

$measurementSource = $null
$measurementScope = $null
$bootEvent = $null
$bootData = $null
$bootTime = $null
$bootCompletionTime = $null
$previousBootTime = $null
$eventLogReady = $null
$shutdownEvent = $null
$shutdownData = $null
$kernelShutdownEvent = $null
$rebootEvent = $null
$rebootType = $null

if ($matchingDiagEvent) {
    $measurementSource = "DiagnosticsPerformance"
    $measurementScope = "WindowsBootPerformance"
    $bootEvent = $matchingDiagEvent
    $bootData = $matchingDiagData
    $bootTime = $bootEvent.TimeCreated
    $bootCompletionTime = $matchingDiagEndTime
    $previousBootTime = $previousKernelStart

    $shutdownEvent = Get-WinEvent -FilterHashtable @{
        LogName = $DiagLog
        Id      = 200
    } -MaxEvents 1 -ErrorAction SilentlyContinue

    if ($shutdownEvent) {
        $shutdownData = Get-EventDataMap $shutdownEvent
        $shutdownEndTime = ConvertTo-UtcEventTime `
            -Value $shutdownData["ShutdownEndTime"] `
            -Fallback $shutdownEvent.TimeCreated
        if (($previousBootTime -and $shutdownEndTime -lt $previousBootTime) -or
            $shutdownEndTime -gt $latestKernelStart) {
            $shutdownEvent = $null
            $shutdownData = $null
        }
    }
} else {
    $measurementSource = "SystemEventLog"
    $measurementScope = "KernelStartToEventLogReady"
    $bootEvent = $latestKernelEvent
    $bootTime = $latestKernelStart
    $previousBootTime = $previousKernelStart

    $eventLogReady = Get-WinEvent -FilterHashtable @{
        LogName      = $SystemLog
        ProviderName = "EventLog"
        Id           = 6005
    } -MaxEvents 50 -ErrorAction SilentlyContinue |
        Where-Object { $_.TimeCreated.ToUniversalTime() -ge $bootTime } |
        Sort-Object TimeCreated |
        Select-Object -First 1

    if ($eventLogReady) {
        $bootCompletionTime = $eventLogReady.TimeCreated.ToUniversalTime()
    }
}

$cycleFilter = @{
    LogName      = $SystemLog
    ProviderName = "User32"
    Id           = 1074
    EndTime      = $latestKernelEvent.TimeCreated
}
if ($kernelStartEvents.Count -gt 1) {
    $cycleFilter["StartTime"] = $kernelStartEvents[1].TimeCreated
}
$rebootEvent = Get-WinEvent -FilterHashtable $cycleFilter -MaxEvents 1 -ErrorAction SilentlyContinue

if ($rebootEvent) {
    $rebootData = Get-EventDataMap $rebootEvent
    $rebootType = $rebootData["param5"]
    $isRestart = [string]::Equals(
        $rebootType,
        "restart",
        [StringComparison]::OrdinalIgnoreCase
    ) -or [string]::Equals(
        $rebootData["param6"],
        $RebootComment,
        [StringComparison]::Ordinal
    )
    if (-not $isRestart) {
        $rebootEvent = $null
    }
}

if (-not $previousBootTime) {
    # Without the previous boot boundary, the latest event may be from an
    # unrelated cycle and cannot be correlated safely.
    $rebootEvent = $null
}

if ($measurementSource -eq "SystemEventLog") {
    $shutdownFilter = @{
        LogName      = $SystemLog
        ProviderName = "Microsoft-Windows-Kernel-General"
        Id           = 13
        EndTime      = $latestKernelEvent.TimeCreated
    }
    if ($kernelStartEvents.Count -gt 1) {
        $shutdownFilter["StartTime"] = $kernelStartEvents[1].TimeCreated
        $kernelShutdownEvent = Get-WinEvent -FilterHashtable $shutdownFilter `
            -MaxEvents 1 -ErrorAction SilentlyContinue
    }
}

if ($measurementSource -eq "SystemEventLog" -and $null -ne $windowsReady.WindowsReady_ms) {
    $measurementScope = "KernelStartToWindowsReady"
}

$jsonReport = [ordered]@{
    Computer          = $env:COMPUTERNAME
    ReportTime        = (Get-Date).ToString("o")
    MeasurementSource = $measurementSource
    MeasurementScope  = $measurementScope
}

$lines = @()
$lines += "Reboot cycle report"
$lines += "==================="
$lines += ""
$lines += "Computer: $env:COMPUTERNAME"
$lines += "Measurement source: $measurementSource"
$lines += "Measurement scope:  $measurementScope"
$lines += ""

if ($rebootEvent) {
    $lines += "Reboot initiation"
    $lines += "-----------------"
    $lines += "Event 1074 time:  $(Format-EventTime $rebootEvent.TimeCreated)"
    $lines += ""

    $jsonReport["RebootInitiation"] = [ordered]@{
        EventTime = Format-EventTime $rebootEvent.TimeCreated
        Type      = $rebootType
    }
} else {
    $lines += "Reboot initiation"
    $lines += "-----------------"
    if ($rebootType) {
        $lines += "The correlated Event 1074 could not be verified as a restart."
        $lines += "Reported shutdown type: $rebootType"
    } else {
        $lines += "Event 1074 not found."
    }
    $lines += ""

    $jsonReport["RebootInitiation"] = $null
}

if ($measurementSource -eq "DiagnosticsPerformance" -and $shutdownEvent) {
    $lines += "Shutdown / restart phase"
    $lines += "------------------------"
    $lines += "Event 200 time:                 $(Format-EventTime $shutdownEvent.TimeCreated)"
    $lines += "ShutdownTime_ms:                $($shutdownData["ShutdownTime"])"
    $lines += "ShutdownUserSessionTime_ms:     $($shutdownData["ShutdownUserSessionTime"])"
    $lines += "ShutdownSystemSessionsTime_ms:  $($shutdownData["ShutdownSystemSessionsTime"])"
    $lines += ""

    $jsonReport["Shutdown"] = [ordered]@{
        EventTime                     = Format-EventTime $shutdownEvent.TimeCreated
        ShutdownTime_ms               = [int]$shutdownData["ShutdownTime"]
        ShutdownUserSessionTime_ms    = [int]$shutdownData["ShutdownUserSessionTime"]
        ShutdownSystemSessionsTime_ms = [int]$shutdownData["ShutdownSystemSessionsTime"]
    }
} elseif ($measurementSource -eq "SystemEventLog" -and $kernelShutdownEvent) {
    $initiationToKernelShutdown = $null
    if ($rebootEvent) {
        $initiationToKernelShutdown = [long][math]::Round(
            ($kernelShutdownEvent.TimeCreated.ToUniversalTime() -
                $rebootEvent.TimeCreated.ToUniversalTime()).TotalMilliseconds
        )
    }

    $lines += "Shutdown / restart phase"
    $lines += "------------------------"
    $lines += "Kernel-General Event 13 time:       $(Format-EventTime $kernelShutdownEvent.TimeCreated)"
    $lines += "InitiationToKernelShutdown_ms:      $initiationToKernelShutdown"
    $lines += ""

    $jsonReport["Shutdown"] = [ordered]@{
        EventTime                      = Format-EventTime $kernelShutdownEvent.TimeCreated
        InitiationToKernelShutdown_ms  = $initiationToKernelShutdown
        ShutdownTime_ms                = $null
        ShutdownUserSessionTime_ms     = $null
        ShutdownSystemSessionsTime_ms  = $null
    }
} else {
    $lines += "Shutdown / restart phase"
    $lines += "------------------------"
    $lines += "A correlated shutdown timing event was not found."
    $lines += ""

    $jsonReport["Shutdown"] = $null
}

if ($measurementSource -eq "DiagnosticsPerformance") {
    $lines += "Boot phase"
    $lines += "----------"
    $diagBootStart = ConvertTo-UtcEventTime $bootData["BootStartTime"] $null

    $lines += "Event 100 time:        $(Format-EventTime $bootTime)"
    $lines += "Kernel start (Ev 12):  $(Format-EventTime $latestKernelStart)"
    $lines += "BootStartTime (Ev 100): $(Format-EventTime $diagBootStart)"
    $lines += "BootTime_ms:           $($bootData["BootTime"])"
    $lines += "MainPathBootTime_ms:   $($bootData["MainPathBootTime"])"
    $lines += "BootPostBootTime_ms:   $($bootData["BootPostBootTime"])"
    $lines += "WindowsReady time:     $($windowsReady.WindowsReadyTime)"
    $lines += "WindowsReady_ms:       $($windowsReady.WindowsReady_ms)"
    $lines += "SystemBootInstance:    $($bootData["SystemBootInstance"])"
    $lines += "BootIsDegradation:     $($bootData["BootIsDegradation"])"
    $lines += ""

    $jsonReport["Boot"] = [ordered]@{
        EventTime                       = Format-EventTime $bootTime
        KernelStartTime                 = Format-EventTime $latestKernelStart
        DiagBootStartTime               = Format-EventTime $diagBootStart
        BootEndTime                     = Format-EventTime $bootCompletionTime
        BootTime_ms                     = [int]$bootData["BootTime"]
        MainPathBootTime_ms             = [int]$bootData["MainPathBootTime"]
        BootPostBootTime_ms             = [int]$bootData["BootPostBootTime"]
        KernelStartToEventLogReady_ms   = $null
        WindowsReadyTime                = $windowsReady.WindowsReadyTime
        WindowsReady_ms                 = $windowsReady.WindowsReady_ms
        SystemBootInstance              = [int]$bootData["SystemBootInstance"]
        BootIsDegradation               = $bootData["BootIsDegradation"]
    }
} else {
    $kernelToEventLog = $null
    $eventLogReadyTime = $null
    if ($eventLogReady) {
        $eventLogReadyUtc = $eventLogReady.TimeCreated.ToUniversalTime()
        $kernelToEventLog = [long][math]::Round(
            ($eventLogReadyUtc - $bootTime).TotalMilliseconds
        )
        $eventLogReadyTime = Format-EventTime $eventLogReady.TimeCreated
    }

    $lines += "Boot phase"
    $lines += "----------"
    $lines += "Kernel-General Event 12 time:       $(Format-EventTime $bootTime)"
    $lines += "EventLog Event 6005 time:           $eventLogReadyTime"
    $lines += "KernelStartToEventLogReady_ms:      $kernelToEventLog"
    $lines += "WindowsReady time:                  $($windowsReady.WindowsReadyTime)"
    $lines += "WindowsReady_ms:                    $($windowsReady.WindowsReady_ms)"
    $lines += ""

    $jsonReport["Boot"] = [ordered]@{
        EventTime                       = Format-EventTime $bootTime
        KernelStartTime                 = Format-EventTime $latestKernelStart
        DiagBootStartTime               = $null
        EventLogReadyTime               = $eventLogReadyTime
        BootTime_ms                     = $null
        MainPathBootTime_ms             = $null
        BootPostBootTime_ms             = $null
        KernelStartToEventLogReady_ms   = $kernelToEventLog
        WindowsReadyTime                = $windowsReady.WindowsReadyTime
        WindowsReady_ms                 = $windowsReady.WindowsReady_ms
        SystemBootInstance              = $null
        BootIsDegradation               = $null
    }
}

# End the wall-clock cycle at WindowsReady when it was measured, otherwise at
# the end point of the measurement source (Event 100 or Event 6005).
$wallClockEnd = $bootCompletionTime
$wallClockEndpoint = "the measured boot endpoint"
if ($null -ne $windowsReady.WindowsReady_ms) {
    $wallClockEnd = $latestKernelStart.AddMilliseconds($windowsReady.WindowsReady_ms)
    $wallClockEndpoint = "WindowsReady"
}

if ($rebootEvent -and $wallClockEnd) {
    $wallClock = ($wallClockEnd -
        $rebootEvent.TimeCreated.ToUniversalTime()).TotalSeconds
    if ($wallClock -gt 0) {
        $lines += "Wall-clock reboot duration"
        $lines += "--------------------------"
        $lines += "From reboot initiation to $($wallClockEndpoint): $([math]::Round($wallClock, 2)) seconds"
        $lines += ""

        $jsonReport["WallClockReboot_s"] = [math]::Round($wallClock, 2)
    }
}

if ($Json) {
    $jsonReport | ConvertTo-Json -Depth 3
} else {
    $lines -join [Environment]::NewLine
    if ($markerNewlyInstalled) {
        Write-Host $WindowsReadyFirstRunNote
    }
}
