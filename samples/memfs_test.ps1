<#
.SYNOPSIS
    Runs FSX, Dokan FsTest, and HLK IFSTest suites against dokan_memfs.

.DESCRIPTION
    Mounts one or more memfs.exe binaries and executes FSX, dokan_fstest, and
    HLK IFSTest.

    For local developer runs on machines without Windows HLK installed, pass
    -SkipIfsTest (and optionally -SkipFsx) to run only the suites you need.
    Defaults remain unchanged for CI.

.PARAMETER Memfs
    One or more memfs.exe paths to test. When omitted, auto-detects built
    x64\Release\memfs.exe and/or Win32\Release\memfs.exe under the repo root.

.PARAMETER ConfigNames
    Optional subset of mount configs to run (drive). Defaults to all configs.

.PARAMETER DriveLetter
    Unused drive letter to mount memfs on (default: M).

.PARAMETER SecondaryTempRoot
    Scratch directory passed to IFSTest /r (default: C:\FSTMP2). Only used when
    IFSTest is enabled; must be empty or contain a .dokan_test_scratch marker
    and is wiped before every config run.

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
    .\samples\memfs_test.ps1 -SkipIfsTest
    Runs FSX and dokan_fstest against auto-detected Release memfs.exe builds
    on drive M: without requiring HLK ifstest.exe.

.EXAMPLE
    .\samples\memfs_test.ps1 -Memfs @('.\x64\Debug\memfs.exe') -DriveLetter N -SkipFsx -SkipIfsTest
    Runs only dokan_fstest against a Debug x64 memfs build mounted on N:.

.EXAMPLE
    .\samples\memfs_test.ps1 -IfsTestCredential (Get-Credential)
    Prompts for an IFSTest account credential instead of using the default CI VM account.
#>
param(
    [Parameter(Mandatory = $false)][string[]] $Memfs = @(),
    [Parameter(Mandatory = $false)][string[]] $ConfigNames = @(),
    [Parameter(Mandatory = $false)][string] $FsTestExe = "",
    [Parameter(Mandatory = $false)][string] $BaselinesDir = "",
    [Parameter(Mandatory = $false)][string] $ResultsDir = "",
    [Parameter(Mandatory = $false)][ValidateSet("fail", "warn")][string] $XpassPolicy = "fail",
    [Parameter(Mandatory = $false)][string] $IfsTestBaselinesDir = "",
    [Parameter(Mandatory = $false)][ValidateSet("", "fail", "warn")][string] $IfsTestXpassPolicy = "",
    [Parameter(Mandatory = $false)][ValidateSet("enforce", "warn")][string] $IfsTestFailurePolicy = "enforce",
    [Parameter(Mandatory = $false)][string] $DriveLetter = "M",
    [Parameter(Mandatory = $false)][string] $SecondaryTempRoot = "C:\FSTMP2",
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

$Memfs = Resolve-DokanTestExecutables `
    -ParameterName 'Memfs' `
    -ExplicitPaths $Memfs `
    -WasExplicitlyBound ($PSBoundParameters.ContainsKey('Memfs')) `
    -DefaultCandidates @(
        (Join-Path -Path $repoRoot -ChildPath 'x64\Release\memfs.exe'),
        (Join-Path -Path $repoRoot -ChildPath 'Win32\Release\memfs.exe')
    )

$fsTestPath2 = Resolve-DokanNonRootDirectoryPath -Path $SecondaryTempRoot -ParameterName 'SecondaryTempRoot'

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
		"MemFSArguments" = "/l $DokanDriverLetter";
		"Destination" = "$($DokanDriverLetter):";
		"Name" = "drive";
		"Target" = "memfs_drive";
	}
)

