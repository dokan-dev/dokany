<#
.SYNOPSIS
    Runs side-by-side Dokan v2 vs. v3 vs. raw NTFS benchmarks using dokan_bench.exe
    and generates a noise-aware Markdown + JSON comparison report.

.DESCRIPTION
    Orchestrates repeatable local VM and CI runs across:
      - ntfs           : raw NTFS scratch directory on the backing volume
      - dokan2_memfs   : pinned Dokan 2.x sample memfs.exe
      - dokan2_mirror  : pinned Dokan 2.x sample mirror.exe (/a 4096 /k 512)
      - dokan3_memfs   : Dokan 3.x memfs.exe (/b by default for v2 parity)
      - dokan3_mirror  : Dokan 3.x mirror.exe (/a 4096 /k 512)
      - optional extra Dokan 3.x target(s) via -Dokan3MemfsExtraArgs /
        -Dokan3MirrorExtraArgs and -ExtraTargetLabel (e.g., cache ON vs OFF).

    Reuses scripts/build_helper.ps1, scripts/cmake_test_helper.ps1, and
    scripts/fstest_common.ps1 without modifying them.
#>
[CmdletBinding()]
param(
    [ValidateSet('quick', 'standard', 'full')]
    [string]$Profile = 'standard',
    [ValidateSet('ntfs', 'dokan2_memfs', 'dokan2_mirror', 'dokan3_memfs', 'dokan3_mirror')]
    [string[]]$Targets = @('ntfs', 'dokan2_memfs', 'dokan2_mirror', 'dokan3_memfs', 'dokan3_mirror'),
    [string]$OutputDir = '',
    [string]$ScratchDir = 'C:\DokanBenchScratch',
    [string]$DriveLetter = 'M',
    [string]$BenchExe = '',
    [string]$Dokan3Dir = '',
    [string]$Dokan2Dir = '',
    [string]$CacheDir = '',
    [string]$PythonExe = '',
    [switch]$EnsureDokan2,
    [switch]$NoBuild,
    [switch]$MemfsCaseInsensitive,
    [switch]$MirrorImpersonate,
    [string[]]$Dokan3MemfsExtraArgs = @(),
    [string[]]$Dokan3MirrorExtraArgs = @(),
    [ValidatePattern('^[A-Za-z0-9_-]+$')]
    [string]$ExtraTargetLabel = 'extra',
    [string]$Filter = '',
    [int]$Rounds = 0,
    [int]$Reps = 0,
    [int]$WarmupReps = -1,
    [int]$TargetRepMs = 0,
    [int]$IoFileMb = 0,
    [int]$ColdWaitMs = -1,
    [string]$Seed = '',
    [int]$QuiesceSeconds = 3,
    [switch]$AddDefenderExclusions,
    [switch]$AllowDriverVerifier,
    [switch]$SkipReport,
    [switch]$FailOnRegression
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path -Path $PSScriptRoot -ChildPath 'build_helper.ps1')
. (Join-Path -Path $PSScriptRoot -ChildPath 'cmake_test_helper.ps1')
. (Join-Path -Path $PSScriptRoot -ChildPath 'fstest_common.ps1')

function Test-DriverVerifierRegistryHygiene {
    [CmdletBinding()]
    param([switch]$AllowVerifier)

    $findings = @()
    $regPath = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management'
    try {
        $props = Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue
        if ($props -and -not [string]::IsNullOrWhiteSpace([string]$props.VerifyDrivers)) {
            $regDrivers = @(([string]$props.VerifyDrivers).Trim() -split '\s+' | Where-Object { $_ })
            if ($regDrivers.Count -gt 0) {
                $findings += "VerifyDrivers=$($regDrivers -join ', ')"
            }
        }
        if ($props -and ($props.VerifierSettingState -is [byte[]]) -and
            (@($props.VerifierSettingState | Where-Object { $_ -ne 0 }).Count -gt 0)) {
            $findings += 'VerifierSettingState has non-zero bits'
        }
    } catch {
        Write-Verbose "Registry Driver Verifier probe skipped: $($_.Exception.Message)"
    }

    if ($findings.Count -eq 0) {
        return
    }
    $msg = "Driver Verifier is configured in registry ($($findings -join '; ')). " +
        'SpecialPool and IRQL checks severely distort benchmark timing. ' +
        "Run 'verifier /reset' in an elevated prompt and reboot before benchmarking, " +
        'or pass -AllowDriverVerifier to override.'
    if (-not $AllowVerifier) {
        throw $msg
    }
    Write-Warning $msg
}

function Test-DriverVerifierBinaryHygiene {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$BenchExePath,
        [switch]$AllowVerifier
    )

    $global:LASTEXITCODE = 0
    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = @(& $BenchExePath --check-verifier 2>&1 | ForEach-Object { "$_" })
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevPref
    }

    $text = ($output -join [Environment]::NewLine).Trim()
    if ($rc -eq 0) {
        if (-not [string]::IsNullOrWhiteSpace($text)) {
            Write-Output $text | Out-Host
        }
        return
    }
    if ($rc -eq 1) {
        $msg = if (-not [string]::IsNullOrWhiteSpace($text)) { $text } else { 'Driver Verifier is configured or active.' }
        $msg += ' Pass -AllowDriverVerifier to override.'
        if (-not $AllowVerifier) {
            throw $msg
        }
        Write-Warning $msg
        return
    }
    throw "dokan_bench.exe --check-verifier failed unexpectedly with exit code ${rc}: $text"
}

function Resolve-BenchRoundCount {
    [CmdletBinding()]
    [OutputType([int])]
    param(
        [int]$RequestedRounds,
        [Parameter(Mandatory = $true)][string[]]$TargetList,
        [bool]$HasMemfsExtra = $false,
        [bool]$HasMirrorExtra = $false
    )

    if ($RequestedRounds -lt 0) {
        throw "Invalid -Rounds value '$RequestedRounds' (expected 0 for auto, or a positive integer)."
    }
    if ($RequestedRounds -gt 0) {
        return $RequestedRounds
    }
    $uniqueTargets = @($TargetList | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -Unique)
    $effectiveCount = $uniqueTargets.Count
    if ($HasMemfsExtra -and ($uniqueTargets -contains 'dokan3_memfs')) {
        $effectiveCount++
    }
    if ($HasMirrorExtra -and ($uniqueTargets -contains 'dokan3_mirror')) {
        $effectiveCount++
    }
    if ($effectiveCount -ge 2) {
        return 6
    }
    return 1
}

