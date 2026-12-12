<#
.SYNOPSIS
    Runs inside the CI benchmark VM: resets Driver Verifier before reboot, then
    installs Dokan 3.x and executes scripts/run_bench.ps1 from a JSON config.

.DESCRIPTION
    Invoked in two phases by scripts/ci/vm/run_vm_bench.sh:
      1. -Phase ResetVerifier
         Clears Driver Verifier settings baked into the CI VM image so a clean
         reboot boots with zero active Verifier drivers.
      2. -Phase RunBenchmarks -ConfigPath C:\ci\bench_config.json
         Confirms Driver Verifier is inactive, installs Dokan 3.x via
         dokanctl.exe /i d (when dokan3_* targets are requested), invokes
         C:\ci\repo\scripts\run_bench.ps1 -NoBuild -SkipReport, and checks for
         BugCheck events.
#>
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('ResetVerifier', 'RunBenchmarks')]
    [string]$Phase,
    [string]$ConfigPath = 'C:\ci\bench_config.json'
)

$ErrorActionPreference = 'Stop'

function Invoke-NativeText {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param([Parameter(Mandatory = $true)][scriptblock]$Command)

    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $lines = @(& $Command 2>&1 | ForEach-Object { "$_" })
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevPref
    }
    return @{
        ExitCode = $code
        Output   = ($lines -join "`n").Trim()
    }
}

function Assert-NoGuestBugCheck {
    [CmdletBinding()]
    param()

    $bugChecks = Get-WinEvent -FilterHashtable @{
        LogName      = 'System'
        Id           = 1001
        ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting'
    } -ErrorAction SilentlyContinue
    if ($bugChecks) {
        $bugChecks | Format-List TimeCreated, Message | Out-String | Write-Host
        throw 'BugCheck event found in the System event log.'
    }
}

function Reset-GuestDriverVerifier {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param()

    if (-not $PSCmdlet.ShouldProcess('Driver Verifier', 'Reset configured drivers and clear registry settings')) {
        return
    }

    $mmKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management'
    # Skip pagefile zeroing on shutdown so the verifier-reset reboot stays fast.
    Set-ItemProperty -Path $mmKey -Name 'ClearPageFileAtShutdown' -Type DWord -Value 0

    $bcd = Invoke-NativeText { & bcdedit.exe /enum '{current}' }
    if ($bcd.ExitCode -ne 0 -or $bcd.Output -notmatch 'testsigning\s+Yes') {
        throw 'Test signing is not enabled in this CI VM image.'
    }

    Write-Host '=== Resetting Driver Verifier settings before reboot ==='
    $res = Invoke-NativeText { & verifier.exe /reset }
    Write-Host "verifier /reset exit=$($res.ExitCode): $($res.Output)"
    # verifier.exe returns 0 (changed/clean) or 2 (reboot required / no settings changed).
    if ($res.ExitCode -ne 0 -and $res.ExitCode -ne 2) {
        throw "verifier.exe /reset failed with exit code $($res.ExitCode)."
    }

    foreach ($propName in @('VerifyDrivers', 'VerifyDriverLevel', 'VerifierSettingState')) {
        Remove-ItemProperty -Path $mmKey -Name $propName -ErrorAction SilentlyContinue
    }
    Write-Host 'Driver Verifier settings cleared; ready for reboot.'
}

function Assert-DriverVerifierRegistryClean {
    [CmdletBinding()]
    param([string]$StageLabel = 'post-reboot')

    $mmKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management'
    $props = Get-ItemProperty -Path $mmKey -ErrorAction SilentlyContinue
    if (-not $props) {
        return
    }
    if (-not [string]::IsNullOrWhiteSpace([string]$props.VerifyDrivers)) {
        throw "Driver Verifier registry VerifyDrivers is still set ($StageLabel): '$($props.VerifyDrivers)'."
    }
    if ($null -ne $props.VerifyDriverLevel -and [int]$props.VerifyDriverLevel -ne 0) {
        throw "Driver Verifier registry VerifyDriverLevel is non-zero ($StageLabel): $($props.VerifyDriverLevel)."
    }
    if ($props.VerifierSettingState -is [byte[]] -and
        @($props.VerifierSettingState | Where-Object { $_ -ne 0 }).Count -gt 0) {
        throw "Driver Verifier registry VerifierSettingState has non-zero bits ($StageLabel)."
    }
}