$ifstestParameters = @(
	"-t", "EndOfFileInformationTest",      # reason: IFSTest crashes 😲. Issue #546
	"-t", "SimpleRenameInformationTest",   # reason: Issue #566
	"-t", "AVChangeLogTest",               # reason: Part of ChangeJournal
	"-t", "MountedDirtyTest",              # reason: Need a reboot to see the result
	"-t", "SetCompressionTest",            # reason: Compression is not enable
	"-t", "FileOpenByIDTest",              # reason: FILE_OPEN_BY_FILE_ID not supported
	"-t", "OpenVolumeTest",                # reason: We do not have FCB for \ to count open
	"-t", "CaseSensitiveTest",             # reason: NTFS and CreateFile is not case sensitive by default
	"-t", "ShortFileNameTest",             # reason: shortname not supported
	"-t", "TunnelingTest",                 # reason: shortname not supported
	"-t", "CompressionInformationTest",    # reason: compression not supported
	"-t", "LinkInformationTest",           # reason: file link not supported
	"-t", "StreamStandardInformationTest", # reason: file link not supported
	"-t", "AlternateNameInformationTest",  # reason: alternate name not supported
	"-t", "HardLinkInformationTest",       # reason: hard link not supported
	"-t", "EaInformationTest",             # reason: extended file attributes not supported
	"-t", "FullDirectoryInformationTest",  # reason: Fail because extended attributes is incorrect
	"-t", "CreatePagingFileTest",          # reason: Paging files are not supported
	# UpdateOnCloseTest variant 2 (CloseDel!uponc!24) expects an explicitly set
	# LastWriteTime to persist while the modifying handles stay open. memfs applies
	# [MS-FSA] 2.1.4.17 eagerly, advancing unfrozen LastWriteTime on each non-paging
	# write (filenode::apply_data_modification_locked in
	# samples/dokan_memfs/filenode.cpp), whereas NTFS defers write-driven
	# LastWriteTime updates until the writing handle is cleaned up.
	"-t", "UpdateOnCloseTest",
	# Disable not supported features
	"-g", "ChangeJournal",
	"-g", "Virus",
	"-g", "DefragEnhancements",
	"-g", "Quotas",
	"-g", "Encryption",
	"-g", "ObjectId",
	"-g", "MountPoints",
	"-g", "ReparsePoints",
	"-g", "SparseFiles",
	"-g", "EaInformation",
	"-g", "FileSystemControlGeneral",      # reason: Retrieval Pointers fsctl not supported
	"/v",                                  # verbose output
	"/d", "\Device\Dokan_3",               # Dokan device named need for FileSystemDeviceOpenTest
	"/r", "$fsTestPath2",                  # SimpleRenameInformationTest need an extra volum
	"/u", $ifstest_user,
	"/U", $ifstest_pass
)

$activeConfigs = Select-DokanTestConfigs -Configs $Configs -ConfigNames $ConfigNames

Assert-DokanDriveLetterAvailable -DriveLetter $DokanDriverLetter -TimeoutMs 5000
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
		-BaselineFileName 'dokan_memfs.json' `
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
		-BaselineFileName 'dokan_memfs.json' `
		-IfsTestBaselinesDir $IfsTestBaselinesDir `
		-XpassPolicy $XpassPolicy `
		-IfsTestXpassPolicy $IfsTestXpassPolicy
}
Write-Output 'Build test tools done.'

foreach ($mfs in $Memfs) {
	$archTag = if ($mfs -match '(?i)(^|[\\/])(x86|Win32)[\\/]') { 'x86' } elseif ($mfs -match '(?i)(^|[\\/])arm64[\\/]') { 'arm64' } else { 'x64' }
	foreach ($Config in $activeConfigs) {
		$command = $Config.Item("MemFSArguments")
		$destination = $Config.Item("Destination")
		$targetName = $Config.Item("Target")
		$rootArg = if ($destination -match '^[a-zA-Z]:$') { "$destination\" } else { $destination }

		Assert-DokanDriveLetterAvailable -DriveLetter $DokanDriverLetter -TimeoutMs 5000

		if (-not $SkipIfsTest) {
			# Cleanup second volume folder without following reparse points
			Reset-DokanCleanDirectory -Path $fsTestPath2 -FsTestExe $cleanupFsTestExe
			Initialize-DokanOwnedScratchDirectory -Path $fsTestPath2 -ParameterName 'SecondaryTempRoot'
		}

		Write-Output "Test memfs $mfs with args $command with $destination as mount"

		$app = Start-Process -PassThru -FilePath $mfs -ArgumentList "$command"
		try {
			# When memfs finished mounting, Test-Path will return success.
			$count = 20;
			while (!(Test-Path -LiteralPath "$($destination)\") -and ($count -ne 0)) {
				if ($app.HasExited) {
					throw "MemFS process exited prematurely with code $($app.ExitCode) for command $command"
				}
				Start-Sleep -Milliseconds 250
				$count -= 1
			}

			if ($app.HasExited) {
				throw "MemFS process exited prematurely with code $($app.ExitCode) for command $command"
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
					$jsonOut = Join-Path $ResultsDir "memfs_${archTag}_$($Config.Item('Name')).json"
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
					-SamplePrefix 'memfs' `
					-IfsTestParameters $ifstestParameters `
					-ResultsDir $ResultsDir `
					-XpassPolicy $ifsTestPaths.EffectiveXpassPolicy `
					-FailurePolicy $IfsTestFailurePolicy
			}
		} finally {
			Stop-DokanMountProcess `
				-Process $app `
				-Destination $destination `
				-DokanDriveLetter $DokanDriverLetter `
				-RepoRoot $repoRoot
		}
		Write-Output "Test Memfs $mfs ended."
	}
}

