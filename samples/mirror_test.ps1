<#
.SYNOPSIS
    Runs FSX, Dokan FsTest, and HLK IFSTest suites against dokan_mirror mount modes.

.DESCRIPTION
    Mounts one or more mirror.exe binaries across selected Dokan mount
    configurations (drive letter, directory junction, IPC batching, removable,
    mount manager, UNC network) and executes FSX, dokan_fstest, and HLK IFSTest.

    For local developer runs on machines without Windows HLK installed, pass
    -SkipIfsTest (and optionally -SkipFsx or -ConfigNames) to run only the
    suites and mount modes you need. Defaults remain unchanged for CI.

.PARAMETER Mirrors
    One or more mirror.exe paths to test. When omitted, auto-detects built
    x64\Release\mirror.exe and/or Win32\Release\mirror.exe under the repo root.

.PARAMETER ConfigNames
    Optional subset of mount configs to run (drive, dirJunction, driveIpcBatch,
    driveRemovable, driveMntMgr, driveRemovableMntMgr, netUnc). Defaults to all
    configs.

.PARAMETER DriveLetter
    Unused drive letter to mount drive-letter and UNC configs on (default: M).

.PARAMETER TempRoot
    Scratch parent directory for backing mirror folders (default: C:\FSTMP).
    Each <TempRoot>\<index>\<config> backing directory is deleted and recreated
    before every test run.

.PARAMETER SecondaryTempRoot
    Scratch directory passed to IFSTest /r (default: C:\FSTMP2). Only used when
    IFSTest is enabled; must be empty or contain a .dokan_test_scratch marker
    and is wiped before every config run.

.PARAMETER MountJunctionPath
    Empty directory used for the dirJunction mount mode (default: C:\DokanMount).
    Must be empty or not yet exist; never wiped if pre-populated.

.PARAMETER IfsTestCredential
    Optional PSCredential for the IFSTest logon account. When omitted, uses the
    default CI VM account.

.PARAMETER SkipFsx
    Skip building and running FSX.

.PARAMETER SkipFsTest
    Skip building and running dokan_fstest.

.PARAMETER SkipIfsTest
    Skip HLK IFSTest (useful on developer machines without Windows HLK).

.EXAMPLE
    .\samples\mirror_test.ps1 -SkipIfsTest -ConfigNames @('drive')
    Runs FSX and dokan_fstest against auto-detected Release mirror.exe builds
    on drive M: without requiring HLK ifstest.exe.

.EXAMPLE
    .\samples\mirror_test.ps1 -Mirrors @('.\x64\Debug\mirror.exe') -DriveLetter N -SkipFsx -SkipIfsTest
    Runs only dokan_fstest against a Debug x64 mirror build mounted on N:.

.EXAMPLE
    .\samples\mirror_test.ps1 -IfsTestCredential (Get-Credential) -ConfigNames @('drive')
    Prompts for an IFSTest account credential instead of using the default CI VM account.
#>
param(
    [Parameter(Mandatory = $false)][string[]] $Mirrors = @(),
    [Parameter(Mandatory = $false)][string[]] $ConfigNames = @(),
    [Parameter(Mandatory = $false)][string] $FsTestExe = "",
    [Parameter(Mandatory = $false)][string] $BaselinesDir = "",
    [Parameter(Mandatory = $false)][string] $ResultsDir = "",
    [Parameter(Mandatory = $false)][ValidateSet("fail", "warn")][string] $XpassPolicy = "fail",
    [Parameter(Mandatory = $false)][string] $IfsTestBaselinesDir = "",
    [Parameter(Mandatory = $false)][ValidateSet("", "fail", "warn")][string] $IfsTestXpassPolicy = "",
    [Parameter(Mandatory = $false)][ValidateSet("enforce", "warn")][string] $IfsTestFailurePolicy = "enforce",
    [Parameter(Mandatory = $false)][string] $DriveLetter = "M",
    [Parameter(Mandatory = $false)][string] $TempRoot = "C:\FSTMP",
    [Parameter(Mandatory = $false)][string] $SecondaryTempRoot = "C:\FSTMP2",
    [Parameter(Mandatory = $false)][string] $MountJunctionPath = "C:\DokanMount",
    [Parameter(Mandatory = $false)][PSCredential] $IfsTestCredential = $null,
    [Parameter(Mandatory = $false)][switch] $SkipFsx,
    [Parameter(Mandatory = $false)][switch] $SkipFsTest,
    [Parameter(Mandatory = $false)][switch] $SkipIfsTest
)

