# Shared PowerShell 5.1+ helpers for running dokan_fstest against Dokan mounts.

. (Join-Path -Path $PSScriptRoot -ChildPath 'build_helper.ps1')

# Single source of truth for the pinned Liryna/fstools commit used by CI and
# sample test scripts (modern MSBuild Current).
$script:DokanFsToolsRevision = '9e378a7745a7dcb6fbfc1f649975e7a47c8f952e'

function Get-DokanFsToolsRevision {
    [CmdletBinding()]
    [OutputType([string])]
    param()

    return $script:DokanFsToolsRevision
}

function Initialize-DokanFsxTool {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,
        [AllowEmptyString()]
        [string]$FsToolsDir = ''
    )

    if ([string]::IsNullOrWhiteSpace($FsToolsDir)) {
        # Match scripts/ci/vm/run_vm_tests.sh and legacy samples/ CWD layout.
        $FsToolsDir = Join-Path -Path $RepoRoot -ChildPath 'samples\fstools'
    }
    $fsxExe = Join-Path -Path $FsToolsDir -ChildPath 'src\fsx\fsx.exe'

    if (-not (Test-Path -LiteralPath $fsxExe -PathType Leaf)) {
        $fstoolsRevision = 'f010a68f96e004e8ef76436c0582e64216f400a0'
        $buildCmd = 'C:\Program Files (x86)\MSBuild\14.0\Bin\MSBuild.exe'
        $vs = Find-DokanVisualStudio -Requires 'Microsoft.Component.MSBuild' -Latest | Select-Object -First 1
        if ($vs) {
            $tmpBuildCmd = Join-Path -Path $vs.Path -ChildPath 'MSBuild\Current\Bin\MSBuild.exe'
            if (Test-Path -LiteralPath $tmpBuildCmd -PathType Leaf) {
                $buildCmd = $tmpBuildCmd
                $fstoolsRevision = Get-DokanFsToolsRevision
            }
        }

        if (-not (Test-Path -LiteralPath $FsToolsDir -PathType Container)) {
            Invoke-DokanExternal { & git clone -q https://github.com/Liryna/fstools.git $FsToolsDir } | Out-Host
        }
        Push-Location -LiteralPath $FsToolsDir
        try {
            Invoke-DokanExternal { & git reset --hard $fstoolsRevision } | Out-Host
        } finally {
            Pop-Location
        }

        $slnPath = Join-Path -Path $FsToolsDir -ChildPath 'winfstest.sln'
        $buildArgs = @(
            $slnPath,
            '/m',
            '/p:Configuration=Release',
            '/p:Platform=x64'
        )
        Invoke-DokanExternal { & $buildCmd @buildArgs } | Out-Host
    }

    if (-not (Test-Path -LiteralPath $fsxExe -PathType Leaf)) {
        throw "fsx.exe not found at $fsxExe"
    }

    return $fsxExe
}

function Find-DokanFsTestExe {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,
        [AllowEmptyString()]
        [string]$FsTestExe = ''
    )

    if (-not [string]::IsNullOrWhiteSpace($FsTestExe)) {
        if (Test-Path -LiteralPath $FsTestExe -PathType Leaf) {
            return $FsTestExe
        }
        return ''
    }

    $candidates = @(
        (Join-Path -Path $RepoRoot -ChildPath 'tests\fstest\ci-bin\dokan_fstest.exe'),
        (Join-Path -Path $RepoRoot -ChildPath 'tests\fstest\build\bin\Release\dokan_fstest.exe'),
        (Join-Path -Path $RepoRoot -ChildPath 'tests\fstest\build\Release\dokan_fstest.exe'),
        (Join-Path -Path $RepoRoot -ChildPath 'tests\fstest\build\dokan_fstest.exe')
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return $candidate
        }
    }
    return ''
}

function Resolve-DokanDriveLetter {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [AllowEmptyString()]
        [string]$DriveLetter
    )

    $trimmed = $DriveLetter.Trim()
    if ($trimmed -notmatch '^[A-Za-z]:?$') {
        throw "Invalid -DriveLetter '$DriveLetter'. Expected a single drive letter such as 'M' or 'M:'."
    }
    return $trimmed.Substring(0, 1).ToUpperInvariant()
}

function Assert-DokanDriveLetterAvailable {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$DriveLetter,
        [int]$TimeoutMs = 0
    )

    $letter = Resolve-DokanDriveLetter -DriveLetter $DriveLetter
    $driveRoot = "${letter}:\"
    $deadline = (Get-Date).AddMilliseconds([Math]::Max(0, $TimeoutMs))
    while ($true) {
        $existingDrives = @([System.IO.DriveInfo]::GetDrives() | ForEach-Object {
            if ($_.Name.Length -ge 1) { $_.Name.Substring(0, 1).ToUpperInvariant() }
        })
        if (($existingDrives -notcontains $letter) -and -not (Test-Path -LiteralPath $driveRoot)) {
            return
        }
        if ((Get-Date) -ge $deadline) {
            throw "Drive ${letter}: is already in use. Choose a free drive letter with -DriveLetter."
        }
        Start-Sleep -Milliseconds 250
    }
}

