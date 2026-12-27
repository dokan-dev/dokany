<#
.SYNOPSIS
    Builds the file system test tools for CI: dokan_fstest.exe (tests/fstest),
    dokan_driver_test.exe (tests/driver_test), and fsx.exe (Liryna/fstools).

.DESCRIPTION
    Independent of the Dokan build, so CI runs fstest and driver_test in
    parallel jobs via -Component (default: all).
    Stages (depending on -Component):
        * $OutputDir\fstest: dokan_fstest.exe, baselines\ and license files (all, fstest)
        * $OutputDir\driver_test: dokan_driver_test.exe and baselines\ (all, driver_test)
        * $OutputDir\fsx.exe (all, fstest)
        * $ReleaseDir\dokan-fstest-<version>.zip (contents of $OutputDir\fstest; all, fstest)
#>
[CmdletBinding()]
param(
    [int]$BuildNumber = 0,
    [ValidateSet('all', 'fstest', 'driver_test')]
    [string]$Component = 'all',
    [string]$OutputDir = 'ci-test-tools',
    [string]$ReleaseDir = 'ci-release-fstest',
    [string]$FsTestDepsCacheDir = '',
    # Optional directory caching prebuilt dokan_fstest.exe, fsx.exe, and LICENSE-googletest.txt.
    # Baselines and repo license files are ALWAYS staged fresh from the current checkout.
    [string]$PrebuiltBinDir = '',
    [switch]$PrebuiltCacheHit,
    [switch]$SavePrebuiltBin,
    # Optional directory caching prebuilt dokan_driver_test.exe.
    [string]$DriverTestPrebuiltBinDir = '',
    [switch]$DriverTestPrebuiltCacheHit,
    [switch]$SaveDriverTestPrebuiltBin,
    # Optional filename prefix for the staged release archive (e.g. 'pr-42-' on pull requests).
    [string]$ArtifactPrefix = ''
)

$ErrorActionPreference = 'Stop'

if ($ArtifactPrefix -notmatch '^[A-Za-z0-9_.-]*$') {
    throw "Invalid ArtifactPrefix '$ArtifactPrefix': only ASCII letters, digits, '_', '.', and '-' are allowed."
}

function Resolve-TargetPath {
    param(
        [Parameter(Mandatory = $true)]
        [string]$BasePath,
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    if ([System.IO.Path]::IsPathRooted($Path)) {
        return $Path
    }
    return (Join-Path -Path $BasePath -ChildPath $Path)
}

function Invoke-WithRetry {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Description,
        [Parameter(Mandatory = $true)]
        [scriptblock]$Action,
        [int]$MaxAttempts = 3,
        [int]$DelaySeconds = 10
    )

    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            & $Action
            return
        } catch {
            if ($attempt -ge $MaxAttempts) {
                throw
            }
            Write-Warning "$Description failed (attempt $attempt/$MaxAttempts): $($_.Exception.Message). Retrying in ${DelaySeconds}s..."
            Start-Sleep -Seconds $DelaySeconds
        }
    }
}

$buildFsTest = $Component -in @('all', 'fstest')
$buildDriverTest = $Component -in @('all', 'driver_test')

$fsTestOnlyParams = @(
    'BuildNumber', 'ReleaseDir', 'PrebuiltBinDir',
    'PrebuiltCacheHit', 'SavePrebuiltBin', 'ArtifactPrefix'
)
$driverTestOnlyParams = @(
    'DriverTestPrebuiltBinDir', 'DriverTestPrebuiltCacheHit',
    'SaveDriverTestPrebuiltBin'
)
$disallowedParams = @()
if (-not $buildFsTest) {
    $disallowedParams += $fsTestOnlyParams
}
if (-not $buildDriverTest) {
    $disallowedParams += $driverTestOnlyParams
}
$unexpectedParams = @($disallowedParams | Where-Object { $PSBoundParameters.ContainsKey($_) })
if ($unexpectedParams.Count -gt 0) {
    $formatted = ($unexpectedParams | ForEach-Object { "-$_" }) -join ', '
    throw "Parameter(s) $formatted cannot be used when -Component is '$Component'."
}

if ($buildFsTest -and -not $PSBoundParameters.ContainsKey('BuildNumber')) {
    throw "-BuildNumber is required when -Component is '$Component'."
}

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $repoRoot

. .\scripts\build_helper.ps1
if ($buildFsTest) {
    . .\scripts\fstest_common.ps1
}