$ErrorActionPreference = 'Stop'

if ($SkipFsx -and $SkipFsTest -and $SkipIfsTest) {
    throw 'At least one test suite must remain enabled (cannot combine -SkipFsx, -SkipFsTest, and -SkipIfsTest).'
}

$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path -Path $repoRoot -ChildPath 'scripts\fstest_common.ps1')

$Mirrors = Resolve-DokanTestExecutables `
    -ParameterName 'Mirrors' `
    -ExplicitPaths $Mirrors `
    -WasExplicitlyBound ($PSBoundParameters.ContainsKey('Mirrors')) `
    -DefaultCandidates @(
        (Join-Path -Path $repoRoot -ChildPath 'x64\Release\mirror.exe'),
        (Join-Path -Path $repoRoot -ChildPath 'Win32\Release\mirror.exe')
    )

$fsTestPath = Resolve-DokanNonRootDirectoryPath -Path $TempRoot -ParameterName 'TempRoot'
$fsTestPath2 = Resolve-DokanNonRootDirectoryPath -Path $SecondaryTempRoot -ParameterName 'SecondaryTempRoot'
$junctionPath = Resolve-DokanNonRootDirectoryPath -Path $MountJunctionPath -ParameterName 'MountJunctionPath'

# Default CI VM IFSTest logon account; pass -IfsTestCredential on local dev
# machines to supply a custom account without putting a password on the CLI.
$ifstest_user = "dokan_ifstest"
$ifstest_pass = "D0kan_1fstest"
if ($null -ne $IfsTestCredential -and $IfsTestCredential -ne [PSCredential]::Empty) {
    $ifstest_user = $IfsTestCredential.UserName
    $ifstest_pass = $IfsTestCredential.GetNetworkCredential().Password
}

