# Shared Windows CMake, Visual Studio toolchain, dependency-cache, and
# static-CRT import-gate helpers used by scripts/build_fstest.ps1 and
# scripts/build_driver_test.ps1.
# Callers must dot-source scripts/build_helper.ps1 before invoking helpers that
# call Find-DokanVisualStudio or Invoke-DokanExternal.

function Get-DokanTestDependencyPins {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$DepsJsonPath,
        [string[]]$RequiredDependencies = @('googletest')
    )

    if (-not (Test-Path -LiteralPath $DepsJsonPath -PathType Leaf)) {
        throw "Dependency pin manifest not found at $DepsJsonPath"
    }

    $pins = [System.IO.File]::ReadAllText($DepsJsonPath) | ConvertFrom-Json
    $result = @{}
    foreach ($depName in $RequiredDependencies) {
        $dep = $pins.$depName
        if ($null -eq $dep) {
            throw "Missing '$depName' entry in $DepsJsonPath"
        }
        foreach ($field in @('version', 'url', 'filename', 'sha256')) {
            if ([string]::IsNullOrWhiteSpace([string]$dep.$field)) {
                throw "Missing '$depName.$field' in $DepsJsonPath"
            }
        }
        $result[$depName] = @{
            Version  = [string]$dep.version
            Url      = [string]$dep.url
            FileName = [string]$dep.filename
            Sha256   = ([string]$dep.sha256).ToLowerInvariant()
        }
    }
    return $result
}

function Resolve-CallerPath {
    param([Parameter(Mandatory = $true)][string]$Path)
    return $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
}

function Get-ExcludedUnixPrefixes {
    $cygwinDir = if (-not [string]::IsNullOrWhiteSpace($env:CYGWIN_INST_DIR)) { $env:CYGWIN_INST_DIR } else { 'C:\cygwin64' }
    $msys2Dir = if (-not [string]::IsNullOrWhiteSpace($env:MSYS2_INST_DIR)) { $env:MSYS2_INST_DIR } else { 'C:\msys64' }
    return @(
        ([System.IO.Path]::GetFullPath($cygwinDir).TrimEnd('\') + '\'),
        ([System.IO.Path]::GetFullPath($msys2Dir).TrimEnd('\') + '\')
    )
}

function Test-ExcludedPath {
    param(
        [Parameter(Mandatory = $true)][string]$FullPath,
        [Parameter(Mandatory = $true)][string[]]$ExcludedPrefixes
    )
    foreach ($prefix in $ExcludedPrefixes) {
        if ($FullPath.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase)) {
            return $true
        }
    }
    return $false
}

function Resolve-VisualStudioInfo {
    $vs = Find-DokanVisualStudio -Requires 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64' -Latest -IncludeVersion -RequireVsWhere | Select-Object -First 1
    if (-not $vs) {
        $vs = Find-DokanVisualStudio -Requires 'Microsoft.Component.MSBuild' -Latest -IncludeVersion -RequireVsWhere | Select-Object -First 1
    }
    if (-not $vs) {
        throw 'Visual Studio installation with C++ tools not found via vswhere.exe.'
    }
    return $vs
}

function Resolve-WindowsCMake {
    param([string]$VsPath = '')
    $excludedPrefixes = Get-ExcludedUnixPrefixes

    foreach ($cmd in @(Get-Command cmake.exe -All -CommandType Application -ErrorAction SilentlyContinue)) {
        if (-not $cmd.Source) { continue }
        $fullSource = [System.IO.Path]::GetFullPath($cmd.Source)
        if (-not (Test-ExcludedPath -FullPath $fullSource -ExcludedPrefixes $excludedPrefixes)) {
            return $fullSource
        }
    }

    $candidates = @(
        "${env:ProgramFiles}\CMake\bin\cmake.exe",
        "${env:ProgramFiles(x86)}\CMake\bin\cmake.exe"
    )
    if (-not [string]::IsNullOrWhiteSpace($VsPath)) {
        $candidates += Join-Path $VsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    }
    foreach ($vs in @(Find-DokanVisualStudio)) {
        $candidates += Join-Path $vs.Path 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    }

    foreach ($candidate in ($candidates | Select-Object -Unique)) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return [System.IO.Path]::GetFullPath($candidate)
        }
    }
    throw 'Native Windows cmake.exe not found (Cygwin and MSYS2 CMake are excluded).'
}

function Resolve-WindowsNinja {
    param([string]$VsPath = '')
    $excludedPrefixes = Get-ExcludedUnixPrefixes

    foreach ($cmd in @(Get-Command ninja.exe -All -CommandType Application -ErrorAction SilentlyContinue)) {
        if (-not $cmd.Source) { continue }
        $fullSource = [System.IO.Path]::GetFullPath($cmd.Source)
        if (-not (Test-ExcludedPath -FullPath $fullSource -ExcludedPrefixes $excludedPrefixes)) {
            return $fullSource
        }
    }

    $candidates = @()
    if (-not [string]::IsNullOrWhiteSpace($VsPath)) {
        $candidates += Join-Path $VsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
    }
    $candidates += @(
        "${env:ProgramFiles}\Ninja\ninja.exe",
        'C:\ProgramData\chocolatey\bin\ninja.exe'
    )
    foreach ($candidate in ($candidates | Select-Object -Unique)) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return [System.IO.Path]::GetFullPath($candidate)
        }
    }
    return $null
}

