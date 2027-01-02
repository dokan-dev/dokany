<#
.SYNOPSIS
    Runs inside the CI test VM: installs Dokan, checks Driver Verifier, runs one test shard, and enforces the post-shard driver unload leak gate.

.DESCRIPTION
    Expects the C:\ci layout staged by run_vm_tests.sh:
        C:\ci\DokanSetup.exe
        C:\ci\GuestNativeHelpers.cs
        C:\ci\verifier_helpers.ps1
        C:\ci\verifier_config.env (optional; staged when OS_ID is set, else common floor 0x020209bb)
        C:\ci\fstest\dokan_fstest.exe, C:\ci\fstest\baselines\
        C:\ci\driver_test\dokan_driver_test.exe, C:\ci\driver_test\baselines\
        C:\ci\repo\samples\memfs_test.ps1, mirror_test.ps1, fstools\src\fsx\fsx.exe
        C:\ci\repo\scripts\run_ifstest.ps1, ifstest_baseline.ps1, fstest_common.ps1, build_helper.ps1
        C:\ci\repo\tests\ifstest\baselines\*.json
    The samples\ harnesses are the same scripts developers run locally, so CI and local runs stay identical.
    Each shard ends by unloading dokan3.sys via dokanctl.exe /s (retrying ERROR_BUSY / 170 up to 15 s)
    and asserting Pool Tracking (0x00000008), Pool Allocations With No Tag == 0, matching load/unload counts,
    zero live Driver Verifier counters, no lingering Dokan/volume objects in \Device or \GLOBAL??, and clean
    fltmc.exe instances output.

    When invoked over Win32-OpenSSH (Session 0), relaunches itself inside interactive Session 1
    (WinSta0\Default) via a one-shot Scheduled Task so IFSTest multi-process security tests
    (CreateProcessWithLogonW) succeed and do not suffer Session 0 desktop/namespace failures.

    Shards (balanced across Server 2016-2025 and Windows 11 26H2 under Driver Verifier):
        shard1: real NTFS --strict gate, driver_test x64, mirror x64 (driveIpcBatch), mirror x86 (drive)
        shard2: memfs x86, mirror x64 (dirJunction, driveRemovableMntMgr), mirror x86 (netUnc)
        shard3: memfs x64, mirror x64 (drive, driveMntMgr, netUnc)
        driver: driver_test x64 only (for targeted local/manual runs)
        all:    everything above (driveRemovable stays in samples/mirror_test.ps1 for manual runs;
                CI covers DOKAN_OPTION_REMOVABLE via RemovableMediaSuite and driveRemovableMntMgr)
#>
param(
    [ValidateSet('all', 'shard1', 'shard2', 'shard3', 'driver')]
    [string]$Shard = 'all',
    # Crash-capture self-tests: crash or hang the guest after Dokan is loaded under Driver Verifier.
    [switch]$SimulateBugCheck,
    [switch]$SimulateHang,
    # Internal parameters used when relaunched inside interactive Session 1.
    [switch]$InSession1,
    [string]$PidFile = '',
    [string]$ExitFile = ''
)

$ErrorActionPreference = 'Stop'

function Write-AtomicAsciiFile {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$Value
    )
    $tmp = "$Path.tmp"
    [System.IO.File]::WriteAllText($tmp, $Value, [System.Text.Encoding]::ASCII)
    # Use .NET File APIs instead of Move-Item to avoid auto-loading
    # Microsoft.PowerShell.Management during Session 1 startup. .NET Framework
    # 4.x lacks the File.Move overwrite overload, so replace existing targets.
    if ([System.IO.File]::Exists($Path)) {
        # [NullString]::Value passes a true null instead of PowerShell's empty-string coercion.
        [System.IO.File]::Replace($tmp, $Path, [NullString]::Value)
    } else {
        [System.IO.File]::Move($tmp, $Path)
    }
}

function Read-GuestLogChunk {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][ref]$ByteOffset,
        [scriptblock]$Writer = { param([string]$Text) [Console]::Write($Text) }
    )
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return }
    $share = [System.IO.FileShare]([System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete)
    $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, $share)
    try {
        if ($fs.Length -le $ByteOffset.Value) { return }
        $fs.Seek($ByteOffset.Value, [System.IO.SeekOrigin]::Begin) | Out-Null
        $sr = New-Object System.IO.StreamReader($fs)
        $text = $sr.ReadToEnd()
        $ByteOffset.Value = $fs.Position
        if ($text.Length -gt 0) {
            & $Writer $text
        }
    } finally {
        $fs.Close()
    }
}

function Open-GuestSession1Process {
    param(
        [Parameter(Mandatory = $true)][int]$ProcessId,
        [Parameter(Mandatory = $true)][string]$ExpectedProcessName,
        [Parameter(Mandatory = $true)][scriptblock]$GetProcessById
    )
    try {
        $proc = & $GetProcessById $ProcessId
    } catch [System.ArgumentException] {
        return @{ Process = $null; Reason = 'ProcessExited'; ExitCode = $null; Warning = '' }
    }
    if ($null -eq $proc) {
        return @{ Process = $null; Reason = 'ProcessExited'; ExitCode = $null; Warning = '' }
    }

    $attached = $false
    try {
        # Reading HasExited opens and retains the native OS process handle before checking
        # ProcessName, preventing PID reuse while the handle is held.
        if ([bool]$proc.HasExited) {
            $code = try { $proc.ExitCode } catch { $null }
            return @{ Process = $null; Reason = 'ProcessExited'; ExitCode = $code; Warning = '' }
        }
        $procName = try { [string]$proc.ProcessName } catch { '' }
        if ([string]::IsNullOrEmpty($procName) -and [bool]$proc.HasExited) {
            $code = try { $proc.ExitCode } catch { $null }
            return @{ Process = $null; Reason = 'ProcessExited'; ExitCode = $code; Warning = '' }
        }
        if (-not [string]::IsNullOrEmpty($ExpectedProcessName) -and $procName -ine $ExpectedProcessName) {
            return @{
                Process  = $null
                Reason   = 'PidReused'
                ExitCode = $null
                Warning  = "Session 1 PID $ProcessId belongs to '$procName' instead of '$ExpectedProcessName'; treating original process as exited."
            }
        }
        $attached = $true
        return @{ Process = $proc; Reason = 'Attached'; ExitCode = $null; Warning = '' }
    } finally {
        if (-not $attached) {
            try {
                $proc.Dispose()
            } catch {
                Write-Verbose "Ignoring Session 1 process handle dispose error: $($_.Exception.Message)"
            }
        }
    }
}

function Read-GuestSession1PidFile {
    param([Parameter(Mandatory = $true)][string]$PidPath)
    if (-not (Test-Path -LiteralPath $PidPath -PathType Leaf)) {
        return $null
    }
    $rawPid = Get-Content -LiteralPath $PidPath -Raw -ErrorAction SilentlyContinue
    if ($null -ne $rawPid -and $rawPid.Trim() -match '^\d+$') {
        return [int]$rawPid.Trim()
    }
    return $null
}

function Invoke-GuestSession1TaskPoll {
    param(
        [Parameter(Mandatory = $true)][string]$TaskName,
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][int]$RunningStartTimeoutSeconds,
        [Parameter(Mandatory = $true)][scriptblock]$GetTaskState
    )
    try {
        $polled = & $GetTaskState $TaskName
        if ([string]::IsNullOrWhiteSpace($polled)) { return }
        $State.LastState = $polled
        if ($polled -ne 'Running' -or $State.SawRunning) { return }
        $State.SawRunning = $true
        if ($RunningStartTimeoutSeconds -gt $State.EffectiveTimeout) {
            $State.EffectiveTimeout = $RunningStartTimeoutSeconds
            $State.Deadline = $State.StartTime.AddSeconds($RunningStartTimeoutSeconds)
        }
    } catch {
        $State.PollErrors++
        $State.LastError = $_.Exception.Message
        if ($State.PollErrors -eq 1 -or ($State.PollErrors % 5) -eq 0) {
            [Console]::Out.Flush()
            Write-Warning "Transient scheduled task query error #$($State.PollErrors) for '$TaskName': $($State.LastError)"
        }
    }
}

