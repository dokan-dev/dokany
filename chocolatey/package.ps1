[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Version,
    [string]$MsiDir = '',
    [string]$OutputDir = '',
    [switch]$SkipPack
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

if ($Version -notmatch '^\d+\.\d+\.\d+\.\d+$') {
    throw "Invalid Version '$Version': expected a 4-part numeric version (e.g. 3.0.0.1000)."
}

$scriptDir = $PSScriptRoot
$repoRoot = Split-Path -Parent $scriptDir
$buildDir = Join-Path $scriptDir 'build'
$resolvedMsiDir = if ([string]::IsNullOrWhiteSpace($MsiDir)) {
    ''
} else {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($MsiDir)
}
$outDir = if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $buildDir
} else {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDir)
}

function Resolve-MsiFile {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$FileName,
        [Parameter(Mandatory = $true)][string]$ArchFolder,
        [Parameter(Mandatory = $true)][string]$RootDir,
        [string]$ExplicitMsiDir = ''
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitMsiDir)) {
        $candidate = Join-Path $ExplicitMsiDir $FileName
        if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) {
            throw "MSI not found in -MsiDir '$ExplicitMsiDir': $candidate"
        }
        return (Resolve-Path -LiteralPath $candidate).ProviderPath
    }

    $stagedPath = Join-Path $RootDir "dokan_wix\$FileName"
    $binPath = Join-Path $RootDir "dokan_wix\bin\$ArchFolder\Release\$FileName"
    $hasStaged = Test-Path -LiteralPath $stagedPath -PathType Leaf
    $hasBin = Test-Path -LiteralPath $binPath -PathType Leaf

    if ($hasStaged -and $hasBin) {
        $stagedHash = (Get-FileHash -LiteralPath $stagedPath -Algorithm SHA256).Hash
        $binHash = (Get-FileHash -LiteralPath $binPath -Algorithm SHA256).Hash
        if ($stagedHash -ine $binHash) {
            throw "Conflicting copies of $FileName found at '$stagedPath' and '$binPath' with different SHA-256 hashes. Remove the stale copy or pass -MsiDir explicitly."
        }
        return (Resolve-Path -LiteralPath $stagedPath).ProviderPath
    }
    if ($hasStaged) {
        return (Resolve-Path -LiteralPath $stagedPath).ProviderPath
    }
    if ($hasBin) {
        return (Resolve-Path -LiteralPath $binPath).ProviderPath
    }
    throw "Required MSI '$FileName' not found. Checked: $stagedPath, $binPath. Build Dokan_WiX.sln or pass -MsiDir."
}

function Get-MsiProductVersion {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$MsiPath
    )

    $installer = $null
    $database = $null
    $view = $null
    $record = $null
    try {
        $installer = New-Object -ComObject WindowsInstaller.Installer
        $database = $installer.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $installer, @($MsiPath, 0))
        $view = $database.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $database, @("SELECT Value FROM Property WHERE Property = 'ProductVersion'"))
        $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, $null) | Out-Null
        $record = $view.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $view, $null)
        if ($null -eq $record) {
            throw "ProductVersion property missing in MSI: $MsiPath"
        }
        $val = $record.GetType().InvokeMember('StringData', 'GetProperty', $null, $record, @(1))
        return ([string]$val).Trim()
    } finally {
        foreach ($obj in @($record, $view, $database, $installer)) {
            if ($null -ne $obj) {
                [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($obj)
            }
        }
    }
}

$x64Msi = Resolve-MsiFile -FileName 'Dokan_x64.msi' -ArchFolder 'x64' -RootDir $repoRoot -ExplicitMsiDir $resolvedMsiDir
$arm64Msi = Resolve-MsiFile -FileName 'Dokan_ARM64.msi' -ArchFolder 'ARM64' -RootDir $repoRoot -ExplicitMsiDir $resolvedMsiDir

foreach ($msi in @($x64Msi, $arm64Msi)) {
    $msiVer = Get-MsiProductVersion -MsiPath $msi
    if ([version]::Parse($msiVer) -ne [version]::Parse($Version)) {
        throw "MSI '$msi' ProductVersion '$msiVer' does not match requested Chocolatey package version '$Version'."
    }
}

$x64Sha = (Get-FileHash -LiteralPath $x64Msi -Algorithm SHA256).Hash.ToUpperInvariant()
$arm64Sha = (Get-FileHash -LiteralPath $arm64Msi -Algorithm SHA256).Hash.ToUpperInvariant()

if (Test-Path -LiteralPath $buildDir) {
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}
$buildToolsDir = Join-Path $buildDir 'tools'
New-Item -ItemType Directory -Path $buildToolsDir -Force | Out-Null

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)

$nuspecTemplate = [System.IO.File]::ReadAllText((Join-Path $scriptDir 'dokany.nuspec.template'), $utf8NoBom)
$nuspecContent = $nuspecTemplate.Replace('[[PackageVersion]]', $Version)
$nuspecPath = Join-Path $buildDir 'dokany.nuspec'
[System.IO.File]::WriteAllText($nuspecPath, $nuspecContent, $utf8NoBom)

$verificationTemplate = [System.IO.File]::ReadAllText((Join-Path $scriptDir 'tools\VERIFICATION.txt.template'), $utf8NoBom)
$verificationContent = $verificationTemplate.
    Replace('[[PackageVersion]]', $Version).
    Replace('[[X64Sha256]]', $x64Sha).
    Replace('[[Arm64Sha256]]', $arm64Sha)
[System.IO.File]::WriteAllText((Join-Path $buildToolsDir 'VERIFICATION.txt'), $verificationContent, $utf8NoBom)

Copy-Item -LiteralPath (Join-Path $scriptDir 'tools\chocolateyinstall.ps1.template') `
    -Destination (Join-Path $buildToolsDir 'chocolateyinstall.ps1')
Copy-Item -LiteralPath (Join-Path $scriptDir 'tools\chocolateyuninstall.ps1') `
    -Destination (Join-Path $buildToolsDir 'chocolateyuninstall.ps1')
Copy-Item -LiteralPath (Join-Path $scriptDir 'tools\LICENSE.txt') `
    -Destination (Join-Path $buildToolsDir 'LICENSE.txt')
Copy-Item -LiteralPath $x64Msi -Destination (Join-Path $buildToolsDir 'Dokan_x64.msi')
Copy-Item -LiteralPath $arm64Msi -Destination (Join-Path $buildToolsDir 'Dokan_ARM64.msi')

if (-not $SkipPack) {
    if (-not (Test-Path -LiteralPath $outDir -PathType Container)) {
        New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    }
    $chocoCmd = Get-Command choco.exe -ErrorAction SilentlyContinue
    if ($null -eq $chocoCmd) {
        throw 'choco.exe not found on PATH. Install Chocolatey or pass -SkipPack to validate staging only.'
    }
    & $chocoCmd.Source pack $nuspecPath --out $outDir
    if ($LASTEXITCODE -ne 0) {
        throw "choco pack failed with exit code $LASTEXITCODE."
    }
}