function Get-BenchRoundTargetOrder {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string[]]$TargetList,
        [Parameter(Mandatory = $true)][int]$RoundIndex
    )

    # Group v2/v3 siblings adjacently and reverse on even rounds (A/B then B/A).
    $canonical = @('ntfs', 'dokan2_memfs', 'dokan3_memfs', 'dokan2_mirror', 'dokan3_mirror')
    $ordered = New-Object System.Collections.Generic.List[string]
    foreach ($name in $canonical) {
        if ($TargetList -contains $name) {
            $ordered.Add($name)
        }
    }
    foreach ($name in $TargetList) {
        if (-not [string]::IsNullOrWhiteSpace($name) -and ($ordered -notcontains $name)) {
            $ordered.Add($name)
        }
    }
    $arr = [string[]]$ordered.ToArray()
    if (($RoundIndex % 2) -eq 0) {
        [Array]::Reverse($arr)
    }
    return $arr
}

function Resolve-BenchExecutable {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$RepoRoot,
        [AllowEmptyString()][string]$ExplicitPath = '',
        [AllowEmptyString()][string]$CacheDirectory = '',
        [switch]$NoBuildFlag
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        return Resolve-DokanSingleExecutablePath -Path $ExplicitPath -ParameterName 'BenchExe'
    }

    $candidates = @(
        (Join-Path $RepoRoot 'tests\bench\build\bin\Release\dokan_bench.exe'),
        (Join-Path $RepoRoot 'tests\bench\build\Release\dokan_bench.exe'),
        (Join-Path $RepoRoot 'tests\bench\build\dokan_bench.exe')
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return Resolve-DokanSingleExecutablePath -Path $candidate -ParameterName 'BenchExe'
        }
    }

    if ($NoBuildFlag) {
        throw "dokan_bench.exe not found (searched: $($candidates -join ', ')) and -NoBuild was specified."
    }

    Write-Output 'dokan_bench.exe not found; building Release binary via scripts\build_bench.ps1...' | Out-Host
    $resolvedBuildCache = if (-not [string]::IsNullOrWhiteSpace($CacheDirectory)) {
        Resolve-CallerPath -Path $CacheDirectory
    } else {
        ''
    }
    $buildScript = Join-Path $RepoRoot 'scripts\build_bench.ps1'
    Push-Location -LiteralPath $RepoRoot
    try {
        $buildParams = @{
            Configuration   = 'Release'
            VerifyStaticCrt = $true
        }
        if (-not [string]::IsNullOrWhiteSpace($resolvedBuildCache)) {
            $buildParams['CacheDir'] = $resolvedBuildCache
        }
        Invoke-DokanExternal { & $buildScript @buildParams } | Out-Host
    } finally {
        Pop-Location
    }
    $built = Join-Path $RepoRoot 'tests\bench\build\bin\Release\dokan_bench.exe'
    return Resolve-DokanSingleExecutablePath -Path $built -ParameterName 'BenchExe'
}

function Get-DokanDllVersion {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$InstallDir,
        [Parameter(Mandatory = $true)][string]$DllName
    )

    $dllCandidates = @(
        (Join-Path $InstallDir "sample\memfs\$DllName"),
        (Join-Path $InstallDir "sample\mirror\$DllName"),
        (Join-Path $InstallDir $DllName)
    )
    foreach ($dllPath in $dllCandidates) {
        if (Test-Path -LiteralPath $dllPath -PathType Leaf) {
            $vi = (Get-Item -LiteralPath $dllPath).VersionInfo
            $raw = if (-not [string]::IsNullOrWhiteSpace($vi.FileVersion)) {
                $vi.FileVersion
            } elseif (-not [string]::IsNullOrWhiteSpace($vi.ProductVersion)) {
                $vi.ProductVersion
            } elseif ($vi.FileMajorPart -gt 0) {
                "$($vi.FileMajorPart).$($vi.FileMinorPart).$($vi.FileBuildPart).$($vi.FilePrivatePart)"
            } else {
                ''
            }
            if (-not [string]::IsNullOrWhiteSpace($raw)) {
                return ($raw -replace '\s*,\s*', '.').Trim()
            }
        }
    }
    return ''
}

function Get-Dokan3SearchDirectory {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$RepoRoot,
        [AllowEmptyString()][string]$ExplicitDir = ''
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitDir)) {
        return [string[]]@((Resolve-CallerPath -Path $ExplicitDir))
    }
    $rawDirs = @(
        (Join-Path $RepoRoot 'x64\Release'),
        [System.Environment]::GetEnvironmentVariable('DokanLibrary3', 'Machine'),
        $env:DokanLibrary3,
        'C:\Program Files\Dokan\DokanLibrary-3',
        'C:\Program Files\Dokan\DokanLibrary-3.0.0',
        'C:\Program Files\Dokan\Dokan Library-3.0.0'
    )
    return [string[]]@($rawDirs | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -Unique)
}

function Find-Dokan3BinariesInDir {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param([Parameter(Mandatory = $true)][string]$Dir)

    if ([string]::IsNullOrWhiteSpace($Dir) -or -not (Test-Path -LiteralPath $Dir -PathType Container)) {
        return $null
    }
    $memfsExe = @(
        (Join-Path $Dir 'memfs.exe'),
        (Join-Path $Dir 'sample\memfs\memfs.exe')
    ) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    $mirrorExe = @(
        (Join-Path $Dir 'mirror.exe'),
        (Join-Path $Dir 'sample\mirror\mirror.exe')
    ) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    $ctlPath = Join-Path $Dir 'dokanctl.exe'
    if (-not ($memfsExe -and $mirrorExe -and (Test-Path -LiteralPath $ctlPath -PathType Leaf))) {
        return $null
    }

    $ver = Get-DokanDllVersion -InstallDir $Dir -DllName 'dokan3.dll'
    if ([string]::IsNullOrWhiteSpace($ver)) {
        $ver = '3.0.0'
    }
    return @{
        RootDir   = $Dir
        MemfsExe  = $memfsExe
        MirrorExe = $mirrorExe
        DokanCtl  = $ctlPath
        Version   = $ver
    }
}

function Resolve-Dokan3Binaries {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$RepoRoot,
        [AllowEmptyString()][string]$ExplicitDir = ''
    )

    $searchDirs = @(Get-Dokan3SearchDirectory -RepoRoot $RepoRoot -ExplicitDir $ExplicitDir)
    foreach ($dir in $searchDirs) {
        $found = Find-Dokan3BinariesInDir -Dir $dir
        if ($null -ne $found) {
            return $found
        }
    }

    throw "Dokan 3.x binaries (memfs.exe, mirror.exe, dokanctl.exe) not found in: $($searchDirs -join ', '). Build x64 Release or pass -Dokan3Dir."
}