function Format-GuestSession1StartTimeout {
    param(
        [Parameter(Mandatory = $true)][string]$TaskName,
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][scriptblock]$GetTaskInfo
    )
    $taskInfo = try { & $GetTaskInfo $TaskName } catch { $null }
    $lastResult = if ($null -ne $taskInfo -and $null -ne $taskInfo.PSObject.Properties['LastTaskResult']) {
        $taskInfo.LastTaskResult
    } else {
        '<unavailable>'
    }
    $errSuffix = if (-not [string]::IsNullOrEmpty($State.LastError)) { ", LastCimError=$($State.LastError)" } else { '' }
    return "Scheduled task '$TaskName' never started Session 1 within $($State.EffectiveTimeout)s (State=$($State.LastState), LastTaskResult=$lastResult$errSuffix)."
}

function Wait-GuestSession1Startup {
    param(
        [Parameter(Mandatory = $true)][string]$TaskName,
        [Parameter(Mandatory = $true)][string]$LogPath,
        [Parameter(Mandatory = $true)][string]$PidPath,
        [Parameter(Mandatory = $true)][string]$ExitPath,
        [Parameter(Mandatory = $true)][ref]$ByteOffset,
        [Parameter(Mandatory = $true)][int]$StartTimeoutSeconds,
        [Parameter(Mandatory = $true)][int]$RunningStartTimeoutSeconds,
        [Parameter(Mandatory = $true)][int]$PollIntervalMs,
        [Parameter(Mandatory = $true)][int]$TaskPollIntervalMs,
        [Parameter(Mandatory = $true)][scriptblock]$GetTaskState,
        [Parameter(Mandatory = $true)][scriptblock]$GetTaskInfo,
        [Parameter(Mandatory = $true)][scriptblock]$LogWriter
    )
    # Poll Get-ScheduledTask slowly inside try/catch so transient WMI/CIM errors
    # (e.g., 0x80070002) warn and retry instead of aborting.
    $startTime = Get-Date
    $state = @{
        SawRunning       = $false
        LastState        = '<unknown>'
        LastError        = ''
        PollErrors       = 0
        StartTime        = $startTime
        EffectiveTimeout = $StartTimeoutSeconds
        Deadline         = $startTime.AddSeconds($StartTimeoutSeconds)
    }
    $nextTaskPoll = $startTime

    while ($true) {
        Read-GuestLogChunk -Path $LogPath -ByteOffset $ByteOffset -Writer $LogWriter

        $childPid = Read-GuestSession1PidFile -PidPath $PidPath
        if ($null -ne $childPid) {
            return @{ ChildPid = $childPid; ChildExited = $false; ExitReason = ''; TaskPollErrors = $state.PollErrors }
        }
        if (Test-Path -LiteralPath $ExitPath -PathType Leaf) {
            return @{ ChildPid = $null; ChildExited = $true; ExitReason = 'ExitFile'; TaskPollErrors = $state.PollErrors }
        }

        $now = Get-Date
        if ($now -ge $nextTaskPoll) {
            $nextTaskPoll = $now.AddMilliseconds($TaskPollIntervalMs)
            Invoke-GuestSession1TaskPoll -TaskName $TaskName -State $state -RunningStartTimeoutSeconds $RunningStartTimeoutSeconds -GetTaskState $GetTaskState
        }
        if ($state.SawRunning -and $state.LastState -notin @('Running', 'Queued')) {
            return @{ ChildPid = $null; ChildExited = $true; ExitReason = 'TaskExitedBeforePid'; TaskPollErrors = $state.PollErrors }
        }
        if ($now -gt $state.Deadline) {
            throw (Format-GuestSession1StartTimeout -TaskName $TaskName -State $state -GetTaskInfo $GetTaskInfo)
        }
        Start-Sleep -Milliseconds $PollIntervalMs
    }
}

function Wait-GuestSession1Process {
    param(
        [Parameter(Mandatory = $true)]$Process,
        [Parameter(Mandatory = $true)][int]$ChildPid,
        [Parameter(Mandatory = $true)][string]$LogPath,
        [Parameter(Mandatory = $true)][string]$ExitPath,
        [Parameter(Mandatory = $true)][ref]$ByteOffset,
        [Parameter(Mandatory = $true)][int]$ExitGraceSeconds,
        [Parameter(Mandatory = $true)][int]$PollIntervalMs,
        [Parameter(Mandatory = $true)][scriptblock]$LogWriter
    )
    $exitFileSeenAt = $null
    while ($true) {
        Read-GuestLogChunk -Path $LogPath -ByteOffset $ByteOffset -Writer $LogWriter
        $hasExit = Test-Path -LiteralPath $ExitPath -PathType Leaf
        if ($hasExit -and $null -eq $exitFileSeenAt) {
            $exitFileSeenAt = Get-Date
        }
        if ([bool]$Process.HasExited) {
            return @{ ChildExited = $true; ExitReason = 'ProcessExited' }
        }
        if ($hasExit -and ((Get-Date) - $exitFileSeenAt).TotalSeconds -ge $ExitGraceSeconds) {
            [Console]::Out.Flush()
            Write-Warning "Session 1 wrote $ExitPath but PID $ChildPid did not exit within ${ExitGraceSeconds}s; proceeding."
            return @{ ChildExited = $false; ExitReason = 'ExitFileGraceTimeout' }
        }
        Start-Sleep -Milliseconds $PollIntervalMs
    }
}

function Format-GuestSession1ExitCode {
    param(
        [AllowNull()]$ChildProc,
        [AllowNull()]$FallbackExitCode
    )
    $procExitCode = if ($null -ne $ChildProc) {
        try { $ChildProc.ExitCode } catch { $null }
    } else {
        $FallbackExitCode
    }
    if ($null -eq $procExitCode) {
        return '<unknown>'
    }
    $u32 = [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$procExitCode), 0)
    return ("$procExitCode (0x{0:X8})" -f $u32)
}

function Resolve-GuestSession1Exit {
    param(
        [Parameter(Mandatory = $true)][string]$ExitPath,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$ExitReason,
        [AllowNull()]$ChildPid,
        [AllowNull()]$ChildProc,
        [AllowNull()]$ChildProcExitCode
    )
    $hasExit = Test-Path -LiteralPath $ExitPath -PathType Leaf
    if ($hasExit) {
        $reason = if ($ExitReason -eq 'ExitFileGraceTimeout') { $ExitReason } else { 'ExitFile' }
        $rawExit = Get-Content -LiteralPath $ExitPath -Raw -ErrorAction SilentlyContinue
        $code = if ($null -ne $rawExit -and $rawExit.Trim() -match '^-?\d+$') { [int]$rawExit.Trim() } else { 1 }
        return @{ SawExitFile = $true; ExitReason = $reason; ExitCode = $code }
    }
    if ($ExitReason -eq 'ProcessExited') {
        $codeDesc = Format-GuestSession1ExitCode -ChildProc $ChildProc -FallbackExitCode $ChildProcExitCode
        [Console]::Out.Flush()
        Write-Warning "Session 1 process (PID $ChildPid) exited with code $codeDesc without writing $ExitPath."
        return @{ SawExitFile = $false; ExitReason = 'ProcessExitedWithoutExitFile'; ExitCode = 1 }
    }
    return @{ SawExitFile = $false; ExitReason = $ExitReason; ExitCode = 1 }
}

function Close-GuestSession1Process {
    param([AllowNull()]$Process)
    if ($null -eq $Process) { return }
    try {
        $Process.Dispose()
    } catch {
        Write-Verbose "Ignoring Session 1 process handle dispose error: $($_.Exception.Message)"
    }
}

