<#
.SYNOPSIS
    Builds and test-signs Dokan 3.x (x64 Release) and dokan_bench.exe for the
    on-demand benchmark CI workflow.

.DESCRIPTION
    Avoids Win32, ARM64, Cygwin, MSYS2, and WiX packaging so on-demand
    benchmark runs spend minimal build time. Stages:
        * $OutputDir\dokan_bench.exe
        * $OutputDir\dokan3\dokan3.sys
        * $OutputDir\dokan3\dokan3.dll
        * $OutputDir\dokan3\dokannp3.dll
        * $OutputDir\dokan3\dokanctl.exe
        * $OutputDir\dokan3\memfs.exe
        * $OutputDir\dokan3\mirror.exe
#>
param(
    [string]$OutputDir = 'ci-bench-payload',
    [string]$FsTestDepsCacheDir = '',
    # Opt in to importing cert\DokanCA.cer into LocalMachine\Root outside CI (CI=true).
    [switch]$InstallTestCert
)

$ErrorActionPreference = 'Stop'

function Resolve-BenchTargetPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$BasePath,
        [Parameter(Mandatory = $true)][string]$Path
    )

    if ([System.IO.Path]::IsPathRooted($Path)) {
        return $Path
    }
    return (Join-Path -Path $BasePath -ChildPath $Path)
}

function Find-SignToolExe {
    [CmdletBinding()]
    [OutputType([string])]
    param([Parameter(Mandatory = $true)][string]$RepoRoot)

    $kitsMatch = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.*\x64\signtool.exe' -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($kitsMatch) {
        return $kitsMatch.FullName
    }
    $nugetMatch = Get-ChildItem "$RepoRoot\packages\Microsoft.Windows.SDK.CPP.x64.*\c\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($nugetMatch) {
        return $nugetMatch.FullName
    }
    throw 'signtool.exe not found in Windows Kits or restored WDK NuGet packages.'
}

function Restore-WdkNuGetBeforeTestCert {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$RepoRoot)

    $packagesDir = Join-Path $RepoRoot 'packages'
    $sysPackagesConfig = Join-Path $RepoRoot 'sys\packages.config'
    $packagesXml = [xml](Get-Content -LiteralPath $sysPackagesConfig)
    $allPresent = $true
    foreach ($pkg in @($packagesXml.packages.package)) {
        $pkgDir = Join-Path $packagesDir "$($pkg.id).$($pkg.version)"
        if (-not (Test-Path -LiteralPath $pkgDir -PathType Container) -or
            -not (Get-ChildItem -LiteralPath $pkgDir -ErrorAction SilentlyContinue | Select-Object -First 1)) {
            $allPresent = $false
            break
        }
    }
    if ($allPresent) {
        return
    }
    if (-not (Get-Command -Name nuget -ErrorAction SilentlyContinue)) {
        return
    }
    Write-Host 'Restoring WDK NuGet packages from sys\packages.config before importing test certs...'
    Exec-External { & nuget restore $sysPackagesConfig -PackagesDirectory $packagesDir }
}

function Import-TemporaryTestCert {
    [CmdletBinding()]
    [OutputType([string[]])]
    param([Parameter(Mandatory = $true)][string]$RepoRoot)

    $dokanCaThumbprint = '0FE89BCAB1F3D14145698F95F9C9422ECA62217E'
    $dokanSignThumbprint = 'C179DAE2A6BD88C54F765853028E46827AC44C95'
    $imported = New-Object System.Collections.Generic.List[string]

    try {
        $rootCaPath = "Cert:\LocalMachine\Root\$dokanCaThumbprint"
        if (-not (Test-Path -LiteralPath $rootCaPath)) {
            $imported.Add($rootCaPath)
        }
        Import-Certificate -FilePath (Join-Path $RepoRoot 'cert\DokanCA.cer') -CertStoreLocation 'Cert:\LocalMachine\Root' | Out-Null

        $trustedPubCaPath = "Cert:\LocalMachine\TrustedPublisher\$dokanCaThumbprint"
        if (-not (Test-Path -LiteralPath $trustedPubCaPath)) {
            $imported.Add($trustedPubCaPath)
        }
        Import-Certificate -FilePath (Join-Path $RepoRoot 'cert\DokanCA.cer') -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' | Out-Null

        $signCertPath = "Cert:\CurrentUser\My\$dokanSignThumbprint"
        if (-not (Test-Path -LiteralPath $signCertPath)) {
            $imported.Add($signCertPath)
        }
        Import-PfxCertificate -FilePath (Join-Path $RepoRoot 'cert\DokanSign.pfx') -CertStoreLocation 'Cert:\CurrentUser\My' | Out-Null
    } catch {
        Remove-TemporaryTestCert -CertPaths $imported.ToArray()
        throw
    }

    return [string[]]$imported.ToArray()
}

function Remove-TemporaryTestCert {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [AllowNull()]
        [AllowEmptyCollection()]
        [AllowEmptyString()]
        [string[]]$CertPaths
    )

    foreach ($certPath in @($CertPaths | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })) {
        if (-not $PSCmdlet.ShouldProcess($certPath, 'Remove temporary test certificate')) {
            continue
        }
        try {
            if (Test-Path -LiteralPath $certPath) {
                Remove-Item -LiteralPath $certPath -Force -ErrorAction SilentlyContinue
            }
        } catch {
            Write-Warning "Failed to remove temporary test certificate '$certPath': $($_.Exception.Message)"
        }
    }
}