function ConvertTo-DokanComparableWinPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $slashed = $Path.Replace('/', '\').TrimEnd('\')
    $parts = @($slashed -split '\\')
    for ($i = 0; $i -lt $parts.Count; $i++) {
        if ($i -gt 0 -and -not [string]::IsNullOrEmpty($parts[$i])) {
            $parts[$i] = $parts[$i].TrimEnd('.', ' ')
        }
    }
    return ($parts -join '\').TrimEnd('\')
}

function Test-DokanPathEqualsOrUnder {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$BasePath,
        [switch]$AllowDescendants
    )

    if ($Path -ieq $BasePath) {
        return $true
    }
    if (-not $AllowDescendants) {
        return $false
    }
    $prefix = $BasePath.TrimEnd('\') + '\'
    return $Path.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase)
}

function Test-DokanMatchesEnvProtectedPath {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$ComparablePath,
        [Parameter(Mandatory = $true)]
        [string[]]$EnvNames,
        [switch]$AllowDescendants
    )

    foreach ($envName in $EnvNames) {
        $val = [System.Environment]::GetEnvironmentVariable($envName)
        if ([string]::IsNullOrWhiteSpace($val)) {
            continue
        }
        $prot = ConvertTo-DokanComparableWinPath -Path $val
        if (Test-DokanPathEqualsOrUnder -Path $ComparablePath -BasePath $prot -AllowDescendants:$AllowDescendants) {
            return $true
        }
    }
    return $false
}

function Test-DokanProtectedDirectoryPath {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$NormalizedPath
    )

    $comparable = ConvertTo-DokanComparableWinPath -Path $NormalizedPath
    if ($comparable -match '^[A-Za-z]:\\(.*)$') {
        $tail = $Matches[1]
        $topLevelExact = @(
            'Users', 'Program Files', 'Program Files (x86)',
            'ProgramData', 'System Volume Information', '$Recycle.Bin'
        )
        if ($topLevelExact -contains $tail) {
            return $true
        }
        if ((Test-DokanPathEqualsOrUnder -Path $tail -BasePath 'Windows' -AllowDescendants) -or
            (Test-DokanPathEqualsOrUnder -Path $tail -BasePath 'Boot' -AllowDescendants)) {
            return $true
        }
    }

    if (Test-DokanMatchesEnvProtectedPath -ComparablePath $comparable -EnvNames @('SystemRoot', 'windir') -AllowDescendants) {
        return $true
    }
    return Test-DokanMatchesEnvProtectedPath -ComparablePath $comparable -EnvNames @(
        'ProgramFiles', 'ProgramFiles(x86)', 'ProgramData',
        'USERPROFILE', 'ALLUSERSPROFILE', 'PUBLIC'
    )
}

function Assert-DokanRawDirectoryPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [AllowEmptyString()]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$ParameterName
    )

    if ([string]::IsNullOrWhiteSpace($Path)) {
        throw "-$ParameterName must not be empty."
    }
    $trimmed = $Path.Trim()
    if ($trimmed -match '[\x00-\x1F"]') {
        throw "-$ParameterName contains unsupported characters: '$Path'."
    }
    if ($trimmed -match '^[\\/]+$') {
        throw "-$ParameterName ('$Path') must be a subdirectory path, not a drive or filesystem root."
    }
    if ($trimmed -match '^[A-Za-z]:(?![\\/])') {
        throw "-$ParameterName ('$Path') must not be a bare drive or drive-relative path."
    }
    if ($trimmed -match '^[\\/]{2}[\.\?]([\\/]|$)' -or $trimmed -match '^\\\?\?([\\/]|$)') {
        throw "-$ParameterName ('$Path') must not use extended or device namespace prefixes."
    }
    if ($trimmed -match '^[A-Za-z][A-Za-z0-9+.-]+:') {
        throw "-$ParameterName ('$Path') must be a filesystem path, not a PowerShell provider path."
    }
    if ($trimmed -match '(^|[\\/])\.\.([\\/]|$)') {
        throw "-$ParameterName ('$Path') must not contain '..' path segments."
    }
    return $trimmed
}

function ConvertTo-DokanWindowsDirectoryPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$TrimmedPath,
        [Parameter(Mandatory = $true)]
        [string]$WithoutTrailing
    )

    if ($TrimmedPath -match '^[A-Za-z]:[\\/]' -or $TrimmedPath -match '^[\\/]{2}') {
        $inputPath = if ($WithoutTrailing -match '^[A-Za-z]:$') { "$WithoutTrailing\" } else { $WithoutTrailing }
        return ([System.IO.Path]::GetFullPath($inputPath)).TrimEnd('\', '/')
    }
    $fsCwd = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
    if ($TrimmedPath -match '^[\\/]') {
        $driveRoot = [System.IO.Path]::GetPathRoot($fsCwd)
        $rel = $WithoutTrailing.TrimStart('\', '/')
        return ([System.IO.Path]::GetFullPath((Join-Path -Path $driveRoot -ChildPath $rel))).TrimEnd('\', '/')
    }
    return ([System.IO.Path]::GetFullPath((Join-Path -Path $fsCwd -ChildPath $WithoutTrailing))).TrimEnd('\', '/')
}

function ConvertTo-DokanNormalizedDirectoryPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$TrimmedPath
    )

    $withoutTrailing = $TrimmedPath.TrimEnd('\', '/')
    if ($env:OS -eq 'Windows_NT') {
        return ConvertTo-DokanWindowsDirectoryPath -TrimmedPath $TrimmedPath -WithoutTrailing $withoutTrailing
    }

    if ($TrimmedPath -match '^[\\/]{2}') {
        $slashNorm = $withoutTrailing.Replace('/', '\')
        return ('\\' + ($slashNorm.Substring(2) -replace '\\{2,}', '\')).TrimEnd('\')
    }
    if ($TrimmedPath -match '^[A-Za-z]:[\\/]') {
        $slashNorm = $withoutTrailing.Replace('/', '\')
        return ($slashNorm.Substring(0, 2) + ($slashNorm.Substring(2) -replace '\\{2,}', '\')).TrimEnd('\')
    }

    $fsCwd = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
    $joined = if ($withoutTrailing.StartsWith('/')) { $withoutTrailing } else { Join-Path -Path $fsCwd -ChildPath $withoutTrailing }
    return ([System.IO.Path]::GetFullPath($joined)).TrimEnd('\', '/')
}

function Resolve-DokanNonRootDirectoryPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [AllowEmptyString()]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$ParameterName
    )

    $trimmed = Assert-DokanRawDirectoryPath -Path $Path -ParameterName $ParameterName
    $normalized = ConvertTo-DokanNormalizedDirectoryPath -TrimmedPath $trimmed

    if ([string]::IsNullOrWhiteSpace($normalized) -or
        $normalized -match '^[A-Za-z]:$' -or
        $normalized -match '^[\\/]{2}[^\\/]+[\\/][^\\/]+$' -or
        $normalized -match '^[\\/]{2}[^\\/]+$') {
        throw "-$ParameterName ('$Path') must be a subdirectory path, not a drive, filesystem, or UNC share root."
    }
    if ($normalized -match '(?i)^[\\/]{2}[^\\/]+[\\/]([A-Za-z]\$|ADMIN\$|IPC\$)([\\/]|$)') {
        throw "-$ParameterName ('$Path') must not target a UNC administrative share."
    }
    if (Test-DokanProtectedDirectoryPath -NormalizedPath $normalized) {
        throw "-$ParameterName ('$Path') targets a protected system or user directory."
    }
    return $normalized
}

function Assert-DokanDistinctDirectoryPaths {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [hashtable[]]$Entries
    )

    for ($i = 0; $i -lt $Entries.Count; $i++) {
        $pathA = ConvertTo-DokanComparableWinPath -Path $Entries[$i].Path
        for ($j = $i + 1; $j -lt $Entries.Count; $j++) {
            $pathB = ConvertTo-DokanComparableWinPath -Path $Entries[$j].Path
            if ((Test-DokanPathEqualsOrUnder -Path $pathA -BasePath $pathB -AllowDescendants) -or
                (Test-DokanPathEqualsOrUnder -Path $pathB -BasePath $pathA -AllowDescendants)) {
                throw "-$($Entries[$i].Name) ('$($Entries[$i].Path)') and -$($Entries[$j].Name) ('$($Entries[$j].Path)') must not overlap."
            }
        }
    }
}

function Assert-DokanDirectoryNotReparsePoint {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $item = $null
    try {
        $item = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    } catch [System.Management.Automation.ItemNotFoundException] {
        return
    }
    if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Refusing to operate on reparse point (junction/symlink): '$Path'."
    }
    if (-not $item.PSIsContainer) {
        throw "Expected a directory at '$Path', found a file."
    }
}

function Assert-DokanDirectoryEmptyOrMissing {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$ParameterName
    )

    Assert-DokanDirectoryNotReparsePoint -Path $Path
    if (-not (Test-Path -LiteralPath $Path -PathType Container)) {
        return
    }
    $firstChild = Get-ChildItem -LiteralPath $Path -Force | Select-Object -First 1
    if ($null -ne $firstChild) {
        throw "-$ParameterName ('$Path') must be an empty directory. Clear it manually or specify a different empty path."
    }
}

function Initialize-DokanOwnedScratchDirectory {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$ParameterName,
        [string]$MarkerFileName = '.dokan_test_scratch'
    )

    Assert-DokanDirectoryNotReparsePoint -Path $Path
    $markerPath = Join-Path -Path $Path -ChildPath $MarkerFileName
    if (Test-Path -LiteralPath $Path -PathType Container) {
        $firstChild = Get-ChildItem -LiteralPath $Path -Force | Select-Object -First 1
        if ($null -ne $firstChild -and -not (Test-Path -LiteralPath $markerPath -PathType Leaf)) {
            throw "-$ParameterName ('$Path') is not empty and does not contain a '$MarkerFileName' marker. Refusing to wipe an unrecognized directory; clear it manually or pass an empty directory."
        }
    } else {
        New-Item -ItemType Directory -Force -Path $Path | Out-Null
    }
    if (-not (Test-Path -LiteralPath $markerPath -PathType Leaf)) {
        [System.IO.File]::WriteAllText($markerPath, "Managed by Dokan sample test harness.`n", [System.Text.Encoding]::ASCII)
    }
}

function Grant-DokanAdminDirectoryAccess {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    Assert-DokanDirectoryNotReparsePoint -Path $Path
    if ($env:OS -ne 'Windows_NT') {
        return
    }
    # Reclaim ownership for BUILTIN\Administrators (locale-independent /A) and
    # grant Administrators (*S-1-5-32-544) Full Control (/L avoids traversing a
    # reparse point) if a prior aborted run left a restricted DACL.
    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & takeown.exe /F $Path /A 2>$null | Out-Null
        & icacls.exe $Path /grant '*S-1-5-32-544:F' /L /Q 2>$null | Out-Null
        $global:LASTEXITCODE = 0
    } finally {
        $ErrorActionPreference = $prevPref
    }
}

function Remove-DokanFileSystemEntryNoFollow {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [Parameter(Mandatory = $true)]
        [System.IO.FileSystemInfo]$Entry
    )

    if (-not $PSCmdlet.ShouldProcess($Entry.FullName, 'Remove filesystem entry')) {
        return
    }
    $isReparse = ($Entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0
    if (-not $isReparse -and (($Entry.Attributes -band [System.IO.FileAttributes]::ReadOnly) -ne 0)) {
        try {
            $Entry.Attributes = $Entry.Attributes -band (-bnot [System.IO.FileAttributes]::ReadOnly)
        } catch {
            Write-Verbose "Ignoring attribute reset error on '$($Entry.FullName)': $($_.Exception.Message)"
        }
    }
    if ($Entry -is [System.IO.DirectoryInfo]) {
        [System.IO.Directory]::Delete($Entry.FullName, $false)
    } else {
        [System.IO.File]::Delete($Entry.FullName)
    }
}

function Remove-DokanTreeNoFollow {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    Assert-DokanDirectoryNotReparsePoint -Path $Path
    if (-not (Test-Path -LiteralPath $Path)) {
        return
    }
    if (-not $PSCmdlet.ShouldProcess($Path, 'Remove directory tree without following reparse points')) {
        return
    }

    try {
        $rootDir = [System.IO.DirectoryInfo]::new($Path)
        foreach ($child in $rootDir.EnumerateFileSystemInfos()) {
            $isReparse = ($child.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0
            if (($child -is [System.IO.DirectoryInfo]) -and -not $isReparse) {
                Remove-DokanTreeNoFollow -Path $child.FullName
            } else {
                Remove-DokanFileSystemEntryNoFollow -Entry $child
            }
        }
        Remove-DokanFileSystemEntryNoFollow -Entry $rootDir
    } catch [System.UnauthorizedAccessException], [System.IO.IOException] {
        throw "Failed to remove '$Path' without dokan_fstest.exe ($($_.Exception.Message)). Build dokan_fstest.exe via scripts\build_fstest.ps1 or remove '$Path' manually."
    }
}

function Reset-DokanCleanDirectory {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [AllowEmptyString()]
        [string]$FsTestExe = ''
    )

    $safePath = Resolve-DokanNonRootDirectoryPath -Path $Path -ParameterName 'Path'
    Assert-DokanDirectoryNotReparsePoint -Path $safePath
    if (-not $PSCmdlet.ShouldProcess($safePath, 'Reset clean directory')) {
        return
    }

    if (-not [string]::IsNullOrWhiteSpace($FsTestExe)) {
        $prevPref = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $cleanupOutput = @()
        try {
            $global:LASTEXITCODE = 0
            # dokan_fstest --cleanup-dir safely removes nested D:P / non-admin-owned
            # subtrees, >MAX_PATH trees, and reparse points without following links.
            $cleanupOutput = @(& $FsTestExe "--cleanup-dir=$safePath" 2>&1)
            $cleanupExit = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevPref
        }
        if ($cleanupExit -ne 0) {
            $cleanupText = ($cleanupOutput | ForEach-Object { $_.ToString() }) -join "`n"
            $isRootOpenAccessDenied = $cleanupText -match 'Failed to open cleanup target .*: ERROR_ACCESS_DENIED\b'
            if (($cleanupText -match 'Refused unsafe --cleanup-dir target') -and -not $isRootOpenAccessDenied) {
                throw "dokan_fstest refused unsafe cleanup target '$safePath': $cleanupText"
            }
            Grant-DokanAdminDirectoryAccess -Path $safePath
            Invoke-DokanExternal { & $FsTestExe "--cleanup-dir=$safePath" } | Out-Null
        }
    } elseif (Test-Path -LiteralPath $safePath) {
        Remove-DokanTreeNoFollow -Path $safePath
    }
    New-Item -ItemType Directory -Force -Path $safePath | Out-Null
}

function Resolve-DokanSingleExecutablePath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [string]$ParameterName
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Executable specified in -$ParameterName was not found at '$Path'."
    }
    $pathInfo = Resolve-Path -LiteralPath $Path -ErrorAction Stop
    if ($pathInfo.Provider.Name -ne 'FileSystem') {
        throw "Executable specified in -$ParameterName must be a filesystem path: '$Path'."
    }
    return $pathInfo.ProviderPath
}

function Resolve-DokanTestExecutables {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$ParameterName,
        [Parameter(Mandatory = $true)]
        [AllowEmptyCollection()]
        [string[]]$ExplicitPaths,
        [Parameter(Mandatory = $true)]
        [bool]$WasExplicitlyBound,
        [Parameter(Mandatory = $true)]
        [string[]]$DefaultCandidates
    )

    if ($WasExplicitlyBound) {
        $candidates = @($ExplicitPaths | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
        if ($candidates.Count -eq 0) {
            throw "At least one executable path must be provided for -$ParameterName."
        }
        $resolved = @($candidates | ForEach-Object {
            Resolve-DokanSingleExecutablePath -Path $_ -ParameterName $ParameterName
        })
        return , [string[]]$resolved
    }

    $detected = @($DefaultCandidates |
        Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } |
        ForEach-Object { Resolve-DokanSingleExecutablePath -Path $_ -ParameterName $ParameterName })
    if ($detected.Count -eq 0) {
        $searched = $DefaultCandidates -join ', '
        throw "No sample executable found for -$ParameterName. Searched: $searched. Build the solution or pass -$ParameterName explicitly."
    }
    return , [string[]]$detected
}