function Install-PinnedDokan2 {
    [CmdletBinding(SupportsShouldProcess = $true)]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$Pin,
        [Parameter(Mandatory = $true)][string]$InstallDir,
        [Parameter(Mandatory = $true)][string]$MsiProperties,
        [AllowEmptyString()][string]$CacheDirectory = ''
    )

    $effectiveCache = if (-not [string]::IsNullOrWhiteSpace($CacheDirectory)) {
        Resolve-CallerPath -Path $CacheDirectory
    } else {
        Join-Path ([System.IO.Path]::GetTempPath()) 'dokan_bench_cache'
    }

    if (-not $PSCmdlet.ShouldProcess("Dokan v$($Pin.Version) MSI", "Download (SHA-256 verified) and install to $InstallDir")) {
        return $InstallDir
    }

    $cached = Get-CachedDependency `
        -CacheDirectory $effectiveCache `
        -Url $Pin.Url `
        -FileName $Pin.FileName `
        -ExpectedSha256 $Pin.Sha256
    $hitState = if ($cached.CacheHit) { 'cache hit' } else { 'downloaded' }
    Write-Output "Dokan v$($Pin.Version) MSI ($hitState): $($cached.Path)" | Out-Host

    $msiLog = Join-Path $effectiveCache "dokan2_install_$([guid]::NewGuid().ToString('N').Substring(0, 8)).log"
    $msiArgs = "/i `"$($cached.Path)`" INSTALLDIR=`"$InstallDir`" $MsiProperties /qn /norestart /L*v `"$msiLog`""
    Write-Output "Installing pinned Dokan v$($Pin.Version) side-by-side to '$InstallDir' (log: $msiLog)..." | Out-Host
    $proc = Start-Process -FilePath 'msiexec.exe' -ArgumentList $msiArgs -Wait -PassThru -NoNewWindow
    if ($proc.ExitCode -eq 3010) {
        throw "Dokan v$($Pin.Version) MSI installation requested a reboot (exit 3010). Reboot the machine and re-run run_bench.ps1."
    }
    if ($proc.ExitCode -ne 0) {
        throw "Dokan v$($Pin.Version) MSI installation failed with exit code $($proc.ExitCode). Inspect $msiLog."
    }
    return $InstallDir
}

function Get-NormalizedUniquePath {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)]
        [AllowNull()]
        [AllowEmptyCollection()]
        [AllowEmptyString()]
        [string[]]$Paths
    )

    if ($null -eq $Paths) {
        return [string[]]@()
    }
    $seen = @{}
    $result = New-Object System.Collections.Generic.List[string]
    foreach ($rawDir in $Paths) {
        if ([string]::IsNullOrWhiteSpace($rawDir)) {
            continue
        }
        $dir = $rawDir.Trim()
        if ($dir.Length -gt 3) {
            $dir = $dir.TrimEnd('\', '/')
        }
        if ([string]::IsNullOrWhiteSpace($dir) -or $seen.ContainsKey($dir)) {
            continue
        }
        $seen[$dir] = $true
        $result.Add($dir)
    }
    return [string[]]$result.ToArray()
}

function Read-Dokan2BinariesInDir {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param([Parameter(Mandatory = $true)][string]$Dir)

    $memfsExe = Join-Path $Dir 'sample\memfs\memfs.exe'
    $mirrorExe = Join-Path $Dir 'sample\mirror\mirror.exe'
    $ctlPath = Join-Path $Dir 'dokanctl.exe'
    if (-not ((Test-Path -LiteralPath $memfsExe -PathType Leaf) -and
              (Test-Path -LiteralPath $mirrorExe -PathType Leaf) -and
              (Test-Path -LiteralPath $ctlPath -PathType Leaf))) {
        return $null
    }
    return @{
        RootDir   = $Dir
        MemfsExe  = $memfsExe
        MirrorExe = $mirrorExe
        DokanCtl  = $ctlPath
        Version   = (Get-DokanDllVersion -InstallDir $Dir -DllName 'dokan2.dll')
    }
}

function Find-Dokan2InstallDir {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [AllowNull()]
        [AllowEmptyCollection()]
        [AllowEmptyString()]
        [string[]]$Candidates,
        [AllowEmptyString()][string]$ExpectedVersion = ''
    )

    $mismatches = @()
    foreach ($dir in @(Get-NormalizedUniquePath -Paths $Candidates)) {
        $entry = Read-Dokan2BinariesInDir -Dir $dir
        if ($null -eq $entry) {
            continue
        }
        if ([string]::IsNullOrWhiteSpace($ExpectedVersion) -or ($entry.Version -eq $ExpectedVersion)) {
            return @{ Match = $entry; Mismatches = $mismatches }
        }
        $verLabel = if ([string]::IsNullOrWhiteSpace($entry.Version)) { 'unknown' } else { "v$($entry.Version)" }
        $mismatches += "$dir ($verLabel)"
    }
    return @{ Match = $null; Mismatches = $mismatches }
}

function Get-Dokan2CandidateDir {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [AllowEmptyString()][string]$DefaultDir = '',
        [AllowEmptyString()][string]$InstalledDir = ''
    )

    return [string[]]@(
        [System.Environment]::GetEnvironmentVariable('DokanLibrary2', 'Machine'),
        $env:DokanLibrary2,
        $InstalledDir,
        $DefaultDir,
        'C:\Program Files\Dokan\DokanLibrary-2.3.1',
        'C:\Program Files\Dokan\Dokan Library-2.3.1'
    )
}

function Resolve-ExplicitDokan2Dir {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$ExplicitDir,
        [Parameter(Mandatory = $true)][string]$PinnedVersion,
        [Parameter(Mandatory = $true)][string]$ServiceName
    )

    $explicitResolved = Resolve-CallerPath -Path $ExplicitDir
    $explicitProbe = Find-Dokan2InstallDir -Candidates @($explicitResolved)
    if ($null -eq $explicitProbe.Match) {
        throw "Dokan 2.x binaries not found under explicitly specified -Dokan2Dir '$explicitResolved' (expected sample\memfs\memfs.exe, sample\mirror\mirror.exe, dokanctl.exe)."
    }
    $foundExplicit = $explicitProbe.Match
    if ([string]::IsNullOrWhiteSpace($foundExplicit.Version)) {
        Write-Warning "Could not determine dokan2.dll version under explicit -Dokan2Dir '$explicitResolved'; recording version as 'unknown'."
        $foundExplicit['Version'] = 'unknown'
    } elseif ($foundExplicit.Version -ne $PinnedVersion) {
        Write-Warning "Explicit -Dokan2Dir '$explicitResolved' has Dokan v$($foundExplicit.Version) (pinned baseline is v$PinnedVersion); recording detected version."
    }
    $foundExplicit['ServiceName'] = $ServiceName
    return $foundExplicit
}

