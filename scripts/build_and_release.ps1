<#
.SYNOPSIS
    Builds, signs, and packages an official Dokan release locally on Windows.

.DESCRIPTION
    Official releases are built and signed locally (not in GitHub Actions)
    because the EV certificate and Microsoft Hardware Dev Center attestation
    signing cannot run on hosted CI runners. Keep this script (and the scripts
    it invokes) completely independent of GitHub Actions environment variables,
    caches, and artifacts. See RELEASING.md for the full release procedure.

    Required environment variables:
      SIGNTOOL             - Full path to signtool.exe
      SHA2_CERTTHUMBPRINT  - SHA-256 signing certificate thumbprint

    Optional environment variables:
      EV_CERTTHUMBPRINT    - EV certificate thumbprint for Dokan.cab signing and
                             stripping test signatures from *.sys before
                             Microsoft Hardware Dev Center submission
      SHA1_CERTTHUMBPRINT  - Legacy SHA-1 dual-signing certificate thumbprint
      DOKAN_TIMESTAMP_URL  - Timestamp server URL (default in scripts/sign.ps1:
                             http://timestamp.digicert.com)
      CHOCO_API_KEY        - Chocolatey API key to push dokany3
      CYGWIN_INST_DIR      - Cygwin install root (default: C:\cygwin64)
      MSYS2_INST_DIR       - MSYS2 install root (default: C:\msys64)
#>
[CmdletBinding()]
param(
    # Permit skipping missing Cygwin or MSYS2 FUSE toolchains for partial local
    # builds. Never pass this when building an official release.
    [switch]$AllowMissingFuse
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
Push-Location -LiteralPath $repoRoot
try {
    . (Join-Path -Path $PSScriptRoot -ChildPath 'build_helper.ps1')

    Add-VisualStudio-Path

    if ([string]::IsNullOrWhiteSpace($env:SIGNTOOL) -or -not (Test-Path -LiteralPath $env:SIGNTOOL -PathType Leaf)) {
        throw 'SIGNTOOL env variable must point to an existing signtool.exe.'
    }
    if ([string]::IsNullOrWhiteSpace($env:SHA2_CERTTHUMBPRINT)) {
        throw 'SHA2_CERTTHUMBPRINT env variable is not set.'
    }
    if (-not [string]::IsNullOrWhiteSpace($env:DOKAN_SKIP_TIMESTAMP)) {
        throw 'DOKAN_SKIP_TIMESTAMP must be unset for official releases so signatures receive an RFC 3161 timestamp.'
    }

    $sevenZip = Resolve-SevenZipPath
    $fuse = Get-DokanFuseToolchainStatus
    if (-not $AllowMissingFuse -and -not ($fuse.HasCygwin -and $fuse.HasMsys2)) {
        throw "Cygwin ($($fuse.CygwinDir), found: $($fuse.HasCygwin)) and MSYS2 MINGW32/UCRT64 ($($fuse.Msys2Dir), found: $($fuse.HasMsys2)) toolchains are required for an official release. Install both or pass -AllowMissingFuse for a partial local build."
    }

    $needSysNuget = -not (Test-NuGetPackagesComplete -PackagesConfigPath '.\sys\packages.config' -PackagesDirectory '.\packages')
    $needWixcaNuget = -not (Test-NuGetPackagesComplete -PackagesConfigPath '.\dokan_wix\WiXCA\packages.config' -PackagesDirectory '.\dokan_wix\packages')
    if (($needSysNuget -or $needWixcaNuget) -and -not (Get-Command -Name nuget -ErrorAction SilentlyContinue)) {
        throw "nuget.exe was not found on PATH and NuGet packages are incomplete (sys: $needSysNuget, WiXCA: $needWixcaNuget)."
    }

    $versionXmlPath = Join-Path -Path $repoRoot -ChildPath 'dokan_wix\version.xml'
    & .\scripts\set_assembly_version.ps1 -ChangelogPath .\CHANGELOG.md -VersionXmlPath $versionXmlPath -RepoRoot $repoRoot
    Write-Output 'Build dokan version done !'

    $buildParts = @('win')
    if ($fuse.HasCygwin) { $buildParts += 'cygwin' }
    if ($fuse.HasMsys2) { $buildParts += 'msys2' }
    Exec-External { & .\scripts\build.ps1 -BuildPart $buildParts }

    Exec-External { & .\scripts\sign.ps1 }

    Exec-External { MakeCab /f .\dokan_wix\dokan.ddf }
    if (-not [string]::IsNullOrWhiteSpace($env:EV_CERTTHUMBPRINT)) {
        Write-Output 'EV Sign cab ...'
        Exec-External { & .\scripts\sign.ps1 -Sha2Only -CertThumbprint $env:EV_CERTTHUMBPRINT -Files '.\dokan_wix\Dokan.cab' }
        Write-Output 'EV Sign cab done'
        Read-Host -Prompt 'Submit dokan_wix\Dokan.cab to Microsoft Hardware Dev Center, copy signed driver outputs into {x64,ARM64}\{Release,Debug}\Driver\sys\ (and optionally Driver\dokan3.sys for dokan.zip), then hit ENTER...'
    } else {
        Write-Output 'EV_CERTTHUMBPRINT env variable is missing. EV-signed Dokan.cab is needed for Microsoft Hardware Dev Center submission.'
    }

    Write-Output $(if ($fuse.HasCygwin) { 'Include Cygwin binaries in installer' } else { 'Exclude Cygwin binaries in installer' })
    Write-Output $(if ($fuse.HasMsys2) { 'Include MSYS2 binaries in installer' } else { 'Exclude MSYS2 binaries from installer' })
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    $versionXmlText = [System.IO.File]::ReadAllText($versionXmlPath, $utf8NoBom)
    $versionXmlText = $versionXmlText -replace 'BuildCygwin="(true|false)"', "BuildCygwin=`"$($fuse.HasCygwin.ToString().ToLowerInvariant())`""
    $versionXmlText = $versionXmlText -replace 'BuildMsys2="(true|false)"', "BuildMsys2=`"$($fuse.HasMsys2.ToString().ToLowerInvariant())`""
    [System.IO.File]::WriteAllText($versionXmlPath, $versionXmlText, $utf8NoBom)

    Write-Output 'Build installer ...'
    if ($needWixcaNuget) {
        Exec-External { nuget restore .\dokan_wix\WiXCA\packages.config -PackagesDirectory .\dokan_wix\packages }
    }
    Exec-External { msbuild .\dokan_wix\Dokan_WiX.sln /t:Restore /m /nodeReuse:False /p:Platform="Mixed Platforms" }
    Exec-External { msbuild .\dokan_wix\Dokan_WiX.sln /p:Configuration=Release /p:Platform="Mixed Platforms" /t:rebuild /fileLogger /fileLoggerParameters:LogFile=msbuild-release.log }
    Copy-Item -LiteralPath .\dokan_wix\Bootstrapper\bin\x86\Release\DokanSetup.exe -Destination .\dokan_wix\ -Force
    Copy-Item -LiteralPath .\dokan_wix\bin\x64\Release\Dokan_x64.msi -Destination .\dokan_wix\ -Force
    Copy-Item -LiteralPath .\dokan_wix\bin\ARM64\Release\Dokan_ARM64.msi -Destination .\dokan_wix\ -Force
    Exec-External { msbuild .\dokan_wix\Dokan_WiX.sln /p:Configuration=Debug /p:Platform="Mixed Platforms" /t:rebuild /fileLogger /fileLoggerParameters:LogFile=msbuild-debug.log }
    Copy-Item -LiteralPath .\dokan_wix\Bootstrapper\bin\x86\Debug\DokanSetup.exe -Destination .\dokan_wix\DokanSetupDbg.exe -Force
    Write-Output 'Build installer done !'

    Write-Output 'Build archive ...'
    $archivePath = '.\dokan_wix\dokan.zip'
    Remove-Item -LiteralPath $archivePath -Force -ErrorAction SilentlyContinue
    Exec-External { & $sevenZip a -tzip $archivePath Win32 x64 ARM64 }
    Write-Output 'Build archive done !'

    if ([string]::IsNullOrWhiteSpace($env:CHOCO_API_KEY)) {
        Write-Output 'Skip Chocolatey publication due to missing CHOCO_API_KEY env variable'
        return
    }
    $baseVersion = (Select-String -LiteralPath $versionXmlPath -Pattern 'BaseVersion="([^"]+)"' | Select-Object -First 1).Matches[0].Groups[1].Value
    $buildVersion = (Select-String -LiteralPath $versionXmlPath -Pattern 'BuildVersion="([^"]+)"' | Select-Object -First 1).Matches[0].Groups[1].Value
    $releaseVersion = "$baseVersion.$buildVersion"
    $publishChocoConfirmation = Read-Host "Publish dokany3 $releaseVersion to Chocolatey? Ensure GitHub release v$releaseVersion (Dokan_x64.msi and Dokan_ARM64.msi) is uploaded first [y/n]"
    if ($publishChocoConfirmation -ne 'y') {
        return
    }
    Exec-External { & .\chocolatey\release.ps1 $releaseVersion }
} finally {
    Pop-Location
}