function Select-DokanTestConfigs {
    [CmdletBinding()]
    [OutputType([hashtable[]])]
    param(
        [Parameter(Mandatory = $true)]
        [hashtable[]]$Configs,
        [AllowEmptyCollection()]
        [string[]]$ConfigNames = @()
    )

    if ($ConfigNames.Count -eq 0) {
        return , [hashtable[]]$Configs
    }
    $validNames = @($Configs | ForEach-Object { $_.Item('Name') })
    $unknownNames = @($ConfigNames | Where-Object { $validNames -notcontains $_ })
    if ($unknownNames.Count -gt 0) {
        throw "Unknown config name(s): $($unknownNames -join ', '). Valid names: $($validNames -join ', ')"
    }
    return , [hashtable[]]@($Configs | Where-Object { $ConfigNames -contains $_.Item('Name') })
}

function Resolve-DokanFsTestPaths {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,
        [Parameter(Mandatory = $true)]
        [string]$BaselineFileName,
        [AllowEmptyString()]
        [string]$FsTestExe = '',
        [AllowEmptyString()]
        [string]$BaselinesDir = ''
    )

    if ([string]::IsNullOrWhiteSpace($FsTestExe)) {
        $FsTestExe = Find-DokanFsTestExe -RepoRoot $RepoRoot
        if ([string]::IsNullOrWhiteSpace($FsTestExe)) {
            if ($env:CI) {
                throw 'dokan_fstest.exe not found in CI; pass -FsTestExe (or stage it at tests\fstest\ci-bin\dokan_fstest.exe)'
            }
            Write-Information -MessageData 'Building dokan_fstest.exe via scripts\build_fstest.ps1...' -InformationAction Continue
            $buildScript = Join-Path -Path $RepoRoot -ChildPath 'scripts\build_fstest.ps1'
            Push-Location -LiteralPath $RepoRoot
            try {
                Invoke-DokanExternal { & $buildScript -Configuration Release } | Out-Host
            } finally {
                Pop-Location
            }
            $FsTestExe = Join-Path -Path $RepoRoot -ChildPath 'tests\fstest\build\bin\Release\dokan_fstest.exe'
        }
    }
    if (-not (Test-Path -LiteralPath $FsTestExe -PathType Leaf)) {
        throw "dokan_fstest.exe not found at $FsTestExe"
    }

    if ([string]::IsNullOrWhiteSpace($BaselinesDir)) {
        $exeDir = Split-Path -Path $FsTestExe -Parent
        $adjacentBaselines = if ($exeDir) { Join-Path -Path $exeDir -ChildPath 'baselines' } else { '' }
        if ($adjacentBaselines -and (Test-Path -LiteralPath $adjacentBaselines -PathType Container)) {
            $BaselinesDir = $adjacentBaselines
        } else {
            $BaselinesDir = Join-Path -Path $RepoRoot -ChildPath 'tests\fstest\baselines'
        }
    }

    $baselineFile = Join-Path -Path $BaselinesDir -ChildPath $BaselineFileName
    if (-not (Test-Path -LiteralPath $baselineFile -PathType Leaf)) {
        throw "Baseline manifest not found at $baselineFile"
    }

    return @{
        FsTestExe    = $FsTestExe
        BaselinesDir = $BaselinesDir
        BaselineFile = $baselineFile
    }
}

