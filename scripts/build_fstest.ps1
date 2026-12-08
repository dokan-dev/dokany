[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',
    [string]$BuildDir = 'tests\fstest\build',
    [string]$CacheDir = '',
    [string]$GTestSourceDir = '',
    [string]$JsonSourceDir = '',
    [ValidateSet('msvc', 'clang-cl')]
    [string]$Compiler = 'msvc',
    [switch]$VerifyStaticCrt,
    [switch]$SkipSelfTest,
    [switch]$SkipCli,
    [switch]$WarningsAsErrors,
    [string[]]$CMakeExtraArgs = @()
)

$ErrorActionPreference = 'Stop'

if ($VerifyStaticCrt -and $SkipCli) {
    throw '-VerifyStaticCrt cannot be combined with -SkipCli because static libraries (.lib) do not have a PE import table to verify via dumpbin /imports.'
}

$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path -Path $PSScriptRoot -ChildPath 'build_helper.ps1')
. (Join-Path -Path $PSScriptRoot -ChildPath 'cmake_test_helper.ps1')

$sourceDir = Join-Path $repoRoot 'tests\fstest'
if (-not (Test-Path -LiteralPath (Join-Path $sourceDir 'CMakeLists.txt') -PathType Leaf)) {
    throw "tests/fstest/CMakeLists.txt not found at $sourceDir"
}

$deps = Get-DokanTestDependencyPins `
    -DepsJsonPath (Join-Path $sourceDir 'deps.json') `
    -RequiredDependencies @('googletest', 'nlohmann_json')

$resolvedBuildDir = if ($PSBoundParameters.ContainsKey('BuildDir')) {
    Resolve-CallerPath -Path $BuildDir
} else {
    Join-Path $repoRoot $BuildDir
}
$resolvedCacheDir = if (-not [string]::IsNullOrWhiteSpace($CacheDir)) {
    Resolve-CallerPath -Path $CacheDir
} else {
    ''
}
$resolvedGTestSourceDir = if (-not [string]::IsNullOrWhiteSpace($GTestSourceDir)) {
    Resolve-CallerPath -Path $GTestSourceDir
} else {
    ''
}
$resolvedJsonSourceDir = if (-not [string]::IsNullOrWhiteSpace($JsonSourceDir)) {
    Resolve-CallerPath -Path $JsonSourceDir
} else {
    ''
}

$gtestArchiveUrl = ''
$jsonArchiveUrl = ''
if (-not [string]::IsNullOrWhiteSpace($resolvedCacheDir)) {
    if ([string]::IsNullOrWhiteSpace($resolvedGTestSourceDir)) {
        $gt = $deps['googletest']
        $gtestCache = Get-CachedDependency `
            -CacheDirectory $resolvedCacheDir `
            -Url $gt.Url `
            -FileName $gt.FileName `
            -ExpectedSha256 $gt.Sha256
        $gtestArchiveUrl = $gtestCache.CMakeUrl
        $hitState = if ($gtestCache.CacheHit) { 'cache hit' } else { 'downloaded' }
        Write-Output "GoogleTest v$($gt.Version) ($hitState): $($gtestCache.Path)"
    }
    if (-not $SkipCli -and [string]::IsNullOrWhiteSpace($resolvedJsonSourceDir)) {
        $js = $deps['nlohmann_json']
        $jsonCache = Get-CachedDependency `
            -CacheDirectory $resolvedCacheDir `
            -Url $js.Url `
            -FileName $js.FileName `
            -ExpectedSha256 $js.Sha256
        $jsonArchiveUrl = $jsonCache.CMakeUrl
        $hitState = if ($jsonCache.CacheHit) { 'cache hit' } else { 'downloaded' }
        Write-Output "nlohmann/json v$($js.Version) ($hitState): $($jsonCache.Path)"
    }
}

$vsInfo = Resolve-VisualStudioInfo
$cmakeExe = Resolve-WindowsCMake -VsPath $vsInfo.Path
Write-Output "Using Visual Studio: $($vsInfo.Path) (version $($vsInfo.Version))"
Write-Output "Using CMake: $cmakeExe"

