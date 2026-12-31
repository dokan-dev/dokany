<#
.SYNOPSIS
    Verifies Dokan 3.x installer lifecycle, in-place upgrades, and 2.x/3.x side-by-side coexistence.

.DESCRIPTION
    Standalone verification harness designed for both local developer VMs and
    automated offline CI VMs. Supports split PreReboot / PostReboot phases so
    an external VM runner can perform a clean guest reboot between driver
    uninstall/upgrade and post-reboot leak or survival assertions.

    Scenarios:
      - Lifecycle:
          Fresh install -> layout/service/ProviderOrder/registry/env/dokanctl
          checks -> live x64 + WOW64 x86 memfs mount/I/O -> silent repair ->
          clean uninstall -> (PostReboot) zero-leak verification.
      - Upgrade:
          Install Dokan3 vA -> in-place upgrade to Dokan3 vB -> verify version
          bump, preserved service/ProviderOrder, no DeleteFlag -> verify
          downgrade vB -> vA is blocked -> (PostReboot) verify running vB
          driver version and live memfs mount/I/O.
      - CoexistenceUninstall3First:
          Install Dokan 2.x + Dokan 3.x -> verify both drivers and ProviderOrder
          tokens coexist -> concurrent live 2.x + 3.x mounts/I/O with isolation
          checks -> uninstall 3.x -> verify 3.x removed while 2.x stays healthy
          and mounts cleanly -> (PostReboot) verify zero 3.x leaks and surviving
          2.x driver still boots and mounts cleanly.
      - CoexistenceUninstall2First:
          Same as above, uninstalling 2.x first and verifying 3.x stays healthy
          immediately and after reboot.
      - All:
          Single-pass chain: install 3.x -> verify layout -> repair ->
          optional in-place upgrade & downgrade block -> optional side-by-side
          2.x install, concurrent mounts, and 3.x uninstall leaving 2.x intact
          (or 3.x-only memfs mounts and 3.x uninstall when Dokan 2.x is
          omitted). Supports PreReboot and PostReboot phases.

.EXAMPLE
    .\verify_installer_coexistence.ps1 `
        -Dokan3Installer C:\pkg\DokanSetup.exe `
        -Dokan2Installer C:\pkg\DokanSetup_2.3.1.1000.exe `
        -Scenario CoexistenceUninstall3First `
        -Phase PreReboot `
        -StateFile C:\ci\state.json `
        -ResultsJson C:\ci\installer_pre.json
#>
[CmdletBinding()]
param(
    [string]$Dokan3Installer = '',
    [string]$Dokan3UpgradeInstaller = '',
    [string]$Dokan2Installer = '',
    [switch]$DownloadDokan2,
    [ValidateSet('Lifecycle', 'Upgrade', 'CoexistenceUninstall3First', 'CoexistenceUninstall2First', 'All')]
    [string]$Scenario = 'Lifecycle',
    [ValidateSet('Full', 'PreReboot', 'PostReboot')]
    [string]$Phase = 'Full',
    [string]$StateFile = (Join-Path $env:TEMP 'dokan_installer_verify_state.json'),
    [string]$LogDir = (Join-Path $env:TEMP 'dokan_installer_verify_logs'),
    [string]$ResultsJson = '',
    [string]$MountDrive2 = 'X',
    [string]$MountDrive3 = 'Y',
    [string]$MountDrive3Wow64 = 'Z',
    [bool]$InstallDevFiles = $true,
    [switch]$CleanupSurvivor,
    [switch]$SkipBugCheckAudit
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

# Pinned official Dokan 2.x release for optional -DownloadDokan2 helper.
$script:Dokan2ReleaseVersion = '2.3.1.1000'
$script:Dokan2DownloadUrl = 'https://github.com/dokan-dev/dokany/releases/download/v2.3.1.1000/DokanSetup.exe'
$script:Dokan2DownloadSha256 = 'bf602263a594f595b4fdd8c4e822172b103de93f07fd6a51a8ff69569bfd1460'

$script:StartTimeUtc = [DateTime]::UtcNow
$script:Checks = New-Object System.Collections.ArrayList
$script:LogCounter = 0
$script:LoadedRunState = $null

function Resolve-FullPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    return $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
}

function Get-HostArchTag {
    [CmdletBinding()]
    [OutputType([string])]
    param()

    $procArch = [string]$env:PROCESSOR_ARCHITECTURE
    $nativeArch = ''
    try {
        $envKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment'
        $regArch = (Get-ItemProperty -LiteralPath $envKey -Name 'PROCESSOR_ARCHITECTURE' -ErrorAction Stop).PROCESSOR_ARCHITECTURE
        if (-not [string]::IsNullOrWhiteSpace($regArch)) {
            $nativeArch = [string]$regArch
        }
    } catch {
        Write-Verbose "Registry host architecture lookup failed; falling back to environment: $($_.Exception.Message)"
    }
    if ([string]::IsNullOrWhiteSpace($nativeArch)) {
        $nativeArch = if (-not [string]::IsNullOrWhiteSpace($env:PROCESSOR_ARCHITEW6432)) {
            [string]$env:PROCESSOR_ARCHITEW6432
        } else {
            $procArch
        }
    }
    if ($nativeArch -ine $procArch) {
        throw "verify_installer_coexistence.ps1 must be run from a native 64-bit PowerShell session (OS='$nativeArch', process='$procArch')."
    }
    if ($nativeArch -ieq 'ARM64') {
        return 'ARM64'
    }
    if ($nativeArch -ieq 'AMD64') {
        return 'x64'
    }
    throw "Unsupported host architecture for Dokan 3.x: '$nativeArch' (requires 64-bit x64 or ARM64)."
}

function Test-IsAdministrator {
    [CmdletBinding()]
    [OutputType([bool])]
    param()

    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Add-CheckResult {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][ValidateSet('PASS', 'FAIL', 'SKIP')][string]$Status,
        [string]$Detail = '',
        [long]$DurationMs = 0
    )

    $entry = [ordered]@{
        name        = $Name
        status      = $Status
        detail      = $Detail
        duration_ms = $DurationMs
    }
    $script:Checks.Add([PSCustomObject]$entry) | Out-Null
    $line = if ([string]::IsNullOrEmpty($Detail)) {
        "[$Status] $Name"
    } else {
        "[$Status] $Name -- $Detail"
    }
    [Console]::WriteLine($line)
}

function Invoke-Check {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][scriptblock]$Body
    )

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    try {
        $detailObj = & $Body
        $sw.Stop()
        $detail = if ($null -eq $detailObj) { '' } else { ($detailObj | Out-String).Trim() }
        Add-CheckResult -Name $Name -Status 'PASS' -Detail $detail -DurationMs $sw.ElapsedMilliseconds
    } catch {
        $sw.Stop()
        Add-CheckResult -Name $Name -Status 'FAIL' -Detail $_.Exception.Message -DurationMs $sw.ElapsedMilliseconds
        throw
    }
}

function Confirm-Condition {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][bool]$Condition,
        [Parameter(Mandatory = $true)][string]$Message
    )

    if (-not $Condition) {
        throw $Message
    }
}

function Get-InstallerKind {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    $ext = [System.IO.Path]::GetExtension($Path)
    if ($ext -ieq '.msi') {
        return 'msi'
    }
    if ($ext -ieq '.exe') {
        return 'exe'
    }
    throw "Unsupported installer extension '$ext' for '$Path' (expected .exe or .msi)."
}

function Resolve-ExistingFile {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$ParameterName
    )

    if ([string]::IsNullOrWhiteSpace($Path)) {
        throw "$ParameterName is required."
    }
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "$ParameterName file not found: $Path"
    }
    return (Resolve-Path -LiteralPath $Path).ProviderPath
}

function Resolve-Dokan2InstallerPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [string]$ExplicitPath,
        [bool]$AllowDownload,
        [string]$CacheDir
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        if (-not (Test-Path -LiteralPath $ExplicitPath -PathType Leaf)) {
            throw "Dokan 2.x installer not found: $ExplicitPath"
        }
        return (Resolve-Path -LiteralPath $ExplicitPath).ProviderPath
    }

    if (-not $AllowDownload) {
        throw 'Dokan 2.x coexistence requires -Dokan2Installer <path> (or pass -DownloadDokan2 on online machines).'
    }

    $fullCacheDir = Resolve-FullPath -Path $CacheDir
    if (-not (Test-Path -LiteralPath $fullCacheDir -PathType Container)) {
        New-Item -ItemType Directory -Path $fullCacheDir -Force | Out-Null
    }
    $target = Join-Path $fullCacheDir "DokanSetup_$($script:Dokan2ReleaseVersion).exe"
    if (Test-Path -LiteralPath $target -PathType Leaf) {
        $existingHash = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
        if ($existingHash -ieq $script:Dokan2DownloadSha256) {
            return (Resolve-Path -LiteralPath $target).ProviderPath
        }
        Remove-Item -LiteralPath $target -Force
    }

    [Console]::WriteLine("Downloading Dokan $($script:Dokan2ReleaseVersion) from $($script:Dokan2DownloadUrl)...")
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $tmp = "$target.download"
    Invoke-WebRequest -Uri $script:Dokan2DownloadUrl -OutFile $tmp -UseBasicParsing
    $actualHash = (Get-FileHash -LiteralPath $tmp -Algorithm SHA256).Hash
    if ($actualHash -ine $script:Dokan2DownloadSha256) {
        Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch for Dokan 2.x download: expected $($script:Dokan2DownloadSha256), got $actualHash."
    }
    Move-Item -LiteralPath $tmp -Destination $target -Force
    return (Resolve-Path -LiteralPath $target).ProviderPath
}

function Invoke-ProcessWithTimeout {
    [CmdletBinding()]
    [OutputType([int])]
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string]$ArgumentList,
        [Parameter(Mandatory = $true)][int]$TimeoutSec,
        [string]$RedirectStdOut = '',
        [string]$RedirectStdErr = '',
        [string]$TimeoutContext = ''
    )

    $startArgs = @{
        FilePath     = $FilePath
        ArgumentList = $ArgumentList
        PassThru     = $true
        NoNewWindow  = $true
    }
    if (-not [string]::IsNullOrEmpty($RedirectStdOut)) {
        $startArgs.RedirectStandardOutput = $RedirectStdOut
    }
    if (-not [string]::IsNullOrEmpty($RedirectStdErr)) {
        $startArgs.RedirectStandardError = $RedirectStdErr
    }

    $proc = $null
    try {
        $proc = Start-Process @startArgs
        # Cache the native handle immediately so PowerShell 5.1 retains ExitCode after WaitForExit(int).
        $null = $proc.Handle
        if (-not $proc.WaitForExit($TimeoutSec * 1000)) {
            try { $proc.Kill() } catch { Write-Verbose "Failed to kill timed-out process: $($_.Exception.Message)" }
            $suffix = if ([string]::IsNullOrEmpty($TimeoutContext)) { '' } else { " ($TimeoutContext)" }
            throw "Process timed out after ${TimeoutSec}s: $FilePath $ArgumentList$suffix"
        }
        $proc.WaitForExit()
        return [int]$proc.ExitCode
    } finally {
        if ($null -ne $proc) {
            $proc.Dispose()
        }
    }
}