$DokanDriverLetter = Resolve-DokanDriveLetter -DriveLetter $DriveLetter
$Configs = @(
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /p";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "drive";
		"Target" = "mirror_drive";
	},
	@{
		"MirrorArguments" = "/l `"$junctionPath`" /p";
		"Destination" = $junctionPath;
		"Name" = "dirJunction";
		"Target" = "mirror_junction";
	},
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /g /p";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "driveIpcBatch";
		"Target" = "mirror_ipc_batch";
	},
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /m /p";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "driveRemovable";
		"Target" = "mirror_removable";
	},
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /o /p";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "driveMntMgr";
		"Target" = "mirror_mntmgr";
	},
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /o /m /p";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "driveRemovableMntMgr";
		"Target" = "mirror_removable_mntmgr";
	},
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /n \myfs\dokan /p";
		"Destination" = "\\myfs\dokan";
		"Name" = "netUnc";
		"Target" = "mirror_unc";
	}
)

$ifstestParameters = @(
	"-t", "AVChangeLogTest"                # reason: Part of ChangeJournal
	"-t", "MountedDirtyTest"               # reason: Need a reboot to see the result
	"-t", "SetCompressionTest"             # reason: Compression is not enable on Mirror
	"-t", "FileOpenByIDTest"               # reason: FILE_OPEN_BY_FILE_ID not supported
	"-t", "CaseSensitiveTest"              # reason: NTFS and CreateFile is not case sensitive by default
	"-t", "ShortFileNameTest"              # reason: shortname not supported by Mirror
	"-t", "TunnelingTest"                  # reason: shortname not supported by Mirror
	"-t", "CompressionInformationTest"     # reason: compression not supported
	"-t", "LinkInformationTest"            # reason: file link not supported
	"-t", "AlternateNameInformationTest"   # reason: alternate name not supported
	"-t", "HardLinkInformationTest"        # reason: hard link not supported
	"-t", "EaInformationTest"              # reason: extended file attributes not supported
	"-t", "CreatePagingFileTest"           # reason: Paging files are not supported
	#Disable not supported features
	"-g", "ChangeJournal"
	"-g", "Virus"
	"-g", "DefragEnhancements"
	"-g", "Quotas"
	"-g", "Encryption"
	"-g", "ObjectId"
	"-g", "MountPoints"
	"-g", "ReparsePoints"
	"-g", "SparseFiles"
	"-g", "EaInformation"
	"-g", "FileSystemControlGeneral"       # reason: Retrieval Pointers fsctl not supported
	"/v",                                  # verbose output
	"/d", "\Device\Dokan_3"                # Dokan device named need for FileSystemDeviceOpenTest
	"/r", "$fsTestPath2"                   # SimpleRenameInformationTest need an extra volum
	"/u", $ifstest_user,
	"/U", $ifstest_pass
)

$activeConfigs = Select-DokanTestConfigs -Configs $Configs -ConfigNames $ConfigNames

$pathCheckEntries = @(@{ Name = 'TempRoot'; Path = $fsTestPath })
if (-not $SkipIfsTest) {
	$pathCheckEntries += @{ Name = 'SecondaryTempRoot'; Path = $fsTestPath2 }
}
$usesJunctionConfig = @($activeConfigs | Where-Object { $_.Item('Name') -eq 'dirJunction' }).Count -gt 0
if ($usesJunctionConfig) {
	$pathCheckEntries += @{ Name = 'MountJunctionPath'; Path = $junctionPath }
}
Assert-DokanDistinctDirectoryPaths -Entries $pathCheckEntries

$usesDriveLetterConfig = @($activeConfigs | Where-Object { $_.Item('Name') -ne 'dirJunction' }).Count -gt 0
if ($usesDriveLetterConfig) {
	Assert-DokanDriveLetterAvailable -DriveLetter $DokanDriverLetter -TimeoutMs 5000
}
if ($usesJunctionConfig) {
	Assert-DokanDirectoryEmptyOrMissing -Path $junctionPath -ParameterName 'MountJunctionPath'
}
if (-not $SkipIfsTest) {
	Initialize-DokanOwnedScratchDirectory -Path $fsTestPath2 -ParameterName 'SecondaryTempRoot'
}

Write-Output 'Build test tools'
$fsxExe = ''
if (-not $SkipFsx) {
	$fsxExe = Initialize-DokanFsxTool -RepoRoot $repoRoot
}
$baselineFile = ''
$cleanupFsTestExe = ''
if (-not $SkipFsTest) {
	$fsTestPaths = Resolve-DokanFsTestPaths `
		-RepoRoot $repoRoot `
		-BaselineFileName 'dokan_mirror.json' `
		-FsTestExe $FsTestExe `
		-BaselinesDir $BaselinesDir
	$FsTestExe = $fsTestPaths.FsTestExe
	$BaselinesDir = $fsTestPaths.BaselinesDir
	$baselineFile = $fsTestPaths.BaselineFile
	$cleanupFsTestExe = $FsTestExe
} else {
	$cleanupFsTestExe = Find-DokanFsTestExe -RepoRoot $repoRoot -FsTestExe $FsTestExe
}
$ifsTestPaths = $null
if (-not $SkipIfsTest) {
	$ifsTestPaths = Resolve-DokanIfsTestPaths `
		-RepoRoot $repoRoot `
		-BaselineFileName 'dokan_mirror.json' `
		-IfsTestBaselinesDir $IfsTestBaselinesDir `
		-XpassPolicy $XpassPolicy `
		-IfsTestXpassPolicy $IfsTestXpassPolicy
}
Write-Output 'Build test tools done.'

# Protected NTFS data-volume-root DACL so non-admin callers (such as IFSTest
# dokan_ifstest) receive standard Modify access under /p instead of inheriting
# C:\'s hardened OS-drive ACL:
#   BA/SY = FA (Full Control)
#   AU    = 0x1301bf (Modify (M))
#   BU    = 0x1200a9 (Read & Execute (RX))
$mirrorRootSddl = 'D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1301bf;;;AU)(A;OICI;0x1200a9;;;BU)'

