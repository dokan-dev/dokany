<#
.SYNOPSIS
    Downloads, GPG-verifies, and installs the Cygwin build toolchain for Dokan CI.

.DESCRIPTION
    Supports two cache modes:
      * Installed-tree archive (-InstalledArchive): unpacks a store-mode .7z
        snapshot of $InstallRoot (preserving Cygwin's NTFS SYSTEM symlink
        attributes) and verifies cmake/gcc/g++/make/pkg-config with a compile
        smoke test, falling back to full GPG-verified setup-x86_64.exe on any
        error. When -SaveInstalledArchive is set after a fresh install, writes
        the .7z snapshot for subsequent runs.
      * Package cache ($PackageDir without -InstalledArchive): caches
        setup-x86_64.exe, its detached GPG signature, and downloaded packages.

    Whenever setup-x86_64.exe runs, it always attempts a fresh download of
    Cygwin's pubring.asc outside the weekly cache so signing-key expiry
    extensions and revocations take effect immediately, falling back with a
    warning to the weekly cached keyring only if cygwin.com is transiently
    unreachable.
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$PackageDir,
    [string]$InstallRoot = 'C:\cygwin64',
    # True when the configured cache ($InstalledArchive if provided, else $PackageDir) hit.
    [switch]$CacheHit,
    # Optional path to a .7z archive caching the installed $InstallRoot tree.
    [string]$InstalledArchive = '',
    # Pack $InstallRoot into $InstalledArchive after a fresh setup-x86_64.exe install.
    [switch]$SaveInstalledArchive
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

# Pinned Cygwin signing key fingerprint (current key expires 2027-02-27).
# Require GOODSIG (rejects expired/revoked keys; fails closed if Cygwin briefly
# lapses past expiry) alongside VALIDSIG (pins the full 40-hex fingerprint).
$script:CygwinKeyFingerprint = '56405CF6FCC81574682A5D561A698DE9E2E56300'

function Assert-CygwinGpgVerification {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [int]$ExitCode,
        [AllowEmptyString()]
        [string]$StatusOutput = '',
        [string]$ExpectedFingerprint = $script:CygwinKeyFingerprint
    )

    $expectedKeyId = $ExpectedFingerprint.Substring($ExpectedFingerprint.Length - 16)
    if ($ExitCode -ne 0 `
        -or $StatusOutput -notmatch "(?m)^\[GNUPG:\] GOODSIG ${expectedKeyId}\b" `
        -or $StatusOutput -notmatch "(?m)^\[GNUPG:\] VALIDSIG ${ExpectedFingerprint}\b") {
        throw "GPG verification of Cygwin setup-x86_64.exe failed (exit code $ExitCode)."
    }
}

function Invoke-DownloadWithRetry {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Uri,
        [Parameter(Mandatory = $true)]
        [string]$OutFile,
        [int]$MaxAttempts = 3,
        [int]$DelaySeconds = 10
    )

    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            Invoke-WebRequest -UseBasicParsing -Uri $Uri -OutFile $OutFile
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

function Resolve-SevenZip {
    $cmd = Get-Command 7z.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($null -ne $cmd -and -not [string]::IsNullOrWhiteSpace($cmd.Source)) {
        return $cmd.Source
    }
    $fallback = 'C:\Program Files\7-Zip\7z.exe'
    if (Test-Path -LiteralPath $fallback -PathType Leaf) {
        return $fallback
    }
    return $null
}

function Test-CygwinToolchain {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Root
    )

    $bash = Join-Path -Path $Root -ChildPath 'bin\bash.exe'
    if (-not (Test-Path -LiteralPath $bash -PathType Leaf)) {
        return $false
    }

    $smokeCmd = @'
set -e
for tool in cmake gcc g++ make pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || exit 1
done
cmake --version >/dev/null
gcc --version >/dev/null
g++ --version >/dev/null
make --version >/dev/null
pkg-config --version >/dev/null
tmp_exe="/tmp/cygwin-smoke-$$.exe"
trap 'rm -f "$tmp_exe"' EXIT
printf 'int main(void) { return 0; }\n' | gcc -x c - -o "$tmp_exe"
"$tmp_exe"
'@ -replace "`r`n", "`n"

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $bash -l -c $smokeCmd 2>&1 | Out-Null
        return ($LASTEXITCODE -eq 0)
    } catch {
        return $false
    } finally {
        $ErrorActionPreference = $prevEap
    }
}