function Invoke-ProcessCaptured {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string]$ArgumentList,
        [int]$TimeoutSec = 300
    )

    $script:LogCounter++
    $outPath = Join-Path $LogDir ("proc_{0:D3}_out.log" -f $script:LogCounter)
    $errPath = Join-Path $LogDir ("proc_{0:D3}_err.log" -f $script:LogCounter)

    $procArgs = @{
        FilePath       = $FilePath
        ArgumentList   = $ArgumentList
        TimeoutSec     = $TimeoutSec
        RedirectStdOut = $outPath
        RedirectStdErr = $errPath
    }
    $code = Invoke-ProcessWithTimeout @procArgs

    $stdout = if (Test-Path -LiteralPath $outPath) { (Get-Content -LiteralPath $outPath -Raw -ErrorAction SilentlyContinue) } else { '' }
    $stderr = if (Test-Path -LiteralPath $errPath) { (Get-Content -LiteralPath $errPath -Raw -ErrorAction SilentlyContinue) } else { '' }
    return @{
        ExitCode = $code
        StdOut   = if ($null -eq $stdout) { '' } else { $stdout.Trim() }
        StdErr   = if ($null -eq $stderr) { '' } else { $stderr.Trim() }
    }
}

function Invoke-InstallerAction {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$InstallerPath,
        [Parameter(Mandatory = $true)][ValidateSet('Install', 'Repair', 'Uninstall')][string]$Action,
        [Parameter(Mandatory = $true)][ValidateSet(2, 3)][int]$MajorVersion,
        [bool]$WithDevFiles = $true,
        [string]$LogTag = '',
        [int]$TimeoutSec = 600
    )

    if (-not (Test-Path -LiteralPath $InstallerPath -PathType Leaf)) {
        throw "Installer file not found: $InstallerPath"
    }

    $resolved = (Resolve-Path -LiteralPath $InstallerPath).ProviderPath
    $kind = Get-InstallerKind -Path $resolved
    $script:LogCounter++
    $tag = if ([string]::IsNullOrWhiteSpace($LogTag)) { "v${MajorVersion}_${Action}" } else { $LogTag }
    $logFile = Join-Path $LogDir ("{0:D3}_{1}.log" -f $script:LogCounter, $tag)

    $exe = $resolved
    $argLine = ''
    if ($kind -eq 'exe') {
        switch ($Action) {
            'Install' {
                $argLine = "/quiet /norestart /log `"$logFile`""
                if ($MajorVersion -eq 3 -and -not $WithDevFiles) {
                    $argLine += ' DevFilesCheckbox=0'
                }
            }
            'Repair' {
                $argLine = "/repair /quiet /norestart /log `"$logFile`""
                if ($MajorVersion -eq 3 -and -not $WithDevFiles) {
                    $argLine += ' DevFilesCheckbox=0'
                }
            }
            'Uninstall' {
                $argLine = "/uninstall /quiet /norestart /log `"$logFile`""
            }
        }
    } else {
        $exe = 'msiexec.exe'
        switch ($Action) {
            'Install' {
                $argLine = "/i `"$resolved`" /qn /norestart /l*v `"$logFile`""
                if ($WithDevFiles) {
                    $argLine += ' INSTALLDEVFILES=1'
                }
            }
            'Repair' {
                # Use /i + REINSTALL=ALL rather than /f so /norestart maps to
                # REBOOT=ReallySuppress and never triggers an unattended 1641 reboot.
                $argLine = "/i `"$resolved`" REINSTALL=ALL REINSTALLMODE=omus /qn /norestart /l*v `"$logFile`""
            }
            'Uninstall' {
                $argLine = "/x `"$resolved`" /qn /norestart /l*v `"$logFile`""
            }
        }
    }

    $code = Invoke-ProcessWithTimeout -FilePath $exe -ArgumentList $argLine -TimeoutSec $TimeoutSec -TimeoutContext "log: $logFile"
    return @{
        ExitCode = $code
        LogFile  = $logFile
        Command  = "$exe $argLine"
    }
}

function Get-ProviderOrderTokens {
    [CmdletBinding()]
    [OutputType([object[]])]
    param()

    $keyPath = 'HKLM:\SYSTEM\CurrentControlSet\Control\NetworkProvider\Order'
    $raw = (Get-ItemProperty -LiteralPath $keyPath -Name 'ProviderOrder' -ErrorAction Stop).ProviderOrder
    if ([string]::IsNullOrEmpty($raw)) {
        return ,@()
    }
    $tokens = @($raw -split ',' | Where-Object { -not [string]::IsNullOrEmpty($_) })
    return ,$tokens
}

function Get-TokenCount {
    [CmdletBinding()]
    [OutputType([int])]
    param(
        [string[]]$Tokens,
        [Parameter(Mandatory = $true)][string]$Target
    )

    $count = 0
    foreach ($t in @($Tokens)) {
        if ($t -ieq $Target) {
            $count++
        }
    }
    return $count
}

function Get-MachineEnvVar {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][string]$Name
    )

    $val = [Environment]::GetEnvironmentVariable($Name, 'Machine')
    if ($null -eq $val) {
        return ''
    }
    return [string]$val
}

function Get-ServiceDeleteFlag {
    [CmdletBinding()]
    [OutputType([object])]
    param(
        [Parameter(Mandatory = $true)][string]$ServiceName
    )

    $path = "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName"
    if (-not (Test-Path -LiteralPath $path)) {
        return $null
    }
    $item = Get-ItemProperty -LiteralPath $path -Name 'DeleteFlag' -ErrorAction SilentlyContinue
    if ($null -eq $item) {
        return $null
    }
    return $item.DeleteFlag
}

function Get-PendingFileRenameEntries {
    [CmdletBinding()]
    [OutputType([object[]])]
    param()

    $smKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager'
    $item = Get-ItemProperty -LiteralPath $smKey -Name 'PendingFileRenameOperations' -ErrorAction SilentlyContinue
    if ($null -eq $item -or $null -eq $item.PendingFileRenameOperations) {
        return ,@()
    }
    return ,@($item.PendingFileRenameOperations)
}

function Test-FileRemovedOrPendingDelete {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    if (-not (Test-Path -LiteralPath $Path)) {
        return $true
    }
    $pfro = Get-PendingFileRenameEntries
    # PendingFileRenameOperations stores (source, destination) pairs; an empty
    # destination indicates a pending deletion rather than a rename/replace.
    for ($i = 0; $i + 1 -lt $pfro.Length; $i += 2) {
        $src = $pfro[$i]
        $dst = $pfro[$i + 1]
        if ($src -and [string]::IsNullOrEmpty($dst)) {
            $normalizedSrc = $src -replace '^\\\?\?\\', ''
            if ($normalizedSrc -ieq $Path) {
                return $true
            }
        }
    }
    return $false
}

function Get-Dokan3MountSpecs {
    [CmdletBinding()]
    [OutputType([object[]])]
    param(
        [Parameter(Mandatory = $true)][string]$InstallDir,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][string]$LabelPrefix,
        [bool]$IncludeWow64 = $true
    )

    $dokanCtl = Join-Path $InstallDir 'dokanctl.exe'
    $specs = @(
        @{
            Label    = "${LabelPrefix}_native"
            Drive    = $MountDrive3
            MemFsExe = (Join-Path $InstallDir 'sample\memfs\memfs.exe')
            DokanCtl = $dokanCtl
        }
    )
    if ($IncludeWow64 -and $Arch -eq 'x64') {
        $specs += @{
            Label    = "${LabelPrefix}_wow64"
            Drive    = $MountDrive3Wow64
            MemFsExe = (Join-Path $InstallDir 'x86\sample\memfs\memfs.exe')
            DokanCtl = $dokanCtl
        }
    }
    return ,$specs
}

function Test-DirectoryRemovedOrPendingDelete {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    if (-not (Test-Path -LiteralPath $Path)) {
        return $true
    }
    $trimmed = $Path.TrimEnd('\', '/')
    $dirCandidates = if ($trimmed -match '^[A-Za-z]:$') { @("$trimmed\") } else { @($trimmed, "$trimmed\") }
    foreach ($candidate in $dirCandidates) {
        if (Test-FileRemovedOrPendingDelete -Path $candidate) {
            return $true
        }
    }
    $remaining = @(Get-ChildItem -LiteralPath $Path -Recurse -File -Force -ErrorAction Stop)
    if ($remaining.Count -eq 0) {
        return $false
    }
    foreach ($file in $remaining) {
        if (-not (Test-FileRemovedOrPendingDelete -Path $file.FullName)) {
            return $false
        }
    }
    return $true
}

function Test-Dokan3CmakeRegistryValue {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$KeyPath,
        [Parameter(Mandatory = $true)][bool]$ExpectPresent,
        [string]$ExpectedDir = ''
    )

    $val = $null
    if (Test-Path -LiteralPath $KeyPath) {
        $prop = Get-ItemProperty -LiteralPath $KeyPath -Name 'DokanLibrary3' -ErrorAction SilentlyContinue
        if ($null -ne $prop) {
            $val = [string]$prop.DokanLibrary3
        }
    }
    if (-not $ExpectPresent) {
        Confirm-Condition ([string]::IsNullOrEmpty($val)) "Unexpected CMake package registry value at ${KeyPath}\DokanLibrary3='$val'."
        return
    }
    Confirm-Condition (-not [string]::IsNullOrWhiteSpace($val)) "Missing CMake package registry value at ${KeyPath}\DokanLibrary3."
    Confirm-Condition ($val.TrimEnd('\', '/') -ieq $ExpectedDir.TrimEnd('\', '/')) "CMake package registry ${KeyPath}\DokanLibrary3='$val' != '$ExpectedDir'."
}

function Test-StagedFileMatchesVersion {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][version]$ExpectedVersion
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        return $false
    }
    $stagedVer = [string](Get-Item -LiteralPath $Path -Force).VersionInfo.FileVersion
    if ([string]::IsNullOrWhiteSpace($stagedVer)) {
        return $false
    }
    $parsedVer = $null
    if (-not [version]::TryParse($stagedVer, [ref]$parsedVer)) {
        return $false
    }
    return ($parsedVer -eq $ExpectedVersion)
}

function Test-FilePendingReplacementVersion {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)][string]$DestinationPath,
        [Parameter(Mandatory = $true)][version]$ExpectedVersion
    )

    $pfro = Get-PendingFileRenameEntries
    # smss.exe executes PendingFileRenameOperations pairs sequentially; track
    # the last effective operation targeting $DestinationPath.
    $pendingMatch = $false
    for ($i = 0; $i + 1 -lt $pfro.Length; $i += 2) {
        $src = [string]$pfro[$i]
        $dst = [string]$pfro[$i + 1]
        if ([string]::IsNullOrEmpty($src)) {
            continue
        }
        $normalizedSrc = $src -replace '^\\\?\?\\', ''
        if ([string]::IsNullOrEmpty($dst)) {
            if ($normalizedSrc -ieq $DestinationPath) {
                $pendingMatch = $false
            }
            continue
        }
        $normalizedDst = ($dst -replace '^!', '') -replace '^\\\?\?\\', ''
        if ($normalizedDst -ieq $DestinationPath) {
            $pendingMatch = Test-StagedFileMatchesVersion -Path $normalizedSrc -ExpectedVersion $ExpectedVersion
        }
    }
    return $pendingMatch
}

function Test-Dokan3BinaryVersions {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string[]]$Files,
        [Parameter(Mandatory = $true)][string]$ExpectedVersion,
        [bool]$AllowPendingBinaryReplacement = $false
    )

    $expectedParsed = [version]::Parse($ExpectedVersion)
    foreach ($file in $Files) {
        Confirm-Condition (Test-Path -LiteralPath $file -PathType Leaf) "Missing Dokan 3 binary: $file"
        $actualVer = [string](Get-Item -LiteralPath $file).VersionInfo.FileVersion
        Confirm-Condition (-not [string]::IsNullOrWhiteSpace($actualVer)) "Missing FileVersion on Dokan 3 binary: $file"
        if ([version]::Parse($actualVer) -eq $expectedParsed) {
            continue
        }
        $pendingOk = $AllowPendingBinaryReplacement -and (Test-FilePendingReplacementVersion -DestinationPath $file -ExpectedVersion $expectedParsed)
        Confirm-Condition $pendingOk "FileVersion mismatch on ${file}: '$actualVer' != '$ExpectedVersion'."
    }
}