function Resolve-DokanIfsTestPaths {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,
        [Parameter(Mandatory = $true)]
        [string]$BaselineFileName,
        [AllowEmptyString()]
        [string]$IfsTestBaselinesDir = '',
        [ValidateSet('fail', 'warn')]
        [string]$XpassPolicy = 'fail',
        [ValidateSet('', 'fail', 'warn')]
        [string]$IfsTestXpassPolicy = ''
    )

    $runIfstestScript = [System.IO.Path]::Combine($RepoRoot, 'scripts', 'run_ifstest.ps1')
    if (-not (Test-Path -LiteralPath $runIfstestScript -PathType Leaf)) {
        throw "IFSTest runner script not found at $runIfstestScript"
    }
    if ([string]::IsNullOrWhiteSpace($IfsTestBaselinesDir)) {
        $IfsTestBaselinesDir = [System.IO.Path]::Combine($RepoRoot, 'tests', 'ifstest', 'baselines')
    }
    $baselineFile = Join-Path -Path $IfsTestBaselinesDir -ChildPath $BaselineFileName
    if (-not (Test-Path -LiteralPath $baselineFile -PathType Leaf)) {
        throw "IFSTest baseline manifest not found at $baselineFile"
    }
    $effectiveXpassPolicy = if ([string]::IsNullOrWhiteSpace($IfsTestXpassPolicy)) {
        $XpassPolicy
    } else {
        $IfsTestXpassPolicy
    }

    return @{
        RunIfsTestScript     = $runIfstestScript
        BaselinesDir         = $IfsTestBaselinesDir
        BaselineFile         = $baselineFile
        EffectiveXpassPolicy = $effectiveXpassPolicy
    }
}

