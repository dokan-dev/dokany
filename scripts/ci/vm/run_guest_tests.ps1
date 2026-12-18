<#
.SYNOPSIS
    Runs inside the CI test VM: installs Dokan, checks Driver Verifier, runs one test shard, and enforces the post-shard driver unload leak gate.

.DESCRIPTION
    Expects the C:\ci layout staged by run_vm_tests.sh:
        C:\ci\DokanSetup.exe
        C:\ci\verifier_helpers.ps1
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

    Shards (minimax-balanced across Server 2016-2025 under Driver Verifier):
        shard1: memfs x86, mirror x64 (drive, dirJunction, netUnc), mirror x86 (drive)
        shard2: real NTFS --strict gate, driver_test x64, memfs x64, mirror x64 (driveRemovable, driveMntMgr, driveRemovableMntMgr), mirror x86 (netUnc)
        driver: driver_test x64 only (for targeted local/manual runs)
        all:    everything above
#>
param(
    [ValidateSet('all', 'shard1', 'shard2', 'driver')]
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
    Move-Item -LiteralPath $tmp -Destination $Path -Force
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

function Wait-GuestSession1Task {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$TaskName,
        [Parameter(Mandatory = $true)][string]$LogPath,
        [Parameter(Mandatory = $true)][string]$PidPath,
        [Parameter(Mandatory = $true)][string]$ExitPath,
        [int]$StartTimeoutSeconds = 60,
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
    $taskPollErrors = 0
    $childPid = $null
    $childProc = $null
    $childProcExitCode = $null
    $childExited = $false
    $hasExit = $false
    $exitReason = ''

    try {
        # Phase 1: Startup window — wait until Session 1 writes its PID (or exit) file.
        # Poll Get-ScheduledTask slowly inside try/catch so transient WMI/CIM errors (e.g., 0x80070002)
        # warn and retry instead of aborting. Always enforce StartTimeoutSeconds until a handoff file appears.
        $sawTaskRunning = $false
        $lastTaskState = '<unknown>'
        $lastTaskError = ''
        $startDeadline = (Get-Date).AddSeconds($StartTimeoutSeconds)
        $nextTaskPoll = Get-Date

        while ($true) {
            Read-GuestLogChunk -Path $LogPath -ByteOffset ([ref]$offset) -Writer $LogWriter

            if (Test-Path -LiteralPath $PidPath -PathType Leaf) {
                $rawPid = Get-Content -LiteralPath $PidPath -Raw -ErrorAction SilentlyContinue
                if ($null -ne $rawPid -and $rawPid.Trim() -match '^\d+$') {
                    $childPid = [int]$rawPid.Trim()
                    break
                }
            }
            if (Test-Path -LiteralPath $ExitPath -PathType Leaf) {
                $childExited = $true
                $exitReason = 'ExitFile'
                break
            }

            $now = Get-Date
            if ($now -ge $nextTaskPoll) {
                $nextTaskPoll = $now.AddMilliseconds($TaskPollIntervalMs)
                try {
                    $state = & $GetTaskState $TaskName
                    if (-not [string]::IsNullOrWhiteSpace($state)) {
                        $lastTaskState = $state
                        if ($state -eq 'Running') { $sawTaskRunning = $true }
                    }
                } catch {
                    $taskPollErrors++
                    $lastTaskError = $_.Exception.Message
                    if ($taskPollErrors -eq 1 -or ($taskPollErrors % 5) -eq 0) {
                        [Console]::Out.Flush()
                        Write-Warning "Transient scheduled task query error #$taskPollErrors for '$TaskName': $lastTaskError"
                    }
                }
            }

            if ($sawTaskRunning -and $lastTaskState -ne 'Running' -and $lastTaskState -ne 'Queued') {
                $childExited = $true
                $exitReason = 'TaskExitedBeforePid'
                break
            }
            if ($now -gt $startDeadline) {
                $taskInfo = try { & $GetTaskInfo $TaskName } catch { $null }
                $lastResult = if ($null -ne $taskInfo -and $null -ne $taskInfo.PSObject.Properties['LastTaskResult']) {
                    $taskInfo.LastTaskResult
                } else {
                    '<unavailable>'
                }
                $errSuffix = if (-not [string]::IsNullOrEmpty($lastTaskError)) { ", LastCimError=$lastTaskError" } else { '' }
                throw "Scheduled task '$TaskName' never started Session 1 within ${StartTimeoutSeconds}s (State=$lastTaskState, LastTaskResult=$lastResult$errSuffix)."
            }

            Start-Sleep -Milliseconds $PollIntervalMs
        }

        # Phase 2: Direct OS process monitoring — zero WMI/CIM calls for the rest of the shard.
        if ($null -ne $childPid) {
            $attach = Open-GuestSession1Process `
                -ProcessId $childPid `
                -ExpectedProcessName $ExpectedProcessName `
                -GetProcessById $GetProcessById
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
                $exitFileSeenAt = $null
                while ($true) {
                    Read-GuestLogChunk -Path $LogPath -ByteOffset ([ref]$offset) -Writer $LogWriter
                    $hasExit = Test-Path -LiteralPath $ExitPath -PathType Leaf
                    if ($hasExit -and $null -eq $exitFileSeenAt) {
                        $exitFileSeenAt = Get-Date
                    }
                    if ([bool]$childProc.HasExited) {
                        $childExited = $true
                        $exitReason = 'ProcessExited'
                        break
                    }
                    if ($hasExit -and ((Get-Date) - $exitFileSeenAt).TotalSeconds -ge $ExitGraceSeconds) {
                        [Console]::Out.Flush()
                        Write-Warning "Session 1 wrote $ExitPath but PID $childPid did not exit within ${ExitGraceSeconds}s; proceeding."
                        $exitReason = 'ExitFileGraceTimeout'
                        break
                    }
                    Start-Sleep -Milliseconds $PollIntervalMs
                }
            }
        }

        # Final log drain and exit-file reconciliation.
        Read-GuestLogChunk -Path $LogPath -ByteOffset ([ref]$offset) -Writer $LogWriter
        if ($FinalDrainMs -gt 0) {
            Start-Sleep -Milliseconds $FinalDrainMs
            Read-GuestLogChunk -Path $LogPath -ByteOffset ([ref]$offset) -Writer $LogWriter
        }

        $hasExit = Test-Path -LiteralPath $ExitPath -PathType Leaf
        if ($hasExit) {
            if ($exitReason -ne 'ExitFileGraceTimeout') {
                $exitReason = 'ExitFile'
            }
        } elseif ($exitReason -eq 'ProcessExited') {
            $exitReason = 'ProcessExitedWithoutExitFile'
            $procExitCode = if ($null -ne $childProc) {
                try { $childProc.ExitCode } catch { $null }
            } else {
                $childProcExitCode
            }
            $codeDesc = if ($null -ne $procExitCode) {
                $u32 = [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$procExitCode), 0)
                "$procExitCode (0x{0:X8})" -f $u32
            } else {
                '<unknown>'
            }
            [Console]::Out.Flush()
            Write-Warning "Session 1 process (PID $childPid) exited with code $codeDesc without writing $ExitPath."
        }
    } finally {
        if ($null -ne $childProc) {
            try {
                $childProc.Dispose()
            } catch {
                Write-Verbose "Ignoring Session 1 process handle dispose error: $($_.Exception.Message)"
            }
        }
    }

    $childExit = 1
    if ($hasExit) {
        $rawExit = Get-Content -LiteralPath $ExitPath -Raw -ErrorAction SilentlyContinue
        if ($null -ne $rawExit -and $rawExit.Trim() -match '^-?\d+$') {
            $childExit = [int]$rawExit.Trim()
        }
    }
    return @{
        ExitCode       = $childExit
        ChildPid       = $childPid
        ChildExited    = $childExited
        SawExitFile    = $hasExit
        ExitReason     = $exitReason
        TaskPollErrors = $taskPollErrors
    }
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
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Hours 2)
    Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null

    $childExited = $false
    $waitResult = $null
    try {
        Start-ScheduledTask -TaskName $taskName
        $waitResult = Wait-GuestSession1Task `
            -TaskName $taskName `
            -LogPath $logPath `
            -PidPath $pidPath `
            -ExitPath $exitPath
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
        [Parameter(Mandatory = $true)][string]$DirectoryPath
    )
    if (-not ('NtObjectDirectory' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class NtObjectDirectory {
    const uint DIRECTORY_QUERY = 0x0001;
    const uint SYMBOLIC_LINK_QUERY = 0x0001;
    const uint OBJ_CASE_INSENSITIVE = 0x00000040;
    const uint STATUS_SUCCESS = 0x00000000;
    const uint STATUS_MORE_ENTRIES = 0x00000105;
    const uint STATUS_NO_MORE_ENTRIES = 0x8000001A;
    const uint STATUS_BUFFER_TOO_SMALL = 0xC0000023;
    [StructLayout(LayoutKind.Sequential)]
    public struct UNICODE_STRING {
        public ushort Length;
        public ushort MaximumLength;
        public IntPtr Buffer;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct OBJECT_ATTRIBUTES {
        public int Length;
        public IntPtr RootDirectory;
        public IntPtr ObjectName;
        public uint Attributes;
        public IntPtr SecurityDescriptor;
        public IntPtr SecurityQualityOfService;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct OBJECT_DIRECTORY_INFORMATION {
        public UNICODE_STRING Name;
        public UNICODE_STRING TypeName;
    }
    [DllImport("ntdll.dll")]
    static extern uint NtOpenDirectoryObject(out IntPtr handle, uint access, ref OBJECT_ATTRIBUTES attrs);
    [DllImport("ntdll.dll")]
    static extern uint NtQueryDirectoryObject(
        IntPtr handle, IntPtr buffer, uint length,
        [MarshalAs(UnmanagedType.U1)] bool returnSingleEntry,
        [MarshalAs(UnmanagedType.U1)] bool restartScan,
        ref uint context, out uint returnLength);
    [DllImport("ntdll.dll")]
    static extern uint NtOpenSymbolicLinkObject(out IntPtr handle, uint access, ref OBJECT_ATTRIBUTES attrs);
    [DllImport("ntdll.dll")]
    static extern uint NtQuerySymbolicLinkObject(IntPtr handle, ref UNICODE_STRING target, out uint returnedLength);
    [DllImport("ntdll.dll")]
    static extern uint NtClose(IntPtr handle);

    static string TryQuerySymbolicLinkTarget(IntPtr dirHandle, string linkName) {
        if (string.IsNullOrEmpty(linkName) || linkName.Length > (ushort.MaxValue - 2) / 2) {
            return null;
        }
        IntPtr linkBuf = IntPtr.Zero;
        IntPtr linkNamePtr = IntPtr.Zero;
        IntPtr linkHandle = IntPtr.Zero;
        IntPtr targetBuf = IntPtr.Zero;
        try {
            linkBuf = Marshal.StringToHGlobalUni(linkName);
            linkNamePtr = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UNICODE_STRING)));
            var ustr = new UNICODE_STRING {
                Length = (ushort)(linkName.Length * 2),
                MaximumLength = (ushort)((linkName.Length + 1) * 2),
                Buffer = linkBuf
            };
            Marshal.StructureToPtr(ustr, linkNamePtr, false);
            var attrs = new OBJECT_ATTRIBUTES {
                Length = Marshal.SizeOf(typeof(OBJECT_ATTRIBUTES)),
                RootDirectory = dirHandle,
                ObjectName = linkNamePtr,
                Attributes = OBJ_CASE_INSENSITIVE,
                SecurityDescriptor = IntPtr.Zero,
                SecurityQualityOfService = IntPtr.Zero
            };
            if (NtOpenSymbolicLinkObject(out linkHandle, SYMBOLIC_LINK_QUERY, ref attrs) != STATUS_SUCCESS) {
                return null;
            }
            uint targetCap = 2048;
            for (int attempt = 0; attempt < 2; attempt++) {
                targetBuf = Marshal.AllocHGlobal((int)targetCap);
                var target = new UNICODE_STRING {
                    Length = 0,
                    MaximumLength = (ushort)targetCap,
                    Buffer = targetBuf
                };
                uint needed;
                uint st = NtQuerySymbolicLinkObject(linkHandle, ref target, out needed);
                if (st == STATUS_SUCCESS && target.Length > 0) {
                    return Marshal.PtrToStringUni(target.Buffer, target.Length / 2);
                }
                if (st == STATUS_BUFFER_TOO_SMALL && needed > targetCap && needed <= 65534) {
                    Marshal.FreeHGlobal(targetBuf);
                    targetBuf = IntPtr.Zero;
                    targetCap = needed;
                    continue;
                }
                return null;
            }
            return null;
        } finally {
            if (targetBuf != IntPtr.Zero) Marshal.FreeHGlobal(targetBuf);
            if (linkHandle != IntPtr.Zero) NtClose(linkHandle);
            if (linkNamePtr != IntPtr.Zero) Marshal.FreeHGlobal(linkNamePtr);
            if (linkBuf != IntPtr.Zero) Marshal.FreeHGlobal(linkBuf);
        }
    }

    public static string[] List(string path) {
        if (string.IsNullOrEmpty(path) || path.Length > (ushort.MaxValue - 2) / 2) {
            throw new ArgumentOutOfRangeException("path", "Directory path must be non-empty and fit in UNICODE_STRING.");
        }
        IntPtr pathBuf = IntPtr.Zero;
        IntPtr namePtr = IntPtr.Zero;
        IntPtr dirHandle = IntPtr.Zero;
        IntPtr queryBuf = IntPtr.Zero;
        try {
            pathBuf = Marshal.StringToHGlobalUni(path);
            namePtr = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UNICODE_STRING)));
            var ustr = new UNICODE_STRING {
                Length = (ushort)(path.Length * 2),
                MaximumLength = (ushort)((path.Length + 1) * 2),
                Buffer = pathBuf
            };
            Marshal.StructureToPtr(ustr, namePtr, false);
            var attrs = new OBJECT_ATTRIBUTES {
                Length = Marshal.SizeOf(typeof(OBJECT_ATTRIBUTES)),
                RootDirectory = IntPtr.Zero,
                ObjectName = namePtr,
                Attributes = OBJ_CASE_INSENSITIVE,
                SecurityDescriptor = IntPtr.Zero,
                SecurityQualityOfService = IntPtr.Zero
            };
            uint st = NtOpenDirectoryObject(out dirHandle, DIRECTORY_QUERY, ref attrs);
            if (st != STATUS_SUCCESS) {
                throw new InvalidOperationException(string.Format("NtOpenDirectoryObject('{0}') failed: 0x{1:X8}", path, st));
            }
            var names = new List<string>();
            uint bufSize = 65536;
            queryBuf = Marshal.AllocHGlobal((int)bufSize);
            uint context = 0;
            bool restart = true;
            int entrySize = Marshal.SizeOf(typeof(OBJECT_DIRECTORY_INFORMATION));
            while (true) {
                uint retLen;
                st = NtQueryDirectoryObject(dirHandle, queryBuf, bufSize, false, restart, ref context, out retLen);
                if (st == STATUS_BUFFER_TOO_SMALL && retLen > bufSize && retLen <= 4 * 1024 * 1024) {
                    Marshal.FreeHGlobal(queryBuf);
                    queryBuf = IntPtr.Zero;
                    bufSize = retLen;
                    queryBuf = Marshal.AllocHGlobal((int)bufSize);
                    continue;
                }
                if (st == STATUS_NO_MORE_ENTRIES) {
                    break;
                }
                if (st != STATUS_SUCCESS && st != STATUS_MORE_ENTRIES) {
                    throw new InvalidOperationException(string.Format("NtQueryDirectoryObject('{0}') failed: 0x{1:X8}", path, st));
                }
                restart = false;
                int validBytes = (retLen > 0 && retLen < bufSize) ? (int)retLen : (int)bufSize;
                for (int offset = 0; offset + entrySize <= validBytes; offset += entrySize) {
                    var info = (OBJECT_DIRECTORY_INFORMATION)Marshal.PtrToStructure(
                        IntPtr.Add(queryBuf, offset), typeof(OBJECT_DIRECTORY_INFORMATION));
                    if (info.Name.Buffer == IntPtr.Zero && info.TypeName.Buffer == IntPtr.Zero) {
                        break;
                    }
                    if (info.Name.Buffer != IntPtr.Zero && info.Name.Length > 0) {
                        string entryName = Marshal.PtrToStringUni(info.Name.Buffer, info.Name.Length / 2);
                        string typeName = (info.TypeName.Buffer != IntPtr.Zero && info.TypeName.Length > 0)
                            ? Marshal.PtrToStringUni(info.TypeName.Buffer, info.TypeName.Length / 2)
                            : null;
                        if (string.Equals(typeName, "SymbolicLink", StringComparison.OrdinalIgnoreCase)) {
                            string target = TryQuerySymbolicLinkTarget(dirHandle, entryName);
                            if (!string.IsNullOrEmpty(target)) {
                                names.Add(entryName + " -> " + target);
                                continue;
                            }
                        }
                        names.Add(entryName);
                    }
                }
                if (st == STATUS_SUCCESS) {
                    break;
                }
            }
            return names.ToArray();
        } finally {
            if (queryBuf != IntPtr.Zero) Marshal.FreeHGlobal(queryBuf);
            if (dirHandle != IntPtr.Zero) NtClose(dirHandle);
            if (namePtr != IntPtr.Zero) Marshal.FreeHGlobal(namePtr);
            if (pathBuf != IntPtr.Zero) Marshal.FreeHGlobal(pathBuf);
        }
    }
}
'@
    }
    return [NtObjectDirectory]::List($DirectoryPath)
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
        if ($candidate -match '(?i)^Dokan' -or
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
    $os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $sessionId = (Get-Process -Id $PID).SessionId
    Write-Host "=== $($os.ProductName), build $($os.CurrentBuildNumber).$($os.UBR), Session $sessionId, shard $Shard ===" -ForegroundColor Cyan

    # The image clears the pagefile at shutdown only so the bake compacts well; skip that for test VMs.
    Set-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management' -Name 'ClearPageFileAtShutdown' -Type DWord -Value 0
    # Keep MEMORY.DMP when free space on the 20 GiB VM disk is below Windows' default auto-delete threshold.
    Set-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl' -Name 'AlwaysKeepMemoryDump' -Type DWord -Value 1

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
    Assert-DriverVerifierActive -QueryOutput $verifierState

    if ($SimulateHang) {
        Write-Host '=== Self-test: blocking so the host detects a hang and injects an NMI ===' -ForegroundColor Yellow
        Start-Sleep -Seconds 3600
        throw 'The host did not interrupt the simulated hang.'
    }
    if ($SimulateBugCheck) {
        Write-Host '=== Self-test: raising BugCheck 0xDEADDEAD ===' -ForegroundColor Yellow
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class CrashTrigger {
    [DllImport("ntdll.dll")]
    static extern uint RtlAdjustPrivilege(int privilege, bool enable, bool currentThread, out bool enabled);
    [DllImport("ntdll.dll")]
    static extern uint NtRaiseHardError(uint status, uint parameterCount, uint stringMask, IntPtr parameters, uint responseOption, out uint response);
    public static void BugCheck() {
        bool enabled;
        uint response;
        RtlAdjustPrivilege(19 /* SeShutdownPrivilege */, true, false, out enabled);
        NtRaiseHardError(0xDEADDEAD, 0, 0, IntPtr.Zero, 6 /* OptionShutdownSystem */, out response);
    }
}
'@
        [CrashTrigger]::BugCheck()
        throw 'NtRaiseHardError returned without crashing the system.'
    }

    # Normalize token privileges to match an interactive elevated administrator (only SeChangeNotify,
    # SeImpersonate and SeCreateGlobal enabled; all others remain present-but-disabled so tools that
    # need them can re-enable them on demand, while Kernel32 FILE_OPEN_FOR_BACKUP_INTENT never silently
    # bypasses deny DACLs in security tests).
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
public static class TokenPrivileges {
    const uint SE_PRIVILEGE_ENABLED = 0x2;
    const uint TOKEN_ADJUST_PRIVILEGES = 0x20, TOKEN_QUERY = 0x8;
    const int TokenPrivilegesClass = 3;
    const int ERROR_INSUFFICIENT_BUFFER = 122;
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("advapi32.dll", SetLastError = true)]
    static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError = true)]
    static extern bool GetTokenInformation(IntPtr token, int infoClass, IntPtr info, int length, out int returnLength);
    [DllImport("advapi32.dll", SetLastError = true)]
    static extern bool AdjustTokenPrivileges(IntPtr token, bool disableAll, IntPtr newState, int length, IntPtr previous, IntPtr returnLength);
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool LookupPrivilegeNameW(string system, ref long luid, StringBuilder name, ref int length);

    // Disables every enabled privilege whose name is not in 'keep'; returns the names it disabled.
    public static string[] DisableAllExcept(string[] keep) {
        IntPtr token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, out token)) throw new Win32Exception();
        var disabled = new List<string>();
        IntPtr info = IntPtr.Zero;
        try {
            int length;
            if (!GetTokenInformation(token, TokenPrivilegesClass, IntPtr.Zero, 0, out length)) {
                int err = Marshal.GetLastWin32Error();
                if (err != ERROR_INSUFFICIENT_BUFFER || length <= 0) throw new Win32Exception(err);
            }
            info = Marshal.AllocHGlobal(length);
            if (!GetTokenInformation(token, TokenPrivilegesClass, info, length, out length)) throw new Win32Exception();
            int count = Marshal.ReadInt32(info);
            for (int i = 0; i < count; i++) {
                IntPtr entry = IntPtr.Add(info, 4 + i * 12);  // TOKEN_PRIVILEGES: count, then LUID_AND_ATTRIBUTES[]
                long luid = Marshal.ReadInt64(entry);
                uint attributes = (uint)Marshal.ReadInt32(IntPtr.Add(entry, 8));
                if ((attributes & SE_PRIVILEGE_ENABLED) == 0) continue;
                var name = new StringBuilder(64);
                int nameLength = name.Capacity;
                string privilege = LookupPrivilegeNameW(null, ref luid, name, ref nameLength) ? name.ToString() : luid.ToString();
                if (Array.IndexOf(keep, privilege) >= 0) continue;
                IntPtr state = Marshal.AllocHGlobal(16);
                try {
                    Marshal.WriteInt32(state, 1);
                    Marshal.WriteInt64(IntPtr.Add(state, 4), luid);
                    Marshal.WriteInt32(IntPtr.Add(state, 12), 0);
                    if (!AdjustTokenPrivileges(token, false, state, 0, IntPtr.Zero, IntPtr.Zero)) throw new Win32Exception();
                    int adjustErr = Marshal.GetLastWin32Error();
                    if (adjustErr != 0) throw new Win32Exception(adjustErr);
                } finally {
                    Marshal.FreeHGlobal(state);
                }
                disabled.Add(privilege);
            }
        } finally {
            if (info != IntPtr.Zero) Marshal.FreeHGlobal(info);
            CloseHandle(token);
        }
        return disabled.ToArray();
    }
}
'@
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

    if ($Shard -in @('all', 'shard2')) {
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

    if ($Shard -in @('all', 'shard2', 'driver')) {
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
    }

    Push-Location 'C:\ci\repo\samples'
    try {
        switch ($Shard) {
            'shard1' {
                .\memfs_test.ps1 -Memfs @($memfsX86) @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX64) -ConfigNames @('drive', 'dirJunction', 'netUnc') @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX86) -ConfigNames @('drive') @fsTestArgs
            }
            'shard2' {
                .\memfs_test.ps1 -Memfs @($memfsX64) @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX64) -ConfigNames @('driveRemovable', 'driveMntMgr', 'driveRemovableMntMgr') @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX86) -ConfigNames @('netUnc') @fsTestArgs
            }
            'all' {
                .\memfs_test.ps1 -Memfs $memfs @fsTestArgs
                .\mirror_test.ps1 -Mirrors @($mirrorX64) @fsTestArgs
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
    Assert-DriverVerifierFlags -Output $postVerifier -Context 'Driver Verifier /query (post-unload)'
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
    if (-not [string]::IsNullOrWhiteSpace($ExitFile)) {
        Write-AtomicAsciiFile -Path $ExitFile -Value "$scriptExit"
    }
}
exit $scriptExit