function Resolve-Dokan2Binaries {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$RepoRoot,
        [AllowEmptyString()][string]$ExplicitDir = '',
        [AllowEmptyString()][string]$CacheDirectory = '',
        [switch]$AllowInstall
    )

    $baselinePath = Join-Path $RepoRoot 'tests\bench\v2_baseline.json'
    $pins = Get-DokanTestDependencyPins -DepsJsonPath $baselinePath -RequiredDependencies @('dokan2_x64_msi')
    $pin = $pins['dokan2_x64_msi']
    $rawJson = [System.IO.File]::ReadAllText($baselinePath) | ConvertFrom-Json
    $defaultDir = [string]$rawJson.dokan2_x64_msi.default_install_dir
    $serviceName = [string]$rawJson.dokan2_x64_msi.service_name
    if ([string]::IsNullOrWhiteSpace($serviceName)) {
        $serviceName = 'dokan2'
    }
    $msiProps = [string]$rawJson.dokan2_x64_msi.msi_properties
    if ([string]::IsNullOrWhiteSpace($msiProps)) {
        $msiProps = 'INSTALLDEVFILES=1'
    }

    if (-not [string]::IsNullOrWhiteSpace($ExplicitDir)) {
        return Resolve-ExplicitDokan2Dir -ExplicitDir $ExplicitDir -PinnedVersion $pin.Version -ServiceName $serviceName
    }

    $candidates = Get-Dokan2CandidateDir -DefaultDir $defaultDir
    $probe = Find-Dokan2InstallDir -Candidates $candidates -ExpectedVersion $pin.Version
    if ($null -ne $probe.Match) {
        $probe.Match['ServiceName'] = $serviceName
        return $probe.Match
    }
    if ($probe.Mismatches.Count -gt 0) {
        throw "Found Dokan 2.x installation(s) that do not match pinned baseline v$($pin.Version): $($probe.Mismatches -join '; '). Uninstall the non-pinned Dokan 2.x release and re-run with -EnsureDokan2 to install v$($pin.Version), or pass -Dokan2Dir explicitly to benchmark a non-pinned 2.x build."
    }
    if (-not $AllowInstall) {
        $searched = (Get-NormalizedUniquePath -Paths $candidates) -join ', '
        throw "Dokan v$($pin.Version) binaries not found (searched: $searched). Pass -EnsureDokan2 to install pinned Dokan v$($pin.Version) side-by-side, or omit dokan2_* from -Targets."
    }

    $installedDir = Install-PinnedDokan2 -Pin $pin -InstallDir $defaultDir -MsiProperties $msiProps -CacheDirectory $CacheDirectory
    $postCandidates = Get-Dokan2CandidateDir -DefaultDir $defaultDir -InstalledDir $installedDir
    $postProbe = Find-Dokan2InstallDir -Candidates $postCandidates -ExpectedVersion $pin.Version
    if ($null -ne $postProbe.Match) {
        $postProbe.Match['ServiceName'] = $serviceName
        return $postProbe.Match
    }
    if ($postProbe.Mismatches.Count -gt 0) {
        throw "Dokan 2.x MSI finished but found version mismatch(es) against pinned v$($pin.Version): $($postProbe.Mismatches -join '; ')."
    }
    $searched = (Get-NormalizedUniquePath -Paths $postCandidates) -join ', '
    throw "Dokan v$($pin.Version) MSI finished but expected binaries were not found (searched: $searched)."
}

function Assert-DokanKernelServiceRunning {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$ServiceName)

    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    if (-not $svc) {
        throw "Kernel driver service '$ServiceName' is not installed. Install the driver before running $ServiceName benchmarks."
    }
    if ($svc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running) {
        throw "Kernel driver service '$ServiceName' is in state '$($svc.Status)' (expected Running)."
    }
}

