<#
.SYNOPSIS
    Smoke-tests Dokan 3.x CMake package discovery (DokanConfig.cmake / DokanConfigVersion.cmake).

.DESCRIPTION
    Verifies that a downstream CMake consumer can find Dokan 3.x via
    find_package(Dokan 3.0 CONFIG REQUIRED), link Dokan::dokan (and optionally
    Dokan::fuse), copy $<TARGET_FILE:Dokan::dokan> with matching PE architecture,
    and execute DokanVersion() == DOKAN_VERSION (and fuse_version() ==
    FUSE_VERSION when -TestFuse is passed). Also validates version mismatch
    rejection, version ranges, invalid component rejection, and architecture
    mismatch handling.

.EXAMPLE
    .\tests\packaging\test_cmake_config.ps1 -Prefix "C:\Program Files\Dokan\DokanLibrary-3" -TestRegistryDiscovery -TestFuse
#>
[CmdletBinding()]
param(
    [string]$Prefix = '',
    [switch]$TestRegistryDiscovery,
    [string[]]$Architectures = @(),
    [string]$Generator = '',
    [switch]$TestFuse,
    [string]$WorkDir = (Join-Path $env:TEMP 'dokan_cmake_config_test')
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
. (Join-Path $repoRoot 'scripts\build_helper.ps1')
. (Join-Path $repoRoot 'scripts\cmake_test_helper.ps1')
if (-not (Test-Path -Path 'Variable:\global:LASTEXITCODE')) {
    $global:LASTEXITCODE = 0
}

function Get-HostArchTag {
    [CmdletBinding()]
    [OutputType([string])]
    param()

    $nativeArch = ''
    try {
        $envKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment'
        $regArch = (Get-ItemProperty -LiteralPath $envKey -Name 'PROCESSOR_ARCHITECTURE' -ErrorAction Stop).PROCESSOR_ARCHITECTURE
        if (-not [string]::IsNullOrWhiteSpace($regArch)) {
            $nativeArch = [string]$regArch
        }
    } catch {
        Write-Verbose "Registry host architecture lookup failed; falling back to environment: $($_.Exception.Message)"
    }
    if ([string]::IsNullOrWhiteSpace($nativeArch)) {
        $nativeArch = if (-not [string]::IsNullOrWhiteSpace($env:PROCESSOR_ARCHITEW6432)) {
            [string]$env:PROCESSOR_ARCHITEW6432
        } else {
            [string]$env:PROCESSOR_ARCHITECTURE
        }
    }
    if ($nativeArch -ieq 'ARM64') {
        return 'ARM64'
    }
    if ($nativeArch -ieq 'AMD64') {
        return 'x64'
    }
    throw "Unsupported host architecture '$nativeArch' (requires 64-bit x64 or ARM64)."
}

function Get-PeMachineType {
    [CmdletBinding()]
    [OutputType([uint16])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 0x40 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "Not a valid PE binary (missing MZ header): $Path"
    }
    $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOffset -lt 0 -or ($peOffset + 6) -gt $bytes.Length) {
        throw "Invalid PE header offset in $Path"
    }
    if ($bytes[$peOffset] -ne 0x50 -or $bytes[$peOffset + 1] -ne 0x45 -or $bytes[$peOffset + 2] -ne 0 -or $bytes[$peOffset + 3] -ne 0) {
        throw "Missing PE signature in $Path"
    }
    return [BitConverter]::ToUInt16($bytes, $peOffset + 4)
}