function Test-Dokan3DevFeatureState {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$EnvRoot,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][bool]$ExpectDev
    )

    $cmakeDir = Join-Path $EnvRoot 'lib\cmake\Dokan'
    $cmakeReg64 = 'HKLM:\SOFTWARE\Kitware\CMake\Packages\Dokan'
    $cmakeReg32 = 'HKLM:\SOFTWARE\WOW6432Node\Kitware\CMake\Packages\Dokan'

    if ($ExpectDev) {
        foreach ($rel in @(
            'include\dokan\dokan.h',
            'lib\dokan3.lib',
            'sample\memfs\memfs.exe',
            'lib\cmake\Dokan\DokanConfig.cmake',
            'lib\cmake\Dokan\DokanConfigVersion.cmake',
            'lib\cmake\Dokan\DokanTargetsMeta.cmake'
        )) {
            Confirm-Condition (Test-Path -LiteralPath (Join-Path $EnvRoot $rel) -PathType Leaf) "Missing dev file $rel in $EnvRoot"
        }
        $libEnvNames = if ($Arch -eq 'x64') {
            Confirm-Condition (Test-Path -LiteralPath (Join-Path $EnvRoot 'x86\sample\memfs\memfs.exe') -PathType Leaf) 'Missing x86\sample\memfs\memfs.exe'
            @('DokanLibrary3_LibraryPath_x64', 'DokanLibrary3_LibraryPath_x86')
        } else {
            @('DokanLibrary3_LibraryPath_ARM64')
        }
        foreach ($envName in $libEnvNames) {
            $libDir = Get-MachineEnvVar -Name $envName
            Confirm-Condition (-not [string]::IsNullOrWhiteSpace($libDir)) "$envName env var is not set."
            Confirm-Condition (Test-Path -LiteralPath $libDir -PathType Container) "$envName directory does not exist: $libDir"
            Confirm-Condition (Test-Path -LiteralPath (Join-Path $libDir 'dokan3.lib') -PathType Leaf) "$envName directory missing dokan3.lib: $libDir"
        }
        Test-Dokan3CmakeRegistryValue -KeyPath $cmakeReg64 -ExpectPresent $true -ExpectedDir $cmakeDir
        if ($Arch -eq 'x64') {
            Test-Dokan3CmakeRegistryValue -KeyPath $cmakeReg32 -ExpectPresent $true -ExpectedDir $cmakeDir
        }
        return
    }

    $absentDevFiles = @(
        (Join-Path $EnvRoot 'include\dokan\dokan.h'),
        (Join-Path $EnvRoot 'lib\dokan3.lib'),
        (Join-Path $EnvRoot 'lib\cmake\Dokan\DokanConfig.cmake'),
        (Join-Path $EnvRoot 'sample\memfs\memfs.exe')
    )
    if ($Arch -eq 'x64') {
        $absentDevFiles += (Join-Path $EnvRoot 'x86\sample\memfs\memfs.exe')
    }
    foreach ($devFile in $absentDevFiles) {
        Confirm-Condition (-not (Test-Path -LiteralPath $devFile)) "Unexpected dev file installed in runtime-only mode: $devFile"
    }
    foreach ($devEnv in @(
        'DokanLibrary3_LibraryPath_x64',
        'DokanLibrary3_LibraryPath_x86',
        'DokanLibrary3_LibraryPath_ARM64'
    )) {
        $devVal = Get-MachineEnvVar -Name $devEnv
        Confirm-Condition ([string]::IsNullOrEmpty($devVal)) "Unexpected dev env var set in runtime-only mode: $devEnv=$devVal"
    }
    Test-Dokan3CmakeRegistryValue -KeyPath $cmakeReg64 -ExpectPresent $false
    if ($Arch -eq 'x64') {
        Test-Dokan3CmakeRegistryValue -KeyPath $cmakeReg32 -ExpectPresent $false
    }
}