function Write-DokanSkippedIfsTestScorecard {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$BaselineFile,
        [Parameter(Mandatory = $true)][string]$TargetName,
        [Parameter(Mandatory = $true)][string]$ArchTag,
        [Parameter(Mandatory = $true)][string]$Destination,
        [Parameter(Mandatory = $true)][string]$XpassPolicy,
        [Parameter(Mandatory = $true)][string]$FailurePolicy,
        [Parameter(Mandatory = $true)][string]$SkipReason
    )

    if (-not (Get-Command -Name 'Write-IfsTestSkippedScorecardJson' -ErrorAction SilentlyContinue)) {
        $baselineLib = Join-Path -Path $PSScriptRoot -ChildPath 'ifstest_baseline.ps1'
        if (-not [System.IO.File]::Exists($baselineLib)) {
            throw "Required IFSTest baseline module not found at: $baselineLib"
        }
        . $baselineLib
    }
    $osVerObj = [System.Environment]::OSVersion.Version
    $skipArgs = @{
        Path          = $Path
        BaselinePath  = $BaselineFile
        Target        = $TargetName
        Arch          = $ArchTag
        RootPath      = $Destination
        SkipReason    = $SkipReason
        XpassPolicy   = $XpassPolicy
        FailurePolicy = $FailurePolicy
        OsVersion     = "$($osVerObj.Major).$($osVerObj.Minor).$($osVerObj.Build)"
        OsBuild       = [uint32]$osVerObj.Build
    }
    Write-IfsTestSkippedScorecardJson @skipArgs
}

function Invoke-DokanIfsTest {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RunIfsTestScript,
        [Parameter(Mandatory = $true)]
        [string]$BaselineFile,
        [Parameter(Mandatory = $true)]
        [string]$TargetName,
        [Parameter(Mandatory = $true)]
        [string]$ArchTag,
        [Parameter(Mandatory = $true)]
        [string]$Destination,
        [Parameter(Mandatory = $true)]
        [string]$ConfigName,
        [Parameter(Mandatory = $true)]
        [string]$SamplePrefix,
        [Parameter(Mandatory = $true)]
        [string[]]$IfsTestParameters,
        [AllowEmptyString()]
        [string]$ResultsDir = '',
        [ValidateSet('fail', 'warn')]
        [string]$XpassPolicy = 'fail',
        [ValidateSet('enforce', 'warn')]
        [string]$FailurePolicy = 'enforce'
    )

    if ($Destination -notmatch '[a-zA-Z]:') {
        $skipReason = 'HLK IFSTest does not support UNC paths'
        Write-Output 'Skipping IFSTest, because it cannot be run against UNC-Paths'
        if (-not [string]::IsNullOrWhiteSpace($ResultsDir)) {
            $skipParams = @{
                Path          = (Join-Path -Path $ResultsDir -ChildPath "ifstest_${SamplePrefix}_${ArchTag}_${ConfigName}.json")
                BaselineFile  = $BaselineFile
                TargetName    = $TargetName
                ArchTag       = $ArchTag
                Destination   = $Destination
                XpassPolicy   = $XpassPolicy
                FailurePolicy = $FailurePolicy
                SkipReason    = $skipReason
            }
            Write-DokanSkippedIfsTestScorecard @skipParams
        }
        return
    }

    $ifsTestCallArgs = @(
        '-Baseline', $BaselineFile,
        '-BaselineTarget', $TargetName,
        '-Arch', $ArchTag,
        '-XpassPolicy', $XpassPolicy,
        '-FailurePolicy', $FailurePolicy
    )
    if (-not [string]::IsNullOrWhiteSpace($ResultsDir)) {
        New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null
        $ifsTestCallArgs += '-JsonOut'
        $ifsTestCallArgs += (Join-Path -Path $ResultsDir -ChildPath "ifstest_${SamplePrefix}_${ArchTag}_${ConfigName}.json")
    }
    $ifsTestExeArgs = @($IfsTestParameters) + @("$Destination\")
    Write-Output "Start IFSTest ($TargetName / $ArchTag)"
    Invoke-DokanExternal { & $RunIfsTestScript @ifsTestCallArgs -IfsTestArgs $ifsTestExeArgs }
    Write-Output 'IFSTest finished'
}

