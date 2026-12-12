param (
	[Parameter(Mandatory=$true)][string]$BUILD_VERSION,
	[string]$ToolsCacheDir = ''
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

function Invoke-DownloadWithRetry {
	param(
		[Parameter(Mandatory = $true)][string]$Uri,
		[Parameter(Mandatory = $true)][string]$OutFile,
		[string]$ExpectedSha256 = '',
		[int]$MaxAttempts = 3,
		[int]$DelaySeconds = 10
	)

	for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
		try {
			Remove-Item -LiteralPath $OutFile -Force -ErrorAction SilentlyContinue
			Invoke-WebRequest -UseBasicParsing -Uri $Uri -OutFile $OutFile
			if (-not [string]::IsNullOrEmpty($ExpectedSha256)) {
				$actual = (Get-FileHash -LiteralPath $OutFile -Algorithm SHA256).Hash.ToLowerInvariant()
				if ($actual -ne $ExpectedSha256.ToLowerInvariant()) {
					throw "SHA-256 mismatch for ${Uri}: got $actual, expected $ExpectedSha256"
				}
			}
			return
		} catch {
			Remove-Item -LiteralPath $OutFile -Force -ErrorAction SilentlyContinue
			if ($attempt -ge $MaxAttempts) {
				throw
			}
			Write-Warning "Download of $Uri failed (attempt $attempt/$MaxAttempts): $($_.Exception.Message); retrying in ${DelaySeconds}s..."
			Start-Sleep -Seconds $DelaySeconds
		}
	}
}

$repoRoot = (Get-Location).Path
$env:SONAR_SCANNER_VERSION = "8.5.0.16571"
$sonarScannerSha256 = "501569a6da16807f2b456830a898ee9bfe3b44e55ce6a08571e4ec6cf2cddd82"
$env:SONAR_DIRECTORY = [System.IO.Path]::Combine($repoRoot, ".sonar")
$env:SONAR_SCANNER_HOME = Join-Path $env:SONAR_DIRECTORY "sonar-scanner-$env:SONAR_SCANNER_VERSION-windows-x64"
New-Item -Force -Path $env:SONAR_DIRECTORY -Type Directory | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem

$scannerZip = if (-not [string]::IsNullOrWhiteSpace($ToolsCacheDir)) {
	New-Item -Force -Path $ToolsCacheDir -Type Directory | Out-Null
	Join-Path $ToolsCacheDir "sonar-scanner-cli-$env:SONAR_SCANNER_VERSION-windows-x64.zip"
} else {
	Join-Path $env:SONAR_DIRECTORY "sonar-scanner.zip"
}

$needScannerDownload = $true
if (Test-Path -LiteralPath $scannerZip -PathType Leaf) {
	$cachedHash = (Get-FileHash -LiteralPath $scannerZip -Algorithm SHA256).Hash.ToLowerInvariant()
	if ($cachedHash -eq $sonarScannerSha256) {
		$needScannerDownload = $false
	} else {
		Write-Warning "Cached SonarScanner CLI failed SHA-256 verification; re-downloading."
		Remove-Item -LiteralPath $scannerZip -Force -ErrorAction SilentlyContinue
	}
}
if ($needScannerDownload) {
	Invoke-DownloadWithRetry `
		-Uri "https://binaries.sonarsource.com/Distribution/sonar-scanner-cli/sonar-scanner-cli-$env:SONAR_SCANNER_VERSION-windows-x64.zip" `
		-OutFile $scannerZip `
		-ExpectedSha256 $sonarScannerSha256
}

Remove-Item -LiteralPath $env:SONAR_SCANNER_HOME -Force -Recurse -ErrorAction SilentlyContinue
[System.IO.Compression.ZipFile]::ExtractToDirectory($scannerZip, $env:SONAR_DIRECTORY)
if ([string]::IsNullOrWhiteSpace($ToolsCacheDir)) {
	Remove-Item -LiteralPath $scannerZip -Force -ErrorAction SilentlyContinue
}
$env:SONAR_SCANNER_OPTS = "-server"

Remove-Item -LiteralPath "$env:SONAR_DIRECTORY/build-wrapper-win-x86" -Force -Recurse -ErrorAction SilentlyContinue
$buildWrapperZip = Join-Path $env:SONAR_DIRECTORY "build-wrapper-win-x86.zip"
Invoke-DownloadWithRetry `
	-Uri "https://sonarcloud.io/static/cpp/build-wrapper-win-x86.zip" `
	-OutFile $buildWrapperZip
[System.IO.Compression.ZipFile]::ExtractToDirectory($buildWrapperZip, $env:SONAR_DIRECTORY)
Remove-Item -LiteralPath $buildWrapperZip -Force -ErrorAction SilentlyContinue

Remove-Item -LiteralPath "bw-output" -Force -Recurse -ErrorAction SilentlyContinue

function buildWrapper {
	& $env:SONAR_DIRECTORY/build-wrapper-win-x86/build-wrapper-win-x86-64.exe --out-dir bw-output msbuild /nodeReuse:False /p:RunCodeAnalysis=false /p:SignMode=Off $args
}

.\scripts\build.ps1 -BuildPart win -Platforms x64 -Configurations Debug

$compileCommands = "bw-output/compile_commands.json"
if (!(Test-Path -Path $compileCommands -PathType Leaf) -or (Get-Item -Path $compileCommands).Length -eq 0) {
	throw "Sonar build-wrapper did not generate a non-empty $compileCommands"
}

$sonarScannerBat = "$env:SONAR_SCANNER_HOME/bin/sonar-scanner.bat"
if (!(Test-Path -Path $sonarScannerBat -PathType Leaf)) {
	throw "SonarScanner CLI not found at $sonarScannerBat"
}

# Allow non-fatal analyzer stderr without aborting PowerShell; enforce exit code explicitly.
$ErrorActionPreference = "Continue"
try {
	& $sonarScannerBat `
	  -D"sonar.organization=dokan-dev" `
	  -D"sonar.projectKey=dokany" `
	  -D"sonar.projectBaseDir=$repoRoot" `
	  -D"sonar.projectVersion=$BUILD_VERSION" `
	  -D"sonar.sources=." `
	  -D"sonar.exclusions=.sonar/**,bw-output/**,packages/**,samples/dokan_memfs/spdlog/**,tests/fstest/**,tests/ifstest/**,tests/driver_test/**,tests/sys_core/**,tests/bench/**,sys/tools/**,scripts/ci/**,**/*.cs,**/*.ico,**/*.png,**/*.cer,**/*.pfx,**/*.bmp" `
	  -D"sonar.cfamily.compile-commands=$compileCommands" `
	  -D"sonar.host.url=https://sonarcloud.io"
	$scannerExitCode = $LASTEXITCODE
} finally {
	$ErrorActionPreference = "Stop"
}
if ($scannerExitCode -ne 0) {
	throw "sonar-scanner failed with exit code $scannerExitCode"
}
