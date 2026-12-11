[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Version
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

if ($Version -notmatch '^\d+\.\d+\.\d+\.\d+$') {
    throw "Invalid Version '$Version': expected a 4-part numeric version (e.g. 3.0.0.1000)."
}
if ([string]::IsNullOrWhiteSpace($env:CHOCO_API_KEY)) {
    throw 'CHOCO_API_KEY environment variable is required to push the Chocolatey package.'
}

$scriptDir = $PSScriptRoot
& (Join-Path $scriptDir 'package.ps1') -Version $Version

$nupkgPath = Join-Path $scriptDir "build\dokany3.$Version.nupkg"
if (-not (Test-Path -LiteralPath $nupkgPath -PathType Leaf)) {
    throw "Expected Chocolatey package not found after pack: $nupkgPath"
}

& choco.exe push $nupkgPath --api-key="$env:CHOCO_API_KEY" --source="https://push.chocolatey.org/"
if ($LASTEXITCODE -ne 0) {
    throw "choco push failed with exit code $LASTEXITCODE."
}