function Resolve-ClangCl {
    param([string]$VsPath = '')
    $excludedPrefixes = Get-ExcludedUnixPrefixes

    # Prefer the Visual Studio bundled LLVM toolchain so clang-cl matches the
    # active MSVC STL headers (avoiding STL1000 compiler version mismatches).
    $candidates = @()
    if (-not [string]::IsNullOrWhiteSpace($VsPath)) {
        $candidates += Join-Path $VsPath 'VC\Tools\Llvm\x64\bin\clang-cl.exe'
    }
    foreach ($cmd in @(Get-Command clang-cl.exe -All -CommandType Application -ErrorAction SilentlyContinue)) {
        if (-not $cmd.Source) { continue }
        $fullSource = [System.IO.Path]::GetFullPath($cmd.Source)
        if (-not (Test-ExcludedPath -FullPath $fullSource -ExcludedPrefixes $excludedPrefixes)) {
            $candidates += $fullSource
        }
    }
    $candidates += @(
        "${env:ProgramFiles}\LLVM\bin\clang-cl.exe",
        "${env:ProgramFiles(x86)}\LLVM\bin\clang-cl.exe"
    )
    foreach ($candidate in ($candidates | Select-Object -Unique)) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return [System.IO.Path]::GetFullPath($candidate)
        }
    }
    throw 'clang-cl.exe not found on PATH, under Visual Studio LLVM tools, or under Program Files\LLVM.'
}