function Set-DokanDirectorySddl {
	param(
		[Parameter(Mandatory = $true)][string]$Path,
		[Parameter(Mandatory = $true)][string]$Sddl
	)
	Assert-DokanDirectoryNotReparsePoint -Path $Path
	$acl = New-Object System.Security.AccessControl.DirectorySecurity
	$acl.SetSecurityDescriptorSddlForm(
		$Sddl,
		[System.Security.AccessControl.AccessControlSections]::Access
	)
	$applyAcl = {
		# Persist via DirectoryInfo.SetAccessControl (not Set-Acl) so only
		# AccessControlSections::Access (DACL) is written without rewriting SACL.
		$dirInfo = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
		if ($dirInfo.PSObject.Methods['SetAccessControl']) {
			$dirInfo.SetAccessControl($acl)
		} else {
			[System.IO.FileSystemAclExtensions]::SetAccessControl($dirInfo, $acl)
		}
	}
	try {
		& $applyAcl
	} catch {
		Grant-DokanAdminDirectoryAccess -Path $Path
		& $applyAcl
	}
}

Assert-DokanDirectoryNotReparsePoint -Path $fsTestPath
if (!(Test-Path -LiteralPath $fsTestPath)) { New-Item -ItemType Directory -Force -Path $fsTestPath | Out-Null }
Assert-DokanDirectoryNotReparsePoint -Path $fsTestPath
# Grant non-inheriting traverse/RX on $TempRoot so pre-existing sibling folders
# under a custom -TempRoot do not inherit Authenticated Users read access;
# inheritable (OI)(CI)RX is applied only to the per-mirror run directory below.
Invoke-DokanExternal { & icacls.exe $fsTestPath /grant '*S-1-5-11:(RX)' /L /Q } | Out-Null