function Invoke-CmakeCaptured {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$CmakeExe,
        [Parameter(Mandatory = $true)][string[]]$Arguments,
        [Parameter(Mandatory = $true)][string]$LogWorkDir
    )

    $quoted = foreach ($a in $Arguments) {
        if ($a.Length -eq 0 -or $a -match '[\s"]') {
            # Escape embedded quotes and trailing backslashes per CommandLineToArgvW rules.
            '"' + (($a -replace '(\\*)"', '$1$1\"') -replace '(\\+)$', '$1$1') + '"'
        } else {
            $a
        }
    }
    $argLine = $quoted -join ' '
    $outFile = Join-Path $LogWorkDir ("cmake_{0}.out.log" -f [guid]::NewGuid().ToString('N'))
    $errFile = Join-Path $LogWorkDir ("cmake_{0}.err.log" -f [guid]::NewGuid().ToString('N'))

    $proc = $null
    try {
        $startArgs = @{
            FilePath               = $CmakeExe
            ArgumentList           = $argLine
            PassThru               = $true
            NoNewWindow            = $true
            RedirectStandardOutput = $outFile
            RedirectStandardError  = $errFile
        }
        $proc = Start-Process @startArgs
        $null = $proc.Handle
        if (-not $proc.WaitForExit(300000)) {
            try { $proc.Kill() } catch { Write-Verbose "Failed to kill timed-out cmake: $($_.Exception.Message)" }
            throw "cmake timed out: $argLine"
        }
        $proc.WaitForExit()
        $exitCode = [int]$proc.ExitCode
    } finally {
        if ($null -ne $proc) {
            $proc.Dispose()
        }
    }

    $stdout = if (Test-Path -LiteralPath $outFile) { Get-Content -LiteralPath $outFile -Raw -ErrorAction SilentlyContinue } else { '' }
    $stderr = if (Test-Path -LiteralPath $errFile) { Get-Content -LiteralPath $errFile -Raw -ErrorAction SilentlyContinue } else { '' }
    Remove-Item -LiteralPath $outFile, $errFile -Force -ErrorAction SilentlyContinue
    return @{
        ExitCode = $exitCode
        Output   = (("$stdout`n$stderr").Trim())
    }
}

function Get-CmakeRegistryDokanDir {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$Arch
    )

    $keyPath = if ($Arch -eq 'Win32') {
        'HKLM:\SOFTWARE\WOW6432Node\Kitware\CMake\Packages\Dokan'
    } else {
        'HKLM:\SOFTWARE\Kitware\CMake\Packages\Dokan'
    }
    if (-not (Test-Path -LiteralPath $keyPath)) {
        throw "Expected CMake package registry key not found for $Arch`: $keyPath"
    }
    $prop = Get-ItemProperty -LiteralPath $keyPath -Name 'DokanLibrary3' -ErrorAction Stop
    $regDir = [string]$prop.DokanLibrary3
    if ([string]::IsNullOrWhiteSpace($regDir)) {
        throw "Empty DokanLibrary3 value at $keyPath"
    }
    return $regDir
}

function Confirm-ResolvedDokanDirMatches {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$ConfigureOutput,
        [Parameter(Mandatory = $true)][string]$ExpectedDir,
        [Parameter(Mandatory = $true)][string]$Label
    )

    if ($ConfigureOutput -notmatch '(?m)DOKAN_RESOLVED_DIR=(.+)$') {
        throw "[$Label] CMake configure output did not report DOKAN_RESOLVED_DIR:`n$ConfigureOutput"
    }
    $resolvedNorm = ([System.IO.Path]::GetFullPath($Matches[1].Trim())).TrimEnd('\', '/')
    $expectedNorm = ([System.IO.Path]::GetFullPath($ExpectedDir.Trim())).TrimEnd('\', '/')
    if ($resolvedNorm -ine $expectedNorm) {
        throw "[$Label] Dokan_DIR resolved to '$resolvedNorm', expected registry path '$expectedNorm'."
    }
}

function Get-ConsumerConfigureArgs {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$SourceDir,
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$Arch,
        [string]$CmakeGenerator = '',
        [string]$PrefixPath = '',
        [bool]$IsolateRegistryDiscovery = $false,
        [bool]$RequireFuse = $false
    )

    $cfgArgs = @('-S', $SourceDir, '-B', $BuildDir, '-A', $Arch)
    if (-not [string]::IsNullOrWhiteSpace($CmakeGenerator)) {
        $cfgArgs += @('-G', $CmakeGenerator)
    }
    if (-not [string]::IsNullOrWhiteSpace($PrefixPath)) {
        $cfgArgs += @(
            '-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF',
            '-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF',
            "-DCMAKE_PREFIX_PATH=$PrefixPath"
        )
    } elseif ($IsolateRegistryDiscovery) {
        $cfgArgs += @(
            '-DCMAKE_PREFIX_PATH=',
            '-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF',
            '-DCMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH=OFF',
            '-DCMAKE_FIND_USE_CMAKE_ENVIRONMENT_PATH=OFF',
            '-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF',
            '-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=ON'
        )
    }
    if ($RequireFuse) {
        $cfgArgs += '-DDOKAN_TEST_FUSE=ON'
    }
    return $cfgArgs
}