function Test-Dokan3InstalledLayout {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [bool]$ExpectDev = $true,
        [string]$ExpectedVersion = '',
        [bool]$AllowPendingBinaryReplacement = $false
    )

    $arch = Get-HostArchTag
    $sys32 = Join-Path $env:SystemRoot 'System32'
    $requiredFiles = @(
        (Join-Path $sys32 'dokan3.dll'),
        (Join-Path $sys32 'dokannp3.dll'),
        (Join-Path $sys32 'dokanfuse3.dll'),
        (Join-Path $sys32 'drivers\dokan3.sys')
    )
    if ($arch -eq 'x64') {
        $syswow = Join-Path $env:SystemRoot 'SysWOW64'
        $requiredFiles += @(
            (Join-Path $syswow 'dokan3.dll'),
            (Join-Path $syswow 'dokannp3.dll'),
            (Join-Path $syswow 'dokanfuse3.dll')
        )
    }

    $regPath = 'HKLM:\SOFTWARE\Dokan\DokanLibrary3'
    Confirm-Condition (Test-Path -LiteralPath $regPath) "Missing discovery registry key: $regPath"
    $reg = Get-ItemProperty -LiteralPath $regPath
    Confirm-Condition (-not [string]::IsNullOrWhiteSpace($reg.InstallDir)) 'DokanLibrary3\InstallDir is empty.'
    Confirm-Condition (-not [string]::IsNullOrWhiteSpace($reg.Version)) 'DokanLibrary3\Version is empty.'
    Confirm-Condition ($reg.Architecture -ieq $arch) "DokanLibrary3\Architecture '$($reg.Architecture)' != '$arch'."
    if (-not [string]::IsNullOrWhiteSpace($ExpectedVersion)) {
        Confirm-Condition ([version]::Parse([string]$reg.Version) -eq [version]::Parse($ExpectedVersion)) "Expected Dokan 3 Version '$ExpectedVersion', got '$($reg.Version)'."
    }

    Test-Dokan3BinaryVersions -Files $requiredFiles -ExpectedVersion ([string]$reg.Version) -AllowPendingBinaryReplacement $AllowPendingBinaryReplacement

    $depKey = "HKLM:\SOFTWARE\Classes\Installer\Dependencies\DokanLibrary_3_$arch"
    Confirm-Condition (Test-Path -LiteralPath $depKey) "Missing WiX dependency provider key: $depKey"
    $dep = Get-ItemProperty -LiteralPath $depKey
    Confirm-Condition ([version]::Parse([string]$dep.Version) -eq [version]::Parse([string]$reg.Version)) "Dependency provider Version '$($dep.Version)' != '$($reg.Version)'."

    $envRoot = Get-MachineEnvVar -Name 'DokanLibrary3'
    Confirm-Condition (-not [string]::IsNullOrWhiteSpace($envRoot)) 'Machine env var DokanLibrary3 is not set.'
    Confirm-Condition (([string]$reg.InstallDir).TrimEnd('\', '/') -ieq $envRoot.TrimEnd('\', '/')) "DokanLibrary3\InstallDir '$($reg.InstallDir)' != machine env DokanLibrary3 '$envRoot'."
    Confirm-Condition (Test-Path -LiteralPath $envRoot -PathType Container) "DokanLibrary3 directory does not exist: $envRoot"
    Confirm-Condition (Test-Path -LiteralPath (Join-Path $envRoot 'dokanctl.exe') -PathType Leaf) "Missing dokanctl.exe in $envRoot"

    Test-Dokan3DevFeatureState -EnvRoot $envRoot -Arch $arch -ExpectDev $ExpectDev

    $svc = Get-Service -Name 'Dokan3' -ErrorAction SilentlyContinue
    Confirm-Condition ($null -ne $svc) 'Dokan3 service is missing.'
    $svcStatus = [string]$svc.Status
    Confirm-Condition ($svcStatus -eq 'Running') "Dokan3 service status is '$svcStatus', expected 'Running'."

    $df = Get-ServiceDeleteFlag -ServiceName 'Dokan3'
    Confirm-Condition ($null -eq $df -or $df -ne 1) 'Dokan3 service unexpectedly has DeleteFlag=1.'

    $npPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\Dokan3\NetworkProvider'
    Confirm-Condition (Test-Path -LiteralPath $npPath) "Missing NetworkProvider key: $npPath"
    $np = Get-ItemProperty -LiteralPath $npPath
    Confirm-Condition ($np.Name -eq 'Dokan3') "NetworkProvider\Name '$($np.Name)' != 'Dokan3'."
    Confirm-Condition ($np.DeviceName -eq '\Device\DokanRedirector3') "NetworkProvider\DeviceName '$($np.DeviceName)' != '\Device\DokanRedirector3'."
    $expectedNpPath = Join-Path $sys32 'dokannp3.dll'
    Confirm-Condition ($np.ProviderPath -ieq $expectedNpPath -or $np.ProviderPath -ieq '%SystemRoot%\System32\dokannp3.dll') "Unexpected ProviderPath '$($np.ProviderPath)'."

    $tokens = Get-ProviderOrderTokens
    $tokCount = Get-TokenCount -Tokens $tokens -Target 'Dokan3'
    Confirm-Condition ($tokCount -eq 1) "Expected exactly 1 'Dokan3' token in ProviderOrder, found $tokCount ($($tokens -join ','))."

    $ctlRes = Invoke-ProcessCaptured -FilePath (Join-Path $envRoot 'dokanctl.exe') -ArgumentList '/v'
    Confirm-Condition ($ctlRes.ExitCode -eq 0) "dokanctl /v failed (exit $($ctlRes.ExitCode)): $($ctlRes.StdErr)"
    Confirm-Condition ($ctlRes.StdOut -match 'Dokan version\s*:\s*3\.\d+\.\d+') "dokanctl /v did not report 3.x library version: $($ctlRes.StdOut)"
    Confirm-Condition ($ctlRes.StdOut -match 'Dokan driver version\s*:\s*0x00000300\b') "dokanctl /v did not report driver version 0x00000300: $($ctlRes.StdOut)"

    $sysVer = (Get-Item -LiteralPath (Join-Path $sys32 'drivers\dokan3.sys')).VersionInfo.FileVersion
    return @{
        InstallDir           = $envRoot
        Version              = [string]$reg.Version
        SysFileVersion       = [string]$sysVer
        Arch                 = $arch
        UpgradePendingReboot = $false
    }
}

function Test-Dokan2InstalledLayout {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param()

    $arch = Get-HostArchTag
    $sys32 = Join-Path $env:SystemRoot 'System32'
    $requiredFiles = @(
        (Join-Path $sys32 'dokan2.dll'),
        (Join-Path $sys32 'dokannp2.dll'),
        (Join-Path $sys32 'drivers\dokan2.sys')
    )
    if ($arch -eq 'x64') {
        $syswow = Join-Path $env:SystemRoot 'SysWOW64'
        $requiredFiles += @(
            (Join-Path $syswow 'dokan2.dll'),
            (Join-Path $syswow 'dokannp2.dll')
        )
    }

    foreach ($file in $requiredFiles) {
        Confirm-Condition (Test-Path -LiteralPath $file -PathType Leaf) "Missing Dokan 2 binary: $file"
    }

    $envRoot = Get-MachineEnvVar -Name 'DokanLibrary2'
    Confirm-Condition (-not [string]::IsNullOrWhiteSpace($envRoot)) 'Machine env var DokanLibrary2 is not set.'
    Confirm-Condition (Test-Path -LiteralPath $envRoot -PathType Container) "DokanLibrary2 directory does not exist: $envRoot"
    Confirm-Condition (Test-Path -LiteralPath (Join-Path $envRoot 'dokanctl.exe') -PathType Leaf) "Missing dokanctl.exe in $envRoot"

    $svc = Get-Service -Name 'Dokan2' -ErrorAction SilentlyContinue
    Confirm-Condition ($null -ne $svc) 'Dokan2 service is missing.'
    $svcStatus = [string]$svc.Status
    Confirm-Condition ($svcStatus -eq 'Running') "Dokan2 service status is '$svcStatus', expected 'Running'."

    $df = Get-ServiceDeleteFlag -ServiceName 'Dokan2'
    Confirm-Condition ($null -eq $df -or $df -ne 1) 'Dokan2 service unexpectedly has DeleteFlag=1.'

    $tokens = Get-ProviderOrderTokens
    $tokCount = Get-TokenCount -Tokens $tokens -Target 'Dokan2'
    Confirm-Condition ($tokCount -eq 1) "Expected exactly 1 'Dokan2' token in ProviderOrder, found $tokCount ($($tokens -join ','))."

    $ctlRes = Invoke-ProcessCaptured -FilePath (Join-Path $envRoot 'dokanctl.exe') -ArgumentList '/v'
    Confirm-Condition ($ctlRes.ExitCode -eq 0) "Dokan 2 dokanctl /v failed (exit $($ctlRes.ExitCode)): $($ctlRes.StdErr)"
    Confirm-Condition ($ctlRes.StdOut -match 'Dokan version\s*:\s*2\d{2}') "Dokan 2 dokanctl /v did not report 2.x library version: $($ctlRes.StdOut)"
    # Dokan 2.x reports DOKAN_DRIVER_VERSION 0x190 (historically unchanged from 1.5/2.0).
    Confirm-Condition ($ctlRes.StdOut -match 'Dokan driver version\s*:\s*0x190\b') "Dokan 2 dokanctl /v did not report driver version 0x190: $($ctlRes.StdOut)"

    $sysVer = (Get-Item -LiteralPath (Join-Path $sys32 'drivers\dokan2.sys')).VersionInfo.FileVersion
    return @{
        InstallDir     = $envRoot
        SysFileVersion = [string]$sysVer
    }
}

function Confirm-DokanFilesAndServiceClean {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][ValidateSet(2, 3)][int]$MajorVersion,
        [Parameter(Mandatory = $true)][string]$ServiceName,
        [Parameter(Mandatory = $true)][string]$DriverPath,
        [Parameter(Mandatory = $true)][string[]]$DllPaths,
        [Parameter(Mandatory = $true)][bool]$PostReboot,
        [string]$PreviousInstallDir = ''
    )

    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    $svcStatus = if ($null -ne $svc) { [string]$svc.Status } else { '<absent>' }

    if ($PostReboot) {
        Confirm-Condition ($null -eq $svc) "Post-reboot leak: $ServiceName service still exists (status=$svcStatus)."
        Confirm-Condition (-not (Test-Path -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName")) "Post-reboot leak: Services\$ServiceName key still exists."
        Confirm-Condition (-not (Test-Path -LiteralPath $DriverPath)) "Post-reboot leak: $DriverPath still exists."
        foreach ($p in $DllPaths) {
            Confirm-Condition (-not (Test-Path -LiteralPath $p)) "Post-reboot leak: $p still exists."
        }
        if (-not [string]::IsNullOrWhiteSpace($PreviousInstallDir)) {
            Confirm-Condition (-not (Test-Path -LiteralPath $PreviousInstallDir)) "Post-reboot leak: $PreviousInstallDir still exists."
        }
        return
    }

    foreach ($p in $DllPaths) {
        Confirm-Condition (Test-FileRemovedOrPendingDelete -Path $p) "Dokan $MajorVersion DLL not removed or scheduled for delete: $p"
    }
    Confirm-Condition (Test-FileRemovedOrPendingDelete -Path $DriverPath) "Dokan $MajorVersion driver not removed or scheduled for delete: $DriverPath"
    if ($null -ne $svc) {
        $df = Get-ServiceDeleteFlag -ServiceName $ServiceName
        Confirm-Condition ($df -eq 1) "$ServiceName service still exists after uninstall without DeleteFlag=1 (status=$svcStatus, DeleteFlag=$df)."
    }
    if (-not [string]::IsNullOrWhiteSpace($PreviousInstallDir)) {
        Confirm-Condition (Test-DirectoryRemovedOrPendingDelete -Path $PreviousInstallDir) "Dokan $MajorVersion install directory not removed or scheduled for delete: $PreviousInstallDir"
    }
}

function Test-DokanMajorCleaned {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][ValidateSet(2, 3)][int]$MajorVersion,
        [bool]$PostReboot = $false,
        [string]$PreviousInstallDir = ''
    )

    $arch = Get-HostArchTag
    $svcName = "Dokan$MajorVersion"
    $tokens = Get-ProviderOrderTokens
    $tokCount = Get-TokenCount -Tokens $tokens -Target $svcName
    Confirm-Condition ($tokCount -eq 0) "Leaked '$svcName' token in ProviderOrder: $($tokens -join ',')"

    Confirm-Condition (-not (Test-Path -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Services\$svcName\NetworkProvider")) "Leaked Services\$svcName\NetworkProvider"
    if ($MajorVersion -eq 3) {
        Confirm-Condition (-not (Test-Path -LiteralPath 'HKLM:\SOFTWARE\Dokan\DokanLibrary3')) 'Leaked HKLM:\SOFTWARE\Dokan\DokanLibrary3'
        Confirm-Condition (-not (Test-Path -LiteralPath "HKLM:\SOFTWARE\Classes\Installer\Dependencies\DokanLibrary_3_$arch")) "Leaked DokanLibrary_3_$arch dependency key"
        Confirm-Condition (-not (Test-Path -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\EventLog\System\dokan3')) 'Leaked EventLog\System\dokan3'
        Test-Dokan3CmakeRegistryValue -KeyPath 'HKLM:\SOFTWARE\Kitware\CMake\Packages\Dokan' -ExpectPresent $false
        if ($arch -eq 'x64') {
            Test-Dokan3CmakeRegistryValue -KeyPath 'HKLM:\SOFTWARE\WOW6432Node\Kitware\CMake\Packages\Dokan' -ExpectPresent $false
        }
    }

    foreach ($envName in @(
        "DokanLibrary$MajorVersion",
        "DokanLibrary${MajorVersion}_LibraryPath_x64",
        "DokanLibrary${MajorVersion}_LibraryPath_x86",
        "DokanLibrary${MajorVersion}_LibraryPath_ARM64"
    )) {
        $v = Get-MachineEnvVar -Name $envName
        Confirm-Condition ([string]::IsNullOrEmpty($v)) "Leaked machine env var $envName=$v"
    }

    $sys32 = Join-Path $env:SystemRoot 'System32'
    $dllPaths = @(
        (Join-Path $sys32 "dokan$MajorVersion.dll"),
        (Join-Path $sys32 "dokannp$MajorVersion.dll"),
        (Join-Path $sys32 "dokanfuse$MajorVersion.dll")
    )
    if ($arch -eq 'x64') {
        $syswow = Join-Path $env:SystemRoot 'SysWOW64'
        $dllPaths += @(
            (Join-Path $syswow "dokan$MajorVersion.dll"),
            (Join-Path $syswow "dokannp$MajorVersion.dll"),
            (Join-Path $syswow "dokanfuse$MajorVersion.dll")
        )
    }

    $driverPath = Join-Path $sys32 "drivers\dokan$MajorVersion.sys"
    Confirm-DokanFilesAndServiceClean -MajorVersion $MajorVersion -ServiceName $svcName -DriverPath $driverPath -DllPaths $dllPaths -PostReboot $PostReboot -PreviousInstallDir $PreviousInstallDir
}

function Assert-MountDriveLetters {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][hashtable[]]$Drives
    )

    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $Drives) {
        $drive = ([string]$entry.Drive).TrimEnd(':', '\')
        Confirm-Condition ($drive -match '^[A-Za-z]$') "Invalid mount drive letter '$($entry.Drive)' for $($entry.Label)."
        Confirm-Condition ($seen.Add($drive)) "Duplicate mount drive letter '${drive}:' in mount configuration."
        Confirm-Condition (-not (Test-Path -LiteralPath "${drive}:\")) "Mount drive ${drive}:\ is already in use."
    }
}

function Assert-ScenarioMountDrives {
    [CmdletBinding()]
    param()

    if ($Phase -eq 'PostReboot') {
        $drives = @()
        switch ($Scenario) {
            'Upgrade' {
                if ($InstallDevFiles) {
                    $drives += @{ Label = '-MountDrive3'; Drive = $MountDrive3 }
                }
            }
            'CoexistenceUninstall3First' {
                $drives += @{ Label = '-MountDrive2'; Drive = $MountDrive2 }
            }
            'CoexistenceUninstall2First' {
                if ($InstallDevFiles) {
                    $drives += @{ Label = '-MountDrive3'; Drive = $MountDrive3 }
                }
            }
            'All' {
                $peek = $null
                try {
                    $peek = Read-RunState -Path $StateFile
                } catch {
                    Write-Verbose "Deferring unreadable StateFile validation to scenario PostReboot: $($_.Exception.Message)"
                }
                if ($null -ne $peek -and $peek.PSObject.Properties['dokan2_tested'] -and [bool]$peek.dokan2_tested) {
                    $drives += @{ Label = '-MountDrive2'; Drive = $MountDrive2 }
                }
            }
        }
        if ($drives.Count -gt 0) {
            Assert-MountDriveLetters -Drives $drives
        }
        return
    }

    $arch = Get-HostArchTag
    $drives = @()
    $usesDokan2 = ($Scenario -eq 'CoexistenceUninstall3First' -or
        ($Scenario -eq 'CoexistenceUninstall2First' -and $InstallDevFiles) -or
        ($Scenario -eq 'All' -and (-not [string]::IsNullOrWhiteSpace($Dokan2Installer) -or $DownloadDokan2)))
    $usesDokan3 = ($Scenario -in @('Lifecycle', 'CoexistenceUninstall3First', 'CoexistenceUninstall2First', 'All')) -and $InstallDevFiles

    if ($usesDokan2) {
        $drives += @{ Label = '-MountDrive2'; Drive = $MountDrive2 }
    }
    if ($usesDokan3) {
        $drives += @{ Label = '-MountDrive3'; Drive = $MountDrive3 }
        if ($arch -eq 'x64') {
            $drives += @{ Label = '-MountDrive3Wow64'; Drive = $MountDrive3Wow64 }
        }
    }
    if ($drives.Count -gt 0) {
        Assert-MountDriveLetters -Drives $drives
    }
}

function Invoke-MemFsMountIoCheck {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][hashtable[]]$Mounts
    )

    Assert-MountDriveLetters -Drives $Mounts
    $validated = New-Object System.Collections.ArrayList
    foreach ($m in $Mounts) {
        $drive = $m.Drive.TrimEnd(':', '\')
        Confirm-Condition (Test-Path -LiteralPath $m.MemFsExe -PathType Leaf) "memfs.exe not found: $($m.MemFsExe)"
        Confirm-Condition (Test-Path -LiteralPath $m.DokanCtl -PathType Leaf) "dokanctl.exe not found: $($m.DokanCtl)"
        $validated.Add(@{
            Label    = $m.Label
            Drive    = $drive
            MemFsExe = $m.MemFsExe
            DokanCtl = $m.DokanCtl
        }) | Out-Null
    }

    $started = New-Object System.Collections.ArrayList
    try {
        foreach ($m in $validated) {
            $drive = $m.Drive
            $script:LogCounter++
            $outPath = Join-Path $LogDir ("memfs_{0:D3}_{1}.out.log" -f $script:LogCounter, $m.Label)
            $errPath = Join-Path $LogDir ("memfs_{0:D3}_{1}.err.log" -f $script:LogCounter, $m.Label)
            $startArgs = @{
                FilePath               = $m.MemFsExe
                ArgumentList           = "/l $drive"
                PassThru               = $true
                NoNewWindow            = $true
                RedirectStandardOutput = $outPath
                RedirectStandardError  = $errPath
            }
            $proc = Start-Process @startArgs
            $null = $proc.Handle

            $started.Add(@{
                Label    = $m.Label
                Drive    = $drive
                DokanCtl = $m.DokanCtl
                Process  = $proc
            }) | Out-Null
        }

        foreach ($s in $started) {
            $root = "$($s.Drive):\"
            $mounted = $false
            for ($i = 0; $i -lt 50; $i++) {
                if (Test-Path -LiteralPath $root) {
                    $mounted = $true
                    break
                }
                if ($s.Process.HasExited) {
                    throw "memfs ($($s.Label)) exited prematurely with code $($s.Process.ExitCode)."
                }
                Start-Sleep -Milliseconds 300
            }
            Confirm-Condition $mounted "Timed out waiting for memfs ($($s.Label)) to mount $root"
        }

        # Write distinct files/directories onto every mounted volume simultaneously.
        foreach ($s in $started) {
            $root = "$($s.Drive):\"
            $dirPath = Join-Path $root "dir_$($s.Label)"
            New-Item -ItemType Directory -Path $dirPath -Force | Out-Null
            $filePath = Join-Path $dirPath "payload_$($s.Label).txt"
            $payload = "dokan-verify-$($s.Label)-$($s.Drive)"
            Set-Content -LiteralPath $filePath -Value $payload -NoNewline -Encoding Ascii
        }

        # Verify read-back and strict isolation across concurrently mounted volumes.
        foreach ($s in $started) {
            $root = "$($s.Drive):\"
            $dirPath = Join-Path $root "dir_$($s.Label)"
            $filePath = Join-Path $dirPath "payload_$($s.Label).txt"
            $expected = "dokan-verify-$($s.Label)-$($s.Drive)"
            $actual = Get-Content -LiteralPath $filePath -Raw
            Confirm-Condition ($actual -eq $expected) "Content mismatch on $($s.Label) ($root): expected '$expected', got '$actual'."

            foreach ($other in $started) {
                if ($other.Label -ne $s.Label) {
                    $foreignDir = Join-Path $root "dir_$($other.Label)"
                    Confirm-Condition (-not (Test-Path -LiteralPath $foreignDir)) "Cross-volume leak: $foreignDir appeared on $($s.Label)."
                }
            }

            $renamed = Join-Path $dirPath "renamed_$($s.Label).txt"
            Move-Item -LiteralPath $filePath -Destination $renamed
            Confirm-Condition (Test-Path -LiteralPath $renamed -PathType Leaf) "Rename failed on $($s.Label)."
            $entries = @(Get-ChildItem -LiteralPath $dirPath | Select-Object -ExpandProperty Name)
            Confirm-Condition ($entries.Count -eq 1 -and $entries[0] -eq "renamed_$($s.Label).txt") "Directory listing mismatch on $($s.Label): $($entries -join ',')"

            Remove-Item -LiteralPath $renamed -Force
            Remove-Item -LiteralPath $dirPath -Force
            Confirm-Condition (-not (Test-Path -LiteralPath $dirPath)) "Directory delete failed on $($s.Label)."
        }

        # Cleanly unmount each volume via its own major version's dokanctl.exe.
        foreach ($s in $started) {
            $um = Invoke-ProcessCaptured -FilePath $s.DokanCtl -ArgumentList "/u $($s.Drive)"
            Confirm-Condition ($um.ExitCode -eq 0) "dokanctl /u $($s.Drive) failed for $($s.Label) (exit $($um.ExitCode)): $($um.StdErr)"
            $exited = $s.Process.WaitForExit(15000)
            Confirm-Condition $exited "memfs ($($s.Label)) did not exit within 15s after unmount."
            $s.Process.WaitForExit()
            Confirm-Condition ($s.Process.ExitCode -eq 0) "memfs ($($s.Label)) exited with code $($s.Process.ExitCode) after unmount."
        }
    } finally {
        foreach ($s in $started) {
            if ($null -ne $s.Process) {
                if (-not $s.Process.HasExited) {
                    try {
                        Invoke-ProcessCaptured -FilePath $s.DokanCtl -ArgumentList "/u $($s.Drive)" -TimeoutSec 15 | Out-Null
                    } catch {
                        Write-Verbose "Cleanup unmount failed for $($s.Label): $($_.Exception.Message)"
                    }
                    if (-not $s.Process.WaitForExit(5000)) {
                        try { $s.Process.Kill() } catch { Write-Verbose "Cleanup kill failed for $($s.Label): $($_.Exception.Message)" }
                    }
                }
                $s.Process.Dispose()
            }
        }
    }
}

function Test-IsUnexpectedCrashEvent {
    param(
        [Parameter(Mandatory = $true)][object]$EventRecord
    )

    $id = [int]$EventRecord.Id
    $prov = [string]$EventRecord.ProviderName
    if ($id -eq 1001 -and $prov -eq 'Microsoft-Windows-WER-SystemErrorReporting') {
        return $true
    }
    if ($id -eq 6008 -and $prov -eq 'EventLog') {
        return $true
    }
    return ($id -eq 41 -and $prov -eq 'Microsoft-Windows-Kernel-Power')
}

function Test-NoNewBugChecks {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][DateTime]$SinceUtc
    )

    $events = @()
    try {
        $events = @(Get-WinEvent -FilterHashtable @{
            LogName   = 'System'
            Id        = @(1001, 6008, 41)
            StartTime = $SinceUtc.ToLocalTime()
        } -ErrorAction Stop | Where-Object {
            Test-IsUnexpectedCrashEvent -EventRecord $_
        })
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') {
            throw
        }
    }
    if ($events.Count -gt 0) {
        $summary = @($events | ForEach-Object { "ID $($_.Id) ($($_.ProviderName))" }) -join ', '
        throw "Detected $($events.Count) unexpected crash/dirty-reboot event(s) since $($SinceUtc.ToString('o')): $summary."
    }
}

