$ErrorActionPreference = 'Stop'

$packageName  = 'dokany3'
$softwareName = 'Dokan Library 3*'

[array]$keys = @(Get-UninstallRegistryKey -SoftwareName $softwareName | Where-Object {
    $_.PSObject.Properties['WindowsInstaller'] -and $_.WindowsInstaller -eq 1
})

if ($keys.Count -eq 1) {
    $key = $keys[0]
    $productCode = ''
    if ($key.PSChildName -match '^\{[0-9A-Fa-f-]{36}\}$') {
        $productCode = $key.PSChildName
    } elseif ($key.PSObject.Properties['UninstallString'] -and $key.UninstallString -match '(\{[0-9A-Fa-f-]{36}\})') {
        $productCode = $Matches[1]
    }
    if ([string]::IsNullOrWhiteSpace($productCode)) {
        throw "Could not extract MSI ProductCode from uninstall entry '$($key.DisplayName)'."
    }

    $pkgVer = if (-not [string]::IsNullOrWhiteSpace($env:chocolateyPackageVersion)) {
        $env:chocolateyPackageVersion
    } else {
        '3'
    }
    $logFile = Join-Path $env:TEMP "$packageName.$pkgVer.MsiUninstall.log"
    $packageArgs = @{
        packageName    = $packageName
        fileType       = 'MSI'
        silentArgs     = "$productCode /qn /norestart /l*v `"$logFile`""
        validExitCodes = @(0, 3010, 1641, 1605)
    }
    Uninstall-ChocolateyPackage @packageArgs
} elseif ($keys.Count -eq 0) {
    Write-Warning "$packageName has already been uninstalled by other means."
} else {
    Write-Warning "$($keys.Count) matching Dokan 3 MSI uninstall entries found; skipping automatic uninstall to prevent accidental removal:"
    foreach ($k in $keys) {
        Write-Warning "- $($k.DisplayName) ($($k.PSChildName))"
    }
}