$sevenZip = ''
$version = ''
$fsTestExePath = ''
$fsxExePath = ''
$gtestLicensePath = ''
if ($buildFsTest) {
    $sevenZip = (Get-Command 7z.exe -ErrorAction SilentlyContinue | Select-Object -First 1).Source
    if (-not $sevenZip) {
        $sevenZip = 'C:\Program Files\7-Zip\7z.exe'
    }
    if (-not (Test-Path -LiteralPath $sevenZip -PathType Leaf)) {
        throw "7z.exe not found at $sevenZip"
    }

    $version = (& "$PSScriptRoot\get_version.ps1" -BuildNumber $BuildNumber | Select-Object -First 1).ToString().Trim()
    if ($version -notmatch '^\d+\.\d+\.\d+\.\d+$') {
        throw "Invalid version '$version' returned by get_version.ps1"
    }

    $prebuiltAbs = if (-not [string]::IsNullOrWhiteSpace($PrebuiltBinDir)) {
        Resolve-TargetPath -BasePath $repoRoot -Path $PrebuiltBinDir
    } else {
        ''
    }

    $usedPrebuilt = $false
    if ($PrebuiltCacheHit -and -not [string]::IsNullOrWhiteSpace($prebuiltAbs)) {
        $cachedFsTest = Join-Path $prebuiltAbs 'dokan_fstest.exe'
        $cachedFsx = Join-Path $prebuiltAbs 'fsx.exe'
        $cachedGtestLicense = Join-Path $prebuiltAbs 'LICENSE-googletest.txt'
        if ((Test-Path -LiteralPath $cachedFsTest -PathType Leaf) -and
            (Test-Path -LiteralPath $cachedFsx -PathType Leaf) -and
            (Test-Path -LiteralPath $cachedGtestLicense -PathType Leaf)) {
            try {
                $listOut = @(Exec-External { & $cachedFsTest --gtest_list_tests })
                $testCount = @($listOut | Where-Object { $_ -match '^\s+\S' }).Count
                if ($testCount -le 0) {
                    throw "Cached dokan_fstest.exe listed 0 tests."
                }
                Write-Host "Using cached prebuilt test tools from $prebuiltAbs ($testCount fstest tests)."
                $fsTestExePath = $cachedFsTest
                $fsxExePath = $cachedFsx
                $gtestLicensePath = $cachedGtestLicense
                $usedPrebuilt = $true
            } catch {
                Write-Warning "Cached prebuilt test tools failed verification ($($_.Exception.Message)); rebuilding from source."
            }
        } else {
            Write-Warning "Prebuilt cache hit reported, but expected files are missing in $prebuiltAbs; rebuilding from source."
        }
    }

    if (-not $usedPrebuilt) {
        Add-VisualStudio-Path
        $msbuild = (Get-Command msbuild.exe -CommandType Application | Select-Object -First 1).Source
        $fstoolsRevision = Get-DokanFsToolsRevision

        # 1. dokan_fstest.exe: static CRT, Server 2016 import gate, self-tests, warnings-as-errors.
        $fsTestArgs = @{
            Configuration    = 'Release'
            VerifyStaticCrt  = $true
            WarningsAsErrors = $true
        }
        if (-not [string]::IsNullOrWhiteSpace($FsTestDepsCacheDir)) {
            $fsTestArgs['CacheDir'] = $FsTestDepsCacheDir
        }
        & .\scripts\build_fstest.ps1 @fsTestArgs
        if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) {
            throw "scripts\build_fstest.ps1 failed with exit code $LASTEXITCODE"
        }

        # 2. fsx.exe, so the test VMs do not need Visual Studio.
        $fstoolsDir = Join-Path $repoRoot 'build\fstools'
        New-Item -ItemType Directory -Force -Path $fstoolsDir | Out-Null
        Push-Location -LiteralPath $fstoolsDir
        try {
            if (-not (Test-Path -LiteralPath '.git')) {
                Exec-External { & git init -q }
            }
            Invoke-WithRetry -Description "git fetch fstools $fstoolsRevision" -Action {
                Exec-External { & git fetch -q --depth 1 https://github.com/Liryna/fstools.git $fstoolsRevision }
            }
            Exec-External { & git checkout -q --detach FETCH_HEAD }
            Exec-External { & $msbuild '.\winfstest.sln' '/m' '/p:Configuration=Release' '/p:Platform=x64' }
        } finally {
            Pop-Location
        }

        $fsTestExePath = "$repoRoot\tests\fstest\build\bin\Release\dokan_fstest.exe"
        $fsxExePath = "$fstoolsDir\src\fsx\fsx.exe"
        $gtestLicensePath = "$repoRoot\tests\fstest\build\_deps\googletest-src\LICENSE"

        if ($SavePrebuiltBin -and -not [string]::IsNullOrWhiteSpace($prebuiltAbs)) {
            Remove-Item -LiteralPath $prebuiltAbs -Recurse -Force -ErrorAction SilentlyContinue
            New-Item -ItemType Directory -Force -Path $prebuiltAbs | Out-Null
            Copy-Item -LiteralPath $fsTestExePath -Destination (Join-Path $prebuiltAbs 'dokan_fstest.exe')
            Copy-Item -LiteralPath $fsxExePath -Destination (Join-Path $prebuiltAbs 'fsx.exe')
            Copy-Item -LiteralPath $gtestLicensePath -Destination (Join-Path $prebuiltAbs 'LICENSE-googletest.txt')
        }
    }

    # Validate current repo baselines against the active dokan_fstest.exe (catches baseline drift
    # even on prebuilt binary cache hits when only tests/fstest/baselines/** changed).
    foreach ($baselineName in @('dokan_memfs.json', 'dokan_mirror.json')) {
        $baselinePath = Join-Path $repoRoot "tests\fstest\baselines\$baselineName"
        Exec-External { & $fsTestExePath "--validate-baseline=$baselinePath" }
    }
}