function Import-VsDevEnvironment {
    param(
        [Parameter(Mandatory = $true)][string]$VsPath,
        [ValidateSet('amd64', 'x86')][string]$Arch = 'amd64'
    )

    $vsDevCmd = Join-Path $VsPath 'Common7\Tools\VsDevCmd.bat'
    if (-not (Test-Path -LiteralPath $vsDevCmd -PathType Leaf)) {
        throw "VsDevCmd.bat not found at $vsDevCmd"
    }

    $sentinel = '===DOKAN_VSDEV_ENV_START==='
    $tempCmd = Join-Path ([System.IO.Path]::GetTempPath()) ("dokan_vsdev_" + [guid]::NewGuid().ToString('N') + '.cmd')
    try {
        $cmdContent = @(
            '@echo off'
            'set VSCMD_SKIP_SENDTELEMETRY=1'
            "call `"$vsDevCmd`" -arch=$Arch -host_arch=amd64 -no_logo"
            'if errorlevel 1 exit /b %errorlevel%'
            "echo $sentinel"
            'set'
        ) -join "`r`n"
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($tempCmd, $cmdContent + "`r`n", $utf8NoBom)

        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = if ($env:ComSpec) { $env:ComSpec } else { 'cmd.exe' }
        $psi.Arguments = "/d /c `"$tempCmd`""
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.CreateNoWindow = $true

        $proc = New-Object System.Diagnostics.Process
        $proc.StartInfo = $psi
        try {
            [void]$proc.Start()
            $stderrTask = $proc.StandardError.ReadToEndAsync()
            $stdout = $proc.StandardOutput.ReadToEnd()
            $proc.WaitForExit()
            $stderr = $stderrTask.GetAwaiter().GetResult()
            $exitCode = $proc.ExitCode
        } finally {
            $proc.Dispose()
        }

        if ($exitCode -ne 0) {
            throw "VsDevCmd.bat failed (exit $exitCode). Stdout:`n$stdout`nStderr:`n$stderr"
        }

        $inEnv = $false
        $parsed = @{}
        foreach ($rawLine in ($stdout -split "`r?`n")) {
            if (-not $inEnv) {
                if ($rawLine -eq $sentinel) {
                    $inEnv = $true
                }
                continue
            }
            $eqIndex = $rawLine.IndexOf('=')
            if ($eqIndex -gt 0) {
                $name = $rawLine.Substring(0, $eqIndex)
                $value = $rawLine.Substring($eqIndex + 1)
                $parsed[$name] = $value
            }
        }

        if (-not $inEnv -or $parsed.Count -eq 0) {
            throw "Failed to capture environment variables from $vsDevCmd"
        }

        foreach ($kv in $parsed.GetEnumerator()) {
            [System.Environment]::SetEnvironmentVariable($kv.Key, $kv.Value, 'Process')
        }
    } finally {
        Remove-Item -LiteralPath $tempCmd -Force -ErrorAction SilentlyContinue
    }
}

function Get-CachedDependency {
    param(
        [Parameter(Mandatory = $true)][string]$CacheDirectory,
        [Parameter(Mandatory = $true)][string]$Url,
        [Parameter(Mandatory = $true)][string]$FileName,
        [Parameter(Mandatory = $true)][string]$ExpectedSha256
    )

    New-Item -ItemType Directory -Force -Path $CacheDirectory | Out-Null
    $destPath = Join-Path $CacheDirectory $FileName
    $expectedLower = $ExpectedSha256.ToLowerInvariant()

    if (Test-Path -LiteralPath $destPath -PathType Leaf) {
        $existingHash = (Get-FileHash -LiteralPath $destPath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($existingHash -eq $expectedLower) {
            return @{
                Path     = $destPath
                CMakeUrl = ($destPath -replace '\\', '/')
                CacheHit = $true
            }
        }
        Write-Warning "Cached $FileName failed SHA256 check (got $existingHash, expected $expectedLower); re-downloading."
        Remove-Item -LiteralPath $destPath -Force -ErrorAction SilentlyContinue
    }

    if ($PSVersionTable.PSVersion.Major -lt 6) {
        [System.Net.ServicePointManager]::SecurityProtocol = [System.Net.ServicePointManager]::SecurityProtocol -bor [System.Net.SecurityProtocolType]::Tls12
    }

    $tempPath = "$destPath.tmp.$([guid]::NewGuid().ToString('N'))"
    $prevProgress = $ProgressPreference
    $ProgressPreference = 'SilentlyContinue'
    try {
        $maxAttempts = 3
        for ($attempt = 1; $attempt -le $maxAttempts; $attempt++) {
            try {
                Remove-Item -LiteralPath $tempPath -Force -ErrorAction SilentlyContinue
                Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $tempPath
                break
            } catch {
                Write-Warning "Download attempt $attempt/$maxAttempts failed for ${Url}: $($_.Exception.Message)"
                if ($attempt -eq $maxAttempts) {
                    throw
                }
                Start-Sleep -Seconds (2 * [Math]::Pow(2, $attempt - 1))
            }
        }

        $actualHash = (Get-FileHash -LiteralPath $tempPath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actualHash -ne $expectedLower) {
            throw "SHA256 mismatch for $FileName downloaded from ${Url}: got $actualHash, expected $expectedLower"
        }

        Move-Item -LiteralPath $tempPath -Destination $destPath -Force
    } finally {
        $ProgressPreference = $prevProgress
        Remove-Item -LiteralPath $tempPath -Force -ErrorAction SilentlyContinue
    }

    return @{
        Path     = $destPath
        CMakeUrl = ($destPath -replace '\\', '/')
        CacheHit = $false
    }
}

function Resolve-VisualStudioGenerator {
    param(
        [Parameter(Mandatory = $true)][string]$CMakeExe,
        [string]$VsVersion = ''
    )

    $majorVersion = 0
    if (-not [string]::IsNullOrWhiteSpace($VsVersion) -and ($VsVersion -match '^(\d+)')) {
        $majorVersion = [int]$Matches[1]
    }
    $knownGenerators = @{
        18 = 'Visual Studio 18 2026'
        17 = 'Visual Studio 17 2022'
        16 = 'Visual Studio 16 2019'
    }

    $helpText = (@(& $CMakeExe --help 2>&1) -join "`n")
    if ($knownGenerators.ContainsKey($majorVersion)) {
        $preferred = $knownGenerators[$majorVersion]
        if ($helpText -match [regex]::Escape($preferred)) {
            return $preferred
        }
        throw "CMake at $CMakeExe does not support generator '$preferred' and ninja.exe was not found. Install Ninja or upgrade CMake."
    }

    foreach ($ver in @(18, 17, 16)) {
        $candidate = $knownGenerators[$ver]
        if ($helpText -match [regex]::Escape($candidate)) {
            return $candidate
        }
    }
    throw "No supported Visual Studio generator found in $CMakeExe --help and ninja.exe was not found."
}

function Get-DokanCMakeGeneratorArgs {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)][string]$SourceDir,
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$Configuration,
        [ValidateSet('msvc', 'clang-cl')][string]$Compiler = 'msvc',
        [Parameter(Mandatory = $true)][string]$CMakeExe,
        [Parameter(Mandatory = $true)][hashtable]$VsInfo,
        [ValidateSet('x64', 'Win32')][string]$Platform = 'x64'
    )

    $ninjaExe = Resolve-WindowsNinja -VsPath $VsInfo.Path
    $cmakeArgs = @('-S', $SourceDir, '-B', $BuildDir)
    if ($ninjaExe) {
        Write-Output "Using Ninja generator: $ninjaExe" | Out-Host
        $cmakeArgs += @(
            '-G', 'Ninja',
            ("-DCMAKE_MAKE_PROGRAM=" + ($ninjaExe -replace '\\', '/')),
            "-DCMAKE_BUILD_TYPE=$Configuration"
        )
        if ($Compiler -eq 'clang-cl') {
            $clangClExe = Resolve-ClangCl -VsPath $VsInfo.Path
            Write-Output "Using clang-cl compiler: $clangClExe" | Out-Host
            $clangClForward = $clangClExe -replace '\\', '/'
            $cmakeArgs += @(
                "-DCMAKE_C_COMPILER=$clangClForward",
                "-DCMAKE_CXX_COMPILER=$clangClForward"
            )
            if ($Platform -eq 'Win32') {
                $cmakeArgs += @(
                    '-DCMAKE_C_FLAGS=-m32',
                    '-DCMAKE_CXX_FLAGS=-m32'
                )
            }
        } else {
            $cmakeArgs += @(
                '-DCMAKE_C_COMPILER=cl.exe',
                '-DCMAKE_CXX_COMPILER=cl.exe'
            )
        }
    } else {
        $vsGen = Resolve-VisualStudioGenerator -CMakeExe $CMakeExe -VsVersion $VsInfo.Version
        Write-Output "Ninja not found; falling back to generator: $vsGen ($Platform)" | Out-Host
        $cmakeArgs += @('-G', $vsGen, '-A', $Platform)
        if ($Compiler -eq 'clang-cl') {
            $cmakeArgs += @('-T', 'ClangCL')
        }
    }
    return $cmakeArgs
}

