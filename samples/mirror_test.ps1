param(
    [Parameter(Mandatory=$false)][Array] $Mirrors = @(),
    [Parameter(Mandatory=$false)][string[]] $ConfigNames = @(),
    [Parameter(Mandatory=$false)][string] $FsTestExe = "",
    [Parameter(Mandatory=$false)][string] $BaselinesDir = "",
    [Parameter(Mandatory=$false)][string] $ResultsDir = "",
    [Parameter(Mandatory=$false)][ValidateSet("fail", "warn")][string] $XpassPolicy = "fail",
    [Parameter(Mandatory=$false)][string] $IfsTestBaselinesDir = "",
    [Parameter(Mandatory=$false)][ValidateSet("", "fail", "warn")][string] $IfsTestXpassPolicy = "",
    [Parameter(Mandatory=$false)][ValidateSet("enforce", "warn")][string] $IfsTestFailurePolicy = "enforce"
)
#TODO: enable specifying own mirror-commands and own test-commands

$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path -Path $repoRoot -ChildPath 'scripts\fstest_common.ps1')

if (-not $PSBoundParameters.ContainsKey('Mirrors')) {
    $Mirrors = @(
        (Join-Path -Path $repoRoot -ChildPath 'x64\Release\mirror.exe'),
        (Join-Path -Path $repoRoot -ChildPath 'Win32\Release\mirror.exe')
    )
}

$ifstest_user = "dokan_ifstest"
$ifstest_pass = "D0kan_1fstest"
# TODO: read password from command-line or file to keep dev-machines secure

$fsTestPath = "C:\FSTMP"
$fsTestPath2 = "C:\FSTMP2"