function Save-RunState {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][string]$Path
    )

    $fullPath = Resolve-FullPath -Path $Path
    $parent = Split-Path -Path $fullPath -Parent
    if (-not [string]::IsNullOrWhiteSpace($parent) -and -not (Test-Path -LiteralPath $parent -PathType Container)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }
    $json = ConvertTo-Json -InputObject $State -Depth 6
    [System.IO.File]::WriteAllText($fullPath, $json, (New-Object System.Text.UTF8Encoding($false)))
}

function Read-RunState {
    [CmdletBinding()]
    [OutputType([object])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    $fullPath = Resolve-FullPath -Path $Path
    if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
        return $null
    }
    $raw = [System.IO.File]::ReadAllText($fullPath, (New-Object System.Text.UTF8Encoding($false)))
    return ($raw | ConvertFrom-Json)
}

function Assert-RunState {
    [CmdletBinding()]
    [OutputType([object])]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$ExpectedScenario,
        [string]$ExpectedOrder = '',
        [string[]]$RequiredProperties = @()
    )

    $state = Read-RunState -Path $Path
    Confirm-Condition ($null -ne $state) "StateFile not found for $ExpectedScenario PostReboot: $Path"
    $actualScenario = if ($state.PSObject.Properties['scenario']) { [string]$state.scenario } else { '<missing>' }
    Confirm-Condition ($actualScenario -eq $ExpectedScenario) "StateFile '$Path' belongs to scenario '$actualScenario', expected '$ExpectedScenario'."
    if (-not [string]::IsNullOrWhiteSpace($ExpectedOrder)) {
        $actualOrder = if ($state.PSObject.Properties['order']) { [string]$state.order } else { '<missing>' }
        Confirm-Condition ($actualOrder -eq $ExpectedOrder) "StateFile '$Path' belongs to order '$actualOrder', expected '$ExpectedOrder'."
    }
    if ($state.PSObject.Properties['install_dev_files']) {
        $savedDev = [bool]$state.install_dev_files
        Confirm-Condition ($savedDev -eq $InstallDevFiles) "StateFile '$Path' recorded install_dev_files=$savedDev, but PostReboot was invoked with -InstallDevFiles:`$$InstallDevFiles."
    }
    foreach ($prop in @('started_utc') + @($RequiredProperties)) {
        Confirm-Condition ($state.PSObject.Properties[$prop] -and -not [string]::IsNullOrWhiteSpace([string]$state.$prop)) "StateFile '$Path' is missing required field '$prop'."
    }
    $script:LoadedRunState = $state
    return $state
}

function Test-DowngradeRejectionLog {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)][string]$LogFile
    )

    # Covers WiX MajorUpgrade/PreventFourthFieldDowngrade ("newer version"),
    # CheckFourthFieldDowngrade CA, MSI WIX_DOWNGRADE_DETECTED property logs,
    # and WiX v5 Burn bundle downgrade logs ("operation: Downgrade" / 0x80070666).
    $pattern = 'newer version|CheckFourthFieldDowngrade:[^\r\n]*blocking install|DOKANFOURTHFIELDDOWNGRADE\s*=\s*1|Adding WIX_DOWNGRADE_DETECTED property|Property\([SC]\):\s*WIX_DOWNGRADE_DETECTED\s*=|(?:RelatedOperation|operation):\s*Downgrade|0x80070666'
    $dir = Split-Path -Path $LogFile -Parent
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($LogFile)
    $candidates = @()
    if (Test-Path -LiteralPath $LogFile -PathType Leaf) {
        $candidates += $LogFile
    }
    if (-not [string]::IsNullOrWhiteSpace($dir) -and (Test-Path -LiteralPath $dir -PathType Container)) {
        $siblings = @(Get-ChildItem -LiteralPath $dir -Filter "${stem}_*.log" -File -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName)
        $candidates += $siblings
    }
    foreach ($path in $candidates) {
        $text = Get-Content -LiteralPath $path -Raw -ErrorAction SilentlyContinue
        if (-not [string]::IsNullOrEmpty($text) -and $text -match $pattern) {
            return $true
        }
    }
    return $false
}

