param(
	[string[]]$Files = @(),
	[switch]$Sha2Only,
	[string]$CertThumbprint = ''
)

. (Join-Path -Path $PSScriptRoot -ChildPath 'build_helper.ps1')

$ErrorActionPreference = "Stop"

# Environment variables:
# SIGNTOOL             - Required. Full path to signtool.exe
# SHA2_CERTTHUMBPRINT  - Required unless -CertThumbprint is passed. SHA-256 signing certificate thumbprint
# SHA1_CERTTHUMBPRINT  - Optional. Legacy SHA-1 dual-signing certificate thumbprint (Win7/Server 2008 R2)
# EV_CERTTHUMBPRINT    - Optional. If set in default repo mode, strips test signatures from *.sys
# DOKAN_TIMESTAMP_URL  - Optional. Timestamp server URL (default: http://timestamp.digicert.com)
# DOKAN_SKIP_TIMESTAMP - Optional. Set to '1' or 'true' to skip external TSA calls (e.g. CI test-signing)

if ([string]::IsNullOrWhiteSpace($env:SIGNTOOL)) {
	throw ("SIGNTOOL env variable is not set.");
}

$sha2Thumbprint = if (-not [string]::IsNullOrWhiteSpace($CertThumbprint)) {
	$CertThumbprint
} else {
	$env:SHA2_CERTTHUMBPRINT
}
if ([string]::IsNullOrWhiteSpace($sha2Thumbprint)) {
	throw ("SHA2_CERTTHUMBPRINT env variable is not set (or pass -CertThumbprint).");
}

$skipTimestamp = $env:DOKAN_SKIP_TIMESTAMP -in @('1', 'true', 'TRUE', 'True')
$timestampUrl = if (-not [string]::IsNullOrWhiteSpace($env:DOKAN_TIMESTAMP_URL)) {
	$env:DOKAN_TIMESTAMP_URL
} else {
	'http://timestamp.digicert.com'
}

function Invoke-SignToolWithRetry {
	param(
		[Parameter(Mandatory = $true)]
		[string[]]$Arguments,
		[int]$MaxAttempts = 3,
		[int]$DelaySeconds = 10
	)

	for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
		try {
			Exec-External { & $env:SIGNTOOL @Arguments }
			return
		} catch {
			if ($attempt -ge $MaxAttempts) {
				throw
			}
			Write-Warning "signtool failed (attempt $attempt/$MaxAttempts): $($_.Exception.Message). Retrying in ${DelaySeconds}s..."
			Start-Sleep -Seconds $DelaySeconds
		}
	}
}

$explicitFilesMode = $Files.Count -gt 0
if ($explicitFilesMode) {
	$targetFiles = @($Files)
} else {
	Add-VisualStudio-Path
	Write-Host Sign Dokan ...
	New-Item -ItemType Directory -Force -Path Win32,x64,ARM64 | Out-Null
	$targetFiles = @(Get-ChildItem -path Win32,x64,ARM64 -recurse -Include *.dll,*.exe | ForEach-Object { $_.FullName })
}

if ($targetFiles.Count -gt 0) {
	$dualSignSha1 = (-not $Sha2Only) -and (-not [string]::IsNullOrWhiteSpace($env:SHA1_CERTTHUMBPRINT))
	if ($dualSignSha1) {
		$sha1Args = @('sign', '/v', '/fd', 'sha1', '/sha1', $env:SHA1_CERTTHUMBPRINT)
		if (-not $skipTimestamp) {
			$sha1Args += @('/t', $timestampUrl)
		}
		$sha1Args += $targetFiles
		Invoke-SignToolWithRetry -Arguments $sha1Args
	}

	$sha2Args = @('sign', '/v', '/fd', 'sha256')
	if ($dualSignSha1) {
		$sha2Args += '/as'
	}
	if (-not $skipTimestamp) {
		$sha2Args += @('/tr', $timestampUrl, '/td', 'sha256')
	}
	$sha2Args += @('/sha1', $sha2Thumbprint)
	$sha2Args += $targetFiles
	Invoke-SignToolWithRetry -Arguments $sha2Args
}

if (-not $explicitFilesMode) {
	if (-not ([string]::IsNullOrWhiteSpace($env:EV_CERTTHUMBPRINT))) {
		# Remove test signatures before submitting to Microsoft hardware dashboard.
		$drive_files = @(Get-ChildItem -path Win32,x64,ARM64 -recurse -Include *.sys | ForEach-Object { $_.FullName })
		if ($drive_files.Count -gt 0) {
			Exec-External { & $env:SIGNTOOL remove /s @drive_files }
		}
	}
	Write-Host Sign Dokan done !
}