function Confirm-ConsumerPeArtifacts {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][string]$Label,
        [bool]$RequireFuse = $false
    )

    $expectedMachine = switch ($Arch) {
        'x64'   { [uint16]0x8664 }
        'Win32' { [uint16]0x014C }
        'ARM64' { [uint16]0xAA64 }
        default { throw "Unsupported architecture '$Arch'." }
    }

    $artifacts = @(
        @{ Path = (Join-Path $BuildDir 'Release\dokan_cmake_consumer.exe'); Description = 'Built consumer binary' },
        @{ Path = (Join-Path $BuildDir 'Release\dokan3.dll'); Description = 'Copied dokan3.dll' }
    )
    if ($RequireFuse) {
        $artifacts += @{ Path = (Join-Path $BuildDir 'Release\dokanfuse3.dll'); Description = 'Copied dokanfuse3.dll' }
    }

    foreach ($artifact in $artifacts) {
        if (-not (Test-Path -LiteralPath $artifact.Path -PathType Leaf)) {
            throw "[$Label] $($artifact.Description) not found: $($artifact.Path)"
        }
        $machine = Get-PeMachineType -Path $artifact.Path
        if ($machine -ne $expectedMachine) {
            throw "[$Label] $($artifact.Description) PE machine 0x$($machine.ToString('X4')) != expected 0x$($expectedMachine.ToString('X4'))."
        }
    }
}

function Assert-ConsumerBuild {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$CmakeExe,
        [Parameter(Mandatory = $true)][string]$SourceDir,
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$LogWorkDir,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][string]$Label,
        [string]$CmakeGenerator = '',
        [string]$PrefixPath = '',
        [string]$ExpectedDokanDir = '',
        [bool]$IsolateRegistryDiscovery = $false,
        [bool]$RequireFuse = $false
    )

    if (Test-Path -LiteralPath $BuildDir) {
        Remove-Item -LiteralPath $BuildDir -Recurse -Force
    }

    $cfgArgParams = @{
        SourceDir                = $SourceDir
        BuildDir                 = $BuildDir
        Arch                     = $Arch
        CmakeGenerator           = $CmakeGenerator
        PrefixPath               = $PrefixPath
        IsolateRegistryDiscovery = $IsolateRegistryDiscovery
        RequireFuse              = $RequireFuse
    }
    $cfgArgs = Get-ConsumerConfigureArgs @cfgArgParams

    $savedPrefixEnv = $env:CMAKE_PREFIX_PATH
    $savedRootEnv = $env:Dokan_ROOT
    try {
        if ($IsolateRegistryDiscovery) {
            $env:CMAKE_PREFIX_PATH = ''
            $env:Dokan_ROOT = ''
        }
        $cfg = Invoke-CmakeCaptured -CmakeExe $CmakeExe -Arguments $cfgArgs -LogWorkDir $LogWorkDir
    } finally {
        if ($IsolateRegistryDiscovery) {
            $env:CMAKE_PREFIX_PATH = $savedPrefixEnv
            $env:Dokan_ROOT = $savedRootEnv
        }
    }
    if ($cfg.ExitCode -ne 0) {
        throw "[$Label] CMake configure failed (exit $($cfg.ExitCode)):`n$($cfg.Output)"
    }
    if (-not [string]::IsNullOrWhiteSpace($ExpectedDokanDir)) {
        Confirm-ResolvedDokanDirMatches -ConfigureOutput $cfg.Output -ExpectedDir $ExpectedDokanDir -Label $Label
    }

    $bld = Invoke-CmakeCaptured -CmakeExe $CmakeExe -Arguments @('--build', $BuildDir, '--config', 'Release') -LogWorkDir $LogWorkDir
    if ($bld.ExitCode -ne 0) {
        throw "[$Label] CMake build failed (exit $($bld.ExitCode)):`n$($bld.Output)"
    }

    Confirm-ConsumerPeArtifacts -BuildDir $BuildDir -Arch $Arch -Label $Label -RequireFuse $RequireFuse

    $exePath = Join-Path $BuildDir 'Release\dokan_cmake_consumer.exe'
    $out = & $exePath 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "[$Label] Consumer binary exited $LASTEXITCODE`: $($out -join ' ')"
    }
    [Console]::WriteLine("[PASS] $Label ($Arch): $($out -join ' ')")
}