function Invoke-Dokan3UpgradeAndDowngradeCheck {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$BaseInstallerPath,
        [Parameter(Mandatory = $true)][string]$UpgradeInstallerPath,
        [Parameter(Mandatory = $true)][hashtable]$BaseInfo,
        [Parameter(Mandatory = $true)][string]$UpgradeCheckName,
        [Parameter(Mandatory = $true)][string]$DowngradeCheckName,
        [Parameter(Mandatory = $true)][string]$LogPrefix
    )

    $ctx = @{ UpgradedInfo = $null; UpgradePendingReboot = $false }
    Invoke-Check -Name $UpgradeCheckName -Body {
        $up = Invoke-InstallerAction -InstallerPath $UpgradeInstallerPath -Action 'Install' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag "${LogPrefix}_upgrade"
        Confirm-Condition ($up.ExitCode -eq 0 -or $up.ExitCode -eq 3010) "Upgrade exited $($up.ExitCode) (log: $($up.LogFile))"
        $ctx.UpgradePendingReboot = ($up.ExitCode -eq 3010)
        $ctx.UpgradedInfo = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles -AllowPendingBinaryReplacement $ctx.UpgradePendingReboot
        $ctx.UpgradedInfo.UpgradePendingReboot = $ctx.UpgradePendingReboot
        $vOld = [version]::Parse($BaseInfo.Version)
        $vNew = [version]::Parse($ctx.UpgradedInfo.Version)
        Confirm-Condition ($vNew -gt $vOld) "Upgrade version '$vNew' is not greater than base version '$vOld'."
        "exit=$($up.ExitCode) $($BaseInfo.Version) -> $($ctx.UpgradedInfo.Version)"
    }

    Invoke-Check -Name $DowngradeCheckName -Body {
        $down = Invoke-InstallerAction -InstallerPath $BaseInstallerPath -Action 'Install' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag "${LogPrefix}_downgrade"
        # MSI returns 1603 (ERROR_INSTALL_FAILURE); WiX Burn returns 1638 /
        # -2147023258 (0x80070666 ERROR_PRODUCT_VERSION) or -2147023293 (0x80070643).
        $allowedDowngradeCodes = @(1603, 1638, -2147023293, -2147023258)
        Confirm-Condition ($allowedDowngradeCodes -contains $down.ExitCode) "Downgrade exited with unexpected code $($down.ExitCode) (expected one of: $($allowedDowngradeCodes -join ', '); log: $($down.LogFile))."
        Confirm-Condition (Test-DowngradeRejectionLog -LogFile $down.LogFile) "Downgrade log did not record expected downgrade-rejection diagnostic (log: $($down.LogFile))."
        $after = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles -ExpectedVersion $ctx.UpgradedInfo.Version -AllowPendingBinaryReplacement $ctx.UpgradePendingReboot
        "blocked with exit=$($down.ExitCode), downgrade diagnostic verified, version remained $($after.Version)"
    }

    return $ctx.UpgradedInfo
}

function Invoke-Dokan3RepairCheck {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$CheckName,
        [Parameter(Mandatory = $true)][string]$InstallerPath,
        [Parameter(Mandatory = $true)][hashtable]$Info3,
        [Parameter(Mandatory = $true)][string]$LogTag
    )

    Invoke-Check -Name $CheckName -Body {
        $readme = Join-Path $Info3.InstallDir 'README.url'
        $dokanCtl = Join-Path $Info3.InstallDir 'dokanctl.exe'
        Confirm-Condition (Test-Path -LiteralPath $readme -PathType Leaf) "Expected $readme before repair test."
        Confirm-Condition (Test-Path -LiteralPath $dokanCtl -PathType Leaf) "Expected $dokanCtl before repair test."
        Remove-Item -LiteralPath $readme, $dokanCtl -Force
        Confirm-Condition (-not (Test-Path -LiteralPath $readme)) 'Failed to delete README.url before repair.'
        Confirm-Condition (-not (Test-Path -LiteralPath $dokanCtl)) 'Failed to delete dokanctl.exe before repair.'

        $rep = Invoke-InstallerAction -InstallerPath $InstallerPath -Action 'Repair' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag $LogTag
        Confirm-Condition ($rep.ExitCode -eq 0 -or $rep.ExitCode -eq 3010) "Repair exited $($rep.ExitCode) (log: $($rep.LogFile))"
        Confirm-Condition (Test-Path -LiteralPath $readme -PathType Leaf) 'Repair did not restore README.url.'
        Confirm-Condition (Test-Path -LiteralPath $dokanCtl -PathType Leaf) 'Repair did not restore dokanctl.exe.'
        Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles -ExpectedVersion $Info3.Version | Out-Null
        "repair exit=$($rep.ExitCode), README.url and dokanctl.exe restored, layout intact"
    }
}

function Invoke-Dokan2PostRebootSurvivalCheck {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$CheckPrefix,
        [Parameter(Mandatory = $true)][string]$MountLabel,
        [Parameter(Mandatory = $true)][object]$State,
        [Parameter(Mandatory = $true)][string]$CleanupLogTag
    )

    $ctx = @{ Surv2 = $null }
    Invoke-Check -Name "$CheckPrefix.PostReboot.Dokan2SurvivesAndMounts" -Body {
        $ctx.Surv2 = Test-Dokan2InstalledLayout
        $memfs2 = Join-Path $ctx.Surv2.InstallDir 'sample\memfs\memfs.exe'
        Confirm-Condition (Test-Path -LiteralPath $memfs2 -PathType Leaf) "Missing Dokan 2 memfs.exe at $memfs2"
        Invoke-MemFsMountIoCheck -Mounts @(
            @{
                Label    = $MountLabel
                Drive    = $MountDrive2
                MemFsExe = $memfs2
                DokanCtl = (Join-Path $ctx.Surv2.InstallDir 'dokanctl.exe')
            }
        )
        "Dokan 2 running (sys=$($ctx.Surv2.SysFileVersion)) and mount/I/O passed after reboot"
    }
    if ($CleanupSurvivor -and $State.PSObject.Properties['dokan2_installer'] -and -not [string]::IsNullOrWhiteSpace([string]$State.dokan2_installer)) {
        Invoke-Check -Name "$CheckPrefix.PostReboot.CleanupDokan2" -Body {
            $un2 = Invoke-InstallerAction -InstallerPath ([string]$State.dokan2_installer) -Action 'Uninstall' -MajorVersion 2 -LogTag $CleanupLogTag
            Confirm-Condition ($un2.ExitCode -eq 0 -or $un2.ExitCode -eq 3010) "Dokan 2 cleanup uninstall exited $($un2.ExitCode)."
            Test-DokanMajorCleaned -MajorVersion 2 -PostReboot $false -PreviousInstallDir $ctx.Surv2.InstallDir
            "Dokan 2 cleanup exit=$($un2.ExitCode)"
        }
    }
}

function Write-ResultsScorecard {
    [CmdletBinding()]
    param(
        [string]$Path = '',
        [Parameter(Mandatory = $true)][string]$RunScenario,
        [Parameter(Mandatory = $true)][string]$RunPhase,
        [Parameter(Mandatory = $true)][int]$ExitCode
    )

    if ([string]::IsNullOrWhiteSpace($Path)) {
        return
    }
    $fullPath = Resolve-FullPath -Path $Path
    $parent = Split-Path -Path $fullPath -Parent
    if (-not [string]::IsNullOrWhiteSpace($parent) -and -not (Test-Path -LiteralPath $parent -PathType Container)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }

    $passCount = 0
    $failCount = 0
    $skipCount = 0
    $checkArray = @()
    foreach ($c in $script:Checks) {
        if ($c.status -eq 'PASS') {
            $passCount++
        } elseif ($c.status -eq 'FAIL') {
            $failCount++
        } elseif ($c.status -eq 'SKIP') {
            $skipCount++
        }
        $checkArray += $c
    }

    $card = [ordered]@{
        suite     = 'installer_coexistence'
        scenario  = $RunScenario
        phase     = $RunPhase
        arch      = [string]$env:PROCESSOR_ARCHITECTURE
        os_build  = [Environment]::OSVersion.Version.Build
        exit_code = $ExitCode
        summary   = [ordered]@{
            total   = $checkArray.Count
            pass    = $passCount
            fail    = $failCount
            skipped = $skipCount
        }
        checks    = $checkArray
    }

    $json = ConvertTo-Json -InputObject $card -Depth 6
    [System.IO.File]::WriteAllText($fullPath, $json, (New-Object System.Text.UTF8Encoding($false)))
}

function Invoke-LifecycleScenario {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$PhaseMode
    )

    if ($PhaseMode -eq 'PostReboot') {
        $state = Assert-RunState -Path $StateFile -ExpectedScenario 'Lifecycle' -RequiredProperties @('dokan3_install_dir')
        $prevDir = [string]$state.dokan3_install_dir
        Invoke-Check -Name 'Lifecycle.PostReboot.ZeroLeaks' -Body {
            Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $true -PreviousInstallDir $prevDir
            'Dokan 3 service, driver, DLLs, registry, env vars, and ProviderOrder are completely absent'
        }
        return
    }

    $resolved3 = Resolve-ExistingFile -Path $Dokan3Installer -ParameterName '-Dokan3Installer'
    $ctx = @{ Info3 = $null }

    Invoke-Check -Name 'Lifecycle.InstallDokan3' -Body {
        $res = Invoke-InstallerAction -InstallerPath $resolved3 -Action 'Install' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag 'lifecycle_install'
        Confirm-Condition ($res.ExitCode -eq 0) "Dokan 3 fresh install exited $($res.ExitCode) (log: $($res.LogFile))"
        "exit=0 log=$($res.LogFile)"
    }

    Invoke-Check -Name 'Lifecycle.VerifyLayout' -Body {
        $ctx.Info3 = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles
        "version=$($ctx.Info3.Version) sys=$($ctx.Info3.SysFileVersion) dir=$($ctx.Info3.InstallDir)"
    }

    if ($InstallDevFiles) {
        Invoke-Check -Name 'Lifecycle.LiveMemFsMounts' -Body {
            $mounts = Get-Dokan3MountSpecs -InstallDir $ctx.Info3.InstallDir -Arch $ctx.Info3.Arch -LabelPrefix 'dokan3'
            Invoke-MemFsMountIoCheck -Mounts $mounts
            "mounted and verified $($mounts.Count) volume(s)"
        }
    } else {
        Add-CheckResult -Name 'Lifecycle.LiveMemFsMounts' -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
    }

    Invoke-Dokan3RepairCheck -CheckName 'Lifecycle.RepairRestoresDeletedFile' -InstallerPath $resolved3 -Info3 $ctx.Info3 -LogTag 'lifecycle_repair'

    Invoke-Check -Name 'Lifecycle.UninstallDokan3' -Body {
        $un = Invoke-InstallerAction -InstallerPath $resolved3 -Action 'Uninstall' -MajorVersion 3 -LogTag 'lifecycle_uninstall'
        Confirm-Condition ($un.ExitCode -eq 0 -or $un.ExitCode -eq 3010) "Uninstall exited $($un.ExitCode) (log: $($un.LogFile))"
        Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $false -PreviousInstallDir $ctx.Info3.InstallDir
        "uninstall exit=$($un.ExitCode), immediate cleanup verified"
    }

    if ($PhaseMode -eq 'PreReboot') {
        Save-RunState -Path $StateFile -State @{
            scenario           = 'Lifecycle'
            install_dev_files  = $InstallDevFiles
            dokan3_install_dir = $ctx.Info3.InstallDir
            started_utc        = $script:StartTimeUtc.ToString('o')
        }
    }
}

