# No param() block by design: PowerShell positional parameter binding and
# parameter-prefix matching would otherwise steal ad-hoc ifstest.exe arguments
# (such as -t, -g, /v, M:\). Runner options (-Baseline, -BaselineTarget, -Arch,
# -JsonOut, -XpassPolicy, -FailurePolicy, -IfsTestArgs) are parsed explicitly
# from $args via Split-IfsTestRunnerArgs.

Set-StrictMode -Version 2

. (Join-Path -Path $PSScriptRoot -ChildPath 'ifstest_baseline.ps1')

try {
    $runnerCfg = Split-IfsTestRunnerArgs -RawArgs $args
} catch {
    Write-Error "Invalid IFSTest runner arguments: $($_.Exception.Message)" -ErrorAction Continue
    Exit 2
}

$Baseline = $runnerCfg.Baseline
$BaselineTarget = $runnerCfg.BaselineTarget
$Arch = $runnerCfg.Arch
$JsonOut = $runnerCfg.JsonOut
$XpassPolicy = $runnerCfg.XpassPolicy
$FailurePolicy = $runnerCfg.FailurePolicy
$useBaseline = $runnerCfg.UseBaseline
$effectiveIfsArgs = @($runnerCfg.IfsTestArgs)

#TODO: Get Path via some MSI-CmdLet or Registry instead of hardcoding it
$os_version = [Version](Get-CimInstance Win32_OperatingSystem).Version
if ($os_version -lt [Version]'10.0.10240') {
    throw "Unsupported Windows version: $os_version. Windows 10 (build 10240) or newer is required."
}

$resolvedBaseline = $null
$effectiveArch = ''
if ($useBaseline) {
    try {
        $effectiveArch = ConvertTo-IfsTestNormalizedArch -Arch $Arch
        $resolvedBaseline = Resolve-IfsTestBaselineTarget `
            -Path $Baseline `
            -Target $BaselineTarget `
            -OsBuild ([uint32]$os_version.Build) `
            -Arch $effectiveArch
    } catch {
        Write-Error "Invalid IFSTest baseline configuration: $($_.Exception.Message)" -ErrorAction Continue
        Exit 2
    }
}

$hlk_path = "C:\Program Files (x86)\Windows Kits\10\Hardware Lab Kit"

$nttest_path = "${hlk_path}\Tests\${env:PROCESSOR_ARCHITECTURE}\NTTEST"
$ifstest_exe = "${nttest_path}\BASETEST\core_file_services\ifs_test_kit\ifstest.exe"

if (!(Test-Path $ifstest_exe)) {
    throw "$ifstest_exe not found!"
}

$invocationMeta = Get-IfsTestInvocationMeta -IfsTestArgs $effectiveIfsArgs
$rootPath = $invocationMeta.RootPath
$isFilteredRun = $invocationMeta.IsFilteredRun
$hasTestFilter = $invocationMeta.HasTestFilter
$excludedGroups = @($invocationMeta.ExcludedGroups)
$excludedTests = @($invocationMeta.ExcludedTests)

$nativeIfsArgs = @($effectiveIfsArgs)
$nativePassing = Get-Variable -Name 'PSNativeCommandArgumentPassing' -ValueOnly -ErrorAction SilentlyContinue
if ($nativePassing -in @($null, 'Legacy')) {
    # Legacy PowerShell native argument passing (Windows PowerShell 5.1,
    # PowerShell 7.0-7.2, or 7.3+ with Legacy mode) drops unescaped quotes and
    # wraps whitespace-containing arguments without escaping trailing
    # backslashes, causing MSVC argv parsing to misinterpret \". Escape both
    # embedded quotes and trailing backslashes so ifstest.exe receives exact args.
    $nativeIfsArgs = @($effectiveIfsArgs | ForEach-Object {
        $argStr = [regex]::Replace([string]$_, '(\\*)"', '$1$1\"')
        if ($argStr -match '\s' -and $argStr -match '(\\+)$') {
            $argStr + $Matches[1]
        } else {
            $argStr
        }
    })
}

$stopwatch = [System.Diagnostics.Stopwatch]::StartNew()
$allOutput = @()
$ifstestExitCode = 0
$prevEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    #IFSTest does not return error for wrong param so we need to analyse stderr
    & $ifstest_exe @nativeIfsArgs 2>&1 | Tee-Object -Variable allOutput | ForEach-Object {
        if ($_ -is [System.Management.Automation.ErrorRecord]) {
            Write-Host $_.Exception.Message -ForegroundColor Red
        }
        else {
            $_
        }
    }
    $ifstestExitCode = $LASTEXITCODE
} finally {
    $ErrorActionPreference = $prevEap
}
$stopwatch.Stop()

$stderr = @($allOutput | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] })
if ($stderr.Count -gt 0) {
    Write-Error 'IFSTest printed error' -ErrorAction Continue
    Exit 1
}

if ($ifstestExitCode -ne 0) {
    Write-Error "Non-zero exit-code: $ifstestExitCode" -ErrorAction Continue
    Exit $ifstestExitCode
}

if (-not $useBaseline) {
    # Ad-hoc runs without -Baseline still fail closed on recorded test failures,
    # guarded C0000095 setup regressions, zero parsed tests, truncated groups,
    # and malformed records; pass -FailurePolicy warn to downgrade non-unmaskable
    # test failures to warnings.
    $parsedAdHoc = ConvertFrom-IfsTestOutput -OutputLines $allOutput
    $adHocEval = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsedAdHoc -FailurePolicy $FailurePolicy -AllowMissingGroupEnd:$hasTestFilter
    foreach ($warning in @($adHocEval.Warnings)) {
        Write-Warning $warning
    }
    if ($adHocEval.ExitCode -ne 0) {
        Write-Error $adHocEval.ErrorSummary -ErrorAction Continue
        Exit $adHocEval.ExitCode
    }
    Exit 0
}

$parsed = ConvertFrom-IfsTestOutput -OutputLines $allOutput
$evalArgs = @{
    ParsedOutput         = $parsed
    ResolvedBaseline     = $resolvedBaseline
    XpassPolicy          = $XpassPolicy
    FailurePolicy        = $FailurePolicy
    RootPath             = $rootPath
    OsVersion            = $os_version.ToString()
    OsBuild              = [uint32]$os_version.Build
    Arch                 = $effectiveArch
    DurationMs           = $stopwatch.ElapsedMilliseconds
    IsFilteredRun        = $isFilteredRun
    AllowMissingGroupEnd = $hasTestFilter
    ExcludedGroups       = $excludedGroups
    ExcludedTests        = $excludedTests
}
$evaluation = Invoke-IfsTestEvaluation @evalArgs

Write-Output (Format-IfsTestScorecardTable -Evaluation $evaluation)

if (-not [string]::IsNullOrWhiteSpace($JsonOut)) {
    Write-IfsTestScorecardJson -Path $JsonOut -Evaluation $evaluation
}

foreach ($warning in @($evaluation.Warnings)) {
    Write-Warning $warning
}

if ($evaluation.ExitCode -ne 0) {
    Write-Error $evaluation.ErrorSummary -ErrorAction Continue
    Exit $evaluation.ExitCode
}

Exit 0