$resolvedInstallRoot = $InstallRoot.TrimEnd('\')
$sevenZip = $null
if (-not [string]::IsNullOrWhiteSpace($InstalledArchive)) {
    $sevenZip = Resolve-SevenZip
}

# Fast path: restore pre-installed Cygwin tree from store-mode .7z archive (preserves
# NTFS FILE_ATTRIBUTE_SYSTEM required by Cygwin !<symlink> files).
if ($CacheHit -and -not [string]::IsNullOrWhiteSpace($InstalledArchive) -and (Test-Path -LiteralPath $InstalledArchive -PathType Leaf)) {
    if (-not $sevenZip) {
        Write-Warning "7z.exe not found; cannot restore $InstalledArchive. Falling back to setup-x86_64.exe."
    } else {
        Write-Host "Restoring Cygwin toolchain from $InstalledArchive..."
        Remove-Item -LiteralPath $resolvedInstallRoot -Recurse -Force -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Force -Path $resolvedInstallRoot | Out-Null
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & $sevenZip x -y -bd "-o$resolvedInstallRoot" -- $InstalledArchive | Out-Null
            $extractRc = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevEap
        }
        if ($extractRc -eq 0 -and (Test-CygwinToolchain -Root $resolvedInstallRoot)) {
            Write-Host "Restored and verified Cygwin toolchain at $resolvedInstallRoot."
            exit 0
        }
        Write-Warning "Restored Cygwin archive failed verification (extract exit $extractRc); falling back to setup-x86_64.exe."
        Remove-Item -LiteralPath $resolvedInstallRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$resolvedPackageDir = $PackageDir.TrimEnd('\')
New-Item -ItemType Directory -Force -Path $resolvedPackageDir | Out-Null
$setup = Join-Path -Path $resolvedPackageDir -ChildPath 'setup-x86_64.exe'
$setupSig = Join-Path -Path $resolvedPackageDir -ChildPath 'setup-x86_64.exe.sig'
$cachedPubring = Join-Path -Path $resolvedPackageDir -ChildPath 'pubring.asc'

if (-not (Test-Path -LiteralPath $setup -PathType Leaf) -or -not (Test-Path -LiteralPath $setupSig -PathType Leaf)) {
    Invoke-DownloadWithRetry -Uri 'https://cygwin.com/setup-x86_64.exe' -OutFile $setup
    Invoke-DownloadWithRetry -Uri 'https://cygwin.com/setup-x86_64.exe.sig' -OutFile $setupSig
}

$gpgCmd = Get-Command gpg.exe -ErrorAction SilentlyContinue | Select-Object -First 1
$gpg = if ($null -ne $gpgCmd) { $gpgCmd.Source } else { $null }
if (-not $gpg) {
    $gpg = @('C:\Program Files\Git\usr\bin\gpg.exe', 'C:\msys64\usr\bin\gpg.exe') |
        Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } |
        Select-Object -First 1
}
if (-not $gpg) {
    throw 'gpg.exe not found to verify Cygwin setup-x86_64.exe'
}

$cygpath = Join-Path -Path (Split-Path -Parent $gpg) -ChildPath 'cygpath.exe'
$useCygpath = Test-Path -LiteralPath $cygpath -PathType Leaf
function Convert-GpgPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    if (-not $useCygpath) {
        return $Path
    }
    $converted = ((& $cygpath -u $Path) | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrEmpty($converted)) {
        throw "cygpath failed for $Path (exit code $LASTEXITCODE)"
    }
    return $converted
}

$tempRoot = if (-not [string]::IsNullOrWhiteSpace($env:RUNNER_TEMP)) {
    $env:RUNNER_TEMP
} else {
    [System.IO.Path]::GetTempPath()
}
$gpgHome = Join-Path -Path $tempRoot -ChildPath "cygwin-gpg-$PID"
$freshPubring = Join-Path -Path $tempRoot -ChildPath "cygwin-pubring-$PID.asc"
Remove-Item -LiteralPath $gpgHome -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item -LiteralPath $freshPubring -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $gpgHome | Out-Null

try {
    $pubring = $freshPubring
    $fetchedFreshPubring = $false
    try {
        # Fetch pubring.asc (~3 KB) fresh outside the weekly cache so key expiry
        # extensions and revocations take effect immediately.
        Invoke-DownloadWithRetry -Uri 'https://cygwin.com/key/pubring.asc' -OutFile $freshPubring
        $fetchedFreshPubring = $true
    } catch {
        if (Test-Path -LiteralPath $cachedPubring -PathType Leaf) {
            Write-Warning "Failed to refresh pubring.asc from cygwin.com ($($_.Exception.Message)); falling back to cached keyring at $cachedPubring."
            $pubring = $cachedPubring
        } else {
            throw
        }
    }

    $gpgHomeArg = Convert-GpgPath -Path $gpgHome
    $pubringArg = Convert-GpgPath -Path $pubring
    $setupSigArg = Convert-GpgPath -Path $setupSig
    $setupArg = Convert-GpgPath -Path $setup

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $importOut = @(& $gpg --homedir $gpgHomeArg --batch --import $pubringArg 2>&1 | ForEach-Object { "$_" })
        $importRc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($importRc -ne 0) {
        Write-Output ($importOut -join "`n")
        throw "gpg --import failed with exit code $importRc"
    }

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $verifyOut = @(& $gpg --homedir $gpgHomeArg --batch --status-fd=1 --verify $setupSigArg $setupArg 2>&1 | ForEach-Object { "$_" })
        $verifyRc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    $verifyText = $verifyOut -join "`n"
    try {
        Assert-CygwinGpgVerification -ExitCode $verifyRc -StatusOutput $verifyText
    } catch {
        if (-not [string]::IsNullOrWhiteSpace($verifyText)) {
            Write-Output $verifyText
        }
        throw
    }

    # Persist the verified fresh keyring into the weekly cache on cache misses so
    # warm/PR runs stay resilient to transient cygwin.com outages without mutating caches.
    if (-not $CacheHit -and $fetchedFreshPubring) {
        Copy-Item -LiteralPath $freshPubring -Destination $cachedPubring -Force
    }
} finally {
    Remove-Item -LiteralPath $gpgHome -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $freshPubring -Force -ErrorAction SilentlyContinue
}

$setupArgs = @(
    '-gqnNdO', '-R', "`"$resolvedInstallRoot`"", '-l', "`"$resolvedPackageDir`"",
    '-P', 'cmake', '-P', 'make', '-P', 'gcc-core', '-P', 'gcc-g++', '-P', 'pkg-config'
)
$installed = $false
# In package-cache mode (no -InstalledArchive), install offline first; fall back to HTTPS mirrors on error.
if ($CacheHit -and [string]::IsNullOrWhiteSpace($InstalledArchive)) {
    $p = Start-Process -FilePath $setup -ArgumentList ($setupArgs + '-L') -Wait -PassThru
    if ($p.ExitCode -eq 0) {
        $installed = $true
    } else {
        Write-Warning "Offline Cygwin install failed with exit code $($p.ExitCode); falling back to HTTPS mirrors."
    }
}
if (-not $installed) {
    $mirrors = @(
        'https://mirrors.kernel.org/sourceware/cygwin/',
        'https://mirrors.rit.edu/cygwin/'
    )
    foreach ($mirror in $mirrors) {
        $p = Start-Process -FilePath $setup -ArgumentList ($setupArgs + @('-s', $mirror)) -Wait -PassThru
        if ($p.ExitCode -eq 0) {
            $installed = $true
            break
        }
        Write-Warning "Cygwin setup failed with mirror $mirror (exit code $($p.ExitCode))."
    }
}
if (-not $installed) {
    throw "Cygwin setup failed across all mirrors (last exit code $($p.ExitCode))"
}

if (-not (Test-CygwinToolchain -Root $resolvedInstallRoot)) {
    throw "Fresh Cygwin installation at $resolvedInstallRoot failed toolchain smoke verification."
}

if ($SaveInstalledArchive -and -not [string]::IsNullOrWhiteSpace($InstalledArchive)) {
    if (-not $sevenZip) {
        Write-Warning "7z.exe not found; skipping installed Cygwin archive save to $InstalledArchive."
    } else {
        $archiveParent = Split-Path -Parent $InstalledArchive
        if (-not [string]::IsNullOrWhiteSpace($archiveParent)) {
            New-Item -ItemType Directory -Force -Path $archiveParent | Out-Null
        }
        Remove-Item -LiteralPath $InstalledArchive -Force -ErrorAction SilentlyContinue
        Write-Host "Packing $resolvedInstallRoot into $InstalledArchive (store mode)..."
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & $sevenZip a -t7z -mx=0 -bd -y -- $InstalledArchive "$resolvedInstallRoot\*" | Out-Null
            $packRc = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevEap
        }
        if ($packRc -ne 0 -or -not (Test-Path -LiteralPath $InstalledArchive -PathType Leaf)) {
            Remove-Item -LiteralPath $InstalledArchive -Force -ErrorAction SilentlyContinue
            Write-Warning "7z failed to pack $resolvedInstallRoot into $InstalledArchive (exit code $packRc); continuing without saving installed Cygwin cache."
        }
    }
}