function Resolve-DokanCtlExecutable {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot
    )

    $candidates = @()
    if ($env:DokanLibrary3) {
        $candidates += (Join-Path -Path $env:DokanLibrary3 -ChildPath 'dokanctl.exe')
    }
    $candidates += @(
        (Join-Path -Path $RepoRoot -ChildPath 'x64\Release\dokanctl.exe'),
        (Join-Path -Path $RepoRoot -ChildPath 'x64\Debug\dokanctl.exe'),
        (Join-Path -Path $RepoRoot -ChildPath 'Win32\Release\dokanctl.exe'),
        (Join-Path -Path $RepoRoot -ChildPath 'Win32\Debug\dokanctl.exe')
    )
    $found = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if ($null -eq $found) {
        Write-Warning "dokanctl.exe not found (searched: $($candidates -join ', ')); falling back to direct termination."
        return ''
    }
    return [string]$found
}

function Invoke-DokanGracefulUnmount {
    [CmdletBinding()]
    [OutputType([bool])]
    param(
        [Parameter(Mandatory = $true)]
        [System.Diagnostics.Process]$Process,
        [Parameter(Mandatory = $true)]
        [string]$Destination,
        [Parameter(Mandatory = $true)]
        [string]$DokanDriveLetter,
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot
    )

    $dokanCtl = Resolve-DokanCtlExecutable -RepoRoot $RepoRoot
    $unmounted = $false
    if (-not [string]::IsNullOrEmpty($dokanCtl)) {
        $unmountTarget = if ($Destination -like '\\*') { "$($DokanDriveLetter):" } else { $Destination.TrimEnd('\', '/') }
        $ctlProc = Start-Process -FilePath $dokanCtl -ArgumentList "/u `"$unmountTarget`"" -WindowStyle Hidden -PassThru
        if ($ctlProc) {
            try {
                $null = $ctlProc.Handle
                if (-not $ctlProc.WaitForExit(10000)) {
                    Stop-Process -Id $ctlProc.Id -Force -ErrorAction SilentlyContinue
                }
            } finally {
                $ctlProc.Dispose()
            }
        }
        $unmounted = $Process.WaitForExit(10000)
    }

    if (-not $unmounted -and -not $Process.HasExited -and $Process.CloseMainWindow()) {
        $unmounted = $Process.WaitForExit(4000)
    }
    return ($unmounted -or $Process.HasExited)
}

function Get-DokanProcessExitError {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [System.Diagnostics.Process]$Process,
        [Parameter(Mandatory = $true)]
        [string]$Destination,
        [Parameter(Mandatory = $true)]
        [string]$PhaseDescription
    )

    $Process.WaitForExit()
    $exitCode = $Process.ExitCode
    if ($null -eq $exitCode) {
        return "Mount process PID $($Process.Id) ($Destination) $PhaseDescription with unavailable exit code (process handle was not cached before exit)."
    }
    if ($exitCode -ne 0) {
        return "Mount process PID $($Process.Id) ($Destination) $PhaseDescription with non-zero exit code $exitCode."
    }
    return ''
}

function Stop-DokanMountProcess {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [AllowNull()]
        [System.Diagnostics.Process]$Process,
        [Parameter(Mandatory = $true)]
        [string]$Destination,
        [Parameter(Mandatory = $true)]
        [string]$DokanDriveLetter,
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,
        [switch]$SuppressFailure
    )

    if (-not $Process) {
        return
    }
    if (-not $PSCmdlet.ShouldProcess("PID $($Process.Id) ($Destination)", 'Stop Dokan mount process')) {
        return
    }

    $teardownError = ''
    if ($Process.HasExited) {
        $teardownError = Get-DokanProcessExitError -Process $Process -Destination $Destination -PhaseDescription 'already exited before unmount'
    } else {
        $unmountArgs = @{
            Process          = $Process
            Destination      = $Destination
            DokanDriveLetter = $DokanDriveLetter
            RepoRoot         = $RepoRoot
        }
        $unmounted = Invoke-DokanGracefulUnmount @unmountArgs
        if (-not $unmounted -and -not $Process.HasExited) {
            Write-Warning "Force-stopping mount process $($Process.Id) after unmount timeout."
            Stop-Process -Id $Process.Id -Force -ErrorAction SilentlyContinue
            $Process.WaitForExit(5000) | Out-Null
            $teardownError = "Mount process PID $($Process.Id) ($Destination) timed out during unmount and required force-termination."
        } else {
            $teardownError = Get-DokanProcessExitError -Process $Process -Destination $Destination -PhaseDescription 'exited during unmount'
        }
    }

    if ([string]::IsNullOrEmpty($teardownError)) {
        return
    }
    if ($SuppressFailure) {
        Write-Warning $teardownError
    } else {
        throw $teardownError
    }
}

function Add-DokanDefenderExclusion {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    if (-not (Get-Command -Name Add-MpPreference -ErrorAction SilentlyContinue)) {
        return
    }
    try {
        Add-MpPreference -ExclusionPath $Path -ErrorAction Stop
    } catch {
        Write-Warning "Windows Defender exclusion skipped for ${Path}: $($_.Exception.Message)"
    }
}

function Invoke-DokanFsTestVhdxVolumeRoot {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$FsTestExe,
        [Parameter(Mandatory = $true)]
        [string]$JsonOut,
        [AllowEmptyString()]
        [string]$TempDir = ''
    )

    # Volume-root-only tests skip under a subdirectory root, so run them against
    # the root of a throwaway NTFS VHDX: 11 MountRoot*, DotDotTraversalClamps-
    # AtVolumeRoot, 3 CrossVolumeMove* (temp dir lives on another volume),
    # FileFsLabelInfoRejectsNonVolumeHandles,
    # FileFsLabelInfoValidationAndRoundTrip,
    # FileFsLabelInfoOddLengthAndEmbeddedNul, and
    # VerbatimTripleLeadingBackslashRejected.
    $gtestFilter = '*MountRoot*:*DotDotTraversalClampsAtVolumeRoot*:*CrossVolumeMove*:InfoQueriesTest.FileFsLabelInfoRejectsNonVolumeHandles:InfoQueriesTest.FileFsLabelInfoValidationAndRoundTrip:InfoQueriesTest.FileFsLabelInfoOddLengthAndEmbeddedNul:NamingPathsTest.VerbatimTripleLeadingBackslashRejected'
    $minPassed = 19

    if ([string]::IsNullOrWhiteSpace($TempDir)) {
        $TempDir = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [System.IO.Path]::GetTempPath() }
    }
    $usedLetters = @([System.IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name.Substring(0, 1).ToUpperInvariant() })
    $letter = @('V', 'W', 'X', 'Y', 'Z', 'T', 'U') |
        Where-Object { $usedLetters -notcontains $_ } |
        Select-Object -First 1
    if (-not $letter) {
        throw 'No free drive letter available for the volume-root VHDX.'
    }
    $volRoot = "${letter}:\"

    $vhdxPath = Join-Path -Path $TempDir -ChildPath 'fstest_root.vhdx'
    $createScript = Join-Path -Path $TempDir -ChildPath 'fstest_vhdx_create.txt'
    $detachScript = Join-Path -Path $TempDir -ChildPath 'fstest_vhdx_detach.txt'
    if (Test-Path -LiteralPath $vhdxPath) {
        Remove-Item -LiteralPath $vhdxPath -Force
    }
    @(
        "create vdisk file=`"$vhdxPath`" maximum=256 type=expandable",
        "select vdisk file=`"$vhdxPath`"",
        'attach vdisk',
        'create partition primary',
        'format fs=ntfs quick label=FSTESTROOT',
        "assign letter=$letter"
    ) | Set-Content -LiteralPath $createScript -Encoding ASCII
    @(
        "select vdisk file=`"$vhdxPath`"",
        'detach vdisk'
    ) | Set-Content -LiteralPath $detachScript -Encoding ASCII

    try {
        Invoke-DokanExternal { & diskpart.exe /s $createScript } | Out-Host

        # Mount manager letter assignment can lag diskpart's return.
        $deadline = (Get-Date).AddSeconds(5)
        while (-not [System.IO.Directory]::Exists($volRoot) -and (Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 250
        }
        if (-not [System.IO.Directory]::Exists($volRoot)) {
            throw "VHDX volume $volRoot is not accessible after diskpart."
        }
        Add-DokanDefenderExclusion -Path $volRoot

        & $FsTestExe "--root=$volRoot" '--strict' "--gtest_filter=$gtestFilter" "--json-out=$JsonOut" | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "dokan_fstest --strict (volume root $volRoot) failed with exit code $LASTEXITCODE"
        }

        # Guard against a mis-detected volume root silently skipping every
        # volume-root test while the run still exits 0.
        $card = Get-Content -LiteralPath $JsonOut -Raw | ConvertFrom-Json
        if (-not $card.capabilities.is_volume_root -or $card.summary.skip -ne 0 -or $card.summary.pass -lt $minPassed) {
            throw "Volume-root VHDX run did not exercise volume-root tests (is_volume_root=$($card.capabilities.is_volume_root), pass=$($card.summary.pass), skip=$($card.summary.skip); expected is_volume_root=True, pass>=$minPassed, skip=0)"
        }
    } finally {
        if (Test-Path -LiteralPath $vhdxPath) {
            & diskpart.exe /s $detachScript | Out-Host
            if ($LASTEXITCODE -ne 0) {
                Write-Warning "diskpart VHDX detach failed with exit code $LASTEXITCODE"
            }
            # A best-effort detach failure must not fail the caller's step.
            $global:LASTEXITCODE = 0
            Remove-Item -LiteralPath $vhdxPath -Force -ErrorAction SilentlyContinue
        }
        Remove-Item -LiteralPath $createScript, $detachScript -Force -ErrorAction SilentlyContinue
    }
}