function Wait-GuestSession1Task {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$TaskName,
        [Parameter(Mandatory = $true)][string]$LogPath,
        [Parameter(Mandatory = $true)][string]$PidPath,
        [Parameter(Mandatory = $true)][string]$ExitPath,
        [int]$StartTimeoutSeconds = 60,
        [int]$RunningStartTimeoutSeconds = 0,
        [int]$ExitGraceSeconds = 15,
        [int]$PollIntervalMs = 400,
        [int]$TaskPollIntervalMs = 2000,
        [int]$FinalDrainMs = 200,
        [string]$ExpectedProcessName = 'powershell',
        [scriptblock]$GetTaskState = { param($Name) (Get-ScheduledTask -TaskName $Name).State.ToString() },
        [scriptblock]$GetTaskInfo = { param($Name) Get-ScheduledTaskInfo -TaskName $Name -ErrorAction SilentlyContinue },
        [scriptblock]$GetProcessById = { param($Id) [System.Diagnostics.Process]::GetProcessById($Id) },
        [scriptblock]$LogWriter = { param([string]$Text) [Console]::Write($Text) }
    )

    $offset = [int64]0
    $childProc = $null
    $childProcExitCode = $null
    $resolved = $null

    try {
        $startupArgs = @{
            TaskName                   = $TaskName
            LogPath                    = $LogPath
            PidPath                    = $PidPath
            ExitPath                   = $ExitPath
            ByteOffset                 = [ref]$offset
            StartTimeoutSeconds        = $StartTimeoutSeconds
            RunningStartTimeoutSeconds = $RunningStartTimeoutSeconds
            PollIntervalMs             = $PollIntervalMs
            TaskPollIntervalMs         = $TaskPollIntervalMs
            GetTaskState               = $GetTaskState
            GetTaskInfo                = $GetTaskInfo
            LogWriter                  = $LogWriter
        }
        $startup = Wait-GuestSession1Startup @startupArgs
        $childPid = $startup.ChildPid
        $childExited = $startup.ChildExited
        $exitReason = $startup.ExitReason
        $taskPollErrors = $startup.TaskPollErrors

        # Direct OS process monitoring avoids WMI/CIM calls for the rest of the shard.
        if ($null -ne $childPid) {
            $attachArgs = @{
                ProcessId           = $childPid
                ExpectedProcessName = $ExpectedProcessName
                GetProcessById      = $GetProcessById
            }
            $attach = Open-GuestSession1Process @attachArgs
            $childProc = $attach.Process
            if (-not [string]::IsNullOrEmpty($attach.Warning)) {
                [Console]::Out.Flush()
                Write-Warning $attach.Warning
            }
            if ($null -eq $childProc) {
                $childExited = $true
                $exitReason = $attach.Reason
                $childProcExitCode = $attach.ExitCode
            } else {
                $procArgs = @{
                    Process          = $childProc
                    ChildPid         = $childPid
                    LogPath          = $LogPath
                    ExitPath         = $ExitPath
                    ByteOffset       = [ref]$offset
                    ExitGraceSeconds = $ExitGraceSeconds
                    PollIntervalMs   = $PollIntervalMs
                    LogWriter        = $LogWriter
                }
                $procRes = Wait-GuestSession1Process @procArgs
                $childExited = $procRes.ChildExited
                $exitReason = $procRes.ExitReason
            }
        }

        Read-GuestLogChunk -Path $LogPath -ByteOffset ([ref]$offset) -Writer $LogWriter
        if ($FinalDrainMs -gt 0) {
            Start-Sleep -Milliseconds $FinalDrainMs
            Read-GuestLogChunk -Path $LogPath -ByteOffset ([ref]$offset) -Writer $LogWriter
        }

        $resolveArgs = @{
            ExitPath          = $ExitPath
            ExitReason        = $exitReason
            ChildPid          = $childPid
            ChildProc         = $childProc
            ChildProcExitCode = $childProcExitCode
        }
        $resolved = Resolve-GuestSession1Exit @resolveArgs
    } finally {
        Close-GuestSession1Process -Process $childProc
    }

    return @{
        ExitCode       = $resolved.ExitCode
        ChildPid       = $childPid
        ChildExited    = $childExited
        SawExitFile    = $resolved.SawExitFile
        ExitReason     = $resolved.ExitReason
        TaskPollErrors = $taskPollErrors
    }
}

function Disable-GuestBackgroundService {
    param([Parameter(Mandatory = $true)][string]$Name)
    $svc = $null
    try {
        $svc = Get-Service -Name $Name -ErrorAction Stop
    } catch {
        if ($null -ne $_.CategoryInfo -and $_.CategoryInfo.Category -eq [System.Management.Automation.ErrorCategory]::ObjectNotFound) {
            return 'absent'
        }
        return "query-err:$($_.Exception.GetType().Name)"
    }
    if ($null -eq $svc) { return 'absent' }
    $notes = New-Object 'System.Collections.Generic.List[string]'
    try {
        Set-Service -Name $Name -StartupType Disabled -ErrorAction Stop
        $notes.Add('disabled')
    } catch {
        $notes.Add("disable-err:$($_.Exception.GetType().Name)")
    }
    if ("$($svc.Status)" -eq 'Running') {
        try {
            Stop-Service -Name $Name -Force -NoWait -ErrorAction Stop
            $notes.Add('stopping')
        } catch {
            $notes.Add("stop-err:$($_.Exception.GetType().Name)")
        }
    }
    return ($notes -join '+')
}

function Disable-GuestNgenTasks {
    $disabled = 0
    $stopped = 0
    $errors = 0
    $tasks = @()
    try {
        $tasks = @(Get-ScheduledTask -TaskPath '\Microsoft\Windows\.NET Framework\' -ErrorAction Stop |
            Where-Object { $_.TaskName -like '*NGEN*' })
    } catch {
        if ($null -ne $_.CategoryInfo -and $_.CategoryInfo.Category -eq [System.Management.Automation.ErrorCategory]::ObjectNotFound) {
            return @{ Disabled = 0; Stopped = 0; Errors = 0; QueryError = '' }
        }
        return @{ Disabled = 0; Stopped = 0; Errors = 1; QueryError = $_.Exception.GetType().Name }
    }
    foreach ($task in $tasks) {
        try {
            Disable-ScheduledTask -InputObject $task -ErrorAction Stop | Out-Null
            $disabled++
        } catch {
            $errors++
        }
        if ($task.State -eq 'Running') {
            try {
                Stop-ScheduledTask -InputObject $task -ErrorAction Stop
                $stopped++
            } catch {
                $errors++
            }
        }
    }
    return @{ Disabled = $disabled; Stopped = $stopped; Errors = $errors; QueryError = '' }
}

function Disable-GuestBackgroundMaintenance {
    $maintState = 'ok'
    $maintKey = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Schedule\Maintenance'
    try {
        if (-not (Test-Path -LiteralPath $maintKey)) {
            New-Item -Path $maintKey -Force -ErrorAction Stop | Out-Null
        }
        Set-ItemProperty -LiteralPath $maintKey -Name 'MaintenanceDisabled' -Type DWord -Value 1 -ErrorAction Stop
    } catch {
        $maintState = "err:$($_.Exception.GetType().Name)"
    }
    # Keep WSearch enabled on Windows 11 to preserve desktop indexer coverage.
    $svcParts = @('UsoSvc', 'DiagTrack' | ForEach-Object { "$_=$(Disable-GuestBackgroundService -Name $_)" })
    $ngen = Disable-GuestNgenTasks
    $ngenQueryNote = if ([string]::IsNullOrEmpty($ngen.QueryError)) { '' } else { ", NgenQuery=err:$($ngen.QueryError)" }
    Write-Host "=== Background maintenance suppression: MaintenanceDisabled=$maintState, Services=[$($svcParts -join ',')], NgenDisabled=$($ngen.Disabled), NgenStopped=$($ngen.Stopped), NgenErrors=$($ngen.Errors)$ngenQueryNote ==="
}

function Enable-GuestProcessCreationAudit {
    $regState = 'ok'
    $auditKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System\Audit'
    try {
        if (-not (Test-Path -LiteralPath $auditKey)) {
            New-Item -Path $auditKey -Force -ErrorAction Stop | Out-Null
        }
        Set-ItemProperty -LiteralPath $auditKey -Name 'ProcessCreationIncludeCmdLine_Enabled' -Type DWord -Value 1 -ErrorAction Stop
    } catch {
        $regState = "err:$($_.Exception.GetType().Name)"
    }
    # Locale-independent GUID for Detailed Tracking -> Process Creation (Event 4688).
    $auditExit = 'err'
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & auditpol.exe /set '/subcategory:{0CCE922B-69AE-11D9-BED3-505054503030}' /success:enable /failure:enable 2>&1 | Out-Null
        $auditExit = "$LASTEXITCODE"
    } catch {
        $auditExit = "err:$($_.Exception.GetType().Name)"
    } finally {
        $ErrorActionPreference = $prevEap
    }
    Write-Host "=== Process creation audit (4688): CmdLineReg=$regState, AuditPolExit=$auditExit ==="
}