# 2b. dokan_driver_test.exe: static CRT, dynamic dokan3.dll loading, Server 2016 import gate.
$driverTestExePath = ''
if ($buildDriverTest) {
    $driverPrebuiltAbs = if (-not [string]::IsNullOrWhiteSpace($DriverTestPrebuiltBinDir)) {
        Resolve-TargetPath -BasePath $repoRoot -Path $DriverTestPrebuiltBinDir
    } else {
        ''
    }
    $usedDriverPrebuilt = $false
    if ($DriverTestPrebuiltCacheHit -and -not [string]::IsNullOrWhiteSpace($driverPrebuiltAbs)) {
        $cachedDriverTest = Join-Path $driverPrebuiltAbs 'dokan_driver_test.exe'
        if (Test-Path -LiteralPath $cachedDriverTest -PathType Leaf) {
            try {
                $dtListOut = @(Exec-External { & $cachedDriverTest --gtest_list_tests })
                $dtCount = @($dtListOut | Where-Object { $_ -match '^\s+\S' }).Count
                if ($dtCount -le 0) {
                    throw 'Cached dokan_driver_test.exe listed 0 tests.'
                }
                Write-Host "Using cached prebuilt dokan_driver_test.exe from $driverPrebuiltAbs ($dtCount tests)."
                $driverTestExePath = $cachedDriverTest
                $usedDriverPrebuilt = $true
            } catch {
                Write-Warning "Cached dokan_driver_test.exe failed verification ($($_.Exception.Message)); rebuilding from source."
            }
        } else {
            Write-Warning "Driver-test cache hit reported, but dokan_driver_test.exe is missing in $driverPrebuiltAbs; rebuilding from source."
        }
    }

    if (-not $usedDriverPrebuilt) {
        $driverTestArgs = @{
            Configuration    = 'Release'
            VerifyStaticCrt  = $true
            WarningsAsErrors = $true
        }
        $localGTestSrc = Join-Path $repoRoot 'tests\fstest\build\_deps\googletest-src'
        if (Test-Path -LiteralPath (Join-Path $localGTestSrc 'CMakeLists.txt') -PathType Leaf) {
            $driverTestArgs['GTestSourceDir'] = $localGTestSrc
        }
        $localJsonSrc = Join-Path $repoRoot 'tests\fstest\build\_deps\nlohmann_json-src'
        if ((Test-Path -LiteralPath (Join-Path $localJsonSrc 'include\nlohmann\json.hpp') -PathType Leaf) -or
            (Test-Path -LiteralPath (Join-Path $localJsonSrc 'nlohmann\json.hpp') -PathType Leaf)) {
            $driverTestArgs['JsonSourceDir'] = $localJsonSrc
        }
        if (-not [string]::IsNullOrWhiteSpace($FsTestDepsCacheDir)) {
            $driverTestArgs['CacheDir'] = $FsTestDepsCacheDir
        }
        & .\scripts\build_driver_test.ps1 @driverTestArgs
        if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) {
            throw "scripts\build_driver_test.ps1 failed with exit code $LASTEXITCODE"
        }
        $driverTestExePath = "$repoRoot\tests\driver_test\build\bin\Release\dokan_driver_test.exe"
        if ($SaveDriverTestPrebuiltBin -and -not [string]::IsNullOrWhiteSpace($driverPrebuiltAbs)) {
            Remove-Item -LiteralPath $driverPrebuiltAbs -Recurse -Force -ErrorAction SilentlyContinue
            New-Item -ItemType Directory -Force -Path $driverPrebuiltAbs | Out-Null
            Copy-Item -LiteralPath $driverTestExePath -Destination (Join-Path $driverPrebuiltAbs 'dokan_driver_test.exe')
        }
    }

    # Validate current repo driver-test baseline against the active dokan_driver_test.exe
    # (catches baseline drift even on prebuilt binary cache hits).
    $driverBaselinePath = Join-Path $repoRoot 'tests\driver_test\baselines\dokan_driver.json'
    Exec-External { & $driverTestExePath "--validate-baseline=$driverBaselinePath" }
}