function Get-DumpbinImportedDlls {
    param([Parameter(Mandatory = $true)][string]$BinaryPath)

    $dumpbinCmd = Get-Command dumpbin.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $dumpbinCmd) {
        throw 'dumpbin.exe not found on PATH; cannot verify static CRT imports.'
    }

    $prevPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = @(& $dumpbinCmd.Source /nologo /imports $BinaryPath 2>&1)
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevPreference
    }
    if ($exitCode -ne 0) {
        throw "dumpbin /imports failed with exit code ${exitCode}:`n$($output -join "`n")"
    }

    $importedDlls = New-Object System.Collections.Generic.List[string]
    $seen = @{}
    foreach ($line in $output) {
        $text = [string]$line
        if ($text -match '^\s*Summary\s*$') {
            break
        }
        if ($text -match '^\s+([A-Za-z0-9._-]+\.dll)\s*$') {
            $dll = $Matches[1]
            $key = $dll.ToLowerInvariant()
            if (-not $seen.ContainsKey($key)) {
                $seen[$key] = $true
                $importedDlls.Add($dll)
            }
        }
    }
    return @($importedDlls)
}

function Test-StaticCrtImports {
    param(
        [Parameter(Mandatory = $true)][string]$BinaryPath,
        [string[]]$Allowlist = @(
            'KERNEL32.dll',
            'ADVAPI32.dll',
            'ntdll.dll',
            'bcrypt.dll',
            'bcryptprimitives.dll'
        )
    )

    $importedDlls = @(Get-DumpbinImportedDlls -BinaryPath $BinaryPath)
    if ($importedDlls.Count -eq 0) {
        throw "Failed to parse any imported DLLs from dumpbin /imports output for $BinaryPath."
    }

    $denylistPatterns = @(
        'VCRUNTIME*',
        'MSVCP*',
        'ucrtbase*',
        'CONCRT*',
        'api-ms-win-crt-*',
        'dokan*'
    )

    $deniedHits = @($importedDlls | Where-Object {
        $dllName = $_
        @($denylistPatterns | Where-Object { $dllName -like $_ }).Count -gt 0
    })
    $disallowedHits = @($importedDlls | Where-Object { $Allowlist -notcontains $_ })

    if ($deniedHits.Count -gt 0 -or $disallowedHits.Count -gt 0) {
        $details = @("Import portability gate failed for $BinaryPath.")
        $details += "Imported DLLs: $($importedDlls -join ', ')"
        if ($deniedHits.Count -gt 0) {
            $details += "Denied CRT/Dokan imports: $($deniedHits -join ', ')"
        }
        if ($disallowedHits.Count -gt 0) {
            $details += "Imports outside Server 2016 base-OS allowlist ($($Allowlist -join ', ')): $($disallowedHits -join ', ')"
        }
        throw ($details -join "`n")
    }

    return @($importedDlls)
}