if (-not $InstallTestCert -and $env:CI -ne 'true') {
    throw 'Refusing to import cert\DokanCA.cer outside CI: importing DokanCA.cer trusts a public test Root CA in Cert:\LocalMachine\Root. Re-run with -InstallTestCert (or CI=true) to allow temporary test-certificate installation for this build.'
}

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $repoRoot

. .\scripts\build_helper.ps1
Add-VisualStudio-Path

# Restore WDK NuGet packages BEFORE temporarily trusting the public DokanCA test Root CA.
Restore-WdkNuGetBeforeTestCert -RepoRoot $repoRoot

$signtool = Find-SignToolExe -RepoRoot $repoRoot
Write-Host "Using signtool: $signtool"
$env:Path += ";$(Split-Path -Parent $signtool)"
$dokanSignThumbprint = 'C179DAE2A6BD88C54F765853028E46827AC44C95'
$env:SIGNTOOL = $signtool
$env:SHA2_CERTTHUMBPRINT = $dokanSignThumbprint.ToLowerInvariant()
$env:DOKAN_SKIP_TIMESTAMP = '1'
Remove-Item Env:\SHA1_CERTTHUMBPRINT -ErrorAction SilentlyContinue

$importedCerts = @()
try {
    Write-Host 'Importing temporary Dokan test-signing certificates...'
    $importedCerts = @(Import-TemporaryTestCert -RepoRoot $repoRoot)

    Write-Host 'Building Dokan 3.x (Release|x64)...'
    Exec-External { & .\scripts\build.ps1 -BuildPart win -Platforms x64 -Configurations Release }

    $driverSys = Join-Path $repoRoot 'x64\Release\Driver\sys\dokan3.sys'
    if (-not (Test-Path -LiteralPath $driverSys -PathType Leaf)) {
        $driverSys = Join-Path $repoRoot 'x64\Release\Driver\dokan3.sys'
    }
    if (-not (Test-Path -LiteralPath $driverSys -PathType Leaf)) {
        throw 'Built dokan3.sys not found under x64\Release\Driver.'
    }

    $userBinaries = @(
        (Join-Path $repoRoot 'x64\Release\dokan3.dll'),
        (Join-Path $repoRoot 'x64\Release\dokannp3.dll'),
        (Join-Path $repoRoot 'x64\Release\dokanctl.exe'),
        (Join-Path $repoRoot 'x64\Release\memfs.exe'),
        (Join-Path $repoRoot 'x64\Release\mirror.exe')
    )
    foreach ($binPath in $userBinaries) {
        if (-not (Test-Path -LiteralPath $binPath -PathType Leaf)) {
            throw "Expected Dokan 3.x binary missing after build: $binPath"
        }
    }

    # Sign dokan3.sys together with the user-mode binaries using DokanSign.pfx so
    # it chains cleanly to cert\DokanCA.cer (trusted in baked CI VM images) rather
    # than WDK's ephemeral auto-generated WDKTestCert.
    Write-Host 'Test-signing x64 Release driver and user-mode binaries with DokanSign.pfx...'
    Exec-External { & .\scripts\sign.ps1 -Files (@($driverSys) + $userBinaries) -Sha2Only }

    $sig = Get-AuthenticodeSignature -FilePath $driverSys
    if ($sig.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
        throw "Test signature verification failed for '$driverSys' (Status=$($sig.Status): $($sig.StatusMessage))."
    }
    if (-not $sig.SignerCertificate -or $sig.SignerCertificate.Thumbprint -ine $dokanSignThumbprint) {
        $actualThumb = if ($sig.SignerCertificate) { $sig.SignerCertificate.Thumbprint } else { '<none>' }
        throw "Unexpected signer thumbprint for '$driverSys': got '$actualThumb', expected '$dokanSignThumbprint'."
    }
} finally {
    Remove-TemporaryTestCert -CertPaths $importedCerts
}

Write-Host 'Building dokan_bench.exe (Release|x64, static CRT, /WX)...'
$benchBuildArgs = @{
    Configuration    = 'Release'
    VerifyStaticCrt  = $true
    WarningsAsErrors = $true
}
if (-not [string]::IsNullOrWhiteSpace($FsTestDepsCacheDir)) {
    $benchBuildArgs['CacheDir'] = Resolve-BenchTargetPath -BasePath $repoRoot -Path $FsTestDepsCacheDir
}
& .\scripts\build_bench.ps1 @benchBuildArgs
if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) {
    throw "scripts\build_bench.ps1 failed with exit code $LASTEXITCODE"
}

$benchExe = Join-Path $repoRoot 'tests\bench\build\bin\Release\dokan_bench.exe'
if (-not (Test-Path -LiteralPath $benchExe -PathType Leaf)) {
    throw "Built dokan_bench.exe not found at $benchExe"
}

$outputAbs = Resolve-BenchTargetPath -BasePath $repoRoot -Path $OutputDir
$dokan3Stage = Join-Path $outputAbs 'dokan3'
Remove-Item -LiteralPath $outputAbs -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $dokan3Stage | Out-Null

Copy-Item -LiteralPath $benchExe -Destination (Join-Path $outputAbs 'dokan_bench.exe') -Force
Copy-Item -LiteralPath $driverSys -Destination (Join-Path $dokan3Stage 'dokan3.sys') -Force
foreach ($binPath in $userBinaries) {
    Copy-Item -LiteralPath $binPath -Destination (Join-Path $dokan3Stage (Split-Path -Leaf $binPath)) -Force
}

Write-Host "Benchmark payload staged ($outputAbs):"
Get-ChildItem -LiteralPath $outputAbs -Recurse -File | Format-Table FullName, Length