function Initialize-GuestRuntimeEnvironment {
    # TaskScheduler/Operational is disabled by default on Windows Server; enable it best-effort
    # so failure diagnostics capture task lifecycle events without modifying baked VM images.
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & wevtutil.exe sl 'Microsoft-Windows-TaskScheduler/Operational' /e:true 2>&1 | Out-Null
    } catch {
        Write-Verbose "Skipping TaskScheduler/Operational enablement: $($_.Exception.Message)"
    } finally {
        $ErrorActionPreference = $prevEap
    }
    Disable-GuestBackgroundMaintenance
    Enable-GuestProcessCreationAudit
}

# Win32-OpenSSH runs in Session 0 (non-interactive service WindowStation), where IFSTest's
# CreateProcessWithLogonW tests (SetOwnerSecurityTest, DirectoryTraverseTest) fail with
# C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE). Trampoline into interactive Session 1
# (logged in via AutoAdminLogon) and stream the output back over SSH.
if (-not $InSession1 -and (Get-Process -Id $PID).SessionId -eq 0) {
    # Do NOT use Win32_ComputerSystem.UserName: it relies on explorer.exe and returns empty on
    # Windows Server Core. Wait for an active interactive logon (LogonType = 2) plus a user-shell
    # process running in Session >= 1 instead.
    $sessionReady = $false
    for ($i = 0; $i -lt 60; $i++) {
        $interactiveLogon = @(Get-CimInstance -ClassName Win32_LogonSession -Filter 'LogonType = 2' -ErrorAction SilentlyContinue)
        $shellProc = @(Get-Process -Name 'cmd', 'powershell', 'explorer', 'sihost', 'conhost' -ErrorAction SilentlyContinue |
            Where-Object { $_.SessionId -ge 1 })
        if ($interactiveLogon.Count -gt 0 -and $shellProc.Count -gt 0) {
            $sessionReady = $true
            break
        }
        Start-Sleep -Seconds 1
    }
    if (-not $sessionReady) {
        $diagProcs = (Get-Process | Where-Object { $_.SessionId -ge 1 } | Select-Object -First 10 -ExpandProperty ProcessName) -join ', '
        throw "Timed out waiting for interactive Session 1 AutoAdminLogon (Session>=1 processes: $diagProcs)."
    }
    $consoleUser = "$env:COMPUTERNAME\Administrator"
    Write-Host "=== Trampolining from Session 0 into interactive Session 1 as $consoleUser ===" -ForegroundColor Cyan

    Initialize-GuestRuntimeEnvironment

    $taskName = 'DokanCITests'
    $logPath = 'C:\ci\guest_tests.log'
    $pidPath = 'C:\ci\guest_tests.pid'
    $exitPath = 'C:\ci\guest_tests.exit'
    Remove-Item -LiteralPath $logPath, $pidPath, "$pidPath.tmp", $exitPath, "$exitPath.tmp" -Force -ErrorAction SilentlyContinue

    $psArgs = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -InSession1 -Shard $Shard -PidFile `"$pidPath`" -ExitFile `"$exitPath`""
    if ($SimulateBugCheck) { $psArgs += ' -SimulateBugCheck' }
    if ($SimulateHang) { $psArgs += ' -SimulateHang' }

    $action = New-ScheduledTaskAction -Execute 'cmd.exe' -Argument "/d /c `"powershell.exe $psArgs > `"$logPath`" 2>&1`""
    $principal = New-ScheduledTaskPrincipal -UserId $consoleUser -LogonType Interactive -RunLevel Highest
    # Task Scheduler defaults to Priority 7 (BELOW_NORMAL_PRIORITY_CLASS with low
    # I/O and memory priority); use 4 (NORMAL_PRIORITY_CLASS) so tests are not
    # starved by post-boot background work.
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -Priority 4 -ExecutionTimeLimit (New-TimeSpan -Hours 2)
    Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null

    $childExited = $false
    $waitResult = $null
    try {
        Start-ScheduledTask -TaskName $taskName
        $waitArgs = @{
            TaskName                   = $taskName
            LogPath                    = $logPath
            PidPath                    = $pidPath
            ExitPath                   = $exitPath
            RunningStartTimeoutSeconds = 180
        }
        $waitResult = Wait-GuestSession1Task @waitArgs
        $childExited = $waitResult.ChildExited
    } finally {
        if (-not $childExited) {
            Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
        }
        Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    }

    if ($waitResult.ExitCode -ne 0 -or $waitResult.TaskPollErrors -gt 0) {
        Write-Host "=== Session 1 trampoline summary: PID=$($waitResult.ChildPid), Reason=$($waitResult.ExitReason), Exit=$($waitResult.ExitCode), TaskPollErrors=$($waitResult.TaskPollErrors) ===" -ForegroundColor Yellow
    }
    exit $waitResult.ExitCode
}

if (-not [string]::IsNullOrWhiteSpace($PidFile)) {
    Write-AtomicAsciiFile -Path $PidFile -Value "$PID"
}

function Assert-DriverVerifierZeroScalar {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][string]$Label,
        [Parameter(Mandatory = $true)][string]$Scope
    )
    $escaped = [regex]::Escape($Label)
    $m = [regex]::Match($Text, "(?im)^\s*$escaped\s*:\s*(\d+)\s*$")
    if (-not $m.Success) {
        throw "Driver Verifier /query $Scope missing $Label."
    }
    if ([int64]$m.Groups[1].Value -ne 0) {
        throw "Driver Verifier $Scope reported $Label=$($m.Groups[1].Value) (expected 0)."
    }
}

function Assert-DriverVerifierZeroPair {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][string]$Label,
        [Parameter(Mandatory = $true)][string]$Scope
    )
    $escaped = [regex]::Escape($Label)
    $m = [regex]::Match($Text, "(?im)^\s*$escaped\s*:\s*\(\s*(\d+)\s*/\s*(\d+)\s*\)\s*$")
    if (-not $m.Success) {
        throw "Driver Verifier /query $Scope missing $Label."
    }
    if ([int64]$m.Groups[1].Value -ne 0 -or [int64]$m.Groups[2].Value -ne 0) {
        throw "Driver Verifier $Scope reported $Label=($($m.Groups[1].Value) / $($m.Groups[2].Value)) (expected (0 / 0))."
    }
}

function Assert-DriverVerifierUnloadedSection {
    param(
        [AllowEmptyString()][string]$Section,
        [Parameter(Mandatory = $true)][string]$DriverName
    )
    # Windows omits the per-module Pool Allocation Statistics block once a driver
    # is unloaded (after Pool Tracking 0x00000008 verifies zero leaked allocations
    # on image unload, bugchecking 0xC4/0x62 otherwise). If an OS build still
    # emits stats, verify every live counter is zero.
    if ([string]::IsNullOrWhiteSpace($Section)) {
        return
    }
    if ($Section -notmatch '(?i)Pool Allocation Statistics|Current Pool Allocations|Current Pool Bytes|Contiguous Memory Bytes') {
        throw "Driver Verifier /query section for $DriverName contained unexpected text after unload:`n$Section"
    }
    $scope = "section for $DriverName"
    Assert-DriverVerifierZeroPair -Text $Section -Label 'Current Pool Allocations' -Scope $scope
    Assert-DriverVerifierZeroPair -Text $Section -Label 'Current Pool Bytes' -Scope $scope
    Assert-DriverVerifierZeroScalar -Text $Section -Label 'Contiguous Memory Bytes' -Scope $scope
}