function Assert-GuestDriverVerifierInactive {
    [CmdletBinding()]
    param([string]$StageLabel = 'post-reboot')

    Assert-DriverVerifierRegistryClean -StageLabel $StageLabel

    $q = Invoke-NativeText { & verifier.exe /query }
    if ($q.ExitCode -ne 0 -and $q.ExitCode -ne 2) {
        throw "verifier.exe /query failed ($StageLabel) with exit code $($q.ExitCode): $($q.Output)"
    }
    $flagsMatch = [regex]::Match($q.Output, 'Verifier Flags:\s*0x([0-9a-fA-F]+)', 'IgnoreCase')
    if ($flagsMatch.Success -and [Convert]::ToUInt32($flagsMatch.Groups[1].Value, 16) -ne 0) {
        throw "Driver Verifier runtime flags are non-zero ($StageLabel): 0x$($flagsMatch.Groups[1].Value)."
    }
    foreach ($line in ($q.Output -split "`r?`n")) {
        if ($line -match '^\s*(MODULE|Name):\s+(\S+)') {
            throw "Driver Verifier is still active ($StageLabel; detected: '$($line.Trim())')."
        }
    }
    Write-Host "Verified: Driver Verifier is inactive ($StageLabel)."
}

function Set-BenchVmPerformanceHygiene {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param()

    if (-not $PSCmdlet.ShouldProcess('Benchmark VM', 'Activate High Performance power plan and stop noisy background services')) {
        return
    }

    Write-Host '=== Configuring ephemeral CI VM for low-noise benchmarking ==='
    $pwr = Invoke-NativeText { & powercfg.exe /setactive SCHEME_MIN }
    Write-Host "powercfg /setactive SCHEME_MIN exit=$($pwr.ExitCode)"

    foreach ($svcName in @('WSearch', 'SysMain', 'wuauserv', 'UsoSvc', 'TrustedInstaller', 'DiagTrack')) {
        $svc = Get-Service -Name $svcName -ErrorAction SilentlyContinue
        if ($svc -and $svc.Status -eq [System.ServiceProcess.ServiceControllerStatus]::Running) {
            Stop-Service -Name $svcName -Force -ErrorAction SilentlyContinue
            Write-Host "Stopped noisy background service: $svcName"
        }
    }

    $fltmc = Invoke-NativeText { & fltmc.exe filters }
    if ($fltmc.ExitCode -eq 0 -and -not [string]::IsNullOrWhiteSpace($fltmc.Output)) {
        Write-Host "=== Loaded filesystem minifilters (fltmc filters) ===`n$($fltmc.Output)"
    }
}

function Install-StagedDokan3Driver {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Dokan3Dir)

    $sysSrc = Join-Path $Dokan3Dir 'dokan3.sys'
    $dllSrc = Join-Path $Dokan3Dir 'dokan3.dll'
    $npSrc = Join-Path $Dokan3Dir 'dokannp3.dll'
    $ctlExe = Join-Path $Dokan3Dir 'dokanctl.exe'
    foreach ($required in @($sysSrc, $dllSrc, $npSrc, $ctlExe)) {
        if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
            throw "Required Dokan 3.x payload file missing: $required"
        }
    }

    Write-Host "=== Installing Dokan 3.x driver from $Dokan3Dir ==="
    Copy-Item -LiteralPath $sysSrc -Destination 'C:\Windows\System32\drivers\dokan3.sys' -Force
    Copy-Item -LiteralPath $dllSrc -Destination 'C:\Windows\System32\dokan3.dll' -Force
    Copy-Item -LiteralPath $npSrc -Destination 'C:\Windows\System32\dokannp3.dll' -Force

    $inst = Invoke-NativeText { & $ctlExe /i d }
    Write-Host $inst.Output
    if ($inst.ExitCode -ne 0) {
        throw "dokanctl.exe /i d failed with exit code $($inst.ExitCode)."
    }

    $svc = Get-Service -Name 'dokan3' -ErrorAction SilentlyContinue
    if (-not $svc -or $svc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running) {
        $state = if ($svc) { $svc.Status } else { 'missing' }
        throw "dokan3 driver service is not Running after installation (state: $state)."
    }
    Write-Host 'dokan3 kernel driver service is Running.'
}