function Assert-FindPackageProbe {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$CmakeExe,
        [Parameter(Mandatory = $true)][string]$ProbeName,
        [Parameter(Mandatory = $true)][string]$FindStatement,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][string]$DokanDir,
        [Parameter(Mandatory = $true)][string]$ProbeWorkDir,
        [Parameter(Mandatory = $true)][bool]$ExpectSuccess,
        [string]$CmakeGenerator = '',
        [string]$ExpectedErrorSubstring = ''
    )

    $probeSrc = Join-Path $ProbeWorkDir "probe_${ProbeName}_src"
    $probeBld = Join-Path $ProbeWorkDir "probe_${ProbeName}_bld"
    foreach ($d in @($probeSrc, $probeBld)) {
        if (Test-Path -LiteralPath $d) {
            Remove-Item -LiteralPath $d -Recurse -Force
        }
    }
    New-Item -ItemType Directory -Path $probeSrc -Force | Out-Null

    $cmakeLists = @"
cmake_minimum_required(VERSION 3.15)
project(dokan_probe_$ProbeName LANGUAGES C)
$FindStatement
"@
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $probeSrc 'CMakeLists.txt'), $cmakeLists, $utf8NoBom)

    $cfgArgs = @(
        '-S', $probeSrc,
        '-B', $probeBld,
        '-A', $Arch,
        '-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF',
        '-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF',
        "-DDokan_DIR=$DokanDir"
    )
    if (-not [string]::IsNullOrWhiteSpace($CmakeGenerator)) {
        $cfgArgs += @('-G', $CmakeGenerator)
    }

    $res = Invoke-CmakeCaptured -CmakeExe $CmakeExe -Arguments $cfgArgs -LogWorkDir $ProbeWorkDir
    if ($ExpectSuccess) {
        if ($res.ExitCode -ne 0) {
            throw "[Probe:$ProbeName] Expected success, got exit $($res.ExitCode):`n$($res.Output)"
        }
    } else {
        if ($res.ExitCode -eq 0) {
            throw "[Probe:$ProbeName] Expected failure, but configure succeeded."
        }
        $normalizedOutput = $res.Output -replace '\s+', ' '
        if (-not [string]::IsNullOrEmpty($ExpectedErrorSubstring) -and $normalizedOutput.IndexOf($ExpectedErrorSubstring, [StringComparison]::OrdinalIgnoreCase) -lt 0) {
            throw "[Probe:$ProbeName] Failed as expected, but output lacked '$ExpectedErrorSubstring':`n$($res.Output)"
        }
    }
    [Console]::WriteLine("[PASS] Probe:$ProbeName (expectSuccess=$ExpectSuccess)")
}

$hostArch = Get-HostArchTag
if ($Architectures.Count -eq 0) {
    $Architectures = if ($hostArch -eq 'ARM64') { @('ARM64') } else { @('x64', 'Win32') }
}

if ([string]::IsNullOrWhiteSpace($Prefix)) {
    $envRoot = [Environment]::GetEnvironmentVariable('DokanLibrary3', 'Machine')
    if (-not [string]::IsNullOrWhiteSpace($envRoot)) {
        $Prefix = $envRoot
    } elseif (-not $TestRegistryDiscovery) {
        throw 'Specify -Prefix <DokanLibrary-3 path> or install Dokan 3.x with INSTALLDEVFILES=1.'
    }
}