function Assert-DriverVerifierUnloadedClean {
    param(
        [AllowEmptyString()][string]$QueryOutput,
        [string]$DriverName = 'dokan3.sys'
    )
    if ([string]::IsNullOrWhiteSpace($QueryOutput)) {
        throw 'Driver Verifier /query output was empty.'
    }
    $flagsMatch = [regex]::Match($QueryOutput, '(?im)^\s*Verifier Flags:\s*0x([0-9a-fA-F]+)\s*$')
    if (-not $flagsMatch.Success) {
        throw 'Driver Verifier /query output did not contain Verifier Flags.'
    }
    $flags = [Convert]::ToUInt32($flagsMatch.Groups[1].Value, 16)
    if (($flags -band [uint32]0x00000008) -eq 0) {
        throw ("Driver Verifier /query flags 0x{0:x8} missing Pool tracking bit 0x00000008." -f $flags)
    }

    $firstModule = [regex]::Match($QueryOutput, '(?im)^\s*MODULE:\s+')
    $globalSection = if ($firstModule.Success) { $QueryOutput.Substring(0, $firstModule.Index) } else { $QueryOutput }
    Assert-DriverVerifierZeroScalar -Text $globalSection -Label 'Pool Allocations Failed' -Scope 'global summary'
    Assert-DriverVerifierZeroScalar -Text $globalSection -Label 'Pool Allocations With No Tag' -Scope 'global summary'

    $escaped = [regex]::Escape($DriverName)
    $headerPattern = "(?im)^\s*MODULE:\s+$escaped\s+\(\s*load:\s*(\d+)\s*/\s*unload:\s*(\d+)\s*\)\s*$"
    $headerMatch = [regex]::Match($QueryOutput, $headerPattern)
    if (-not $headerMatch.Success) {
        throw "Driver Verifier /query output did not list MODULE: $DriverName with load/unload counts."
    }
    $loadCount = [int64]$headerMatch.Groups[1].Value
    $unloadCount = [int64]$headerMatch.Groups[2].Value
    if ($loadCount -lt 1 -or $unloadCount -ne $loadCount) {
        throw "Driver Verifier reported $DriverName not cleanly unloaded (load: $loadCount / unload: $unloadCount)."
    }

    $rest = $QueryOutput.Substring($headerMatch.Index + $headerMatch.Length)
    $nextModule = [regex]::Match($rest, '(?im)^\s*MODULE:\s+')
    $section = if ($nextModule.Success) { $rest.Substring(0, $nextModule.Index) } else { $rest }
    Assert-DriverVerifierUnloadedSection -Section $section -DriverName $DriverName
}

function Invoke-DokanDriverUnload {
    param(
        [Parameter(Mandatory = $true)][string]$DokanCtlPath,
        [int]$TimeoutSeconds = 15,
        [int]$PollIntervalMs = 250,
        [scriptblock]$RunUnload = {
            param([string]$Exe)
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $text = (& $Exe /s 2>&1 | ForEach-Object { "$_" }) -join [Environment]::NewLine
                return @{ ExitCode = $LASTEXITCODE; Output = $text }
            } finally {
                $ErrorActionPreference = $prevEap
            }
        },
        [scriptblock]$SleepMs = { param([int]$Ms) Start-Sleep -Milliseconds $Ms }
    )
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    $attempt = 0
    while ($true) {
        $attempt++
        $res = & $RunUnload $DokanCtlPath
        $outText = [string]$res.Output
        if ($res.ExitCode -eq 0) {
            Write-Host $outText
            return
        }
        $isBusy = $outText -match 'error\s*=\s*170\b'
        if (-not $isBusy -or [DateTime]::UtcNow -ge $deadline) {
            Write-Host $outText
            throw "dokanctl.exe /s failed after $attempt attempt(s) with exit code $($res.ExitCode)."
        }
        Write-Host "dokanctl.exe /s reported ERROR_BUSY (170) on attempt $attempt; retrying in ${PollIntervalMs}ms..." -ForegroundColor Yellow
        if ($PollIntervalMs -gt 0) {
            & $SleepMs $PollIntervalMs
        }
    }
}

function Wait-DriverVerifierUnloaded {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [string]$DriverName = 'dokan3.sys',
        [int]$TimeoutSeconds = 15,
        [int]$PollIntervalMs = 250,
        [scriptblock]$QueryVerifier = {
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $out = (& verifier.exe /query 2>&1 | ForEach-Object { "$_" }) -join [Environment]::NewLine
                if ($LASTEXITCODE -ne 0) {
                    throw "verifier.exe /query failed with exit code $LASTEXITCODE.`n$out"
                }
                return $out
            } finally {
                $ErrorActionPreference = $prevEap
            }
        },
        [scriptblock]$SleepMs = { param([int]$Ms) Start-Sleep -Milliseconds $Ms }
    )
    $escaped = [regex]::Escape($DriverName)
    $headerPattern = "(?im)^\s*MODULE:\s+$escaped\s+\(\s*load:\s*(\d+)\s*/\s*unload:\s*(\d+)\s*\)\s*$"
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    $lastOutput = ''
    while ($true) {
        $lastOutput = [string](& $QueryVerifier)
        $m = [regex]::Match($lastOutput, $headerPattern)
        if ($m.Success -and [int64]$m.Groups[1].Value -ge 1 -and
            [int64]$m.Groups[1].Value -eq [int64]$m.Groups[2].Value) {
            return $lastOutput
        }
        if ([DateTime]::UtcNow -ge $deadline) {
            throw "Timed out after ${TimeoutSeconds}s waiting for $DriverName to unload in Driver Verifier.`n$lastOutput"
        }
        if ($PollIntervalMs -gt 0) {
            & $SleepMs $PollIntervalMs
        }
    }
}

function Get-NtDirectoryEntries {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$DirectoryPath,
        [string]$DriverTestExe = 'C:\ci\driver_test\dokan_driver_test.exe',
        [scriptblock]$RunHelper = {
            param([string]$Exe, [string]$Dir)
            if (-not (Test-Path -LiteralPath $Exe -PathType Leaf)) {
                throw "dokan_driver_test.exe not found at $Exe (required to enumerate NT Object Manager directory '$Dir')."
            }
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $lines = @(& $Exe '--helper=list-nt-dir' "--dir=$Dir" 2>&1 | ForEach-Object { "$_" })
                return @{ ExitCode = $LASTEXITCODE; Lines = $lines }
            } finally {
                $ErrorActionPreference = $prevEap
            }
        }
    )
    $res = & $RunHelper $DriverTestExe $DirectoryPath
    $lines = @($res.Lines | ForEach-Object { "$_" })
    if ($res.ExitCode -ne 0) {
        $detail = $lines -join [Environment]::NewLine
        throw "dokan_driver_test.exe --helper=list-nt-dir --dir=$DirectoryPath failed with exit code $($res.ExitCode).`n$detail"
    }
    return @($lines | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
}

function Test-IsDokanObjectName {
    param(
        [Parameter(Mandatory = $true)][string]$Name
    )
    $candidates = @($Name)
    if ($Name -match '^(.+?)\s+->\s+(.+)$') {
        $targetLeaf = ($Matches[2] -split '\\')[-1]
        $candidates = @($Matches[1], $targetLeaf)
    }
    foreach ($candidate in $candidates) {
        if ($candidate -match '(?i)^Dokan(_3(\{|$)|Fs3$|CdFs3$|Redirector3(\{|$))' -or
            $candidate -match '(?i)^Volume\{9819c768-[0-9a-f]{4}-[0-9a-f]{4}-90f4-fdb87add2fdd\}$') {
            return $true
        }
    }
    return $false
}

function Assert-NoLingeringDokanObjects {
    param(
        [scriptblock]$GetEntries = { param([string]$Dir) Get-NtDirectoryEntries -DirectoryPath $Dir }
    )
    $lingering = @()
    foreach ($dir in @('\Device', '\GLOBAL??')) {
        $entries = @(& $GetEntries $dir)
        if ($entries.Count -eq 0) {
            throw "NT Object Manager directory '$dir' enumeration returned zero entries."
        }
        foreach ($entry in $entries) {
            if (-not [string]::IsNullOrEmpty($entry) -and (Test-IsDokanObjectName -Name $entry)) {
                $lingering += "$dir\$entry"
            }
        }
    }
    if ($lingering.Count -gt 0) {
        throw "Lingering Dokan kernel object(s) found after driver unload: $($lingering -join ', ')"
    }
}