function Add-OptionalBenchParam {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][hashtable]$Params,
        [Parameter(Mandatory = $true)]$Config
    )

    $scalarSpecs = @(
        @{ Key = 'Filter';               Val = [string]$Config.filter;                    Include = (-not [string]::IsNullOrWhiteSpace([string]$Config.filter)) },
        @{ Key = 'Reps';                 Val = $Config.reps;                              Include = ($null -ne $Config.reps -and [int]$Config.reps -gt 0) },
        @{ Key = 'WarmupReps';           Val = $Config.warmup_reps;                       Include = ($null -ne $Config.warmup_reps -and [int]$Config.warmup_reps -ge 0) },
        @{ Key = 'TargetRepMs';          Val = $Config.target_rep_ms;                     Include = ($null -ne $Config.target_rep_ms -and [int]$Config.target_rep_ms -gt 0) },
        @{ Key = 'IoFileMb';             Val = $Config.io_file_mb;                        Include = ($null -ne $Config.io_file_mb -and [int]$Config.io_file_mb -gt 0) },
        @{ Key = 'Seed';                 Val = [string]$Config.seed;                      Include = (-not [string]::IsNullOrWhiteSpace([string]$Config.seed)) },
        @{ Key = 'MemfsCaseInsensitive'; Val = $true;                                     Include = [bool]$Config.memfs_case_insensitive },
        @{ Key = 'MirrorImpersonate';    Val = $true;                                     Include = [bool]$Config.mirror_impersonate },
        @{ Key = 'ExtraTargetLabel';     Val = [string]$Config.extra_target_label;        Include = (-not [string]::IsNullOrWhiteSpace([string]$Config.extra_target_label)) }
    )
    foreach ($spec in $scalarSpecs) {
        if ($spec.Include) {
            $Params[$spec.Key] = $spec.Val
        }
    }

    foreach ($arrSpec in @(
        @{ Key = 'Dokan3MemfsExtraArgs';  Raw = $Config.dokan3_memfs_extra_args },
        @{ Key = 'Dokan3MirrorExtraArgs'; Raw = $Config.dokan3_mirror_extra_args }
    )) {
        $items = @($arrSpec.Raw | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
        if ($items.Count -gt 0) {
            $Params[$arrSpec.Key] = $items
        }
    }
}

function Get-RunBenchParameterMap {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param([Parameter(Mandatory = $true)]$Config)

    $targets = @($Config.targets | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    if ($targets.Count -eq 0) {
        throw 'bench_config.json must contain at least one target.'
    }

    $params = @{
        Profile               = [string]$Config.profile
        Targets               = $targets
        OutputDir             = 'C:\ci\bench-results'
        ScratchDir            = 'C:\DokanBenchScratch'
        BenchExe              = 'C:\ci\dokan_bench.exe'
        Dokan3Dir             = 'C:\ci\dokan3'
        CacheDir              = 'C:\ci\bench-cache'
        NoBuild               = $true
        SkipReport            = $true
        AddDefenderExclusions = $true
    }
    if (@($targets | Where-Object { $_ -like 'dokan2_*' }).Count -gt 0) {
        $params['EnsureDokan2'] = $true
    }
    Add-OptionalBenchParam -Params $params -Config $Config
    return $params
}

$os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
Write-Host "=== $($os.ProductName), build $($os.CurrentBuildNumber).$($os.UBR), phase=$Phase ==="

if ($Phase -eq 'ResetVerifier') {
    Reset-GuestDriverVerifier
    exit 0
}

Assert-GuestDriverVerifierInactive
Set-BenchVmPerformanceHygiene

if (-not (Test-Path -LiteralPath $ConfigPath -PathType Leaf)) {
    throw "Benchmark config file not found: $ConfigPath"
}
$config = [System.IO.File]::ReadAllText($ConfigPath) | ConvertFrom-Json
$benchParams = Get-RunBenchParameterMap -Config $config

if (@($benchParams['Targets'] | Where-Object { $_ -like 'dokan3_*' }).Count -gt 0) {
    Install-StagedDokan3Driver -Dokan3Dir 'C:\ci\dokan3'
    Assert-GuestDriverVerifierInactive -StageLabel 'post-dokan3-load'
}

Remove-Item -LiteralPath 'C:\ci\bench-results' -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "=== Running scripts\run_bench.ps1 (profile=$($benchParams['Profile']), targets=$($benchParams['Targets'] -join ',')) ==="
& 'C:\ci\repo\scripts\run_bench.ps1' @benchParams
Assert-NoGuestBugCheck
Write-Host '=== Guest benchmark run completed cleanly ==='
exit 0