function Invoke-UpgradeScenario {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$PhaseMode
    )

    if ($PhaseMode -eq 'PostReboot') {
        $state = Assert-RunState -Path $StateFile -ExpectedScenario 'Upgrade' -RequiredProperties @('target_version')
        $expectedVer = [string]$state.target_version
        $ctx = @{ UpPostInfo = $null }

        Invoke-Check -Name 'Upgrade.PostReboot.VerifyDriverAndLayout' -Body {
            $ctx.UpPostInfo = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles -ExpectedVersion $expectedVer
            "version=$expectedVer sys=$($ctx.UpPostInfo.SysFileVersion) arch=$($ctx.UpPostInfo.Arch)"
        }
        if ($InstallDevFiles) {
            Invoke-Check -Name 'Upgrade.PostReboot.LiveMemFsMount' -Body {
                $mounts = Get-Dokan3MountSpecs -InstallDir $ctx.UpPostInfo.InstallDir -Arch $ctx.UpPostInfo.Arch -LabelPrefix 'dokan3_upgraded' -IncludeWow64 $false
                Invoke-MemFsMountIoCheck -Mounts $mounts
                'post-reboot mount/I/O passed on upgraded driver'
            }
        } else {
            Add-CheckResult -Name 'Upgrade.PostReboot.LiveMemFsMount' -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
        }
        return
    }

    $resolved3 = Resolve-ExistingFile -Path $Dokan3Installer -ParameterName '-Dokan3Installer'
    $resolvedUp = Resolve-ExistingFile -Path $Dokan3UpgradeInstaller -ParameterName '-Dokan3UpgradeInstaller'
    $ctx = @{ BaseInfo = $null; UpgradedInfo = $null }

    Invoke-Check -Name 'Upgrade.InstallBase' -Body {
        $res = Invoke-InstallerAction -InstallerPath $resolved3 -Action 'Install' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag 'upgrade_base'
        Confirm-Condition ($res.ExitCode -eq 0) "Base install exited $($res.ExitCode) (log: $($res.LogFile))"
        $ctx.BaseInfo = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles
        "base=$($ctx.BaseInfo.Version)"
    }

    $upgradeArgs = @{
        BaseInstallerPath    = $resolved3
        UpgradeInstallerPath = $resolvedUp
        BaseInfo             = $ctx.BaseInfo
        UpgradeCheckName     = 'Upgrade.InPlaceUpgrade'
        DowngradeCheckName   = 'Upgrade.BlockDowngrade'
        LogPrefix            = 'upgrade'
    }
    $ctx.UpgradedInfo = Invoke-Dokan3UpgradeAndDowngradeCheck @upgradeArgs

    if ($PhaseMode -eq 'PreReboot') {
        Save-RunState -Path $StateFile -State @{
            scenario           = 'Upgrade'
            install_dev_files  = $InstallDevFiles
            base_version       = $ctx.BaseInfo.Version
            target_version     = $ctx.UpgradedInfo.Version
            dokan3_install_dir = $ctx.UpgradedInfo.InstallDir
            started_utc        = $script:StartTimeUtc.ToString('o')
        }
    }
}

function Invoke-CoexistencePostRebootPhase {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Uninstall3First', 'Uninstall2First')][string]$Order,
        [Parameter(Mandatory = $true)][string]$Prefix
    )

    $reqProps = if ($Order -eq 'Uninstall3First') { @('dokan3_install_dir') } else { @('dokan2_install_dir') }
    $state = Assert-RunState -Path $StateFile -ExpectedScenario $Scenario -ExpectedOrder $Order -RequiredProperties $reqProps
    $ctx = @{ Surv3 = $null }

    if ($Order -eq 'Uninstall3First') {
        $prev3 = [string]$state.dokan3_install_dir
        Invoke-Check -Name "$Prefix.PostReboot.Dokan3ZeroLeaks" -Body {
            Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $true -PreviousInstallDir $prev3
            'Dokan 3 completely absent after reboot'
        }
        Invoke-Dokan2PostRebootSurvivalCheck -CheckPrefix $Prefix -MountLabel 'dokan2_postreboot' -State $state -CleanupLogTag 'coex_cleanup_v2'
        return
    }

    $prev2 = [string]$state.dokan2_install_dir
    Invoke-Check -Name "$Prefix.PostReboot.Dokan2ZeroLeaks" -Body {
        Test-DokanMajorCleaned -MajorVersion 2 -PostReboot $true -PreviousInstallDir $prev2
        'Dokan 2 completely absent after reboot'
    }
    Invoke-Check -Name "$Prefix.PostReboot.Dokan3SurvivesAndMounts" -Body {
        $ctx.Surv3 = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles
        if ($InstallDevFiles) {
            $mounts = Get-Dokan3MountSpecs -InstallDir $ctx.Surv3.InstallDir -Arch $ctx.Surv3.Arch -LabelPrefix 'dokan3_postreboot' -IncludeWow64 $false
            Invoke-MemFsMountIoCheck -Mounts $mounts
            "Dokan 3 running (ver=$($ctx.Surv3.Version), sys=$($ctx.Surv3.SysFileVersion)) and mount/I/O passed after reboot"
        } else {
            "Dokan 3 running (ver=$($ctx.Surv3.Version), sys=$($ctx.Surv3.SysFileVersion))"
        }
    }
    if (-not $InstallDevFiles) {
        Add-CheckResult -Name "$Prefix.PostReboot.Dokan3Mount" -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
    }
    if ($CleanupSurvivor -and $state.PSObject.Properties['dokan3_installer'] -and -not [string]::IsNullOrWhiteSpace([string]$state.dokan3_installer)) {
        Invoke-Check -Name "$Prefix.PostReboot.CleanupDokan3" -Body {
            $un3 = Invoke-InstallerAction -InstallerPath ([string]$state.dokan3_installer) -Action 'Uninstall' -MajorVersion 3 -LogTag 'coex_cleanup_v3'
            Confirm-Condition ($un3.ExitCode -eq 0 -or $un3.ExitCode -eq 3010) "Dokan 3 cleanup uninstall exited $($un3.ExitCode)."
            Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $false -PreviousInstallDir $ctx.Surv3.InstallDir
            "Dokan 3 cleanup exit=$($un3.ExitCode)"
        }
    }
}

function Invoke-CoexistenceUninstallOrderCheck {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Uninstall3First', 'Uninstall2First')][string]$Order,
        [Parameter(Mandatory = $true)][string]$Prefix,
        [Parameter(Mandatory = $true)][string]$ResolvedDokan2,
        [Parameter(Mandatory = $true)][string]$ResolvedDokan3,
        [Parameter(Mandatory = $true)][hashtable]$Context
    )

    if ($Order -eq 'Uninstall3First') {
        Invoke-Check -Name "$Prefix.UninstallDokan3LeavesDokan2Intact" -Body {
            $un3 = Invoke-InstallerAction -InstallerPath $ResolvedDokan3 -Action 'Uninstall' -MajorVersion 3 -LogTag "${Prefix}_uninstall_v3"
            Confirm-Condition ($un3.ExitCode -eq 0 -or $un3.ExitCode -eq 3010) "Dokan 3 uninstall exited $($un3.ExitCode) (log: $($un3.LogFile))"
            Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $false -PreviousInstallDir $Context.Info3.InstallDir
            Test-Dokan2InstalledLayout | Out-Null

            $memfs2 = Join-Path $Context.Info2.InstallDir 'sample\memfs\memfs.exe'
            Invoke-MemFsMountIoCheck -Mounts @(
                @{
                    Label    = 'dokan2_after_v3_uninstall'
                    Drive    = $MountDrive2
                    MemFsExe = $memfs2
                    DokanCtl = (Join-Path $Context.Info2.InstallDir 'dokanctl.exe')
                }
            )
            "Dokan 3 uninstalled (exit=$($un3.ExitCode)); Dokan 2 stayed Running and mounted cleanly"
        }
        return
    }

    Invoke-Check -Name "$Prefix.UninstallDokan2LeavesDokan3Intact" -Body {
        $un2 = Invoke-InstallerAction -InstallerPath $ResolvedDokan2 -Action 'Uninstall' -MajorVersion 2 -LogTag "${Prefix}_uninstall_v2"
        Confirm-Condition ($un2.ExitCode -eq 0 -or $un2.ExitCode -eq 3010) "Dokan 2 uninstall exited $($un2.ExitCode) (log: $($un2.LogFile))"
        Test-DokanMajorCleaned -MajorVersion 2 -PostReboot $false -PreviousInstallDir $Context.Info2.InstallDir
        Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles | Out-Null

        if ($InstallDevFiles) {
            $mounts = Get-Dokan3MountSpecs -InstallDir $Context.Info3.InstallDir -Arch $Context.Info3.Arch -LabelPrefix 'dokan3_after_v2_uninstall' -IncludeWow64 $false
            Invoke-MemFsMountIoCheck -Mounts $mounts
            "Dokan 2 uninstalled (exit=$($un2.ExitCode)); Dokan 3 stayed Running and mounted cleanly"
        } else {
            "Dokan 2 uninstalled (exit=$($un2.ExitCode)); Dokan 3 stayed Running"
        }
    }
    if (-not $InstallDevFiles) {
        Add-CheckResult -Name "$Prefix.Dokan3MountAfterDokan2Uninstall" -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
    }
}

function Invoke-CoexistenceScenario {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Uninstall3First', 'Uninstall2First')][string]$Order,
        [Parameter(Mandatory = $true)][string]$PhaseMode
    )

    $prefix = if ($Order -eq 'Uninstall3First') { 'Coex3First' } else { 'Coex2First' }

    if ($PhaseMode -eq 'PostReboot') {
        Invoke-CoexistencePostRebootPhase -Order $Order -Prefix $prefix
        return
    }

    $resolved3 = Resolve-ExistingFile -Path $Dokan3Installer -ParameterName '-Dokan3Installer'
    $resolved2 = Resolve-Dokan2InstallerPath -ExplicitPath $Dokan2Installer -AllowDownload ([bool]$DownloadDokan2) -CacheDir $LogDir
    $ctx = @{ Info2 = $null; Info3 = $null }

    Invoke-Check -Name "$prefix.InstallDokan2" -Body {
        $r2 = Invoke-InstallerAction -InstallerPath $resolved2 -Action 'Install' -MajorVersion 2 -WithDevFiles $true -LogTag "${prefix}_install_v2"
        Confirm-Condition ($r2.ExitCode -eq 0 -or $r2.ExitCode -eq 3010) "Dokan 2 install exited $($r2.ExitCode) (log: $($r2.LogFile))"
        $ctx.Info2 = Test-Dokan2InstalledLayout
        "exit=$($r2.ExitCode) sys=$($ctx.Info2.SysFileVersion) dir=$($ctx.Info2.InstallDir)"
    }

    Invoke-Check -Name "$prefix.InstallDokan3AlongsideDokan2" -Body {
        $r3 = Invoke-InstallerAction -InstallerPath $resolved3 -Action 'Install' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag "${prefix}_install_v3"
        Confirm-Condition ($r3.ExitCode -eq 0 -or $r3.ExitCode -eq 3010) "Dokan 3 side-by-side install exited $($r3.ExitCode) (log: $($r3.LogFile))"
        $ctx.Info3 = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles
        Test-Dokan2InstalledLayout | Out-Null
        $tokens = Get-ProviderOrderTokens
        Confirm-Condition ((Get-TokenCount -Tokens $tokens -Target 'Dokan2') -eq 1 -and (Get-TokenCount -Tokens $tokens -Target 'Dokan3') -eq 1) "ProviderOrder missing Dokan2 or Dokan3: $($tokens -join ',')"
        "both Dokan2 and Dokan3 running; ProviderOrder=$($tokens -join ',')"
    }

    if (-not $InstallDevFiles) {
        Add-CheckResult -Name "$prefix.ConcurrentMountsAndIsolation" -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
    } else {
        Invoke-Check -Name "$prefix.ConcurrentMountsAndIsolation" -Body {
            $memfs2 = Join-Path $ctx.Info2.InstallDir 'sample\memfs\memfs.exe'
            Confirm-Condition (Test-Path -LiteralPath $memfs2 -PathType Leaf) "Dokan 2 sample memfs.exe not found at $memfs2"
            $mounts = @(
                @{
                    Label    = 'dokan2_x64'
                    Drive    = $MountDrive2
                    MemFsExe = $memfs2
                    DokanCtl = (Join-Path $ctx.Info2.InstallDir 'dokanctl.exe')
                }
            )
            $mounts += Get-Dokan3MountSpecs -InstallDir $ctx.Info3.InstallDir -Arch $ctx.Info3.Arch -LabelPrefix 'dokan3'
            Invoke-MemFsMountIoCheck -Mounts $mounts
            "concurrent I/O and isolation passed across $($mounts.Count) volumes"
        }
    }

    Invoke-CoexistenceUninstallOrderCheck -Order $Order -Prefix $prefix -ResolvedDokan2 $resolved2 -ResolvedDokan3 $resolved3 -Context $ctx

    if ($PhaseMode -eq 'PreReboot') {
        Save-RunState -Path $StateFile -State @{
            scenario           = $Scenario
            order              = $Order
            install_dev_files  = $InstallDevFiles
            dokan2_install_dir = $ctx.Info2.InstallDir
            dokan3_install_dir = $ctx.Info3.InstallDir
            dokan2_installer   = $resolved2
            dokan3_installer   = $resolved3
            started_utc        = $script:StartTimeUtc.ToString('o')
        }
    }
}