function Assert-FltmcNoLingeringDokan {
    param(
        [scriptblock]$RunFltmc = {
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $text = (& fltmc.exe instances 2>&1 | ForEach-Object { "$_" }) -join [Environment]::NewLine
                return @{ ExitCode = $LASTEXITCODE; Output = $text }
            } finally {
                $ErrorActionPreference = $prevEap
            }
        }
    )
    $res = & $RunFltmc
    $outText = [string]$res.Output
    if ($res.ExitCode -ne 0) {
        Write-Host $outText
        throw "fltmc.exe instances failed after driver unload with exit code $($res.ExitCode)."
    }
    if ([string]::IsNullOrWhiteSpace($outText)) {
        throw 'fltmc.exe instances produced empty output after driver unload.'
    }
    $hits = @(
        $outText -split '\r?\n' |
            Where-Object { $_ -match '(?i)dokan|9819c768-[0-9a-f]{4}-[0-9a-f]{4}-90f4-fdb87add2fdd' } |
            ForEach-Object { $_.Trim() }
    )
    if ($hits.Count -gt 0) {
        Write-Host $outText
        throw "fltmc.exe instances listed lingering Dokan instance(s) after driver unload: $($hits -join '; ')"
    }
}

function Import-GuestNativeHelpers {
    param(
        [string]$Path = (Join-Path -Path $PSScriptRoot -ChildPath 'GuestNativeHelpers.cs')
    )
    if (-not ('TokenPrivileges' -as [type]) -or
        -not ('CrashTrigger' -as [type]) -or
        -not ('KernelModules' -as [type]) -or
        -not ('PrivilegeRestoreException' -as [type])) {
        if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
            throw "Guest native helper source not found at $Path."
        }
        Add-Type -LiteralPath $Path
    }
}

function Test-IsPrivilegeRestoreException {
    param(
        [AllowNull()][System.Exception]$Exception
    )
    $restoreType = 'PrivilegeRestoreException' -as [type]
    if ($null -eq $restoreType) {
        return $false
    }
    $cur = $Exception
    while ($null -ne $cur) {
        if ($cur -is $restoreType) {
            return $true
        }
        $cur = $cur.InnerException
    }
    return $false
}

function Write-KernelModuleSnapshot {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$Label,
        [AllowEmptyCollection()][string[]]$Previous = @(),
        [scriptblock]$GetModules = { [KernelModules]::GetLoadedModules() },
        [scriptblock]$WriteLine = { param([string]$Line) Write-Host $Line }
    )
    $current = @()
    try {
        $current = @(& $GetModules | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    } catch {
        # Never swallow a failed privilege restore: subsequent sample tests
        # inherit this process token and require the normalized privilege set.
        if (Test-IsPrivilegeRestoreException -Exception $_.Exception) {
            throw
        }
        Write-Warning "Failed to capture kernel module snapshot ($Label): $($_.Exception.Message)"
        return $Previous
    }
    if ($current.Count -eq 0) {
        Write-Warning "Kernel module snapshot ($Label) returned zero entries."
        return $Previous
    }
    if ($Previous.Count -eq 0) {
        & $WriteLine "=== Loaded kernel modules ($Label, count=$($current.Count)) ==="
        & $WriteLine 'Base               Size       Timestamp  Name Path'
        foreach ($line in $current) {
            & $WriteLine $line
        }
        return $current
    }
    $prevSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::Ordinal)
    foreach ($line in $Previous) { [void]$prevSet.Add($line) }
    $currSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::Ordinal)
    foreach ($line in $current) { [void]$currSet.Add($line) }
    $removed = @($Previous | Where-Object { -not $currSet.Contains($_) })
    $added = @($current | Where-Object { -not $prevSet.Contains($_) })
    if ($removed.Count -eq 0 -and $added.Count -eq 0) {
        & $WriteLine "=== Loaded kernel modules ($Label): unchanged (count=$($current.Count)) ==="
        return $current
    }
    & $WriteLine "=== Loaded kernel modules delta ($Label, -$($removed.Count)/+$($added.Count), count=$($current.Count)) ==="
    foreach ($line in $removed) { & $WriteLine "- $line" }
    foreach ($line in $added) { & $WriteLine "+ $line" }
    return $current
}

function Test-IsNgenTaskEvent {
    param([Parameter(Mandatory = $true)]$EventRecord)
    $msg = if ($null -ne $EventRecord.Message) { [string]$EventRecord.Message } else { '' }
    if (-not [string]::IsNullOrEmpty($msg)) {
        return ($msg -match '(?i)\bNGEN\b')
    }
    try {
        return (([string]$EventRecord.ToXml()) -match '(?i)\bNGEN\b')
    } catch {
        return $false
    }
}

function Get-GuestSummaryEvents {
    param(
        [Parameter(Mandatory = $true)][string]$LogName,
        [Parameter(Mandatory = $true)][string]$XPath,
        [Parameter(Mandatory = $true)][int]$Limit,
        [Parameter(Mandatory = $true)][scriptblock]$QueryEvents
    )
    try {
        $events = @(& $QueryEvents $LogName $XPath $Limit | Where-Object { $null -ne $_ })
        return @{ Ok = $true; Events = $events; Truncated = ($events.Count -ge $Limit) }
    } catch {
        if ($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound*') {
            return @{ Ok = $true; Events = @(); Truncated = $false }
        }
        return @{ Ok = $false; Events = @(); Truncated = $false }
    }
}

function Format-GuestSummaryCount {
    param(
        [Parameter(Mandatory = $true)][int]$Count,
        [Parameter(Mandatory = $true)][bool]$Truncated
    )
    if ($Truncated) { return "${Count}+" }
    return "$Count"
}

function Format-GuestEventTimestampList {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][object[]]$Events,
        [int]$MaxTimestamps = 10,
        [bool]$Truncated = $false
    )
    $times = New-Object 'System.Collections.Generic.List[string]'
    foreach ($ev in $Events) {
        $prop = $ev.PSObject.Properties['TimeCreated']
        if ($null -ne $prop -and $null -ne $prop.Value) {
            $times.Add(([DateTime]$prop.Value).ToUniversalTime().ToString('o'))
        } else {
            $times.Add('<n/a>')
        }
    }
    if ($times.Count -eq 0) { return '' }
    # Ordinal sort is locale-independent and puts '<n/a>' after timestamps.
    $times.Sort([System.StringComparer]::Ordinal)
    $shown = @($times | Select-Object -First $MaxTimestamps)
    if ($times.Count -gt $MaxTimestamps -or $Truncated) {
        $shown += '...'
    }
    return ($shown -join ',')
}

function Get-GuestProviderEventSummary {
    param(
        [Parameter(Mandatory = $true)][int]$EventId,
        [Parameter(Mandatory = $true)][string]$ProviderName,
        [Parameter(Mandatory = $true)][string]$TimeClause,
        [Parameter(Mandatory = $true)][int]$Limit,
        [Parameter(Mandatory = $true)][scriptblock]$QueryEvents
    )
    # Filter provider name case-insensitively in PowerShell: Windows emits 'disk'
    # on Windows 11 and 'Disk' on Server 2019, and Event Log XPath is case-sensitive.
    $res = Get-GuestSummaryEvents -LogName 'System' -XPath "*[System[EventID=$EventId and $TimeClause]]" -Limit $Limit -QueryEvents $QueryEvents
    if (-not $res.Ok) {
        return @{ CountText = 'err'; Events = @(); Truncated = $false }
    }
    $matched = @($res.Events | Where-Object { $_.ProviderName -ieq $ProviderName })
    return @{
        CountText = Format-GuestSummaryCount -Count $matched.Count -Truncated $res.Truncated
        Events    = $matched
        Truncated = $res.Truncated
    }
}