if (-not [string]::IsNullOrWhiteSpace($Prefix)) {
    if (-not (Test-Path -LiteralPath $Prefix -PathType Container)) {
        throw "Dokan prefix directory not found: $Prefix"
    }
    $resolvedPrefix = (Resolve-Path -LiteralPath $Prefix).ProviderPath
    if ($resolvedPrefix -notmatch '^[A-Za-z]:\\$') {
        $resolvedPrefix = $resolvedPrefix.TrimEnd('\', '/')
    }
    $Prefix = $resolvedPrefix
}

$WorkDir = Resolve-CallerPath -Path $WorkDir
$cmakeExe = Resolve-WindowsCMake
$consumerSrc = Join-Path $PSScriptRoot 'cmake_consumer'
if (-not (Test-Path -LiteralPath (Join-Path $consumerSrc 'CMakeLists.txt') -PathType Leaf)) {
    throw "Consumer CMakeLists.txt not found under $consumerSrc"
}

if (Test-Path -LiteralPath $WorkDir) {
    Remove-Item -LiteralPath $WorkDir -Recurse -Force
}
New-Item -ItemType Directory -Path $WorkDir -Force | Out-Null

foreach ($arch in $Architectures) {
    if (-not [string]::IsNullOrWhiteSpace($Prefix)) {
        $explicitArgs = @{
            CmakeExe       = $cmakeExe
            SourceDir      = $consumerSrc
            BuildDir       = (Join-Path $WorkDir "explicit_$arch")
            LogWorkDir     = $WorkDir
            Arch           = $arch
            Label          = 'ExplicitPrefix'
            CmakeGenerator = $Generator
            PrefixPath     = $Prefix
            RequireFuse    = [bool]$TestFuse
        }
        Assert-ConsumerBuild @explicitArgs
    }
    if ($TestRegistryDiscovery) {
        $expectedRegDir = Get-CmakeRegistryDokanDir -Arch $arch
        $registryArgs = @{
            CmakeExe                 = $cmakeExe
            SourceDir                = $consumerSrc
            BuildDir                 = (Join-Path $WorkDir "registry_$arch")
            LogWorkDir               = $WorkDir
            Arch                     = $arch
            Label                    = 'RegistryDiscovery'
            CmakeGenerator           = $Generator
            PrefixPath               = ''
            ExpectedDokanDir         = $expectedRegDir
            IsolateRegistryDiscovery = $true
            RequireFuse              = [bool]$TestFuse
        }
        Assert-ConsumerBuild @registryArgs
    }
}

if ([string]::IsNullOrWhiteSpace($Prefix)) {
    [Console]::WriteLine('[SKIP] Prefix-based find_package probes skipped (-Prefix not provided and DokanLibrary3 env var is unset).')
} else {
    $dokanConfigDir = Join-Path $Prefix 'lib\cmake\Dokan'
    if (-not (Test-Path -LiteralPath (Join-Path $dokanConfigDir 'DokanConfig.cmake') -PathType Leaf)) {
        throw "DokanConfig.cmake not found in $dokanConfigDir"
    }
    $metaFile = Join-Path $dokanConfigDir 'DokanTargetsMeta.cmake'
    if (-not (Test-Path -LiteralPath $metaFile -PathType Leaf)) {
        throw "DokanTargetsMeta.cmake not found in $dokanConfigDir"
    }
    $metaContent = Get-Content -LiteralPath $metaFile -Raw
    if ($metaContent -notmatch '_DOKAN_PACKAGE_VERSION\s+"([^"]+)"') {
        throw "Unable to parse _DOKAN_PACKAGE_VERSION from $metaFile"
    }
    $installedVersion = $Matches[1]
    $instVerObj = [version]::Parse($installedVersion)
    $exactMismatchRev = if ($instVerObj.Revision -gt 0) { $instVerObj.Revision - 1 } else { 1 }
    $exactMismatchVersion = "$($instVerObj.Major).$($instVerObj.Minor).$($instVerObj.Build).$exactMismatchRev"
    $incompatMsg = 'Could not find a configuration file for package "Dokan" that is compatible'
    $exactMismatchMsg = "Could not find a configuration file for package `"Dokan`" that exactly matches requested version `"$exactMismatchVersion`""
    $optionalProbeStmt = @"
find_package(Dokan 3.0 CONFIG REQUIRED OPTIONAL_COMPONENTS nonexistent)
if(NOT Dokan_FOUND OR Dokan_nonexistent_FOUND)
  message(FATAL_ERROR "Unexpected OPTIONAL_COMPONENTS result: FOUND=`${Dokan_FOUND} non=`${Dokan_nonexistent_FOUND}")
endif()
"@

    $probes = @(
        @{ ProbeName = 'RejectV2';                    FindStatement = 'find_package(Dokan 2.0 CONFIG REQUIRED)';                       ExpectSuccess = $false; ExpectedErrorSubstring = $incompatMsg },
        @{ ProbeName = 'RejectV4';                    FindStatement = 'find_package(Dokan 4.0 CONFIG REQUIRED)';                       ExpectSuccess = $false; ExpectedErrorSubstring = $incompatMsg },
        @{ ProbeName = 'RejectHigherMinor';           FindStatement = 'find_package(Dokan 3.99 CONFIG REQUIRED)';                      ExpectSuccess = $false; ExpectedErrorSubstring = $incompatMsg },
        @{ ProbeName = 'AcceptExactVersion';          FindStatement = "find_package(Dokan $installedVersion EXACT CONFIG REQUIRED)";   ExpectSuccess = $true;  ExpectedErrorSubstring = '' },
        @{ ProbeName = 'RejectExactMismatch';         FindStatement = "find_package(Dokan $exactMismatchVersion EXACT CONFIG REQUIRED)"; ExpectSuccess = $false; ExpectedErrorSubstring = $exactMismatchMsg },
        @{ ProbeName = 'AcceptRangeExcludeUpper';     FindStatement = 'find_package(Dokan 3.0...<4.0 CONFIG REQUIRED)';                ExpectSuccess = $true;  ExpectedErrorSubstring = '' },
        @{ ProbeName = 'AcceptRangeIncludeUpper';     FindStatement = 'find_package(Dokan 3.0...3.0 CONFIG REQUIRED)';                 ExpectSuccess = $true;  ExpectedErrorSubstring = '' },
        @{ ProbeName = 'AcceptCrossMajorRange';       FindStatement = 'find_package(Dokan 2.0...3.5 CONFIG REQUIRED)';                 ExpectSuccess = $true;  ExpectedErrorSubstring = '' },
        @{ ProbeName = 'RejectRangeBelowV3';          FindStatement = 'find_package(Dokan 2.0...<3.0 CONFIG REQUIRED)';                ExpectSuccess = $false; ExpectedErrorSubstring = $incompatMsg },
        @{ ProbeName = 'AcceptOptionalBadComponent';  FindStatement = $optionalProbeStmt;                                              ExpectSuccess = $true;  ExpectedErrorSubstring = '' },
        @{ ProbeName = 'RejectBadComponent';          FindStatement = 'find_package(Dokan 3.0 CONFIG REQUIRED COMPONENTS nonexistent)'; ExpectSuccess = $false; ExpectedErrorSubstring = 'Unsupported Dokan component' }
    )

    foreach ($arch in $Architectures) {
        foreach ($probe in $probes) {
            $probeArgs = @{
                CmakeExe               = $cmakeExe
                ProbeName              = "$($probe.ProbeName)_$arch"
                FindStatement          = $probe.FindStatement
                Arch                   = $arch
                DokanDir               = $dokanConfigDir
                ProbeWorkDir           = $WorkDir
                CmakeGenerator         = $Generator
                ExpectSuccess          = $probe.ExpectSuccess
                ExpectedErrorSubstring = $probe.ExpectedErrorSubstring
            }
            Assert-FindPackageProbe @probeArgs
        }

        # Synthetic arch-mismatch test: copy config files with mismatched installed archs.
        $mismatchArch = if ($arch -eq 'ARM64') { 'x64' } else { 'ARM64' }
        $synDir = Join-Path $WorkDir "synthetic_arch_mismatch_$arch\lib\cmake\Dokan"
        New-Item -ItemType Directory -Path $synDir -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $dokanConfigDir 'DokanConfig.cmake') -Destination $synDir
        Copy-Item -LiteralPath (Join-Path $dokanConfigDir 'DokanConfigVersion.cmake') -Destination $synDir
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        $metaText = @"
set(_DOKAN_PACKAGE_VERSION "$installedVersion")
set(_DOKAN_MAJOR_VERSION "3")
set(_DOKAN_INSTALLED_ARCHS "$mismatchArch")
"@
        [System.IO.File]::WriteAllText((Join-Path $synDir 'DokanTargetsMeta.cmake'), $metaText, $utf8NoBom)

        $archMismatchArgs = @{
            CmakeExe               = $cmakeExe
            ProbeName              = "RejectArchMismatch_$arch"
            FindStatement          = 'find_package(Dokan 3.0 CONFIG REQUIRED)'
            Arch                   = $arch
            DokanDir               = $synDir
            ProbeWorkDir           = $WorkDir
            CmakeGenerator         = $Generator
            ExpectSuccess          = $false
            ExpectedErrorSubstring = 'does not include target architecture'
        }
        Assert-FindPackageProbe @archMismatchArgs
    }
}

[Console]::WriteLine('[PASS] All Dokan CMake package configuration tests succeeded.')