function Stop-BenchMountProcess {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [AllowNull()][System.Diagnostics.Process]$Process,
        [Parameter(Mandatory = $true)][string]$DriveLetter,
        [Parameter(Mandatory = $true)][string]$DokanCtlPath
    )

    if (-not $Process -or $Process.HasExited) {
        return
    }
    if (-not $PSCmdlet.ShouldProcess("PID $($Process.Id) (${DriveLetter}:)", 'Unmount and stop Dokan mount process')) {
        return
    }

    $unmounted = $false
    if (Test-Path -LiteralPath $DokanCtlPath -PathType Leaf) {
        $ctlProc = Start-Process -FilePath $DokanCtlPath -ArgumentList "/u `"${DriveLetter}:`"" -WindowStyle Hidden -PassThru
        if ($ctlProc -and -not $ctlProc.WaitForExit(10000)) {
            Stop-Process -Id $ctlProc.Id -Force -ErrorAction SilentlyContinue
        }
        $unmounted = $Process.WaitForExit(10000)
    }

    if (-not $unmounted -and -not $Process.HasExited) {
        if ($Process.CloseMainWindow()) {
            $unmounted = $Process.WaitForExit(4000)
        }
    }
    if (-not $unmounted -and -not $Process.HasExited) {
        Write-Warning "Force-stopping mount process PID $($Process.Id) after unmount timeout."
        Stop-Process -Id $Process.Id -Force -ErrorAction SilentlyContinue
        $Process.WaitForExit(5000) | Out-Null
    }
}

function Wait-MountRootReady {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)][string]$MountRoot,
        [Parameter(Mandatory = $true)][System.Diagnostics.Process]$Process,
        [int]$TimeoutSeconds = 20
    )

    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        if ($Process.HasExited) {
            return $false
        }
        if (Test-Path -LiteralPath $MountRoot) {
            return $true
        }
        Start-Sleep -Milliseconds 250
    }
    return $false
}

function Format-QuotedWinArg {
    [CmdletBinding()]
    [OutputType([string])]
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Value)

    if ($Value.Length -eq 0) {
        return '""'
    }
    if ($Value -match '[\s"]') {
        $escaped = ($Value -replace '(\\*)"', '$1$1\"') -replace '(\\+)$', '$1$1'
        return '"' + $escaped + '"'
    }
    return $Value
}

function Get-BenchArgumentList {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$RootPath,
        [Parameter(Mandatory = $true)][string]$Label,
        [Parameter(Mandatory = $true)][string]$FsImpl,
        [Parameter(Mandatory = $true)][string]$JsonOutPath,
        [AllowEmptyString()][string]$DokanVersion = '',
        [string[]]$MountOptions = @(),
        [int]$TargetPid = 0,
        [int]$EffectiveReps = 0
    )

    $benchArgs = New-Object System.Collections.Generic.List[string]
    foreach ($arg in @(
        "--root=$RootPath",
        "--label=$Label",
        "--fs-impl=$FsImpl",
        "--profile=$Profile",
        "--json-out=$JsonOutPath"
    )) {
        $benchArgs.Add($arg)
    }

    $optionalFlags = @(
        @{ Flag = '--dokan-version'; Value = $DokanVersion; Include = (-not [string]::IsNullOrWhiteSpace($DokanVersion)) },
        @{ Flag = '--target-pid';    Value = $TargetPid;    Include = ($TargetPid -gt 0) },
        @{ Flag = '--filter';        Value = $Filter;       Include = (-not [string]::IsNullOrWhiteSpace($Filter)) },
        @{ Flag = '--reps';          Value = $EffectiveReps; Include = ($EffectiveReps -gt 0) },
        @{ Flag = '--warmup-reps';   Value = $WarmupReps;   Include = ($WarmupReps -ge 0) },
        @{ Flag = '--target-rep-ms'; Value = $TargetRepMs;  Include = ($TargetRepMs -gt 0) },
        @{ Flag = '--io-file-mb';    Value = $IoFileMb;     Include = ($IoFileMb -gt 0) },
        @{ Flag = '--cold-wait-ms';  Value = $ColdWaitMs;   Include = ($ColdWaitMs -ge 0) },
        @{ Flag = '--seed';          Value = $Seed;         Include = (-not [string]::IsNullOrWhiteSpace($Seed)) }
    )
    foreach ($entry in $optionalFlags) {
        if ($entry.Include) {
            $benchArgs.Add("$($entry.Flag)=$($entry.Value)")
        }
    }
    foreach ($opt in @($MountOptions | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })) {
        $benchArgs.Add("--mount-opt=$opt")
    }
    if (-not $AllowDriverVerifier) {
        $benchArgs.Add('--fail-on-verifier')
    }
    return [string[]]$benchArgs.ToArray()
}

function Invoke-BenchRun {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$BenchExePath,
        [Parameter(Mandatory = $true)][string]$RootPath,
        [Parameter(Mandatory = $true)][string]$Label,
        [Parameter(Mandatory = $true)][string]$FsImpl,
        [Parameter(Mandatory = $true)][string]$JsonOutPath,
        [AllowEmptyString()][string]$DokanVersion = '',
        [string[]]$MountOptions = @(),
        [int]$TargetPid = 0
    )

    $benchArgs = Get-BenchArgumentList `
        -RootPath $RootPath `
        -Label $Label `
        -FsImpl $FsImpl `
        -JsonOutPath $JsonOutPath `
        -DokanVersion $DokanVersion `
        -MountOptions $MountOptions `
        -TargetPid $TargetPid `
        -EffectiveReps $script:EffectiveReps

    Write-Output "=== Running benchmark target: $Label (root=$RootPath) ===" | Out-Host
    $global:LASTEXITCODE = 0
    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $BenchExePath @benchArgs | Out-Host
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevPref
    }
    if ($rc -eq 1 -and (Test-Path -LiteralPath $JsonOutPath -PathType Leaf)) {
        Write-Warning "Target '$Label' reported one or more workload errors (exit 1; JSON written to '$JsonOutPath'). Continuing remaining targets so the comparison report is preserved."
        $script:TargetsWithWorkloadErrors.Add($Label) | Out-Null
        return
    }
    if ($rc -ne 0) {
        throw "dokan_bench.exe failed for target '$Label' with exit code $rc."
    }
}

function Invoke-MountedTarget {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$BenchExePath,
        [Parameter(Mandatory = $true)][string]$SampleExe,
        [Parameter(Mandatory = $true)][string]$DokanCtlPath,
        [Parameter(Mandatory = $true)][string[]]$MountArgs,
        [Parameter(Mandatory = $true)][string]$DriveLetter,
        [Parameter(Mandatory = $true)][string]$Label,
        [Parameter(Mandatory = $true)][string]$FsImpl,
        [Parameter(Mandatory = $true)][string]$DokanVersion,
        [Parameter(Mandatory = $true)][string]$JsonOutPath,
        [AllowEmptyString()][string]$BackingDir = ''
    )

    Assert-DokanDriveLetterAvailable -DriveLetter $DriveLetter -TimeoutMs 10000
    if (-not [string]::IsNullOrWhiteSpace($BackingDir)) {
        if (Test-Path -LiteralPath $BackingDir) {
            Remove-DokanTreeNoFollow -Path $BackingDir
        }
        New-Item -ItemType Directory -Force -Path $BackingDir | Out-Null
    }

    $argLine = ($MountArgs | ForEach-Object { Format-QuotedWinArg -Value $_ }) -join ' '
    Write-Output "Mounting $Label via: $SampleExe $argLine" | Out-Host
    $mountRoot = "${DriveLetter}:\"
    $proc = Start-Process -FilePath $SampleExe -ArgumentList $argLine -PassThru -WindowStyle Hidden
    $runSucceeded = $false
    try {
        if (-not (Wait-MountRootReady -MountRoot $mountRoot -Process $proc -TimeoutSeconds 20)) {
            $exitNote = if ($proc.HasExited) { "process exited early with code $($proc.ExitCode)" } else { 'timed out waiting for mount root' }
            throw "Failed to mount $Label at $mountRoot ($exitNote)."
        }
        Invoke-BenchRun `
            -BenchExePath $BenchExePath `
            -RootPath $mountRoot `
            -Label $Label `
            -FsImpl $FsImpl `
            -JsonOutPath $JsonOutPath `
            -DokanVersion $DokanVersion `
            -MountOptions $MountArgs `
            -TargetPid $proc.Id
        $runSucceeded = $true
    } finally {
        Stop-BenchMountProcess -Process $proc -DriveLetter $DriveLetter -DokanCtlPath $DokanCtlPath
        try {
            Assert-DokanDriveLetterAvailable -DriveLetter $DriveLetter -TimeoutMs 10000
            if (-not [string]::IsNullOrWhiteSpace($BackingDir) -and (Test-Path -LiteralPath $BackingDir)) {
                Remove-DokanTreeNoFollow -Path $BackingDir
            }
        } catch {
            if ($runSucceeded) {
                throw
            }
            Write-Warning "Cleanup after failed target '$Label' encountered an error: $($_.Exception.Message)"
        }
    }
}

function Resolve-PythonCommand {
    [CmdletBinding()]
    [OutputType([string])]
    param([AllowEmptyString()][string]$ExplicitPython = '')

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPython)) {
        return Resolve-DokanSingleExecutablePath -Path $ExplicitPython -ParameterName 'PythonExe'
    }
    foreach ($name in @('python3', 'python', 'py')) {
        foreach ($cmd in @(Get-Command $name -All -CommandType Application -ErrorAction SilentlyContinue)) {
            if ($cmd -and $cmd.Source -and ($cmd.Source -notmatch 'WindowsApps\\python')) {
                return $cmd.Source
            }
        }
    }
    return ''
}

function Test-HasComparableBenchPair {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)]
        [AllowEmptyCollection()]
        [AllowEmptyString()]
        [string[]]$Stems
    )

    $validStems = @($Stems | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -Unique)
    if ($validStems.Count -lt 2) {
        return $false
    }
    $stemSet = @{}
    foreach ($s in $validStems) {
        $stemSet[$s] = $true
    }
    if ($stemSet.ContainsKey('ntfs')) {
        return $true
    }
    foreach ($family in @('memfs', 'mirror')) {
        $hasV2 = $stemSet.ContainsKey("dokan2_$family")
        $hasV3 = $stemSet.ContainsKey("dokan3_$family")
        if ($hasV2 -and $hasV3) {
            return $true
        }
        $prefix = "dokan3_${family}_"
        $hasExtra = @($validStems | Where-Object { $_.StartsWith($prefix) }).Count -gt 0
        $hasBase = $hasV3 -or $hasV2
        if ($hasExtra -and $hasBase) {
            return $true
        }
    }
    return $false
}

function Invoke-TargetQuiesce {
    [CmdletBinding()]
    param()

    if ($script:CompletedTargetRuns -gt 0 -and $QuiesceSeconds -gt 0) {
        Start-Sleep -Seconds $QuiesceSeconds
    }
    $script:CompletedTargetRuns++
}

function Invoke-Dokan3VariantPair {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$BaseSpec,
        [AllowNull()][hashtable]$ExtraSpec,
        [bool]$ExtraFirst
    )

    $specs = if ($null -eq $ExtraSpec) {
        @($BaseSpec)
    } elseif ($ExtraFirst) {
        @($ExtraSpec, $BaseSpec)
    } else {
        @($BaseSpec, $ExtraSpec)
    }
    $labels = New-Object System.Collections.Generic.List[string]
    foreach ($spec in $specs) {
        Invoke-TargetQuiesce
        Invoke-MountedTarget @spec
        $labels.Add($spec.Label)
    }
    return [string[]]$labels.ToArray()
}

function Get-MirrorMountArgList {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$BackingDir,
        [Parameter(Mandatory = $true)][string]$DriveLetterNorm
    )

    $argsList = @('/r', $BackingDir, '/l', $DriveLetterNorm, '/a', '4096', '/k', '512')
    if ($MirrorImpersonate) {
        $argsList += '/p'
    }
    return [string[]]$argsList
}

function Invoke-NtfsTarget {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$BenchExePath,
        [Parameter(Mandatory = $true)][string]$SafeScratch,
        [Parameter(Mandatory = $true)][string]$RoundOutDir
    )

    Invoke-TargetQuiesce
    $ntfsDir = Join-Path $SafeScratch 'ntfs'
    if (Test-Path -LiteralPath $ntfsDir) {
        Remove-DokanTreeNoFollow -Path $ntfsDir
    }
    New-Item -ItemType Directory -Force -Path $ntfsDir | Out-Null
    try {
        Invoke-BenchRun `
            -BenchExePath $BenchExePath `
            -RootPath $ntfsDir `
            -Label 'ntfs' `
            -FsImpl 'ntfs' `
            -JsonOutPath (Join-Path $RoundOutDir 'ntfs.json')
    } finally {
        if (Test-Path -LiteralPath $ntfsDir) {
            Remove-DokanTreeNoFollow -Path $ntfsDir
        }
    }
    return [string[]]@('ntfs')
}