$DokanDriverLetter = "M"
$Configs = @(
	@{
		"MirrorArguments" = "/l $DokanDriverLetter /p";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "drive";
		"Target" = "mirror_drive";
	},
	@{
		"MirrorArguments" = "/l C:\DokanMount /p";
		"Destination" = "C:\DokanMount";
		"Name" = "dirJunction";
		"Target" = "mirror_junction";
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
	"-t", "EndOfFileInformationTest",      # reason: IFSTest crashes 😲. Issue #546
	"-t", "SimpleRenameInformationTest"    # reason: Issue #566
	"-t", "AVChangeLogTest"                # reason: Part of ChangeJournal
	"-t", "MountedDirtyTest"               # reason: Need a reboot to see the result
	"-t", "SetCompressionTest"             # reason: Compression is not enable on Mirror
	"-t", "FileOpenByIDTest"               # reason: FILE_OPEN_BY_FILE_ID not supported
	"-t", "OpenVolumeTest"                 # reason: We do not have FCB for \ to count open
	"-t", "CaseSensitiveTest"              # reason: NTFS and CreateFile is not case sensitive by default
	"-t", "ShortFileNameTest"              # reason: shortname not supported by Mirror
	"-t", "TunnelingTest"                  # reason: shortname not supported by Mirror
	"-t", "CompressionInformationTest"     # reason: compression not supported
	"-t", "LinkInformationTest"            # reason: file link not supported
	"-t", "StreamStandardInformationTest"  # reason: file link not supported
	"-t", "AlternateNameInformationTest"   # reason: alternate name not supported
	"-t", "HardLinkInformationTest"        # reason: hard link not supported
	"-t", "EaInformationTest"              # reason: extended file attributes not supported
	"-t", "FullDirectoryInformationTest"   # reason: Fail because extended attributes is incorrect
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

Write-Output 'Build test tools'
$fsxExe = Initialize-DokanFsxTool -RepoRoot $repoRoot
$fsTestPaths = Resolve-DokanFsTestPaths `
	-RepoRoot $repoRoot `
	-BaselineFileName 'dokan_mirror.json' `
	-FsTestExe $FsTestExe `
	-BaselinesDir $BaselinesDir
$FsTestExe = $fsTestPaths.FsTestExe
$BaselinesDir = $fsTestPaths.BaselinesDir
$baselineFile = $fsTestPaths.BaselineFile
$runIfstestScript = Join-Path -Path $repoRoot -ChildPath 'scripts\run_ifstest.ps1'
if ([string]::IsNullOrWhiteSpace($IfsTestBaselinesDir)) {
	$IfsTestBaselinesDir = Join-Path -Path $repoRoot -ChildPath 'tests\ifstest\baselines'
}
$ifsTestBaselineFile = Join-Path -Path $IfsTestBaselinesDir -ChildPath 'dokan_mirror.json'
if (-not (Test-Path -LiteralPath $ifsTestBaselineFile -PathType Leaf)) {
	throw "IFSTest baseline manifest not found at $ifsTestBaselineFile"
}
$effectiveIfsXpassPolicy = if ([string]::IsNullOrWhiteSpace($IfsTestXpassPolicy)) { $XpassPolicy } else { $IfsTestXpassPolicy }
Write-Output 'Build test tools done.'

# Protected NTFS data-volume-root DACL so non-admin callers (such as IFSTest
# dokan_ifstest) receive standard Modify access under /p instead of inheriting
# C:\'s hardened OS-drive ACL:
#   BA/SY = FA (Full Control)
#   AU    = 0x1301bf (Modify (M))
#   BU    = 0x1200a9 (Read & Execute (RX))
$mirrorRootSddl = 'D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1301bf;;;AU)(A;OICI;0x1200a9;;;BU)'

function Grant-DokanAdminDirectoryAccess {
	param(
		[Parameter(Mandatory = $true)][string]$Path
	)
	# Reclaim ownership for BUILTIN\Administrators (locale-independent /A) and
	# grant Administrators (*S-1-5-32-544) Full Control if a prior aborted run
	# left a restricted DACL owned by another account.
	$prevPref = $ErrorActionPreference
	$ErrorActionPreference = 'Continue'
	try {
		& takeown.exe /F $Path /A 2>$null | Out-Null
		& icacls.exe $Path /grant '*S-1-5-32-544:F' /Q 2>$null | Out-Null
		$global:LASTEXITCODE = 0
	} finally {
		$ErrorActionPreference = $prevPref
	}
}

function Set-DokanDirectorySddl {
	param(
		[Parameter(Mandatory = $true)][string]$Path,
		[Parameter(Mandatory = $true)][string]$Sddl
	)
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

function Reset-DokanCleanDirectory {
	param(
		[Parameter(Mandatory = $true)][string]$Path,
		[Parameter(Mandatory = $true)][string]$FsTestExe
	)
	$prevPref = $ErrorActionPreference
	$ErrorActionPreference = 'Continue'
	try {
		$global:LASTEXITCODE = 0
		# dokan_fstest --cleanup-dir safely removes nested D:P / non-admin-owned
		# subtrees, >MAX_PATH trees, and reparse points without following links.
		& $FsTestExe "--cleanup-dir=$Path" | Out-Null
		$cleanupExit = $LASTEXITCODE
	} finally {
		$ErrorActionPreference = $prevPref
	}
	if ($cleanupExit -ne 0) {
		Grant-DokanAdminDirectoryAccess -Path $Path
		Invoke-DokanExternal { & $FsTestExe "--cleanup-dir=$Path" } | Out-Null
	}
	New-Item -ItemType Directory -Force -Path $Path | Out-Null
}

if (!(Test-Path $fsTestPath)) { New-Item $fsTestPath -type directory | Out-Null }
# Ensure intermediate directories under C:\FSTMP grant Authenticated Users
# traverse/RX (locale-independent well-known SID) for non-admin /p callers.
Invoke-DokanExternal { & icacls.exe $fsTestPath /grant '*S-1-5-11:(OI)(CI)RX' /Q } | Out-Null
if (!(Test-Path $fsTestPath2)) { New-Item $fsTestPath2 -type directory | Out-Null }

$activeConfigs = $Configs
if ($ConfigNames.Count -gt 0) {
	$validNames = @($Configs | ForEach-Object { $_.Item("Name") })
	$unknownNames = @($ConfigNames | Where-Object { $validNames -notcontains $_ })
	if ($unknownNames.Count -gt 0) {
		throw ("Unknown config name(s): $($unknownNames -join ', '). Valid names: $($validNames -join ', ')")
	}
	$activeConfigs = @($Configs | Where-Object { $ConfigNames -contains $_.Item("Name") })
}

$mirrorCount = 1;
foreach ($mirror in $Mirrors) {
	$archTag = if ($mirror -match '(?i)(^|[\\/])(x86|Win32)[\\/]') { 'x86' } elseif ($mirror -match '(?i)(^|[\\/])arm64[\\/]') { 'arm64' } else { 'x64' }
	foreach ($Config in $activeConfigs) {
		$command = $Config.Item("MirrorArguments")
		$destination = $Config.Item("Destination")
		$targetName = $Config.Item("Target")
		$rootArg = if ($destination -match '^[a-zA-Z]:$') { "$destination\" } else { $destination }
		$Name  = "$mirrorCount\$($Config.Item("Name"))"
		$MirrorDir = "$fsTestPath\$Name"

		# Remove any leftover subtrees before applying the protected SDDL so
		# ACEs are applied only to a clean empty root, then create tmp so it
		# inherits the protected NTFS data-volume-root DACL.
		Reset-DokanCleanDirectory -Path $MirrorDir -FsTestExe $FsTestExe
		Set-DokanDirectorySddl -Path $MirrorDir -Sddl $mirrorRootSddl
		Reset-DokanCleanDirectory -Path $fsTestPath2 -FsTestExe $FsTestExe
		# dummy file used for checking that the mount succeeded further below
		New-Item -Force "$MirrorDir\tmp" | Out-Null

		Write-Output "Test mirror $mirror with args /r $MirrorDir $command with $destination as mount"
		if ($destination.StartsWith("C:\")) {   # destination is a directory junction
			# Cleanup mount folder - Ensure the target dir is empty when mounting to a directory junction
			Reset-DokanCleanDirectory -Path $destination -FsTestExe $FsTestExe
			# Grant Authenticated Users traverse/RX (locale-independent SID) so
			# non-admin callers (such as IFSTest dokan_ifstest) can traverse the
			# junction mount point under /p.
			Invoke-DokanExternal { & icacls.exe $destination /grant '*S-1-5-11:(OI)(CI)RX' /Q } | Out-Null
		}

		$app = Start-Process -passthru $mirror -ArgumentList "/r $MirrorDir $command"
		try {
			# When mirror finished mounting, Test-Path will return success.
			$count = 20;
			while (!(Test-Path "$($destination)\tmp") -and ($count -ne 0)) { Start-Sleep -m 250; $count -= 1 }

			if ($count -eq 0) {
				throw ("Impossible to mount for command $command")
			}

			Write-Output "Start FSX Test"
			Invoke-DokanExternal { & $fsxExe -N 5000 "$($destination)\fsxtest" }
			Write-Output "FSX Test finished"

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

			if ($destination -match "[a-zA-Z]:") {
				$ifsTestCallArgs = @(
					'-Baseline', $ifsTestBaselineFile,
					'-BaselineTarget', $targetName,
					'-Arch', $archTag,
					'-XpassPolicy', $effectiveIfsXpassPolicy,
					'-FailurePolicy', $IfsTestFailurePolicy
				)
				if (-not [string]::IsNullOrWhiteSpace($ResultsDir)) {
					New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null
					$ifsTestCallArgs += '-JsonOut'
					$ifsTestCallArgs += (Join-Path $ResultsDir "ifstest_mirror_${archTag}_$($Config.Item('Name')).json")
				}
				$ifsTestExeArgs = @($ifstestParameters) + @("$($destination)\")
				Write-Output "Start IFSTest ($targetName / $archTag)"
				Invoke-DokanExternal { & $runIfstestScript @ifsTestCallArgs -IfsTestArgs $ifsTestExeArgs }
				Write-Output "IFSTest finished"
			} else {
				Write-Output "Skipping IFSTest, because it cannot be run against UNC-Paths"
			}
		} finally {
			Stop-DokanMountProcess `
				-Process $app `
				-Destination $destination `
				-DokanDriveLetter $DokanDriverLetter `
				-RepoRoot $repoRoot
		}
		Write-Output "Test mirror $mirror ended."
	}
	$mirrorCount += 1;
}