# 3. Stage the selected tools and (for fstest) the dokan-fstest release zip.
$outputAbs = Resolve-TargetPath -BasePath $repoRoot -Path $OutputDir
Remove-Item -LiteralPath $outputAbs -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $outputAbs | Out-Null
$stagedDirs = @($outputAbs)

if ($buildDriverTest) {
    $driverTestStage = Join-Path $outputAbs 'driver_test'
    New-Item -ItemType Directory -Force -Path $driverTestStage | Out-Null
    Copy-Item -LiteralPath $driverTestExePath -Destination "$driverTestStage\dokan_driver_test.exe"
    Copy-Item -LiteralPath "$repoRoot\tests\driver_test\baselines" -Destination $driverTestStage -Recurse
}

if ($buildFsTest) {
    $releaseAbs = Resolve-TargetPath -BasePath $repoRoot -Path $ReleaseDir
    Remove-Item -LiteralPath $releaseAbs -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force -Path $releaseAbs | Out-Null
    $stagedDirs += $releaseAbs

    $fsTestStage = Join-Path $outputAbs 'fstest'
    New-Item -ItemType Directory -Force -Path $fsTestStage | Out-Null
    Copy-Item -LiteralPath $fsTestExePath -Destination "$fsTestStage\dokan_fstest.exe"
    Copy-Item -LiteralPath "$repoRoot\tests\fstest\baselines" -Destination $fsTestStage -Recurse
    Copy-Item -LiteralPath "$repoRoot\tests\fstest\LICENSE" -Destination "$fsTestStage\LICENSE"
    Copy-Item -LiteralPath $gtestLicensePath -Destination "$fsTestStage\LICENSE-googletest.txt"
    Copy-Item -LiteralPath "$repoRoot\tests\fstest\LICENSE-nlohmann-json.txt" -Destination "$fsTestStage\LICENSE-nlohmann-json.txt"
    Copy-Item -LiteralPath $fsxExePath -Destination "$outputAbs\fsx.exe"

    $releaseZip = Join-Path $releaseAbs "${ArtifactPrefix}dokan-fstest-$version.zip"
    Exec-External { & $sevenZip a -tzip $releaseZip "$fsTestStage\*" | Out-Null }

    # 4. Round-trip verify the release archive contents.
    $tempRoot = if (-not [string]::IsNullOrWhiteSpace($env:RUNNER_TEMP)) {
        $env:RUNNER_TEMP
    } else {
        [System.IO.Path]::GetTempPath()
    }
    $verifyDir = Join-Path $tempRoot "verify-dokan-fstest-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory -Force -Path $verifyDir | Out-Null
    try {
        Exec-External { & $sevenZip x -y "-o$verifyDir" -- $releaseZip | Out-Null }
        $expectedFiles = @(
            'dokan_fstest.exe',
            'baselines\dokan_memfs.json',
            'baselines\dokan_mirror.json',
            'LICENSE',
            'LICENSE-googletest.txt',
            'LICENSE-nlohmann-json.txt'
        )
        foreach ($relPath in $expectedFiles) {
            $extractedPath = Join-Path $verifyDir $relPath
            if (-not (Test-Path -LiteralPath $extractedPath -PathType Leaf)) {
                throw "Archive verification failed: '$relPath' missing from $releaseZip"
            }
        }
    } finally {
        Remove-Item -LiteralPath $verifyDir -Recurse -Force -ErrorAction SilentlyContinue
    }

    if ($env:GITHUB_OUTPUT) {
        Add-Content -Path $env:GITHUB_OUTPUT -Value "version=$version"
    }
}
Get-ChildItem -LiteralPath $stagedDirs -Recurse -File | Format-Table FullName, Length