function Invoke-SingleSuiteTarget {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$Target,
        [Parameter(Mandatory = $true)][string]$RoundOutDir,
        [bool]$ExtraFirst,
        [Parameter(Mandatory = $true)][string]$BenchExePath,
        [Parameter(Mandatory = $true)][string]$SafeScratch,
        [Parameter(Mandatory = $true)][string]$DriveLetterNorm,
        [AllowNull()][hashtable]$V2Info,
        [AllowNull()][hashtable]$V3Info
    )

    switch ($Target) {
        'ntfs' {
            return (Invoke-NtfsTarget -BenchExePath $BenchExePath -SafeScratch $SafeScratch -RoundOutDir $RoundOutDir)
        }
        'dokan2_memfs' {
            Invoke-TargetQuiesce
            Invoke-MountedTarget `
                -BenchExePath $BenchExePath `
                -SampleExe $V2Info.MemfsExe `
                -DokanCtlPath $V2Info.DokanCtl `
                -MountArgs @('/l', $DriveLetterNorm) `
                -DriveLetter $DriveLetterNorm `
                -Label 'dokan2_memfs' `
                -FsImpl 'memfs' `
                -DokanVersion $V2Info.Version `
                -JsonOutPath (Join-Path $RoundOutDir 'dokan2_memfs.json')
            return [string[]]@('dokan2_memfs')
        }
        'dokan2_mirror' {
            Invoke-TargetQuiesce
            $backing = Join-Path $SafeScratch 'mirror_v2'
            $mArgs = Get-MirrorMountArgList -BackingDir $backing -DriveLetterNorm $DriveLetterNorm
            Invoke-MountedTarget `
                -BenchExePath $BenchExePath `
                -SampleExe $V2Info.MirrorExe `
                -DokanCtlPath $V2Info.DokanCtl `
                -MountArgs $mArgs `
                -DriveLetter $DriveLetterNorm `
                -Label 'dokan2_mirror' `
                -FsImpl 'mirror' `
                -DokanVersion $V2Info.Version `
                -JsonOutPath (Join-Path $RoundOutDir 'dokan2_mirror.json') `
                -BackingDir $backing
            return [string[]]@('dokan2_mirror')
        }
        'dokan3_memfs' {
            # Pass /b by default for apples-to-apples parity with Dokan 2.3.1's
            # hardcoded DOKAN_OPTION_CASE_SENSITIVE in memfs.
            $mArgs = @('/l', $DriveLetterNorm)
            if (-not $MemfsCaseInsensitive) { $mArgs += '/b' }
            $baseSpec = @{
                BenchExePath = $BenchExePath; SampleExe = $V3Info.MemfsExe
                DokanCtlPath = $V3Info.DokanCtl; MountArgs = $mArgs
                DriveLetter = $DriveLetterNorm; Label = 'dokan3_memfs'
                FsImpl = 'memfs'; DokanVersion = $V3Info.Version
                JsonOutPath = (Join-Path $RoundOutDir 'dokan3_memfs.json')
            }
            $extraSpec = $null
            if ($Dokan3MemfsExtraArgs -and $Dokan3MemfsExtraArgs.Count -gt 0) {
                $extraLabel = "dokan3_memfs_$ExtraTargetLabel"
                $extraSpec = @{
                    BenchExePath = $BenchExePath; SampleExe = $V3Info.MemfsExe
                    DokanCtlPath = $V3Info.DokanCtl; MountArgs = ($mArgs + $Dokan3MemfsExtraArgs)
                    DriveLetter = $DriveLetterNorm; Label = $extraLabel
                    FsImpl = 'memfs'; DokanVersion = $V3Info.Version
                    JsonOutPath = (Join-Path $RoundOutDir "$extraLabel.json")
                }
            }
            return (Invoke-Dokan3VariantPair -BaseSpec $baseSpec -ExtraSpec $extraSpec -ExtraFirst $ExtraFirst)
        }
        'dokan3_mirror' {
            $backing = Join-Path $SafeScratch 'mirror_v3'
            $mArgs = Get-MirrorMountArgList -BackingDir $backing -DriveLetterNorm $DriveLetterNorm
            $baseSpec = @{
                BenchExePath = $BenchExePath; SampleExe = $V3Info.MirrorExe
                DokanCtlPath = $V3Info.DokanCtl; MountArgs = $mArgs
                DriveLetter = $DriveLetterNorm; Label = 'dokan3_mirror'
                FsImpl = 'mirror'; DokanVersion = $V3Info.Version
                JsonOutPath = (Join-Path $RoundOutDir 'dokan3_mirror.json')
                BackingDir = $backing
            }
            $extraSpec = $null
            if ($Dokan3MirrorExtraArgs -and $Dokan3MirrorExtraArgs.Count -gt 0) {
                $extraLabel = "dokan3_mirror_$ExtraTargetLabel"
                $extraBack = Join-Path $SafeScratch "mirror_v3_$ExtraTargetLabel"
                $extraArgs = Get-MirrorMountArgList -BackingDir $extraBack -DriveLetterNorm $DriveLetterNorm
                $extraSpec = @{
                    BenchExePath = $BenchExePath; SampleExe = $V3Info.MirrorExe
                    DokanCtlPath = $V3Info.DokanCtl; MountArgs = ($extraArgs + $Dokan3MirrorExtraArgs)
                    DriveLetter = $DriveLetterNorm; Label = $extraLabel
                    FsImpl = 'mirror'; DokanVersion = $V3Info.Version
                    JsonOutPath = (Join-Path $RoundOutDir "$extraLabel.json")
                    BackingDir = $extraBack
                }
            }
            return (Invoke-Dokan3VariantPair -BaseSpec $baseSpec -ExtraSpec $extraSpec -ExtraFirst $ExtraFirst)
        }
    }
    return [string[]]@()
}

# --- Main Execution ---
$hasMemfsExtra = ($null -ne $Dokan3MemfsExtraArgs -and $Dokan3MemfsExtraArgs.Count -gt 0)
$hasMirrorExtra = ($null -ne $Dokan3MirrorExtraArgs -and $Dokan3MirrorExtraArgs.Count -gt 0)
$effectiveRounds = Resolve-BenchRoundCount `
    -RequestedRounds $Rounds `
    -TargetList $Targets `
    -HasMemfsExtra $hasMemfsExtra `
    -HasMirrorExtra $hasMirrorExtra
$script:EffectiveReps = if ($Reps -gt 0) { $Reps } elseif ($effectiveRounds -gt 1) { 1 } else { 0 }

Test-DriverVerifierRegistryHygiene -AllowVerifier:$AllowDriverVerifier

$driveLetterNorm = Resolve-DokanDriveLetter -DriveLetter $DriveLetter
$safeScratch = Resolve-DokanNonRootDirectoryPath -Path $ScratchDir -ParameterName 'ScratchDir'
$resolvedOutputDir = if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $stamp = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ')
    Join-Path $repoRoot "bench-results\$stamp"
} else {
    Resolve-CallerPath -Path $OutputDir
}
$safeOutput = Resolve-DokanNonRootDirectoryPath -Path $resolvedOutputDir -ParameterName 'OutputDir'
Assert-DokanDistinctDirectoryPaths -Entries @(
    @{ Name = 'ScratchDir'; Path = $safeScratch },
    @{ Name = 'OutputDir'; Path = $safeOutput }
)

$resolvedCacheDir = if (-not [string]::IsNullOrWhiteSpace($CacheDir)) {
    Resolve-CallerPath -Path $CacheDir
} else {
    ''
}
Assert-DokanDirectoryEmptyOrMissing -Path $safeOutput -ParameterName 'OutputDir'
Initialize-DokanOwnedScratchDirectory -Path $safeScratch -ParameterName 'ScratchDir' -MarkerFileName '.dokan_bench_scratch'
New-Item -ItemType Directory -Force -Path $safeOutput | Out-Null
if ($AddDefenderExclusions) {
    Add-DokanDefenderExclusion -Path $safeScratch
    Add-DokanDefenderExclusion -Path "${driveLetterNorm}:\"
}

$benchExePath = Resolve-BenchExecutable -RepoRoot $repoRoot -ExplicitPath $BenchExe -CacheDirectory $resolvedCacheDir -NoBuildFlag:$NoBuild
Write-Output "Using dokan_bench.exe: $benchExePath"
Test-DriverVerifierBinaryHygiene -BenchExePath $benchExePath -AllowVerifier:$AllowDriverVerifier

$needV2 = @($Targets | Where-Object { $_ -like 'dokan2_*' }).Count -gt 0
$needV3 = @($Targets | Where-Object { $_ -like 'dokan3_*' }).Count -gt 0
$v2Info = $null
$v3Info = $null
$script:TargetsWithWorkloadErrors = New-Object System.Collections.Generic.List[string]
$script:CompletedTargetRuns = 0

if ($needV2) {
    $v2Info = Resolve-Dokan2Binaries -RepoRoot $repoRoot -ExplicitDir $Dokan2Dir -CacheDirectory $resolvedCacheDir -AllowInstall:$EnsureDokan2
    Assert-DokanKernelServiceRunning -ServiceName $v2Info.ServiceName
    Write-Output "Using Dokan 2.x ($($v2Info.Version)): $($v2Info.RootDir)"
}
if ($needV3) {
    $v3Info = Resolve-Dokan3Binaries -RepoRoot $repoRoot -ExplicitDir $Dokan3Dir
    Assert-DokanKernelServiceRunning -ServiceName 'dokan3'
    Write-Output "Using Dokan 3.x ($($v3Info.Version)): $($v3Info.RootDir)"
}

if ($effectiveRounds -gt 1) {
    Write-Output "Running $effectiveRounds interleaved A/B/B/A outer mount rounds (reps per round: $($script:EffectiveReps))."
    $manifestRounds = @()
    $roundsRoot = Join-Path $safeOutput 'rounds'
    New-Item -ItemType Directory -Force -Path $roundsRoot | Out-Null
    for ($roundIdx = 1; $roundIdx -le $effectiveRounds; $roundIdx++) {
        $roundName = 'round_{0:D2}' -f $roundIdx
        $roundDir = Join-Path $roundsRoot $roundName
        New-Item -ItemType Directory -Force -Path $roundDir | Out-Null
        $roundTargets = @(Get-BenchRoundTargetOrder -TargetList $Targets -RoundIndex $roundIdx)
        $extraFirst = (($roundIdx % 2) -eq 0)
        Write-Output "=== Round $roundIdx/$effectiveRounds ($roundName): $($roundTargets -join ', ') ==="
        $executed = @()
        foreach ($target in $roundTargets) {
            $executed += @(Invoke-SingleSuiteTarget `
                -Target $target `
                -RoundOutDir $roundDir `
                -ExtraFirst $extraFirst `
                -BenchExePath $benchExePath `
                -SafeScratch $safeScratch `
                -DriveLetterNorm $driveLetterNorm `
                -V2Info $v2Info `
                -V3Info $v3Info)
        }
        $manifestRounds += @{
            round   = $roundIdx
            dir     = $roundName
            targets = $executed
        }
    }
    $manifestJson = (@{
        schema_version = 1
        rounds         = $effectiveRounds
        reps_per_round = $script:EffectiveReps
        order          = $manifestRounds
    } | ConvertTo-Json -Depth 6) + "`n"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $roundsRoot 'manifest.json'), $manifestJson, $utf8NoBom)
} else {
    foreach ($target in $Targets) {
        Invoke-SingleSuiteTarget `
            -Target $target `
            -RoundOutDir $safeOutput `
            -ExtraFirst $false `
            -BenchExePath $benchExePath `
            -SafeScratch $safeScratch `
            -DriveLetterNorm $driveLetterNorm `
            -V2Info $v2Info `
            -V3Info $v3Info | Out-Null
    }
}

if (-not $SkipReport) {
    $reportFiles = if ($effectiveRounds -gt 1) {
        @(Get-ChildItem -LiteralPath (Join-Path $safeOutput 'rounds') -Directory -Filter 'round_*' |
            ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -Filter '*.json' -File } |
            Where-Object { $_.Name -ne 'comparison.json' -and -not $_.Name.StartsWith('.') })
    } else {
        @(Get-ChildItem -LiteralPath $safeOutput -Filter '*.json' -File |
            Where-Object { $_.Name -ne 'comparison.json' -and -not $_.Name.StartsWith('.') })
    }
    $reportStems = @($reportFiles | ForEach-Object { [System.IO.Path]::GetFileNameWithoutExtension($_.Name) })
    if (-not (Test-HasComparableBenchPair -Stems $reportStems)) {
        $pairMsg = "No comparable benchmark pair found in '$safeOutput' (reports: $($reportStems -join ', '))."
        if ($FailOnRegression) {
            throw "$pairMsg -FailOnRegression requires at least one comparable pair."
        }
        Write-Warning "Skipping comparison report: $pairMsg"
    } else {
        $compareScript = Join-Path $repoRoot 'tests\bench\scripts\compare_bench.py'
        $pythonPath = Resolve-PythonCommand -ExplicitPython $PythonExe
        if ([string]::IsNullOrWhiteSpace($pythonPath)) {
            $skipMsg = "Python 3 not found on PATH; skipping report generation. Run manually: python3 $compareScript --suite-dir `"$safeOutput`" --markdown-out `"$safeOutput\report.md`" --json-out `"$safeOutput\comparison.json`""
            if ($FailOnRegression) {
                throw "Python 3 is required when -FailOnRegression is specified. $skipMsg"
            }
            Write-Warning $skipMsg
        } else {
            $mdPath = Join-Path $safeOutput 'report.md'
            $cmpJsonPath = Join-Path $safeOutput 'comparison.json'
            $pyArgs = @($compareScript, '--suite-dir', $safeOutput, '--markdown-out', $mdPath, '--json-out', $cmpJsonPath)
            if ($FailOnRegression) {
                $pyArgs += '--fail-on-regression'
            }
            Write-Output "Generating comparison report via $pythonPath $compareScript..."
            $global:LASTEXITCODE = 0
            $prevPref = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                if ((Split-Path -Leaf $pythonPath) -ieq 'py.exe') {
                    & $pythonPath -3 @pyArgs | Out-Host
                } else {
                    & $pythonPath @pyArgs | Out-Host
                }
                $cmpExit = $LASTEXITCODE
            } finally {
                $ErrorActionPreference = $prevPref
            }
            Write-Output "Comparison report: $mdPath"
            Write-Output "Comparison JSON:   $cmpJsonPath"
            if ($cmpExit -eq 1) {
                throw "compare_bench.py detected regression(s) or workload error(s) (exit 1; inspect $mdPath)."
            }
            if ($cmpExit -eq 2) {
                throw "compare_bench.py exited 2 (underpowered run, gated parameter mismatch, empty overlapping workloads, or invalid schema/CLI arguments; inspect $mdPath)."
            }
            if ($cmpExit -ne 0) {
                throw "compare_bench.py failed with exit code $cmpExit (inspect $mdPath)."
            }
        }
    }
}

if ($script:TargetsWithWorkloadErrors.Count -gt 0) {
    $errTargets = @($script:TargetsWithWorkloadErrors | Select-Object -Unique) -join ', '
    throw "Benchmark suite completed with workload errors in target(s): $errTargets. Artifacts saved under: $safeOutput"
}

Write-Output "Benchmark suite completed. Artifacts saved under: $safeOutput"