function Write-GuestBackgroundActivitySummary {
    param(
        [DateTime]$NowUtc = [DateTime]::UtcNow,
        [int]$MaxEvents = 1000,
        [scriptblock]$GetBootTime = {
            $os = Get-CimInstance -ClassName Win32_OperatingSystem -OperationTimeoutSec 10 -ErrorAction SilentlyContinue
            if ($null -ne $os) { return $os.LastBootUpTime }
            return $null
        },
        [scriptblock]$QueryEvents = {
            param([string]$LogName, [string]$XPath, [int]$Limit)
            Get-WinEvent -LogName $LogName -FilterXPath $XPath -MaxEvents $Limit -ErrorAction Stop
        },
        [scriptblock]$WriteLine = { param([string]$Line) Write-Host $Line }
    )
    # Cover the full ephemeral VM boot (shards may exceed 60m); fall back to the
    # last 60m only when LastBootUpTime is unavailable or ahead of $now. Note
    # that TaskScheduler/Operational is disabled by default on Windows Server
    # until Initialize-GuestRuntimeEnvironment enables it, so NgenStarts and
    # NgenEnds only reflect events logged after that point.
    $now = $NowUtc.ToUniversalTime()
    $endUtc = $now.AddMinutes(5)
    $boot = try { & $GetBootTime } catch { $null }
    $bootUtc = if ($null -ne $boot) { ([DateTime]$boot).ToUniversalTime() } else { $null }
    $sinceUtc = if ($null -ne $bootUtc -and $bootUtc -le $now) { $bootUtc } else { $now.AddMinutes(-60) }
    $startStr = $sinceUtc.ToString('o')
    $endStr = $endUtc.ToString('o')
    $timeClause = "TimeCreated[@SystemTime>='$startStr' and @SystemTime<='$endStr']"

    $disk = Get-GuestProviderEventSummary -EventId 153 -ProviderName 'disk' -TimeClause $timeClause -Limit $MaxEvents -QueryEvents $QueryEvents
    $diskUtc = Format-GuestEventTimestampList -Events $disk.Events -Truncated $disk.Truncated
    $diskUtcNote = if ([string]::IsNullOrEmpty($diskUtc)) { '' } else { ", Disk153Utc=[$diskUtc]" }
    $ahci = Get-GuestProviderEventSummary -EventId 129 -ProviderName 'storahci' -TimeClause $timeClause -Limit $MaxEvents -QueryEvents $QueryEvents

    $schedRes = Get-GuestSummaryEvents -LogName 'Microsoft-Windows-TaskScheduler/Operational' -XPath "*[System[(EventID=100 or EventID=102) and $timeClause]]" -Limit $MaxEvents -QueryEvents $QueryEvents
    $ngenStarts = 'err'
    $ngenEnds = 'err'
    if ($schedRes.Ok) {
        $ngenEvents = @($schedRes.Events | Where-Object { Test-IsNgenTaskEvent -EventRecord $_ })
        $ngenStarts = Format-GuestSummaryCount -Count (@($ngenEvents | Where-Object { $_.Id -eq 100 }).Count) -Truncated $schedRes.Truncated
        $ngenEnds = Format-GuestSummaryCount -Count (@($ngenEvents | Where-Object { $_.Id -eq 102 }).Count) -Truncated $schedRes.Truncated
    }

    & $WriteLine "=== Guest background activity summary: Disk153=$($disk.CountText)$diskUtcNote, Storahci129=$($ahci.CountText), NgenStarts=$ngenStarts, NgenEnds=$ngenEnds, SinceUtc=$startStr ==="
}

function Assert-NoBugCheck {
    $bugChecks = Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 1001; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -ErrorAction SilentlyContinue
    if ($bugChecks) {
        $bugChecks | Format-List TimeCreated, Message | Out-String | Write-Host
        throw 'BugCheck event found in the System event log.'
    }
}