$mirrorCount = 1;
foreach ($mirror in $Mirrors) {
	$archTag = if ($mirror -match '(?i)(^|[\\/])(x86|Win32)[\\/]') { 'x86' } elseif ($mirror -match '(?i)(^|[\\/])arm64[\\/]') { 'arm64' } else { 'x64' }
	$mirrorRunRoot = Join-Path -Path $fsTestPath -ChildPath "$mirrorCount"
	Assert-DokanDirectoryNotReparsePoint -Path $mirrorRunRoot
	if (!(Test-Path -LiteralPath $mirrorRunRoot)) {
		New-Item -ItemType Directory -Force -Path $mirrorRunRoot | Out-Null
	}
	Assert-DokanDirectoryNotReparsePoint -Path $mirrorRunRoot
	Invoke-DokanExternal { & icacls.exe $mirrorRunRoot /grant '*S-1-5-11:(OI)(CI)RX' /L /Q } | Out-Null

	foreach ($Config in $activeConfigs) {
		$command = $Config.Item("MirrorArguments")
		$destination = $Config.Item("Destination")
		$targetName = $Config.Item("Target")
		$rootArg = if ($destination -match '^[a-zA-Z]:$') { "$destination\" } else { $destination }
		$Name  = "$mirrorCount\$($Config.Item("Name"))"
		$MirrorDir = "$fsTestPath\$Name"

		if ($Config.Item("Name") -ne "dirJunction") {
			Assert-DokanDriveLetterAvailable -DriveLetter $DokanDriverLetter -TimeoutMs 5000
		}

		# Remove any leftover subtrees before applying the protected SDDL so
		# ACEs are applied only to a clean empty root, then create tmp so it
		# inherits the protected NTFS data-volume-root DACL.
		Reset-DokanCleanDirectory -Path $MirrorDir -FsTestExe $cleanupFsTestExe
		Set-DokanDirectorySddl -Path $MirrorDir -Sddl $mirrorRootSddl
		if (-not $SkipIfsTest) {
			Reset-DokanCleanDirectory -Path $fsTestPath2 -FsTestExe $cleanupFsTestExe
			Initialize-DokanOwnedScratchDirectory -Path $fsTestPath2 -ParameterName 'SecondaryTempRoot'
		}
		# dummy file used for checking that the mount succeeded further below
		New-Item -ItemType File -Force -Path "$MirrorDir\tmp" | Out-Null

		Write-Output "Test mirror $mirror with args /r `"$MirrorDir`" $command with $destination as mount"
		if ($Config.Item("Name") -eq "dirJunction") {
			# Refuse pre-populated junction mount dirs instead of wiping them;
			# Dokan requires an empty directory and leaves it empty after unmount.
			Assert-DokanDirectoryEmptyOrMissing -Path $destination -ParameterName 'MountJunctionPath'
			if (!(Test-Path -LiteralPath $destination)) {
				New-Item -ItemType Directory -Force -Path $destination | Out-Null
			}
			Assert-DokanDirectoryNotReparsePoint -Path $destination
			# Grant Authenticated Users traverse/RX (locale-independent SID) so
			# non-admin callers (such as IFSTest dokan_ifstest) can traverse the
			# junction mount point under /p.
			Invoke-DokanExternal { & icacls.exe $destination /grant '*S-1-5-11:(OI)(CI)RX' /L /Q } | Out-Null
		}

		$app = Start-Process -PassThru -FilePath $mirror -ArgumentList "/r `"$MirrorDir`" $command"
		$null = $app.Handle
		$testBodySucceeded = $false
		try {
			# When mirror finishes mounting, Test-Path returns success (up to 15s).
			$count = 60;
			while (!(Test-Path -LiteralPath "$($destination)\tmp") -and ($count -ne 0)) {
				if ($app.HasExited) {
					throw "Mirror process exited prematurely with code $($app.ExitCode) for command $command"
				}
				Start-Sleep -Milliseconds 250
				$count -= 1
			}

			if ($app.HasExited) {
				throw "Mirror process exited prematurely with code $($app.ExitCode) for command $command"
			}
			if ($count -eq 0) {
				throw ("Impossible to mount for command $command")
			}

			if (-not $SkipFsx) {
				Write-Output "Start FSX Test"
				Invoke-DokanExternal { & $fsxExe -N 5000 "$($destination)\fsxtest" }
				Write-Output "FSX Test finished"
			}

			if (-not $SkipFsTest) {
				$fsTestArgs = @(
					"--root=$rootArg",
					"--baseline=$baselineFile",
					"--target=$targetName",
					"--target-arch=$archTag",
					"--xpass-policy=$XpassPolicy"
				)
				if (-not [string]::IsNullOrWhiteSpace($ResultsDir)) {
					New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null
					$jsonOut = Join-Path $ResultsDir "mirror_${archTag}_$($Config.Item('Name')).json"
					$fsTestArgs += "--json-out=$jsonOut"
				}

				Write-Output "Start Dokan FsTest ($targetName / $archTag)"
				Invoke-DokanExternal { & $FsTestExe @fsTestArgs }
				Write-Output "Dokan FsTest finished"
			}

			if (-not $SkipIfsTest) {
				Invoke-DokanIfsTest `
					-RunIfsTestScript $ifsTestPaths.RunIfsTestScript `
					-BaselineFile $ifsTestPaths.BaselineFile `
					-TargetName $targetName `
					-ArchTag $archTag `
					-Destination $destination `
					-ConfigName $Config.Item('Name') `
					-SamplePrefix 'mirror' `
					-IfsTestParameters $ifstestParameters `
					-ResultsDir $ResultsDir `
					-XpassPolicy $ifsTestPaths.EffectiveXpassPolicy `
					-FailurePolicy $IfsTestFailurePolicy
			}
			$testBodySucceeded = $true
		} finally {
			try {
				$stopArgs = @{
					Process          = $app
					Destination      = $destination
					DokanDriveLetter = $DokanDriverLetter
					RepoRoot         = $repoRoot
					SuppressFailure  = (-not $testBodySucceeded)
				}
				Stop-DokanMountProcess @stopArgs
			} finally {
				if ($null -ne $app) {
					$app.Dispose()
				}
			}
		}
		Write-Output "Test mirror $mirror ended."
	}
	$mirrorCount += 1;
}