function Invoke-WithVsDevEnvironment {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$VsPath,
        [ValidateSet('amd64', 'x86')][string]$Arch = 'amd64',
        [Parameter(Mandatory = $true)][scriptblock]$Action
    )

    $savedEnv = @{}
    foreach ($entry in [System.Environment]::GetEnvironmentVariables('Process').GetEnumerator()) {
        $savedEnv[$entry.Key] = $entry.Value
    }
    try {
        Import-VsDevEnvironment -VsPath $VsPath -Arch $Arch
        & $Action
    } finally {
        $currentKeys = @([System.Environment]::GetEnvironmentVariables('Process').Keys)
        foreach ($key in $currentKeys) {
            if (-not $savedEnv.ContainsKey($key)) {
                [System.Environment]::SetEnvironmentVariable($key, $null, 'Process')
            }
        }
        foreach ($kv in $savedEnv.GetEnumerator()) {
            [System.Environment]::SetEnvironmentVariable($kv.Key, $kv.Value, 'Process')
        }
    }
}

function Test-GTestExecutableSmoke {
    [CmdletBinding()]
    [OutputType([int])]
    param([Parameter(Mandatory = $true)][string]$ExecutablePath)

    Write-Output "Running smoke check ($ExecutablePath --gtest_list_tests)..." | Out-Host
    $listOutput = @(Invoke-DokanExternal { & $ExecutablePath --gtest_list_tests })
    $testCount = @($listOutput | Where-Object { $_ -match '^\s+\S' }).Count
    if ($testCount -le 0) {
        throw "Smoke check '$ExecutablePath --gtest_list_tests' listed 0 tests."
    }
    return $testCount
}