$scriptExit = 1
try {
    . (Join-Path -Path $PSScriptRoot -ChildPath 'repo\scripts\build_helper.ps1')
    . (Join-Path -Path $PSScriptRoot -ChildPath 'verifier_helpers.ps1')
    $verifierCfgPath = Join-Path -Path $PSScriptRoot -ChildPath 'verifier_config.env'
    if (Test-Path -LiteralPath $verifierCfgPath -PathType Leaf) {
        $verifierCfg = Import-DriverVerifierConfig -Path $verifierCfgPath
    } else {
        Write-Warning "Driver Verifier config not found at $verifierCfgPath (OS_ID not set); using common floor 0x020209bb."
        $verifierCfg = Get-DefaultDriverVerifierConfig
    }
    $os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $sessionId = (Get-Process -Id $PID).SessionId
    Write-Host "=== $($os.ProductName), build $($os.CurrentBuildNumber).$($os.UBR), Session $sessionId, shard $Shard ===" -ForegroundColor Cyan

    # The image clears the pagefile at shutdown only so the bake compacts well; skip that for test VMs.
    Set-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management' -Name 'ClearPageFileAtShutdown' -Type DWord -Value 0
    # Keep MEMORY.DMP when free space on the VM disk (e.g. 20 GiB Server Core) is below Windows' default auto-delete threshold.
    Set-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl' -Name 'AlwaysKeepMemoryDump' -Type DWord -Value 1
    if (-not $InSession1) {
        Initialize-GuestRuntimeEnvironment
    }

    if ((& bcdedit.exe /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') {
        throw 'Test signing is not enabled in this image.'
    }

    Write-Host '=== Installing Dokan ===' -ForegroundColor Cyan
    $install = Start-Process -PassThru -Wait -FilePath 'C:\ci\DokanSetup.exe' -ArgumentList @('/quiet', '/norestart', '/log', 'C:\ci\dokan_install.log')
    if ($install.ExitCode -ne 0) {
        Get-Content 'C:\ci\dokan_install*.log' -ErrorAction SilentlyContinue | Select-Object -Last 80
        throw "DokanSetup.exe failed with exit code $($install.ExitCode)"
    }

    $verifierState = & verifier.exe /query | Out-String
    Write-Host $verifierState
    Assert-DriverVerifierActive -QueryOutput $verifierState -RequiredMask $verifierCfg.RequiredMask
    if (@($verifierCfg.RequiredRuleClasses | Where-Object { $_ -gt 32 }).Count -gt 0) {
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            $verifierSettings = (& verifier.exe /querysettings 2>&1 | Out-String)
            $settingsExit = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevEap
        }
        if ($settingsExit -notin @(0, 2)) {
            throw "verifier.exe /querysettings failed with exit code $settingsExit.`n$verifierSettings"
        }
        Write-Host $verifierSettings
        Assert-DriverVerifierSettings -QuerySettingsOutput $verifierSettings -RequiredMask $verifierCfg.RequiredMask -RequiredRuleClasses $verifierCfg.RequiredRuleClasses
    }

    # Record loaded kernel module bases before tests or self-test crashes so a
    # Hyper-V crash MSR RIP can be mapped to a driver even when no dump is saved.
    Import-GuestNativeHelpers
    $kernelModules = @(Write-KernelModuleSnapshot -Label 'post-install')

    if ($SimulateHang) {
        Write-Host '=== Self-test: blocking so the host detects a hang and injects an NMI ===' -ForegroundColor Yellow
        Start-Sleep -Seconds 3600
        throw 'The host did not interrupt the simulated hang.'
    }
    if ($SimulateBugCheck) {
        Write-Host '=== Self-test: raising BugCheck 0xDEADDEAD ===' -ForegroundColor Yellow
        # Let the Session 0 trampoline (400 ms poll) stream the module map before crashing.
        [Console]::Out.Flush()
        Start-Sleep -Seconds 1
        [CrashTrigger]::BugCheck()
        throw 'NtRaiseHardError returned without crashing the system.'
    }

    # Normalize token privileges to match an interactive elevated administrator (only SeChangeNotify,
    # SeImpersonate and SeCreateGlobal enabled; all others remain present-but-disabled so tools that
    # need them can re-enable them on demand, while Kernel32 FILE_OPEN_FOR_BACKUP_INTENT never silently
    # bypasses deny DACLs in security tests).
    $disabledPrivileges = [TokenPrivileges]::DisableAllExcept(@('SeChangeNotifyPrivilege', 'SeImpersonatePrivilege', 'SeCreateGlobalPrivilege'))
    Write-Host "Disabled privileges for the tests: $($disabledPrivileges -join ', ')"
    & whoami.exe /user /priv

    $env:DokanLibrary3 = [System.Environment]::GetEnvironmentVariable('DokanLibrary3', 'Machine')
    if ([string]::IsNullOrWhiteSpace($env:DokanLibrary3)) {
        throw 'DokanLibrary3 machine environment variable was not set by DokanSetup.exe.'
    }
    $fsTestExe = 'C:\ci\fstest\dokan_fstest.exe'
    $baselinesDir = 'C:\ci\fstest\baselines'
    $resultsDir = 'C:\ci\fstest-results'
    New-Item -ItemType Directory -Force -Path $resultsDir | Out-Null
    $fsTestArgs = @{ FsTestExe = $fsTestExe; BaselinesDir = $baselinesDir; ResultsDir = $resultsDir }

    $memfsX64 = "$env:DokanLibrary3\sample\memfs\memfs.exe"
    $memfsX86 = "$env:DokanLibrary3\x86\sample\memfs\memfs.exe"
    $memfs = @($memfsX64, $memfsX86)
    $mirrorX64 = "$env:DokanLibrary3\sample\mirror\mirror.exe"
    $mirrorX86 = "$env:DokanLibrary3\x86\sample\mirror\mirror.exe"

    if ($Shard -in @('all', 'shard1')) {
        Write-Host '=== Real NTFS --strict gate (C:\fstest_ntfs) ===' -ForegroundColor Cyan
        $ntfsRoot = 'C:\fstest_ntfs'
        New-Item -ItemType Directory -Force -Path $ntfsRoot | Out-Null
        try {
            Exec-External { & $fsTestExe "--root=$ntfsRoot" '--strict' "--json-out=$resultsDir\ntfs_strict.json" }
        } finally {
            & $fsTestExe "--cleanup-dir=$ntfsRoot"
            if ($LASTEXITCODE -ne 0) {
                & cmd.exe /d /c "rmdir /s /q \\?\$ntfsRoot"
            }
        }
    }

    if ($Shard -in @('all', 'shard1', 'driver')) {
        $driverTestExe = 'C:\ci\driver_test\dokan_driver_test.exe'
        if (-not (Test-Path -LiteralPath $driverTestExe -PathType Leaf)) {
            throw "dokan_driver_test.exe not found at $driverTestExe."
        }
        $driverBaseline = 'C:\ci\driver_test\baselines\dokan_driver.json'
        if (-not (Test-Path -LiteralPath $driverBaseline -PathType Leaf)) {
            throw "dokan_driver.json baseline not found at $driverBaseline."
        }
        Write-Host '=== Driver kernel-integration suite (dokan_driver_test.exe) ===' -ForegroundColor Cyan
        $dtUser = 'dokan_dt_unpriv'
        $dtUserCreated = $false
        $dtArgs = @(
            "--dokan-dll=$env:DokanLibrary3\dokan3.dll"
            "--baseline=$driverBaseline"
            '--xpass-policy=fail'
            "--json-out=$resultsDir\driver_test.json"
            "--gtest_output=xml:$resultsDir\driver_test.xml"
        )
        $rng = $null
        $rngBytes = $null
        $dtPwdSecure = $null
        try {
            $rngBytes = New-Object byte[] 18
            $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
            $rng.GetBytes($rngBytes)
            $dtPwdPlain = 'Dt!' + [Convert]::ToBase64String($rngBytes) + '9a'
            $dtPwdSecure = ConvertTo-SecureString -String $dtPwdPlain -AsPlainText -Force
            if (Get-LocalUser -Name $dtUser -ErrorAction SilentlyContinue) {
                Remove-LocalUser -Name $dtUser -ErrorAction Stop
            }
            New-LocalUser -Name $dtUser -Password $dtPwdSecure -PasswordNeverExpires -UserMayNotChangePassword -Description 'Temporary unprivileged driver_test account' | Out-Null
            $dtUserCreated = $true
            Add-LocalGroupMember -SID 'S-1-5-32-545' -Member $dtUser -ErrorAction Stop
            $env:DOKAN_DRIVER_TEST_USER_PWD = $dtPwdPlain
            $dtPwdPlain = $null
            $dtArgs += @(
                "--unprivileged-user=$dtUser"
                '--unprivileged-password-env=DOKAN_DRIVER_TEST_USER_PWD'
            )
            Exec-External { & $driverTestExe @dtArgs }
        } finally {
            Remove-Item -Path 'Env:DOKAN_DRIVER_TEST_USER_PWD' -ErrorAction SilentlyContinue
            $dtPwdPlain = $null
            if ($null -ne $rngBytes) {
                [Array]::Clear($rngBytes, 0, $rngBytes.Length)
            }
            if ($null -ne $dtPwdSecure) {
                $dtPwdSecure.Dispose()
            }
            if ($null -ne $rng) {
                $rng.Dispose()
            }
            if ($dtUserCreated) {
                $rmErr = @()
                Remove-LocalUser -Name $dtUser -ErrorAction Continue -ErrorVariable rmErr
                if ($rmErr) {
                    Write-Warning "Failed to remove ${dtUser}: $rmErr"
                }
            }
        }
        # UnloadSuite reloads dokan3.sys, which can assign a new load base.
        $kernelModules = @(Write-KernelModuleSnapshot -Label 'post-driver_test' -Previous $kernelModules)
    }

    Push-Location 'C:\ci\repo\samples'
    try {
        switch ($Shard) {
            'shard1' {
                .\mirror_test.ps1 -Mirrors @($mirrorX64) -ConfigNames @('driveIpcBatch') @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX86) -ConfigNames @('drive') @fsTestArgs
            }
            'shard2' {
                .\memfs_test.ps1 -Memfs @($memfsX86) @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX64) -ConfigNames @('dirJunction', 'driveRemovableMntMgr') @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX86) -ConfigNames @('netUnc') @fsTestArgs
            }
            'shard3' {
                .\memfs_test.ps1 -Memfs @($memfsX64) @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX64) -ConfigNames @('drive', 'driveMntMgr', 'netUnc') @fsTestArgs
            }
            'all' {
                .\memfs_test.ps1 -Memfs $memfs @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX64) -ConfigNames @('drive', 'dirJunction', 'driveIpcBatch', 'driveMntMgr', 'driveRemovableMntMgr', 'netUnc') @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX86) -ConfigNames @('drive', 'netUnc') @fsTestArgs
            }
        }
    } finally {
        Pop-Location
    }

    Write-Host '=== Unloading Dokan driver and checking Driver Verifier statistics ===' -ForegroundColor Cyan
    $dokanCtlExe = Join-Path -Path $env:DokanLibrary3 -ChildPath 'dokanctl.exe'
    if (-not (Test-Path -LiteralPath $dokanCtlExe -PathType Leaf)) {
        throw "dokanctl.exe not found at $dokanCtlExe."
    }
    try {
        Invoke-DokanDriverUnload -DokanCtlPath $dokanCtlExe
    } catch {
        Write-Host 'Dumping active mounts, service state, and Driver Verifier output after unload failure:' -ForegroundColor Yellow
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & $dokanCtlExe /l a
            & sc.exe query dokan3
            & verifier.exe /query
        } finally {
            $ErrorActionPreference = $prevEap
        }
        throw
    }
    $postVerifier = Wait-DriverVerifierUnloaded
    Write-Host $postVerifier
    Assert-DriverVerifierFlags -Output $postVerifier -Context 'Driver Verifier /query (post-unload)' -RequiredMask $verifierCfg.RequiredMask
    Assert-DriverVerifierUnloadedClean -QueryOutput $postVerifier
    Assert-NoLingeringDokanObjects
    Assert-FltmcNoLingeringDokan
    Assert-NoBugCheck
    Write-Host "=== Shard $Shard passed ===" -ForegroundColor Green
    $scriptExit = 0
} catch {
    Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
    if ($_.ScriptStackTrace) {
        Write-Host $_.ScriptStackTrace -ForegroundColor Red
    }
    $scriptExit = 1
} finally {
    try {
        Write-GuestBackgroundActivitySummary
    } catch {
        Write-Host "=== Guest background activity summary: error=$($_.Exception.Message) ==="
    }
    if (-not [string]::IsNullOrWhiteSpace($ExitFile)) {
        Write-AtomicAsciiFile -Path $ExitFile -Value "$scriptExit"
    }
}
exit $scriptExit