function Invoke-AllCoexistenceOrMountChecks {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][bool]$Dokan2Tested,
        [AllowEmptyString()][string]$ResolvedDokan2,
        [Parameter(Mandatory = $true)][hashtable]$Context
    )

    if ($Dokan2Tested) {
        Invoke-Check -Name 'All.InstallDokan2AndCoexist' -Body {
            $r2 = Invoke-InstallerAction -InstallerPath $ResolvedDokan2 -Action 'Install' -MajorVersion 2 -WithDevFiles $true -LogTag 'all_install_v2'
            Confirm-Condition ($r2.ExitCode -eq 0 -or $r2.ExitCode -eq 3010) "Dokan 2 install exited $($r2.ExitCode) (log: $($r2.LogFile))"
            $Context.Info2 = Test-Dokan2InstalledLayout
            Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles -ExpectedVersion $Context.Info3.Version -AllowPendingBinaryReplacement ([bool]$Context.Info3.UpgradePendingReboot) | Out-Null
            if ($InstallDevFiles) {
                $mounts = @(
                    @{
                        Label    = 'all_dokan2'
                        Drive    = $MountDrive2
                        MemFsExe = (Join-Path $Context.Info2.InstallDir 'sample\memfs\memfs.exe')
                        DokanCtl = (Join-Path $Context.Info2.InstallDir 'dokanctl.exe')
                    }
                )
                $mounts += Get-Dokan3MountSpecs -InstallDir $Context.Info3.InstallDir -Arch $Context.Info3.Arch -LabelPrefix 'all_dokan3'
                Invoke-MemFsMountIoCheck -Mounts $mounts
                "coexistence + $($mounts.Count) concurrent mounts passed"
            } else {
                'coexistence layout passed'
            }
        }
        if (-not $InstallDevFiles) {
            Add-CheckResult -Name 'All.ConcurrentMountsAndIsolation' -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
        }
        return
    }

    if ($InstallDevFiles) {
        Invoke-Check -Name 'All.LiveMemFsMounts' -Body {
            $mounts = Get-Dokan3MountSpecs -InstallDir $Context.Info3.InstallDir -Arch $Context.Info3.Arch -LabelPrefix 'all_dokan3'
            Invoke-MemFsMountIoCheck -Mounts $mounts
            "mounted and verified $($mounts.Count) volume(s)"
        }
    } else {
        Add-CheckResult -Name 'All.LiveMemFsMounts' -Status 'SKIP' -Detail 'Dokan 3 sample memfs.exe is not installed when -InstallDevFiles is false'
    }
}

function Invoke-AllScenario {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$PhaseMode
    )

    if ($PhaseMode -eq 'PostReboot') {
        $state = Assert-RunState -Path $StateFile -ExpectedScenario 'All' -RequiredProperties @('dokan3_install_dir')
        $prev3 = [string]$state.dokan3_install_dir

        Invoke-Check -Name 'All.PostReboot.Dokan3ZeroLeaks' -Body {
            Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $true -PreviousInstallDir $prev3
            'Dokan 3 completely absent after reboot'
        }
        if ($state.PSObject.Properties['dokan2_tested'] -and [bool]$state.dokan2_tested) {
            Invoke-Dokan2PostRebootSurvivalCheck -CheckPrefix 'All' -MountLabel 'dokan2_all_postreboot' -State $state -CleanupLogTag 'all_cleanup_v2'
        }
        return
    }

    $activeDokan3 = Resolve-ExistingFile -Path $Dokan3Installer -ParameterName '-Dokan3Installer'
    $resolvedUp = ''
    if (-not [string]::IsNullOrWhiteSpace($Dokan3UpgradeInstaller)) {
        $resolvedUp = Resolve-ExistingFile -Path $Dokan3UpgradeInstaller -ParameterName '-Dokan3UpgradeInstaller'
    }
    $dokan2Tested = (-not [string]::IsNullOrWhiteSpace($Dokan2Installer)) -or [bool]$DownloadDokan2
    $resolved2 = ''
    if ($dokan2Tested) {
        $resolved2 = Resolve-Dokan2InstallerPath -ExplicitPath $Dokan2Installer -AllowDownload ([bool]$DownloadDokan2) -CacheDir $LogDir
    }
    $ctx = @{ Info3 = $null; Info2 = $null }

    Invoke-Check -Name 'All.InstallAndVerifyDokan3' -Body {
        $res = Invoke-InstallerAction -InstallerPath $activeDokan3 -Action 'Install' -MajorVersion 3 -WithDevFiles $InstallDevFiles -LogTag 'all_install_v3'
        Confirm-Condition ($res.ExitCode -eq 0) "Dokan 3 install exited $($res.ExitCode) (log: $($res.LogFile))"
        $ctx.Info3 = Test-Dokan3InstalledLayout -ExpectDev $InstallDevFiles
        "version=$($ctx.Info3.Version) dir=$($ctx.Info3.InstallDir)"
    }

    Invoke-Dokan3RepairCheck -CheckName 'All.RepairDokan3' -InstallerPath $activeDokan3 -Info3 $ctx.Info3 -LogTag 'all_repair_v3'

    if (-not [string]::IsNullOrWhiteSpace($resolvedUp)) {
        $allUpgradeArgs = @{
            BaseInstallerPath    = $activeDokan3
            UpgradeInstallerPath = $resolvedUp
            BaseInfo             = $ctx.Info3
            UpgradeCheckName     = 'All.InPlaceUpgrade'
            DowngradeCheckName   = 'All.BlockDowngrade'
            LogPrefix            = 'all'
        }
        $ctx.Info3 = Invoke-Dokan3UpgradeAndDowngradeCheck @allUpgradeArgs
        $activeDokan3 = $resolvedUp
    }

    Invoke-AllCoexistenceOrMountChecks -Dokan2Tested $dokan2Tested -ResolvedDokan2 $resolved2 -Context $ctx

    Invoke-Check -Name 'All.UninstallDokan3' -Body {
        $un3 = Invoke-InstallerAction -InstallerPath $activeDokan3 -Action 'Uninstall' -MajorVersion 3 -LogTag 'all_uninstall_v3'
        Confirm-Condition ($un3.ExitCode -eq 0 -or $un3.ExitCode -eq 3010) "Dokan 3 uninstall exited $($un3.ExitCode) (log: $($un3.LogFile))"
        Test-DokanMajorCleaned -MajorVersion 3 -PostReboot $false -PreviousInstallDir $ctx.Info3.InstallDir
        if ($dokan2Tested) {
            Test-Dokan2InstalledLayout | Out-Null
            Invoke-MemFsMountIoCheck -Mounts @(
                @{
                    Label    = 'all_dokan2_survivor'
                    Drive    = $MountDrive2
                    MemFsExe = (Join-Path $ctx.Info2.InstallDir 'sample\memfs\memfs.exe')
                    DokanCtl = (Join-Path $ctx.Info2.InstallDir 'dokanctl.exe')
                }
            )
            "Dokan 3 uninstalled (exit=$($un3.ExitCode)); Dokan 2 stayed healthy and mounted cleanly"
        } else {
            "Dokan 3 uninstalled (exit=$($un3.ExitCode))"
        }
    }

    if ($PhaseMode -eq 'PreReboot') {
        Save-RunState -Path $StateFile -State @{
            scenario           = 'All'
            install_dev_files  = $InstallDevFiles
            dokan3_install_dir = $ctx.Info3.InstallDir
            dokan2_tested      = $dokan2Tested
            dokan2_installer   = $resolved2
            started_utc        = $script:StartTimeUtc.ToString('o')
        }
    }
}

function Get-FailedCheckCount {
    [CmdletBinding()]
    [OutputType([int])]
    param()

    $count = 0
    foreach ($c in $script:Checks) {
        if ($c.status -eq 'FAIL') {
            $count++
        }
    }
    return $count
}

# --- Main entry point ---
if (-not (Test-IsAdministrator)) {
    throw 'verify_installer_coexistence.ps1 must be run from an elevated Administrator PowerShell session.'
}

$LogDir = Resolve-FullPath -Path $LogDir
$StateFile = Resolve-FullPath -Path $StateFile
if (-not [string]::IsNullOrWhiteSpace($ResultsJson)) {
    $ResultsJson = Resolve-FullPath -Path $ResultsJson
}

if (-not (Test-Path -LiteralPath $LogDir -PathType Container)) {
    New-Item -ItemType Directory -Path $LogDir -Force | Out-Null
}

$exitCode = 0
try {
    $failsBeforeScenario = Get-FailedCheckCount
    try {
        if ($Phase -eq 'PreReboot' -and (Test-Path -LiteralPath $StateFile -PathType Leaf)) {
            Remove-Item -LiteralPath $StateFile -Force
        }
        Assert-ScenarioMountDrives
        switch ($Scenario) {
            'Lifecycle' {
                Invoke-LifecycleScenario -PhaseMode $Phase
            }
            'Upgrade' {
                Invoke-UpgradeScenario -PhaseMode $Phase
            }
            'CoexistenceUninstall3First' {
                Invoke-CoexistenceScenario -Order 'Uninstall3First' -PhaseMode $Phase
            }
            'CoexistenceUninstall2First' {
                Invoke-CoexistenceScenario -Order 'Uninstall2First' -PhaseMode $Phase
            }
            'All' {
                Invoke-AllScenario -PhaseMode $Phase
            }
        }
    } catch {
        $exitCode = 1
        if ((Get-FailedCheckCount) -eq $failsBeforeScenario) {
            Add-CheckResult -Name "$Scenario.Harness" -Status 'FAIL' -Detail $_.Exception.Message
        }
        Write-Error $_.Exception.Message -ErrorAction Continue
    }

    if (-not $SkipBugCheckAudit) {
        try {
            Invoke-Check -Name 'System.NoNewBugChecks' -Body {
                $auditSince = $script:StartTimeUtc
                if ($Phase -eq 'PostReboot') {
                    $loaded = $script:LoadedRunState
                    if ($null -eq $loaded) {
                        $loaded = Read-RunState -Path $StateFile
                    }
                    if ($null -ne $loaded) {
                        Confirm-Condition ($loaded.PSObject.Properties['started_utc'] -and -not [string]::IsNullOrWhiteSpace([string]$loaded.started_utc)) "StateFile '$StateFile' is missing required field 'started_utc' for PostReboot BugCheck audit."
                        $auditSince = if ($loaded.started_utc -is [DateTime]) {
                            $loaded.started_utc.ToUniversalTime()
                        } else {
                            [DateTime]::Parse(
                                [string]$loaded.started_utc,
                                [System.Globalization.CultureInfo]::InvariantCulture,
                                [System.Globalization.DateTimeStyles]::RoundtripKind
                            ).ToUniversalTime()
                        }
                    } elseif ($exitCode -eq 0) {
                        throw "StateFile not found for PostReboot BugCheck audit: $StateFile"
                    }
                }
                Test-NoNewBugChecks -SinceUtc $auditSince
                "zero unexpected crash/dirty-reboot events (1001/6008/41) since $($auditSince.ToString('o'))"
            }
        } catch {
            $exitCode = 1
            Write-Error $_.Exception.Message -ErrorAction Continue
        }
    }
} finally {
    Write-ResultsScorecard -Path $ResultsJson -RunScenario $Scenario -RunPhase $Phase -ExitCode $exitCode
}

exit $exitCode