Invoke-WithVsDevEnvironment -VsPath $vsInfo.Path -Arch 'amd64' -Action {
    $cmakeArgs = @(Get-DokanCMakeGeneratorArgs `
        -SourceDir $sourceDir `
        -BuildDir $resolvedBuildDir `
        -Configuration $Configuration `
        -Compiler $Compiler `
        -CMakeExe $cmakeExe `
        -VsInfo $vsInfo `
        -Platform 'x64')

    $werrorValue = if ($WarningsAsErrors) { 'ON' } else { 'OFF' }
    $buildCliValue = if ($SkipCli) { 'OFF' } else { 'ON' }
    $cmakeArgs += @(
        '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>',
        '-Dgtest_force_shared_crt=OFF',
        '-DBUILD_GMOCK=OFF',
        '-DINSTALL_GTEST=OFF',
        "-DFSTEST_WERROR=$werrorValue",
        "-DFSTEST_BUILD_CLI=$buildCliValue"
    )

    if (-not [string]::IsNullOrWhiteSpace($resolvedGTestSourceDir)) {
        $cmakeArgs += ("-DFSTEST_GTEST_SOURCE_DIR=" + ($resolvedGTestSourceDir -replace '\\', '/'))
    } elseif (-not [string]::IsNullOrWhiteSpace($gtestArchiveUrl)) {
        $cmakeArgs += "-DFSTEST_GTEST_URL=$gtestArchiveUrl"
    }

    if (-not $SkipCli) {
        if (-not [string]::IsNullOrWhiteSpace($resolvedJsonSourceDir)) {
            $cmakeArgs += ("-DFSTEST_JSON_SOURCE_DIR=" + ($resolvedJsonSourceDir -replace '\\', '/'))
        } elseif (-not [string]::IsNullOrWhiteSpace($jsonArchiveUrl)) {
            $cmakeArgs += "-DFSTEST_JSON_URL=$jsonArchiveUrl"
        }
    }

    if ($CMakeExtraArgs -and $CMakeExtraArgs.Count -gt 0) {
        $cmakeArgs += $CMakeExtraArgs
    }

    Write-Output "Configuring tests/fstest ($Configuration, compiler=$Compiler)..."
    Invoke-DokanExternal { & $cmakeExe @cmakeArgs }

    Write-Output "Building tests/fstest ($Configuration)..."
    $buildArgs = @('--build', $resolvedBuildDir, '--config', $Configuration, '--parallel')
    if ($SkipCli) {
        $buildArgs += @('--target', 'ntfs_helpers', 'ntfs_suite')
    }
    Invoke-DokanExternal { & $cmakeExe @buildArgs }

    if ($SkipCli) {
        $libDir = Join-Path -Path $resolvedBuildDir -ChildPath "lib\$Configuration"
        foreach ($libName in @('ntfs_helpers.lib', 'ntfs_suite_base.lib', 'ntfs_suite.lib')) {
            $libPath = Join-Path -Path $libDir -ChildPath $libName
            if (-not (Test-Path -LiteralPath $libPath -PathType Leaf)) {
                throw "Expected static library not found after build: $libPath"
            }
        }
        Write-Output "Library-only build succeeded (-SkipCli): $libDir"
    } else {
        $binDir = Join-Path $resolvedBuildDir "bin\$Configuration"
        $fsTestExe = Join-Path $binDir 'dokan_fstest.exe'
        $selfTestExe = Join-Path $binDir 'fstest_self_test.exe'

        if (-not (Test-Path -LiteralPath $fsTestExe -PathType Leaf)) {
            throw "Expected binary not found after build: $fsTestExe"
        }

        if (-not $SkipSelfTest) {
            if (-not (Test-Path -LiteralPath $selfTestExe -PathType Leaf)) {
                throw "Expected self-test binary not found after build: $selfTestExe"
            }
            Write-Output "Running fstest_self_test ($selfTestExe)..."
            Invoke-DokanExternal { & $selfTestExe }
        }

        if ($VerifyStaticCrt) {
            Write-Output "Verifying static CRT & Server 2016 base-OS imports for $fsTestExe..."
            $verifiedDlls = Test-StaticCrtImports -BinaryPath $fsTestExe
            Write-Output "Import gate passed. Imported DLLs: $($verifiedDlls -join ', ')"
        }

        $testCount = Test-GTestExecutableSmoke -ExecutablePath $fsTestExe
        Write-Output "Smoke check passed: $fsTestExe lists $testCount tests."
    }
}
