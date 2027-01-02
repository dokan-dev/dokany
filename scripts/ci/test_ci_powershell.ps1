# Behavioral unit tests for Dokan CI and release PowerShell helpers.
# Executed on Linux (pwsh) by scripts/ci/test_ci_scripts.sh.

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$workDir = Join-Path -Path ([System.IO.Path]::GetTempPath()) -ChildPath ("dokan_ci_ps_" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $workDir | Out-Null

Push-Location -LiteralPath (Resolve-Path (Join-Path -Path $PSScriptRoot -ChildPath '../..')).Path
try {

function Import-AstFunction {
    param([string]$FilePath, [string]$FunctionName)
    $resolved = (Resolve-Path $FilePath).Path
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($resolved, [ref]$null, [ref]$null)
    $fn = $ast.Find({
        param($n)
        $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
        $n.Name -eq $FunctionName
    }, $true)
    if ($null -eq $fn) { throw "$FunctionName not found in $FilePath" }
    return $fn.Extent.Text
}

# 2b. Assert-CygwinGpgVerification (scripts/ci/install_cygwin.ps1)
$cygText = Get-Content -LiteralPath (Resolve-Path 'scripts/ci/install_cygwin.ps1').Path -Raw
$fprMatch = [regex]::Match($cygText, "CygwinKeyFingerprint\s*=\s*'([0-9A-F]{40})'")
if (-not $fprMatch.Success) { throw 'CygwinKeyFingerprint constant not found in scripts/ci/install_cygwin.ps1' }
$script:CygwinKeyFingerprint = $fprMatch.Groups[1].Value
$keyId = $script:CygwinKeyFingerprint.Substring($script:CygwinKeyFingerprint.Length - 16)
Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/install_cygwin.ps1' -FunctionName 'Assert-CygwinGpgVerification')

$goodOut = "[GNUPG:] GOODSIG $keyId Cygwin <cygwin@cygwin.com>`n[GNUPG:] VALIDSIG $($script:CygwinKeyFingerprint) 2026-11-01"
Assert-CygwinGpgVerification -ExitCode 0 -StatusOutput $goodOut

foreach ($badCase in @(
    @{ Name = 'expired'; Rc = 0; Out = "[GNUPG:] EXPKEYSIG $keyId Cygwin`n[GNUPG:] VALIDSIG $($script:CygwinKeyFingerprint) 2026-11-01" },
    @{ Name = 'revoked'; Rc = 0; Out = "[GNUPG:] REVKEYSIG $keyId Cygwin`n[GNUPG:] VALIDSIG $($script:CygwinKeyFingerprint) 2026-11-01" },
    @{ Name = 'wrong-fpr'; Rc = 0; Out = "[GNUPG:] GOODSIG $keyId Cygwin`n[GNUPG:] VALIDSIG 0000000000000000000000000000000000000000 2026-11-01" },
    @{ Name = 'nonzero-rc'; Rc = 1; Out = $goodOut }
)) {
    $threw = $false
    try { Assert-CygwinGpgVerification -ExitCode $badCase.Rc -StatusOutput $badCase.Out } catch { $threw = $true }
    if (-not $threw) { throw "Assert-CygwinGpgVerification unexpectedly accepted $($badCase.Name)" }
}
Write-Output 'install_cygwin.ps1 Assert-CygwinGpgVerification unit tests passed.'

# 2c. Import-DriverVerifierConfig / Assert-DriverVerifierSettings / Assert-DriverVerifierActive (scripts/ci/vm/provisioning/verifier_helpers.ps1)
. (Resolve-Path 'scripts/ci/vm/provisioning/verifier_helpers.ps1').Path

# Default floor config helper and strict missing-file check
$defaultCfg = Get-DefaultDriverVerifierConfig
if ($defaultCfg.Mode -ne 'standard_plus_flags' -or $defaultCfg.RequiredMask -ne [uint32]0x020209bb) {
    throw "Unexpected default verifier config: $($defaultCfg | ConvertTo-Json -Compress)"
}
$missingErr = $null
try { [void](Import-DriverVerifierConfig -Path (Join-Path -Path $workDir -ChildPath 'does_not_exist.env')) } catch { $missingErr = $_.Exception.Message }
if ($null -eq $missingErr -or $missingErr -notmatch 'Required Driver Verifier config not found') {
    throw "Import-DriverVerifierConfig missing-file error mismatch: '$missingErr'"
}

# Parse every checked-in per-OS env file dynamically so new OS files cannot skip validation.
$expectedOsCfgs = @{
    server2016 = @{ Mode = 'standard_plus_flags'; Mask = [uint32]0x02024bbb; Extra = [uint32]0x02004200; RuleClasses = @(); Rcs = @() }
    server2019 = @{ Mode = 'ruleclasses'; Mask = [uint32]0x02124bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 26, 34); Rcs = @(10, 15, 26) }
    server2022 = @{ Mode = 'ruleclasses'; Mask = [uint32]0x021a4bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 20, 26, 34); Rcs = @(10, 15, 20, 26) }
    server2025 = @{ Mode = 'ruleclasses'; Mask = [uint32]0x021a4bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 20, 26, 34, 37); Rcs = @(10, 15, 20, 26, 34, 37) }
    'win11-26h2' = @{ Mode = 'ruleclasses'; Mask = [uint32]0x021a4bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 20, 26, 34, 37); Rcs = @(10, 15, 20, 26, 34, 37) }
}
$osEnvFiles = @(Get-ChildItem -Path 'scripts/ci/vm/os/*.env' -File | Sort-Object Name)
if ($osEnvFiles.Count -lt $expectedOsCfgs.Count) {
    throw "Expected at least $($expectedOsCfgs.Count) os/*.env files, found $($osEnvFiles.Count)."
}
foreach ($osFile in $osEnvFiles) {
    $osId = $osFile.BaseName
    $parsed = Import-DriverVerifierConfig -Path $osFile.FullName
    if (-not $expectedOsCfgs.ContainsKey($osId)) {
        continue
    }
    $exp = $expectedOsCfgs[$osId]
    if ($parsed.Mode -ne $exp.Mode -or $parsed.RequiredMask -ne $exp.Mask) {
        throw "Unexpected verifier config for ${osId}: mode=$($parsed.Mode) mask=0x$($parsed.RequiredMask.ToString('x8'))"
    }
    if (($parsed.RuleClasses -join ',') -ne ($exp.RuleClasses -join ',')) {
        throw "Unexpected RuleClasses for ${osId}: $($parsed.RuleClasses -join ',')"
    }
    if (($parsed.RequiredRuleClasses -join ',') -ne ($exp.Rcs -join ',')) {
        throw "Unexpected RequiredRuleClasses for ${osId}: $($parsed.RequiredRuleClasses -join ',')"
    }
    if ($exp.ContainsKey('Extra') -and $parsed.ExtraFlags -ne $exp.Extra) {
        throw "Unexpected ExtraFlags for ${osId}: 0x$($parsed.ExtraFlags.ToString('x8'))"
    }
    if ($exp.Mode -eq 'ruleclasses' -and $parsed.ExtraFlags -ne [uint32]0) {
        throw "Expected zero ExtraFlags in ruleclasses mode for ${osId}: 0x$($parsed.ExtraFlags.ToString('x8'))"
    }
}

foreach ($badEnv in @(
    @{ Name = 'empty-file'; Body = "# comments only`n"; ExpectedError = 'contained no VERIFIER_\* settings' },
    @{ Name = 'unknown-key'; Body = "VERIFIER_REQURIED_MASK=`"0x02124bbb`"`n"; ExpectedError = "Unknown Driver Verifier config key 'VERIFIER_REQURIED_MASK'" },
    @{ Name = 'duplicate-key'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_MODE=`"ruleclasses`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`n"; ExpectedError = "Duplicate Driver Verifier config key 'VERIFIER_MODE'" },
    @{ Name = 'missing-mode'; Body = "VERIFIER_REQUIRED_MASK=`"0x02024bbb`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = "Missing required key 'VERIFIER_MODE'" },
    @{ Name = 'missing-mask'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = "Missing required key 'VERIFIER_REQUIRED_MASK'" },
    @{ Name = 'missing-extra-flags'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = "Missing required key 'VERIFIER_EXTRA_FLAGS'" },
    @{ Name = 'missing-req-rcs'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`n"; ExpectedError = "Missing required key 'VERIFIER_REQUIRED_RULE_CLASSES'" },
    @{ Name = 'empty-mask'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_MASK=`"`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = 'Invalid hex mask for VERIFIER_REQUIRED_MASK' },
    @{ Name = 'empty-mode'; Body = "VERIFIER_MODE=`"`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`n"; ExpectedError = "Unsupported VERIFIER_MODE ''" },
    @{ Name = 'weak-mask'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_MASK=`"0x000209bb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = 'weaker than common floor' },
    @{ Name = 'bad-mode'; Body = "VERIFIER_MODE=`"bogus`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`n"; ExpectedError = "Unsupported VERIFIER_MODE 'bogus'" },
    @{ Name = 'empty-rcs'; Body = "VERIFIER_MODE=`"ruleclasses`"`nVERIFIER_RULE_CLASSES=`"`"`nVERIFIER_REQUIRED_MASK=`"0x02124bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"26`"`n"; ExpectedError = 'requires non-empty VERIFIER_RULE_CLASSES' },
    @{ Name = 'extra-flags-in-rc-mode'; Body = "VERIFIER_MODE=`"ruleclasses`"`nVERIFIER_RULE_CLASSES=`"1 26`"`nVERIFIER_EXTRA_FLAGS=`"0x02000000`"`nVERIFIER_REQUIRED_MASK=`"0x02124bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"26`"`n"; ExpectedError = "VERIFIER_EXTRA_FLAGS is not valid when VERIFIER_MODE='ruleclasses'" },
    @{ Name = 'rcs-in-flags-mode'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_RULE_CLASSES=`"1 26`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = "VERIFIER_RULE_CLASSES is not valid when VERIFIER_MODE='standard_plus_flags'" },
    @{ Name = 'extended-rc-in-flags-mode'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"37`"`n"; ExpectedError = 'entry 37 \(> 32\) is not supported' },
    @{ Name = 'extra-flags-not-in-mask'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02804200`"`nVERIFIER_REQUIRED_MASK=`"0x02024bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = 'does not cover VERIFIER_EXTRA_FLAGS' },
    @{ Name = 'rc-mask-under-covered'; Body = "VERIFIER_MODE=`"ruleclasses`"`nVERIFIER_RULE_CLASSES=`"1 2 4 5 6 8 9 10 12 15 18 20 26 34`"`nVERIFIER_REQUIRED_MASK=`"0x02124bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"10 15 26`"`n"; ExpectedError = 'implied mask 0x021a4bbb does not match VERIFIER_REQUIRED_MASK 0x02124bbb' },
    @{ Name = 'rc-mask-over-claimed'; Body = "VERIFIER_MODE=`"ruleclasses`"`nVERIFIER_RULE_CLASSES=`"1 2 4 5 6 8 9 10 15 18 26 34`"`nVERIFIER_REQUIRED_MASK=`"0x02124bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"10 15 26`"`n"; ExpectedError = 'implied mask 0x021243bb does not match VERIFIER_REQUIRED_MASK 0x02124bbb' },
    @{ Name = 'req-rc-not-in-rcs'; Body = "VERIFIER_MODE=`"ruleclasses`"`nVERIFIER_RULE_CLASSES=`"1 26`"`nVERIFIER_REQUIRED_MASK=`"0x02124bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"26 37`"`n"; ExpectedError = 'entry 37 is missing from VERIFIER_RULE_CLASSES' },
    @{ Name = 'bad-hex'; Body = "VERIFIER_MODE=`"standard_plus_flags`"`nVERIFIER_EXTRA_FLAGS=`"0x02004200`"`nVERIFIER_REQUIRED_MASK=`"nothex`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"`"`n"; ExpectedError = 'Invalid hex mask for VERIFIER_REQUIRED_MASK' },
    @{ Name = 'bad-rc-range'; Body = "VERIFIER_MODE=`"ruleclasses`"`nVERIFIER_RULE_CLASSES=`"1 99`"`nVERIFIER_REQUIRED_MASK=`"0x02124bbb`"`nVERIFIER_REQUIRED_RULE_CLASSES=`"1`"`n"; ExpectedError = 'Rule class 99 in VERIFIER_RULE_CLASSES is out of range' }
)) {
    $badPath = Join-Path -Path $workDir -ChildPath "bad_verifier_$($badEnv.Name).env"
    [System.IO.File]::WriteAllText($badPath, $badEnv.Body, [System.Text.Encoding]::ASCII)
    $errMsg = $null
    try { [void](Import-DriverVerifierConfig -Path $badPath) } catch { $errMsg = $_.Exception.Message }
    if ($null -eq $errMsg) { throw "Import-DriverVerifierConfig unexpectedly accepted $($badEnv.Name)" }
    if ($errMsg -notmatch $badEnv.ExpectedError) { throw "Import-DriverVerifierConfig ($($badEnv.Name)) threw unexpected error '$errMsg' (expected /$($badEnv.ExpectedError)/)" }
}

$goodSettings2016 = "Verifier Flags: 0x02024bbb`r`n    [X] 0x00000001 Special pool.`r`n    [X] 0x00000200 Force pending I/O requests.`r`n    [X] 0x00004000 Invariant MDL checking for driver.`r`n    [X] 0x02000000 Code integrity checks.`r`n  Verified Drivers:`r`n    dokan3.sys`r`n"
$goodSettings2022 = "Verifier Flags: 0x021a4bbb`n    [X] 0x00000200 Force pending I/O requests.`n    [X] 0x00004000 Invariant MDL checking for driver.`n    [X] 0x00080000 DDI compliance checking (additional).`n    [X] 0x02000000 Code integrity checks.`n    [X] 0x00100000 Extended Verifier flags (internal).`n  Verified Drivers:`n    dokan3.sys`n"
$goodSettings2025 = "Verifier Flags: 0x021a4bbb`n    [X] 0x00000001 Special pool.`n    [X] 0x00000200 Force pending I/O requests.`n    [X] 0x00004000 Invariant MDL checking for driver.`n    [X] 0x00080000 DDI compliance checking (additional).`n    [X] 0x02000000 Code integrity checks.`n    [X] 0x00100000 Extended Verifier flags (internal).`n  Active Rule Classes:`n    10 - Force pending I/O requests.`n    15 - Invariant MDL checking for driver.`n    20 - DDI compliance checking (additional).`n    26 - Code integrity checks.`n    34 - WDF Verification.`n    37 - File System Filter verification.`n  Verified Drivers:`n    dokan3.sys`n"
Assert-DriverVerifierSettings -QuerySettingsOutput $goodSettings2016 -RequiredMask ([uint32]0x02024bbb) -RequiredRuleClasses @()
Assert-DriverVerifierSettings -QuerySettingsOutput $goodSettings2022 -RequiredMask ([uint32]0x021a4bbb) -RequiredRuleClasses @(10, 15, 20, 26)
Assert-DriverVerifierSettings -QuerySettingsOutput $goodSettings2025 -RequiredMask ([uint32]0x021a4bbb) -RequiredRuleClasses @(10, 15, 20, 26, 34, 37)

foreach ($badCase in @(
    @{ Name = 'empty'; Out = ''; Mask = [uint32]0x020209bb; Rcs = @(26); ExpectedError = 'did not contain Verifier Flags' },
    @{ Name = 'missing-ci-bit'; Out = "Verifier Flags: 0x001209bb`n    [ ] 0x02000000 Code integrity checks.`n    dokan3.sys`n"; Mask = [uint32]0x020209bb; Rcs = @(26); ExpectedError = 'missing required bits' },
    @{ Name = 'unchecked-ddi-line'; Out = ($goodSettings2022 -replace '\[X\] 0x00080000', '[ ] 0x00080000'); Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26); ExpectedError = 'did not show \[X\] 0x00080000 enabled' },
    @{ Name = 'missing-rc26'; Out = ($goodSettings2025 -replace '26 - Code integrity checks\.', '21 - Extended Verifier flags (internal).'); Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26, 34, 37); ExpectedError = 'missing rule class 26' },
    @{ Name = 'missing-rc34'; Out = ($goodSettings2025 -replace '34 - WDF Verification\.', ''); Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26, 34, 37); ExpectedError = 'missing rule class 34' },
    @{ Name = 'missing-rc37'; Out = ($goodSettings2025 -replace '37 - File System Filter verification\.', ''); Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26, 34, 37); ExpectedError = 'missing rule class 37' },
    @{ Name = 'missing-rc-section-for-rc37'; Out = $goodSettings2022; Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26, 34, 37); ExpectedError = 'missing Active Rule Classes section' },
    @{ Name = 'missing-force-pending'; Out = "Verifier Flags: 0x020249bb`n    [X] 0x00004000 Invariant MDL checking for driver.`n    [X] 0x02000000 Code integrity checks.`n    dokan3.sys`n"; Mask = [uint32]0x02024bbb; Rcs = @(); ExpectedError = 'missing required bits' },
    @{ Name = 'missing-ddi-additional'; Out = ($goodSettings2022 -replace '0x021a4bbb', '0x02124bbb' -replace '\[X\] 0x00080000', '[ ] 0x00080000'); Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26); ExpectedError = 'missing required bits' },
    @{ Name = 'dropped-standard'; Out = "Verifier Flags: 0x02000000`n    [X] 0x02000000 Code integrity checks.`n    dokan3.sys`n"; Mask = [uint32]0x020209bb; Rcs = @(26); ExpectedError = 'missing required bits' },
    @{ Name = 'missing-driver'; Out = ($goodSettings2025 -replace 'dokan3\.sys', 'other.sys'); Mask = [uint32]0x021a4bbb; Rcs = @(10, 15, 20, 26, 34, 37); ExpectedError = 'did not list dokan3\.sys' }
)) {
    $errMsg = $null
    try { Assert-DriverVerifierSettings -QuerySettingsOutput $badCase.Out -RequiredMask $badCase.Mask -RequiredRuleClasses $badCase.Rcs } catch { $errMsg = $_.Exception.Message }
    if ($null -eq $errMsg) { throw "Assert-DriverVerifierSettings unexpectedly accepted $($badCase.Name)" }
    if ($errMsg -notmatch $badCase.ExpectedError) { throw "Assert-DriverVerifierSettings ($($badCase.Name)) threw unexpected error '$errMsg' (expected /$($badCase.ExpectedError)/)" }
}
Write-Output 'verifier_helpers.ps1 Assert-DriverVerifierSettings unit tests passed.'

$goodQuery2016 = "Verifier Flags: 0x02024bbb`r`n    [X] 0x00000200 Force pending I/O requests.`r`n    [X] 0x00004000 Invariant MDL checking for driver.`r`n    [X] 0x02000000 Code integrity checks.`r`n    MODULE: dokan3.sys (load: 1 / unload: 0)`r`n"
$goodQuery2025 = "Verifier Flags: 0x021a4bbb`n    [X] 0x00000200 Force pending I/O requests.`n    [X] 0x00004000 Invariant MDL checking for driver.`n    [X] 0x00080000 DDI compliance checking (additional).`n    [X] 0x02000000 Code integrity checks.`n    [X] 0x00100000 Extended Verifier flags (internal).`n    MODULE: dokan3.sys (load: 1 / unload: 0)`n"
Assert-DriverVerifierActive -QueryOutput $goodQuery2016 -RequiredMask ([uint32]0x02024bbb)
Assert-DriverVerifierActive -QueryOutput $goodQuery2025 -RequiredMask ([uint32]0x021a4bbb)

foreach ($badCase in @(
    @{ Name = 'empty'; Out = ''; Mask = [uint32]0x020209bb; ExpectedError = 'did not contain Verifier Flags' },
    @{ Name = 'missing-ci-bit'; Out = "Verifier Flags: 0x001209bb`n    [ ] 0x02000000 Code integrity checks.`n    MODULE: dokan3.sys (load: 1 / unload: 0)`n"; Mask = [uint32]0x020209bb; ExpectedError = 'missing required bits' },
    @{ Name = 'unchecked-force-pending-line'; Out = ($goodQuery2016 -replace '\[X\] 0x00000200', '[ ] 0x00000200'); Mask = [uint32]0x02024bbb; ExpectedError = 'did not show \[X\] 0x00000200 enabled' },
    @{ Name = 'missing-per-os-ddi'; Out = $goodQuery2016; Mask = [uint32]0x021a4bbb; ExpectedError = 'missing required bits' },
    @{ Name = 'dropped-standard'; Out = "Verifier Flags: 0x02000000`n    [X] 0x02000000 Code integrity checks.`n    MODULE: dokan3.sys (load: 1 / unload: 0)`n"; Mask = [uint32]0x020209bb; ExpectedError = 'missing required bits' },
    @{ Name = 'missing-module'; Out = ($goodQuery2025 -replace 'dokan3\.sys', 'other.sys'); Mask = [uint32]0x021a4bbb; ExpectedError = 'not monitoring dokan3\.sys' }
)) {
    $errMsg = $null
    try { Assert-DriverVerifierActive -QueryOutput $badCase.Out -RequiredMask $badCase.Mask } catch { $errMsg = $_.Exception.Message }
    if ($null -eq $errMsg) { throw "Assert-DriverVerifierActive unexpectedly accepted $($badCase.Name)" }
    if ($errMsg -notmatch $badCase.ExpectedError) { throw "Assert-DriverVerifierActive ($($badCase.Name)) threw unexpected error '$errMsg' (expected /$($badCase.ExpectedError)/)" }
}
Write-Output 'verifier_helpers.ps1 Assert-DriverVerifierActive unit tests passed.'

# 2d. Session-0 -> Session-1 trampoline (scripts/ci/vm/run_guest_tests.ps1),
#     shard partition contract, build helpers, & .ps1 syntax checks
foreach ($psFile in @(
    'scripts/ci/vm/provisioning/provision_guest.ps1',
    'scripts/ci/vm/os/server2016.provision.ps1',
    'scripts/ci/vm/os/win11-26h2.provision.ps1',
    'scripts/ci/vm/run_guest_tests.ps1',
    'scripts/ci/vm/run_guest_bench.ps1',
    'scripts/ci/vm/collect_guest_diagnostics.ps1',
    'scripts/ci/analyze_crash_dumps.ps1',
    'scripts/ci/build_and_package.ps1',
    'scripts/ci/build_bench_payload.ps1',
    'scripts/ci/build_test_tools.ps1',
    'scripts/build.ps1',
    'scripts/build_and_release.ps1',
    'scripts/build_bench.ps1',
    'scripts/build_driver_test.ps1',
    'scripts/build_fstest.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/run_bench.ps1',
    'scripts/set_assembly_version.ps1',
    'scripts/sign.ps1',
    'scripts/sonar-build.ps1',
    'dokan_fuse/build.ps1',
    'chocolatey/package.ps1',
    'chocolatey/release.ps1'
)) {
    $parseErrors = $null
    [void][System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $psFile).Path, [ref]$null, [ref]$parseErrors)
    if ($parseErrors.Count -gt 0) {
        throw "Parse error(s) in ${psFile}: $(($parseErrors | ForEach-Object { $_.Message }) -join '; ')"
    }
}

# Standalone local-release scripts must never reference CI/GitHub Actions env vars (see RELEASING.md).
function Find-CiEnvVarViolation {
    param([Parameter(Mandatory = $true)][string]$FilePath)
    $ast = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path -LiteralPath $FilePath).Path, [ref]$null, [ref]$null)
    $hits = @()
    $hits += $ast.FindAll({
        param($node)
        if ($node -is [System.Management.Automation.Language.VariableExpressionAst]) {
            $vp = $node.VariablePath
            if ($vp.IsDriveQualified -and $vp.DriveName -ieq 'env') {
                $name = $vp.UserPath -replace '^env:', ''
                return ($name -ieq 'CI' -or $name -ilike 'GITHUB_*' -or $name -ilike 'RUNNER_*')
            }
        }
        return $false
    }, $true) | ForEach-Object { $_.Extent.Text }
    $hits += $ast.FindAll({
        param($node)
        if ($node -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -and
            $node.Member -is [System.Management.Automation.Language.StringConstantExpressionAst] -and
            $node.Member.Value -ieq 'GetEnvironmentVariable') {
            return ($node.Extent.Text -match '(?i)[''"](CI|GITHUB_[^''"]*|RUNNER_[^''"]*)[''"]')
        }
        return $false
    }, $true) | ForEach-Object { $_.Extent.Text }
    $hits += $ast.FindAll({
        param($node)
        if ($node -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
            return ($node.Value -match '(?i)^env:\\?(CI$|GITHUB_|RUNNER_)')
        }
        return $false
    }, $true) | ForEach-Object { $_.Extent.Text }
    return @($hits)
}

$badCiFixture = Join-Path -Path $workDir -ChildPath 'bad_ci_env_fixture.ps1'
[System.IO.File]::WriteAllText($badCiFixture, "`$x = `$env:GITHUB_SHA`n`$y = [Environment]::GetEnvironmentVariable('CI')`n`$z = Test-Path Env:RUNNER_OS`n`$ok = `$obj.`$dynMethod()`n", [System.Text.Encoding]::ASCII)
$fixtureHits = @(Find-CiEnvVarViolation -FilePath $badCiFixture)
if ($fixtureHits.Count -ne 3) {
    throw "Find-CiEnvVarViolation positive fixture expected 3 hits, got $($fixtureHits.Count): $($fixtureHits -join ', ')"
}

foreach ($releaseScript in @(
    'scripts/build_and_release.ps1',
    'scripts/set_assembly_version.ps1',
    'scripts/build.ps1',
    'scripts/build_helper.ps1',
    'scripts/sign.ps1',
    'dokan_fuse/build.ps1',
    'chocolatey/package.ps1',
    'chocolatey/release.ps1'
)) {
    $violations = @(Find-CiEnvVarViolation -FilePath $releaseScript)
    if ($violations.Count -gt 0) {
        throw "Standalone release script '${releaseScript}' references CI environment variable(s): $($violations -join ', ')"
    }
}
Write-Output 'Standalone local-release script CI-independence checks passed.'

# Shared helpers in scripts/build_helper.ps1
Invoke-Expression (Import-AstFunction -FilePath 'scripts/build_helper.ps1' -FunctionName 'Test-NuGetPackagesComplete')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/build_helper.ps1' -FunctionName 'Get-DokanFuseToolchainStatus')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/build_helper.ps1' -FunctionName 'Resolve-SevenZipPath')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/build_helper.ps1' -FunctionName 'Get-DokanCabEntries')
$nugetTestDir = Join-Path -Path $workDir -ChildPath 'nuget_pkg_check'
$nugetPkgRoot = Join-Path -Path $nugetTestDir -ChildPath 'packages'
New-Item -ItemType Directory -Force -Path $nugetPkgRoot | Out-Null
$nugetCfg = Join-Path -Path $nugetTestDir -ChildPath 'packages.config'
[System.IO.File]::WriteAllText($nugetCfg, '<?xml version="1.0"?><packages><package id="PkgA" version="1.0.0" /><package id="PkgB" version="2.0.0" /></packages>', [System.Text.Encoding]::ASCII)
if (Test-NuGetPackagesComplete -PackagesConfigPath $nugetCfg -PackagesDirectory $nugetPkgRoot) {
    throw 'Test-NuGetPackagesComplete unexpectedly returned true for empty packages dir'
}
New-Item -ItemType Directory -Force -Path (Join-Path $nugetPkgRoot 'PkgA.0.9.0') | Out-Null
[System.IO.File]::WriteAllText((Join-Path $nugetPkgRoot 'PkgA.0.9.0/marker.txt'), 'old', [System.Text.Encoding]::ASCII)
New-Item -ItemType Directory -Force -Path (Join-Path $nugetPkgRoot 'PkgB.2.0.0') | Out-Null
[System.IO.File]::WriteAllText((Join-Path $nugetPkgRoot 'PkgB.2.0.0/marker.txt'), 'ok', [System.Text.Encoding]::ASCII)
if (Test-NuGetPackagesComplete -PackagesConfigPath $nugetCfg -PackagesDirectory $nugetPkgRoot) {
    throw 'Test-NuGetPackagesComplete unexpectedly returned true for stale package version'
}
New-Item -ItemType Directory -Force -Path (Join-Path $nugetPkgRoot 'PkgA.1.0.0') | Out-Null
if (Test-NuGetPackagesComplete -PackagesConfigPath $nugetCfg -PackagesDirectory $nugetPkgRoot) {
    throw 'Test-NuGetPackagesComplete unexpectedly returned true for empty package subdirectory'
}
[System.IO.File]::WriteAllText((Join-Path $nugetPkgRoot 'PkgA.1.0.0/marker.txt'), 'ok', [System.Text.Encoding]::ASCII)
if (-not (Test-NuGetPackagesComplete -PackagesConfigPath $nugetCfg -PackagesDirectory $nugetPkgRoot)) {
    throw 'Test-NuGetPackagesComplete unexpectedly returned false when all packages were present'
}

# Get-DokanFuseToolchainStatus and Resolve-SevenZipPath
$helperEnvBackup = @{
    CYGWIN_INST_DIR = $env:CYGWIN_INST_DIR
    MSYS2_INST_DIR  = $env:MSYS2_INST_DIR
    ProgramFiles    = $env:ProgramFiles
}
try {
    $fakeTools = Join-Path -Path $workDir -ChildPath 'fake_tools'
    $fakeCyg = Join-Path -Path $fakeTools -ChildPath 'cygwin64'
    $fakeMsys = Join-Path -Path $fakeTools -ChildPath 'msys64'
    $fakePf = Join-Path -Path $fakeTools -ChildPath 'pf'
    $env:CYGWIN_INST_DIR = $fakeCyg
    $env:MSYS2_INST_DIR = $fakeMsys
    $env:ProgramFiles = $fakePf
    $stEmpty = Get-DokanFuseToolchainStatus
    if ($stEmpty.HasCygwin -or $stEmpty.HasMsys2) {
        throw 'Get-DokanFuseToolchainStatus unexpectedly reported toolchains present'
    }
    New-Item -ItemType Directory -Force -Path ([System.IO.Path]::Combine($fakeCyg, 'bin')), ([System.IO.Path]::Combine($fakeMsys, 'usr', 'bin')), ([System.IO.Path]::Combine($fakeMsys, 'ucrt64', 'bin')), ([System.IO.Path]::Combine($fakeMsys, 'mingw32', 'bin')) | Out-Null
    [System.IO.File]::WriteAllText([System.IO.Path]::Combine($fakeCyg, 'bin', 'bash.exe'), '', [System.Text.Encoding]::ASCII)
    [System.IO.File]::WriteAllText([System.IO.Path]::Combine($fakeMsys, 'ucrt64', 'bin', 'gcc.exe'), '', [System.Text.Encoding]::ASCII)
    [System.IO.File]::WriteAllText([System.IO.Path]::Combine($fakeMsys, 'mingw32', 'bin', 'gcc.exe'), '', [System.Text.Encoding]::ASCII)
    [System.IO.File]::WriteAllText([System.IO.Path]::Combine($fakeMsys, 'usr', 'bin', 'make.exe'), '', [System.Text.Encoding]::ASCII)
    $stNoBash = Get-DokanFuseToolchainStatus
    if (-not $stNoBash.HasCygwin -or $stNoBash.HasMsys2) {
        throw 'Get-DokanFuseToolchainStatus must require MSYS2 usr/bin/bash.exe'
    }
    [System.IO.File]::WriteAllText([System.IO.Path]::Combine($fakeMsys, 'usr', 'bin', 'bash.exe'), '', [System.Text.Encoding]::ASCII)
    $stFull = Get-DokanFuseToolchainStatus
    if (-not ($stFull.HasCygwin -and $stFull.HasMsys2)) {
        throw 'Get-DokanFuseToolchainStatus failed to detect complete toolchains'
    }
    Remove-Item -LiteralPath ([System.IO.Path]::Combine($fakeMsys, 'ucrt64', 'bin', 'gcc.exe')) -Force
    $stMissingGcc = Get-DokanFuseToolchainStatus
    if ($stMissingGcc.HasMsys2) {
        throw 'Get-DokanFuseToolchainStatus must require MSYS2 UCRT64/MINGW32 gcc and make, not just bash.exe'
    }
    if (-not (Get-Command 7z.exe -CommandType Application -ErrorAction SilentlyContinue)) {
        $missing7zThrew = $false
        try { [void](Resolve-SevenZipPath) } catch { $missing7zThrew = $true }
        if (-not $missing7zThrew) { throw 'Resolve-SevenZipPath unexpectedly succeeded when 7z.exe was absent' }
        $fake7zDir = Join-Path -Path $fakePf -ChildPath '7-Zip'
        New-Item -ItemType Directory -Force -Path $fake7zDir | Out-Null
        $fake7z = Join-Path -Path $fake7zDir -ChildPath '7z.exe'
        [System.IO.File]::WriteAllText($fake7z, '', [System.Text.Encoding]::ASCII)
        if ((Resolve-SevenZipPath) -ne $fake7z) { throw 'Resolve-SevenZipPath did not return ProgramFiles fallback' }
    }
} finally {
    foreach ($k in $helperEnvBackup.Keys) {
        if ($null -eq $helperEnvBackup[$k]) { Remove-Item "Env:\$k" -ErrorAction SilentlyContinue } else { Set-Item "Env:\$k" $helperEnvBackup[$k] }
    }
}

# dokan_wix/dokan.ddf contract vs Dokan.props and WiX manifests
$propsXml = [xml](Get-Content -LiteralPath 'Dokan.props')
$apiVer = $propsXml.SelectSingleNode('//*[local-name()="DOKANAPIVersion"]').InnerText.Trim()
$cabSections = Get-DokanCabEntries -DdfPath 'dokan_wix/dokan.ddf'
$expectedCab = @{
    Releasex64   = @("x64\Release\Driver\sys\dokan.inf", "x64\Release\Driver\sys\dokan${apiVer}.sys", "x64\Release\Driver\sys\dokan${apiVer}.cat", "x64\Release\Driver\dokan${apiVer}.pdb")
    ReleaseARM64 = @("ARM64\Release\Driver\sys\dokan.inf", "ARM64\Release\Driver\sys\dokan${apiVer}.sys", "ARM64\Release\Driver\sys\dokan${apiVer}.cat", "ARM64\Release\Driver\dokan${apiVer}.pdb")
    Debugx64     = @("x64\Debug\Driver\sys\dokan.inf", "x64\Debug\Driver\sys\dokan${apiVer}.sys", "x64\Debug\Driver\sys\dokan${apiVer}.cat", "x64\Debug\Driver\dokan${apiVer}.pdb")
    DebugARM64   = @("ARM64\Debug\Driver\sys\dokan.inf", "ARM64\Debug\Driver\sys\dokan${apiVer}.sys", "ARM64\Debug\Driver\sys\dokan${apiVer}.cat", "ARM64\Debug\Driver\dokan${apiVer}.pdb")
}
if ($cabSections.Count -ne $expectedCab.Count) {
    throw "Unexpected section count in dokan_wix/dokan.ddf: $($cabSections.Keys -join ', ')"
}
foreach ($sec in $expectedCab.Keys) {
    if (-not $cabSections.ContainsKey($sec) -or (($cabSections[$sec] -join '|') -ne ($expectedCab[$sec] -join '|'))) {
        throw "dokan_wix/dokan.ddf mismatch in section '$sec': got '$($cabSections[$sec] -join '|')'"
    }
}
foreach ($arch in @('x64', 'ARM64')) {
    $wxsRaw = Get-Content -LiteralPath "dokan_wix/Dokan_${arch}.wxs" -Raw
    foreach ($needle in @(
        "..\${arch}\`$(var.Configuration)\Driver\sys\dokan`$(var.MajorVersion).sys",
        "..\${arch}\`$(var.Configuration)\Driver\sys\dokan`$(var.MajorVersion).cat",
        "..\${arch}\`$(var.Configuration)\Driver\sys\dokan.inf",
        "..\${arch}\`$(var.Configuration)\Driver\dokan`$(var.MajorVersion).pdb"
    )) {
        if (-not $wxsRaw.Contains($needle)) {
            throw "dokan_wix/Dokan_${arch}.wxs is missing expected driver source '$needle'"
        }
    }
}
Write-Output 'build_helper.ps1 and dokan_wix/dokan.ddf unit tests passed.'

# scripts/sign.ps1 explicit-file signing behavior (EV -CertThumbprint, default timestamping, dual-sign)
$signTestDir = Join-Path -Path $workDir -ChildPath 'sign_ps1_test'
New-Item -ItemType Directory -Force -Path $signTestDir | Out-Null
$mockSignLog = Join-Path -Path $signTestDir -ChildPath 'calls.log'
$mockSignTool = Join-Path -Path $signTestDir -ChildPath 'mock-signtool.sh'
$mockCab = Join-Path -Path $signTestDir -ChildPath 'Dokan.cab'
[System.IO.File]::WriteAllText($mockCab, 'cab', [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($mockSignTool, "#!/bin/sh`nprintf '%s\n' `"`$*`" >> `"$mockSignLog`"`n", [System.Text.Encoding]::ASCII)
& /bin/chmod +x $mockSignTool
$signEnvBackup = @{
    SIGNTOOL             = $env:SIGNTOOL
    SHA1_CERTTHUMBPRINT  = $env:SHA1_CERTTHUMBPRINT
    SHA2_CERTTHUMBPRINT  = $env:SHA2_CERTTHUMBPRINT
    DOKAN_TIMESTAMP_URL  = $env:DOKAN_TIMESTAMP_URL
    DOKAN_SKIP_TIMESTAMP = $env:DOKAN_SKIP_TIMESTAMP
}
try {
    $env:SIGNTOOL = $mockSignTool
    Remove-Item Env:\SHA1_CERTTHUMBPRINT, Env:\SHA2_CERTTHUMBPRINT, Env:\DOKAN_TIMESTAMP_URL, Env:\DOKAN_SKIP_TIMESTAMP -ErrorAction SilentlyContinue
    $noThumbThrew = $false
    try { & (Resolve-Path 'scripts/sign.ps1').Path -Files $mockCab } catch { $noThumbThrew = $true }
    if (-not $noThumbThrew) { throw 'sign.ps1 unexpectedly succeeded without SHA2_CERTTHUMBPRINT or -CertThumbprint' }

    $env:SHA1_CERTTHUMBPRINT = 'AAA111'
    $env:SHA2_CERTTHUMBPRINT = 'BBB222'
    $env:DOKAN_TIMESTAMP_URL = 'http://tsa.example.test'
    & (Resolve-Path 'scripts/sign.ps1').Path -Sha2Only -CertThumbprint 'EV999' -Files $mockCab
    $evCalls = @(Get-Content -LiteralPath $mockSignLog)
    if ($evCalls.Count -ne 1 -or $evCalls[0] -ne "sign /v /fd sha256 /tr http://tsa.example.test /td sha256 /sha1 EV999 $mockCab") {
        throw "Unexpected EV sign.ps1 invocation: $($evCalls -join ' || ')"
    }

    Remove-Item -LiteralPath $mockSignLog -Force
    Remove-Item Env:\DOKAN_TIMESTAMP_URL -ErrorAction SilentlyContinue
    & (Resolve-Path 'scripts/sign.ps1').Path -Files $mockCab
    $dualCalls = @(Get-Content -LiteralPath $mockSignLog)
    if ($dualCalls.Count -ne 2 -or
        $dualCalls[0] -ne "sign /v /fd sha1 /sha1 AAA111 /t http://timestamp.digicert.com $mockCab" -or
        $dualCalls[1] -ne "sign /v /fd sha256 /as /tr http://timestamp.digicert.com /td sha256 /sha1 BBB222 $mockCab") {
        throw "Unexpected dual-sign sign.ps1 invocations: $($dualCalls -join ' || ')"
    }
} finally {
    foreach ($k in $signEnvBackup.Keys) {
        if ($null -eq $signEnvBackup[$k]) { Remove-Item "Env:\$k" -ErrorAction SilentlyContinue } else { Set-Item "Env:\$k" $signEnvBackup[$k] }
    }
}
Write-Output 'scripts/sign.ps1 unit tests passed.'

# Benchmark harness pure helper unit tests (scripts/run_bench.ps1 & scripts/ci/vm/run_guest_bench.ps1)
Invoke-Expression (Import-AstFunction -FilePath 'scripts/run_bench.ps1' -FunctionName 'Get-NormalizedUniquePath')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/run_bench.ps1' -FunctionName 'Test-HasComparableBenchPair')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/run_bench.ps1' -FunctionName 'Resolve-BenchRoundCount')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/run_bench.ps1' -FunctionName 'Get-BenchRoundTargetOrder')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_bench.ps1' -FunctionName 'Add-OptionalBenchParam')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_bench.ps1' -FunctionName 'Get-RunBenchParameterMap')

$normEmpty = @(Get-NormalizedUniquePath -Paths @($null, '', '   '))
if ($normEmpty.Count -ne 0) { throw "Expected 0 normalized paths, got $($normEmpty.Count)" }
$normDedup = @(Get-NormalizedUniquePath -Paths @($null, 'C:\', 'C:\Dokan\v2\', 'c:\dokan\v2', '  C:\Dokan\v2/  '))
if (($normDedup -join '|') -ne 'C:\|C:\Dokan\v2') { throw "Unexpected normalized paths: $($normDedup -join '|')" }

if (Test-HasComparableBenchPair -Stems @()) { throw 'Empty stems should not be comparable' }
if (Test-HasComparableBenchPair -Stems @('', 'ntfs')) { throw 'Single valid stem should not be comparable' }
if (Test-HasComparableBenchPair -Stems @('dokan3_memfs', 'dokan3_mirror')) { throw 'Unpaired memfs+mirror should not be comparable' }
if (-not (Test-HasComparableBenchPair -Stems @('ntfs', 'dokan3_memfs'))) { throw 'ntfs + dokan3_memfs should be comparable' }
if (-not (Test-HasComparableBenchPair -Stems @('dokan2_memfs', 'dokan3_memfs'))) { throw 'v2 + v3 memfs should be comparable' }
if (-not (Test-HasComparableBenchPair -Stems @('dokan3_mirror', 'dokan3_mirror_cache'))) { throw 'v3 mirror + extra should be comparable' }

$cfgObj = '{"profile":"quick","targets":["ntfs","dokan2_memfs","dokan3_memfs"],"filter":"meta.*","reps":5,"warmup_reps":1,"target_rep_ms":100,"io_file_mb":8,"seed":"0x1234","memfs_case_insensitive":true,"mirror_impersonate":false,"dokan3_memfs_extra_args":["/i","10000"],"dokan3_mirror_extra_args":[],"extra_target_label":"ab"}' | ConvertFrom-Json
$parsedBench = Get-RunBenchParameterMap -Config $cfgObj
if (-not $parsedBench['EnsureDokan2']) { throw 'Expected EnsureDokan2=true when dokan2_memfs is requested' }
if (-not $parsedBench['MemfsCaseInsensitive']) { throw 'Expected MemfsCaseInsensitive=true' }
if ($parsedBench.ContainsKey('MirrorImpersonate')) { throw 'Unexpected MirrorImpersonate when false' }
if (($parsedBench['Dokan3MemfsExtraArgs'] -join ' ') -ne '/i 10000') { throw 'Unexpected Dokan3MemfsExtraArgs' }
if ($parsedBench['ExtraTargetLabel'] -ne 'ab') { throw 'Unexpected ExtraTargetLabel' }

$cfgNoV2 = '{"profile":"standard","targets":["ntfs","dokan3_mirror"],"filter":"","reps":null,"warmup_reps":null,"target_rep_ms":null,"io_file_mb":null,"seed":"","memfs_case_insensitive":false,"mirror_impersonate":true,"dokan3_memfs_extra_args":[],"dokan3_mirror_extra_args":[],"extra_target_label":"extra"}' | ConvertFrom-Json
$parsedNoV2 = Get-RunBenchParameterMap -Config $cfgNoV2
if ($parsedNoV2.ContainsKey('EnsureDokan2')) { throw 'Unexpected EnsureDokan2 when no dokan2_* targets requested' }
if (-not $parsedNoV2['MirrorImpersonate']) { throw 'Expected MirrorImpersonate=true' }
if ((Resolve-BenchRoundCount -RequestedRounds 0 -TargetList @('ntfs')) -ne 1) { throw 'Single target should default to 1 round' }
if ((Resolve-BenchRoundCount -RequestedRounds 0 -TargetList @('ntfs', 'dokan3_memfs')) -ne 6) { throw 'Multi-target should default to 6 rounds' }
if ((Resolve-BenchRoundCount -RequestedRounds 0 -TargetList @('dokan3_memfs') -HasMemfsExtra $true) -ne 6) { throw 'Single target with extra A/B args should default to 6 rounds' }
if ((Resolve-BenchRoundCount -RequestedRounds 3 -TargetList @('ntfs', 'dokan3_memfs')) -ne 3) { throw 'Explicit -Rounds should override default' }
$oddOrder = (Get-BenchRoundTargetOrder -TargetList @('ntfs', 'dokan2_memfs', 'dokan2_mirror', 'dokan3_memfs', 'dokan3_mirror') -RoundIndex 1) -join ','
$evenOrder = (Get-BenchRoundTargetOrder -TargetList @('ntfs', 'dokan2_memfs', 'dokan2_mirror', 'dokan3_memfs', 'dokan3_mirror') -RoundIndex 2) -join ','
if ($oddOrder -ne 'ntfs,dokan2_memfs,dokan3_memfs,dokan2_mirror,dokan3_mirror') { throw "Unexpected odd round order: $oddOrder" }
if ($evenOrder -ne 'dokan3_mirror,dokan2_mirror,dokan3_memfs,dokan2_memfs,ntfs') { throw "Unexpected even round order: $evenOrder" }
$mixedOrder = (Get-BenchRoundTargetOrder -TargetList @('NTFS', 'dokan3_memfs') -RoundIndex 1) -join ','
if ($mixedOrder -ne 'ntfs,dokan3_memfs') { throw "Mixed-case targets should not duplicate: $mixedOrder" }
Write-Output 'run_bench.ps1 and run_guest_bench.ps1 helper unit tests passed.'

# Shard partition invariant: shard1 U shard2 U ... == all with zero duplicates
$guestAst = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path 'scripts/ci/vm/run_guest_tests.ps1').Path, [ref]$null, [ref]$null)
$mirrorAst = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path 'samples/mirror_test.ps1').Path, [ref]$null, [ref]$null)
$mirrorAllConfigs = @()
$configsAssign = $mirrorAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
    $n.Left.Extent.Text -eq '$Configs'
}, $true)
if ($null -eq $configsAssign) { throw 'Could not find $Configs in samples/mirror_test.ps1' }
foreach ($kv in $configsAssign.Right.FindAll({
    param($n)
    $n -is [System.Management.Automation.Language.HashtableAst]
}, $true)) {
    foreach ($pair in $kv.KeyValuePairs) {
        if ($pair.Item1.SafeGetValue() -eq 'Name') {
            $mirrorAllConfigs += $pair.Item2.PipelineElements[0].Expression.SafeGetValue()
        }
    }
}
if ($mirrorAllConfigs.Count -lt 6) { throw "Expected >= 6 mirror configs, got $($mirrorAllConfigs.Count)" }

$guestText = Get-Content -LiteralPath (Resolve-Path 'scripts/ci/vm/run_guest_tests.ps1').Path -Raw
$ntfsGateMatch = [regex]::Match($guestText, "if\s*\(\`$Shard\s+-in\s+@\('all',\s*'(shard\d+)'\)\)")
if (-not $ntfsGateMatch.Success) { throw 'Could not find real NTFS --strict shard gate condition in run_guest_tests.ps1' }
$ntfsGateShard = $ntfsGateMatch.Groups[1].Value

$shardSwitch = $guestAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.SwitchStatementAst] -and
    $n.Condition.Extent.Text -eq '$Shard'
}, $true)
if ($null -eq $shardSwitch) { throw 'Could not find switch ($Shard) in run_guest_tests.ps1' }

$shardItems = @{}
foreach ($clause in $shardSwitch.Clauses) {
    $key = $clause.Item1.SafeGetValue()
    $cmds = $clause.Item2.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true)
    $items = @()
    foreach ($cmd in $cmds) {
        $cmdText = $cmd.Extent.Text
        if ($cmdText -match 'memfs_test\.ps1') {
            $matchedMemfs = $false
            if ($cmdText -match '\$memfsX64') { $items += 'memfs:x64'; $matchedMemfs = $true }
            if ($cmdText -match '\$memfsX86') { $items += 'memfs:x86'; $matchedMemfs = $true }
            if (-not $matchedMemfs) {
                if ($cmdText -match '-Memfs\s+\$memfs\b') { $items += @('memfs:x64', 'memfs:x86') }
                else { throw "Unrecognized memfs invocation in ${key}: $cmdText" }
            }
        } elseif ($cmdText -match 'mirror_test\.ps1') {
            $arch = if ($cmdText -match '\$mirrorX64') { 'x64' } elseif ($cmdText -match '\$mirrorX86') { 'x86' } else { throw "Unrecognized mirror arch in ${key}: $cmdText" }
            $cfgMatch = [regex]::Match($cmdText, '-ConfigNames\s+@\(([^)]+)\)')
            if ($cfgMatch.Success) {
                $cfgs = @([regex]::Matches($cfgMatch.Groups[1].Value, "'([^']+)'") | ForEach-Object { $_.Groups[1].Value })
            } else {
                $cfgs = $mirrorAllConfigs
            }
            foreach ($cfg in $cfgs) { $items += "mirror:${arch}:${cfg}" }
        }
    }
    $shardItems[$key] = $items
}
if (-not $shardItems.ContainsKey('all')) { throw 'switch ($Shard) is missing an ''all'' clause' }
if (-not $shardItems.ContainsKey($ntfsGateShard)) { throw "ntfs_strict gate shard '$ntfsGateShard' not found in switch (`$Shard)" }
$shardItems[$ntfsGateShard] += 'ntfs_strict'
$shardItems['all'] += 'ntfs_strict'
$driverGateMatch = [regex]::Match($guestText, "if\s*\(\`$Shard\s+-in\s+@\('all',\s*'(shard\d+)',\s*'driver'\)\)")
if (-not $driverGateMatch.Success) { throw 'Could not find driver_test shard gate condition in run_guest_tests.ps1' }
$driverGateShard = $driverGateMatch.Groups[1].Value
if (-not $shardItems.ContainsKey($driverGateShard)) { throw "driver_test gate shard '$driverGateShard' not found in switch (`$Shard)" }
$shardItems[$driverGateShard] += 'driver_test'
$shardItems['all'] += 'driver_test'
$shardKeys = @($shardItems.Keys | Where-Object { $_ -ne 'all' } | Sort-Object)
if ($shardKeys.Count -lt 1) { throw 'No non-all shards found in switch ($Shard)' }
$shardParam = $guestAst.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'Shard' } | Select-Object -First 1
if ($null -eq $shardParam) { throw 'Could not find $Shard parameter in run_guest_tests.ps1' }
$validateSetAttr = $shardParam.Attributes | Where-Object { $_.TypeName.Name -eq 'ValidateSet' } | Select-Object -First 1
if ($null -eq $validateSetAttr) { throw 'Could not find [ValidateSet] on $Shard in run_guest_tests.ps1' }
$validateSetShards = @($validateSetAttr.PositionalArguments | ForEach-Object { $_.SafeGetValue() } | Where-Object { $_ -match '^shard\d+$' } | Sort-Object)
if (($validateSetShards -join ',') -ne ($shardKeys -join ',')) {
    throw "run_guest_tests.ps1 ValidateSet shards ($($validateSetShards -join ',')) != switch (`$Shard) keys ($($shardKeys -join ','))"
}
$wfText = Get-Content -LiteralPath (Resolve-Path '.github/workflows/build-and-test.yml').Path -Raw
$wfShardMatches = [regex]::Matches($wfText, '(?m)^\s+shard:\s*\[([^\]]+)\]')
if ($wfShardMatches.Count -ne 5) { throw "Expected 5 per-OS matrix shard lists in .github/workflows/build-and-test.yml, got $($wfShardMatches.Count)" }
foreach ($m in $wfShardMatches) {
    $wfShards = @($m.Groups[1].Value -split ',' | ForEach-Object { $_.Trim().Trim("'", '"') } | Where-Object { $_ } | Sort-Object)
    if (($wfShards -join ',') -ne ($shardKeys -join ',')) {
        throw "build-and-test.yml matrix shard list ($($wfShards -join ',')) != switch (`$Shard) keys ($($shardKeys -join ','))"
    }
}

$combined = @()
foreach ($sk in $shardKeys) { $combined += @($shardItems[$sk]) }
$combinedSorted = @($combined | Sort-Object)
$uniqueSorted = @($combined | Sort-Object -Unique)
$allSorted = @($shardItems['all'] | Sort-Object)
if ($combinedSorted.Count -ne $uniqueSorted.Count) {
    throw "Duplicate mount(s) across shards ($($shardKeys -join ', ')): $($combinedSorted -join ', ')"
}
if (($combinedSorted -join ',') -ne ($allSorted -join ',')) {
    throw "Union of ($($shardKeys -join ', ')) ($($combinedSorted -join ',')) != all ($($allSorted -join ','))"
}
$ciMirrorCfgs = @($allSorted | Where-Object { $_ -like 'mirror:*' } | ForEach-Object { ($_ -split ':')[2] } | Sort-Object -Unique)
$unknownMirrorCfgs = @($ciMirrorCfgs | Where-Object { $_ -notin $mirrorAllConfigs })
if ($unknownMirrorCfgs.Count -gt 0) {
    throw "run_guest_tests.ps1 references unknown mirror_test.ps1 config(s): $($unknownMirrorCfgs -join ', ')"
}
$ciMirrorX64Cfgs = @($allSorted | Where-Object { $_ -like 'mirror:x64:*' } | ForEach-Object { ($_ -split ':')[2] } | Sort-Object -Unique)
$manualOnlyMirrorCfgs = @('driveRemovable')
$omittedMirrorX64 = @($mirrorAllConfigs | Where-Object { $_ -notin $ciMirrorX64Cfgs } | Sort-Object)
if (($omittedMirrorX64 -join ',') -ne (($manualOnlyMirrorCfgs | Sort-Object) -join ',')) {
    throw "Unexpected mirror_test.ps1 x64 configs omitted from CI: ($($omittedMirrorX64 -join ',')) != expected manual-only ($($manualOnlyMirrorCfgs -join ','))"
}
Write-Output 'run_guest_tests.ps1 shard partition contract tests passed.'

# build_test_tools.ps1 -Component contract (all/fstest/driver_test, default all, [CmdletBinding()], param guards)
$bttPath = (Resolve-Path 'scripts/ci/build_test_tools.ps1').Path
$bttAst = [System.Management.Automation.Language.Parser]::ParseFile($bttPath, [ref]$null, [ref]$null)
$compParam = $bttAst.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'Component' } | Select-Object -First 1
if ($null -eq $compParam) { throw 'Could not find $Component parameter in build_test_tools.ps1' }
if ($compParam.DefaultValue.SafeGetValue() -ne 'all') { throw 'build_test_tools.ps1 $Component must default to all' }
$compSet = $compParam.Attributes | Where-Object { $_.TypeName.Name -eq 'ValidateSet' } | Select-Object -First 1
$compVals = @($compSet.PositionalArguments | ForEach-Object { $_.SafeGetValue() } | Sort-Object)
if (($compVals -join ',') -ne 'all,driver_test,fstest') {
    throw "Unexpected build_test_tools.ps1 -Component ValidateSet: $($compVals -join ',')"
}
foreach ($reqComp in @('all', 'fstest')) {
    $bttErr = $null
    try { & $bttPath -Component $reqComp } catch { $bttErr = $_.Exception.Message }
    if ($bttErr -notmatch '-BuildNumber is required') {
        throw "Expected -BuildNumber guard for build_test_tools.ps1 -Component $reqComp, got '$bttErr'"
    }
}
$fsTestOnlyCases = [ordered]@{
    BuildNumber      = 1
    ReleaseDir       = 'x'
    PrebuiltBinDir   = 'x'
    PrebuiltCacheHit = $true
    SavePrebuiltBin  = $true
    ArtifactPrefix   = 'pr-1-'
}
foreach ($entry in $fsTestOnlyCases.GetEnumerator()) {
    $bttArgs = @{ Component = 'driver_test' }
    $bttArgs[$entry.Key] = $entry.Value
    $bttErr = $null
    try { & $bttPath @bttArgs } catch { $bttErr = $_.Exception.Message }
    if ($bttErr -notmatch "-$([regex]::Escape($entry.Key)) cannot be used") {
        throw "Expected -$($entry.Key) guard for build_test_tools.ps1 -Component driver_test, got '$bttErr'"
    }
}
$driverTestOnlyCases = [ordered]@{
    DriverTestPrebuiltBinDir   = 'x'
    DriverTestPrebuiltCacheHit = $true
    SaveDriverTestPrebuiltBin  = $true
}
foreach ($entry in $driverTestOnlyCases.GetEnumerator()) {
    $bttArgs = @{ Component = 'fstest'; BuildNumber = 1 }
    $bttArgs[$entry.Key] = $entry.Value
    $bttErr = $null
    try { & $bttPath @bttArgs } catch { $bttErr = $_.Exception.Message }
    if ($bttErr -notmatch "-$([regex]::Escape($entry.Key)) cannot be used") {
        throw "Expected -$($entry.Key) guard for build_test_tools.ps1 -Component fstest, got '$bttErr'"
    }
}
$bttEx = $null
try { & $bttPath -Component driver_test -NoSuchParam } catch { $bttEx = $_.Exception }
if ($bttEx -isnot [System.Management.Automation.ParameterBindingException] -or $bttEx.Message -notmatch 'NoSuchParam') {
    throw "Expected ParameterBindingException for unknown -NoSuchParam on build_test_tools.ps1, got '$bttEx'"
}
Write-Output 'build_test_tools.ps1 -Component contract tests passed.'

# scripts/set_assembly_version.ps1: verify tracked .rc manifest stays in sync with git ls-files '*.rc'
$savScriptPath = (Resolve-Path 'scripts/set_assembly_version.ps1').Path
$savAst = [System.Management.Automation.Language.Parser]::ParseFile($savScriptPath, [ref]$null, [ref]$null)
$rcAssign = $savAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
    $n.Left.Extent.Text -eq '$script:ResourceFiles'
}, $true)
if ($null -eq $rcAssign) { throw 'Could not find $script:ResourceFiles in scripts/set_assembly_version.ps1' }
$declaredRcs = @($rcAssign.Right.FindAll({
    param($n)
    $n -is [System.Management.Automation.Language.StringConstantExpressionAst]
}, $true) | ForEach-Object { $_.Value } | Sort-Object)
$trackedRcs = @(& git ls-files '*.rc' | Sort-Object)
if (($declaredRcs -join ',') -ne ($trackedRcs -join ',')) {
    throw "set_assembly_version.ps1 ResourceFiles ($($declaredRcs -join ',')) != git ls-files '*.rc' ($($trackedRcs -join ','))"
}

# scripts/set_assembly_version.ps1 end-to-end fixture tests (including relative paths when $PWD != [Environment]::CurrentDirectory)
$utf8NoBom = [System.Text.UTF8Encoding]::new($false)
$savFixture = Join-Path -Path $workDir -ChildPath 'set_assembly_version_fixture'
foreach ($sub in @('dokan', 'dokan_fuse/src', 'dokan_np', 'sys', 'dokan_wix', 'packages/fake')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $savFixture $sub) | Out-Null
}
foreach ($rel in @('CHANGELOG.md', 'Dokan.props', 'dokan/dokan.h', 'sys/public.h', 'dokan/dokan.rc', 'dokan_fuse/src/dokanfuse.rc', 'dokan_np/dokan_np.rc', 'sys/dokan.rc', 'dokan_wix/version.xml')) {
    Copy-Item -LiteralPath (Resolve-Path $rel).Path -Destination (Join-Path $savFixture $rel)
}
$ignoredRc = Join-Path $savFixture 'packages/fake/ignored.rc'
[System.IO.File]::WriteAllText($ignoredRc, "FILEVERSION 9,9,9,9999`r`n`"FileVersion`", `"9.9.9.9999`"`r`n", $utf8NoBom)
$fixtureChangelog = Join-Path $savFixture 'CHANGELOG.md'
# Validate the unmodified repo CHANGELOG.md via set_assembly_version.ps1 -WhatIf
# (checks the first 10 lines with the same 4-part version regex as
# build_and_package.ps1 and enforces Dokan version bounds) since CHANGELOG.md is
# classified as validate-only in classify_changes.py.
$beforeRawXml = [System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan_wix/version.xml'), $utf8NoBom)
Push-Location -LiteralPath $savFixture
try {
    & $savScriptPath -ChangelogPath '.\CHANGELOG.md' -VersionXmlPath '.\dokan_wix\version.xml' -RepoRoot '.' -WhatIf | Out-Null
} finally {
    Pop-Location
}
if ([System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan_wix/version.xml'), $utf8NoBom) -cne $beforeRawXml) {
    throw 'set_assembly_version.ps1 -WhatIf on unmodified CHANGELOG.md unexpectedly modified version.xml'
}
$clText = [System.IO.File]::ReadAllText($fixtureChangelog, $utf8NoBom)
$clText = ([regex]'\b[0-9]{1,5}\.[0-9]{1,5}\.[0-9]{1,5}\.[0-9]{1,5}\b').Replace($clText, '3.1.2.0042', 1)
[System.IO.File]::WriteAllText($fixtureChangelog, $clText, $utf8NoBom)
if (-not ([regex]'## \[(?!3\.1\.2\.0042\])\d+\.\d+\.\d+\.\d+\]').IsMatch($clText)) {
    throw 'Fixture CHANGELOG.md lost historical versions during test setup'
}

# Exercise -WhatIf (must not modify any files)
$beforeXml = [System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan_wix/version.xml'), $utf8NoBom)
Push-Location -LiteralPath $savFixture
try {
    & $savScriptPath -ChangelogPath '.\CHANGELOG.md' -VersionXmlPath '.\dokan_wix\version.xml' -RepoRoot '.' -WhatIf | Out-Null
} finally {
    Pop-Location
}
if ([System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan_wix/version.xml'), $utf8NoBom) -cne $beforeXml) {
    throw 'set_assembly_version.ps1 -WhatIf unexpectedly modified version.xml'
}

# Exercise relative paths from Push-Location where PowerShell $PWD differs from [Environment]::CurrentDirectory
Push-Location -LiteralPath $savFixture
try {
    & $savScriptPath -ChangelogPath '.\CHANGELOG.md' -VersionXmlPath '.\dokan_wix\version.xml' -RepoRoot '.' | Out-Null
} finally {
    Pop-Location
}
$vXmlBytes = [System.IO.File]::ReadAllBytes((Join-Path $savFixture 'dokan_wix/version.xml'))
if ($vXmlBytes.Length -ge 3 -and $vXmlBytes[0] -eq 0xEF -and $vXmlBytes[1] -eq 0xBB -and $vXmlBytes[2] -eq 0xBF) {
    throw 'set_assembly_version.ps1 wrote a UTF-8 BOM to version.xml'
}
$vXmlText = [System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan_wix/version.xml'), $utf8NoBom)
foreach ($needle in @(
    'BaseVersion="3.1.2"',
    'MajorVersion="3"',
    'BuildVersion="0042"'
)) {
    if (-not $vXmlText.Contains($needle)) {
        throw "version.xml missing expected '$needle':`n$vXmlText"
    }
}
if ($vXmlText -match 'ProductCode(?:X86|X64|ARM64)') {
    throw "version.xml should not hardcode ProductCode* defines (WiX v5 auto-generates ProductCode):`n$vXmlText"
}
if ($vXmlText.Contains("`r`n")) {
    throw 'set_assembly_version.ps1 converted LF version.xml to CRLF'
}
foreach ($rcRel in @('dokan/dokan.rc', 'dokan_fuse/src/dokanfuse.rc', 'dokan_np/dokan_np.rc', 'sys/dokan.rc')) {
    $origCrlf = ([System.IO.File]::ReadAllText((Resolve-Path $rcRel).Path, $utf8NoBom)).Contains("`r`n")
    $rcFull = Join-Path $savFixture $rcRel
    $rcBytes = [System.IO.File]::ReadAllBytes($rcFull)
    if ($rcBytes.Length -ge 3 -and $rcBytes[0] -eq 0xEF -and $rcBytes[1] -eq 0xBB -and $rcBytes[2] -eq 0xBF) {
        throw "set_assembly_version.ps1 wrote a UTF-8 BOM to $rcRel"
    }
    $rcText = [System.IO.File]::ReadAllText($rcFull, $utf8NoBom)
    if (-not $rcText.Contains('FILEVERSION 3,1,2,0042') -or -not $rcText.Contains('"ProductVersion", "3.1.2.0042"') -or ($rcText.Contains("`r`n") -ne $origCrlf)) {
        throw "RC file $rcRel did not get expected version or line-ending preservation (expected crlf=$origCrlf)"
    }
}
if (-not ([System.IO.File]::ReadAllText($ignoredRc, $utf8NoBom)).Contains('9.9.9.9999')) {
    throw 'set_assembly_version.ps1 unexpectedly modified packages/fake/ignored.rc'
}
$propsText = [System.IO.File]::ReadAllText((Join-Path $savFixture 'Dokan.props'), $utf8NoBom)
if (-not $propsText.Contains('<DOKANAPIVersion>3</DOKANAPIVersion>') -or -not $propsText.Contains('<DOKANVersion>3.1.2</DOKANVersion>')) {
    throw "Dokan.props not updated as expected:`n$propsText"
}
$dokanHText = [System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan/dokan.h'), $utf8NoBom)
if (-not $dokanHText.Contains('#define DOKAN_VERSION DOKAN_MAKE_VERSION(3, 1, 2)') -or
    -not $dokanHText.Contains('#define DOKAN_MINIMUM_COMPATIBLE_VERSION DOKAN_MAKE_VERSION(3, 0, 0)') -or
    -not $dokanHText.Contains('#define DOKAN_MAJOR_API_VERSION L"3"') -or
    $dokanHText.Contains("`r`n")) {
    throw 'dokan/dokan.h not updated as expected or line endings changed'
}
$publicHText = [System.IO.File]::ReadAllText((Join-Path $savFixture 'sys/public.h'), $utf8NoBom)
if (-not $publicHText.Contains('#define DOKAN_MAJOR_API_VERSION L"3"') -or $publicHText.Contains("`r`n")) {
    throw 'sys/public.h not updated as expected or line endings changed'
}

# Multi-digit and boundary packed-version positive cases (must preserve DOKAN_MINIMUM_COMPATIBLE_VERSION)
$multiChangelog = Join-Path $savFixture 'MULTI_CHANGELOG.md'
foreach ($pos in @(
    @{ Ver = '3.10.12.1000'; Macro = '#define DOKAN_VERSION DOKAN_MAKE_VERSION(3, 10, 12)'; Major = '3' },
    @{ Ver = '65535.255.255.65535'; Macro = '#define DOKAN_VERSION DOKAN_MAKE_VERSION(65535, 255, 255)'; Major = '65535' }
)) {
    [System.IO.File]::WriteAllText($multiChangelog, "## [Unreleased] - $($pos.Ver)`n", $utf8NoBom)
    $posParams = @{
        ChangelogPath  = $multiChangelog
        VersionXmlPath = (Join-Path $savFixture 'dokan_wix/version.xml')
        RepoRoot       = $savFixture
    }
    & $savScriptPath @posParams | Out-Null
    $posHeader = [System.IO.File]::ReadAllText((Join-Path $savFixture 'dokan/dokan.h'), $utf8NoBom)
    $expectedMajor = '#define DOKAN_MAJOR_API_VERSION L"' + $pos.Major + '"'
    if (-not $posHeader.Contains($pos.Macro) -or
        -not $posHeader.Contains('#define DOKAN_MINIMUM_COMPATIBLE_VERSION DOKAN_MAKE_VERSION(3, 0, 0)') -or
        -not $posHeader.Contains($expectedMajor) -or
        $posHeader.Contains("`r`n")) {
        throw "dokan/dokan.h not updated as expected for $($pos.Ver)"
    }
}

# Negative cases: missing version, out-of-range components, missing version.xml anchor
$badChangelog = Join-Path $savFixture 'BAD_CHANGELOG.md'
$oorChangelog = Join-Path $savFixture 'OOR_CHANGELOG.md'
[System.IO.File]::WriteAllText($badChangelog, "# Change Log`nNo version here`n", $utf8NoBom)
foreach ($neg in @(
    @{ Name = 'missing-version'; Cl = $badChangelog; Xml = (Join-Path $savFixture 'dokan_wix/version.xml'); Ver = ''; Expect = '' },
    @{ Name = 'out-of-range-minor'; Cl = $oorChangelog; Xml = (Join-Path $savFixture 'dokan_wix/version.xml'); Ver = '3.256.0.1000'; Expect = 'outside supported Dokan bounds' },
    @{ Name = 'out-of-range-patch'; Cl = $oorChangelog; Xml = (Join-Path $savFixture 'dokan_wix/version.xml'); Ver = '3.0.256.1000'; Expect = 'outside supported Dokan bounds' },
    @{ Name = 'out-of-range-major'; Cl = $oorChangelog; Xml = (Join-Path $savFixture 'dokan_wix/version.xml'); Ver = '65536.0.0.1000'; Expect = 'outside supported Dokan bounds' },
    @{ Name = 'out-of-range-revision'; Cl = $oorChangelog; Xml = (Join-Path $savFixture 'dokan_wix/version.xml'); Ver = '3.0.0.65536'; Expect = 'outside supported Dokan bounds' },
    @{ Name = 'missing-xml-anchor'; Cl = $fixtureChangelog; Xml = (Join-Path $savFixture 'dokan_wix/bad_version.xml'); Ver = ''; Expect = '' }
)) {
    if (-not [string]::IsNullOrEmpty($neg.Ver)) {
        [System.IO.File]::WriteAllText($neg.Cl, "## [Unreleased] - $($neg.Ver)`n", $utf8NoBom)
    } elseif ($neg.Name -eq 'missing-xml-anchor') {
        [System.IO.File]::WriteAllText($neg.Xml, "<Include>`n<?define MajorVersion=`"3`" ?>`n</Include>`n", $utf8NoBom)
    }
    $threw = $false
    $errMsg = ''
    try {
        $savScript = (Resolve-Path 'scripts/set_assembly_version.ps1').Path
        $savParams = @{ ChangelogPath = $neg.Cl; VersionXmlPath = $neg.Xml; RepoRoot = $savFixture }
        & $savScript @savParams | Out-Null
    } catch {
        $threw = $true
        $errMsg = $_.Exception.Message
    }
    if (-not $threw) { throw "set_assembly_version.ps1 unexpectedly accepted $($neg.Name)" }
    if (-not [string]::IsNullOrEmpty($neg.Expect) -and -not $errMsg.Contains($neg.Expect)) {
        throw "set_assembly_version.ps1 rejected $($neg.Name) with unexpected error: $errMsg"
    }
}
Write-Output 'scripts/set_assembly_version.ps1 unit tests passed.'

foreach ($fn in @(
    'Write-AtomicAsciiFile',
    'Read-GuestLogChunk',
    'Open-GuestSession1Process',
    'Read-GuestSession1PidFile',
    'Invoke-GuestSession1TaskPoll',
    'Format-GuestSession1StartTimeout',
    'Wait-GuestSession1Startup',
    'Wait-GuestSession1Process',
    'Format-GuestSession1ExitCode',
    'Resolve-GuestSession1Exit',
    'Close-GuestSession1Process',
    'Wait-GuestSession1Task',
    'Disable-GuestBackgroundService',
    'Disable-GuestNgenTasks',
    'Test-IsNgenTaskEvent',
    'Get-GuestSummaryEvents',
    'Format-GuestSummaryCount',
    'Format-GuestEventTimestampList',
    'Get-GuestProviderEventSummary',
    'Write-GuestBackgroundActivitySummary'
)) {
    Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName $fn)
}

# Write-AtomicAsciiFile: create + overwrite without Move-Item module auto-load
$atomicFnText = Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName 'Write-AtomicAsciiFile'
if ($atomicFnText -match '(?m)^\s*Move-Item\b') {
    throw 'Write-AtomicAsciiFile must use .NET File APIs instead of Move-Item to avoid startup module auto-loading.'
}
$atomicPath = Join-Path -Path $workDir -ChildPath 'atomic_pid.txt'
Write-AtomicAsciiFile -Path $atomicPath -Value '1234'
if ([System.IO.File]::ReadAllText($atomicPath) -cne '1234' -or (Test-Path -LiteralPath "$atomicPath.tmp")) {
    throw 'Write-AtomicAsciiFile failed to create file cleanly.'
}
Write-AtomicAsciiFile -Path $atomicPath -Value '5678'
if ([System.IO.File]::ReadAllText($atomicPath) -cne '5678' -or (Test-Path -LiteralPath "$atomicPath.tmp")) {
    throw 'Write-AtomicAsciiFile failed to overwrite existing file cleanly.'
}

# Trampoline task must set -Priority 4 (NORMAL_PRIORITY_CLASS) and extend startup timeout while Running
if ($guestText -notmatch 'New-ScheduledTaskSettingsSet[^\r\n]*-Priority\s+4\b') {
    throw 'run_guest_tests.ps1 must pass -Priority 4 to New-ScheduledTaskSettingsSet.'
}
if ($guestText -notmatch 'RunningStartTimeoutSeconds\s*=\s*180\b') {
    throw 'run_guest_tests.ps1 must pass RunningStartTimeoutSeconds = 180 to Wait-GuestSession1Task.'
}

$trampDir = Join-Path -Path $workDir -ChildPath 'trampoline_tests'
function Initialize-TrampolineCase {
    param([string]$Name)
    $dir = Join-Path -Path $trampDir -ChildPath $Name
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    return @{
        Log  = Join-Path $dir 'guest.log'
        Pid  = Join-Path $dir 'guest.pid'
        Exit = Join-Path $dir 'guest.exit'
    }
}

function Get-MockProcess {
    param(
        [string]$ProcessName = 'powershell',
        [int]$ExitAfterMs = 40,
        [int]$ExitCode = 0,
        [scriptblock]$OnExit = $null
    )
    $state = @{
        Disposed    = $false
        Exited      = ($ExitAfterMs -eq 0)
        ExitAfterMs = $ExitAfterMs
        ExitAt      = $null
        OnExit      = $OnExit
    }
    $obj = New-Object PSObject -Property @{
        ProcessName = $ProcessName
        ExitCode    = $ExitCode
        _State      = $state
    }
    $obj | Add-Member -MemberType ScriptProperty -Name 'HasExited' -Value {
        if (-not $this._State.Exited -and $this._State.ExitAfterMs -gt 0) {
            if ($null -eq $this._State.ExitAt) {
                $this._State.ExitAt = (Get-Date).AddMilliseconds($this._State.ExitAfterMs)
            } elseif ((Get-Date) -ge $this._State.ExitAt) {
                $this._State.Exited = $true
                if ($null -ne $this._State.OnExit) { & $this._State.OnExit }
            }
        }
        return $this._State.Exited
    }
    $obj | Add-Member -MemberType ScriptMethod -Name 'Dispose' -Value {
        $this._State.Disposed = $true
    }
    return $obj
}

# Read-GuestLogChunk: missing file, incremental read, no-op re-read, trailing bytes without newline
$c = Initialize-TrampolineCase 'chunks'
$buf = New-Object System.Text.StringBuilder
$off = [int64]0
$writer = { param([string]$t) [void]$buf.Append($t) }
Read-GuestLogChunk -Path $c.Log -ByteOffset ([ref]$off) -Writer $writer
[System.IO.File]::WriteAllText($c.Log, "line1`r`n", [System.Text.Encoding]::ASCII)
Read-GuestLogChunk -Path $c.Log -ByteOffset ([ref]$off) -Writer $writer
Read-GuestLogChunk -Path $c.Log -ByteOffset ([ref]$off) -Writer $writer
[System.IO.File]::AppendAllText($c.Log, 'trailing', [System.Text.Encoding]::ASCII)
Read-GuestLogChunk -Path $c.Log -ByteOffset ([ref]$off) -Writer $writer
if ($buf.ToString() -ne "line1`r`ntrailing") { throw "Read-GuestLogChunk mismatch: '$($buf.ToString())'" }

# Happy path: PID attach stops all WMI/CIM Get-ScheduledTask polling and drains trailing output
$c = Initialize-TrampolineCase 'happy'
$out = New-Object System.Text.StringBuilder
$polls = 0
$pidReady = $false
$proc = Get-MockProcess -ExitAfterMs 50 -ExitCode 0 -OnExit {
    [System.IO.File]::AppendAllText($c.Log, "tail`n", [System.Text.Encoding]::ASCII)
    [System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
}
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 3
    ExitGraceSeconds   = 2
    PollIntervalMs     = 10
    TaskPollIntervalMs = 10
    FinalDrainMs       = 10
    WarningVariable    = 'warns'
    WarningAction      = 'SilentlyContinue'
    GetTaskState       = {
        param($Name)
        if ($pidReady) { throw 'Get-ScheduledTask must not be called after PID attach!' }
        $script:polls++
        [System.IO.File]::WriteAllText($c.Log, "start`n", [System.Text.Encoding]::ASCII)
        [System.IO.File]::WriteAllText($c.Pid, '4242', [System.Text.Encoding]::ASCII)
        $script:pidReady = $true
        return 'Queued'
    }
    GetProcessById     = { param($Id) if ($Id -ne 4242) { throw "Unexpected PID $Id" }; return $proc }
    LogWriter          = { param([string]$t) [void]$out.Append($t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 0 -or -not $r.ChildExited -or $r.ExitReason -ne 'ExitFile' -or
    $polls -ne 1 -or -not $proc._State.Disposed -or $out.ToString() -ne "start`ntail`n" -or $warns.Count -ne 0) {
    throw "Happy path failed: $($r | ConvertTo-Json -Compress) polls=$polls out='$($out.ToString())'"
}

# Transient Get-ScheduledTask 0x80070002 during startup recovers once PID file appears
$c = Initialize-TrampolineCase 'transient_cim'
$cimCalls = 0
$proc = Get-MockProcess -ExitAfterMs 40 -ExitCode 0 -OnExit {
    [System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
}
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 3
    ExitGraceSeconds   = 2
    PollIntervalMs     = 10
    TaskPollIntervalMs = 10
    FinalDrainMs       = 10
    WarningVariable    = 'warns'
    WarningAction      = 'SilentlyContinue'
    GetTaskState       = {
        param($Name)
        $script:cimCalls++
        if ($script:cimCalls -ge 2) { [System.IO.File]::WriteAllText($c.Pid, '5150', [System.Text.Encoding]::ASCII) }
        throw 'The system cannot find the file specified. (HRESULT 0x80070002)'
    }
    GetProcessById     = { param($Id) return $proc }
    LogWriter          = { param([string]$t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 0 -or -not $r.ChildExited -or $r.TaskPollErrors -lt 2 -or $warns.Count -lt 1 -or -not $proc._State.Disposed) {
    throw "Transient CIM recovery case failed: $($r | ConvertTo-Json -Compress)"
}

# Fast exit race: exercises real default Process.GetProcessById on a non-existent PID
$c = Initialize-TrampolineCase 'fast_exit'
$out = New-Object System.Text.StringBuilder
[System.IO.File]::WriteAllText($c.Log, "fast-done`n", [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($c.Pid, '2147483647', [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($c.Exit, '42', [System.Text.Encoding]::ASCII)
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 3
    PollIntervalMs     = 10
    TaskPollIntervalMs = 10
    FinalDrainMs       = 10
    GetTaskState       = { param($Name) throw 'Should not query task when PID file already exists' }
    LogWriter          = { param([string]$t) [void]$out.Append($t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 42 -or -not $r.ChildExited -or $r.ExitReason -ne 'ExitFile' -or $out.ToString() -ne "fast-done`n") {
    throw "Fast exit race case failed: $($r | ConvertTo-Json -Compress)"
}

# Abnormal child crash without ExitFile (0xC0000005) exits 1 and warns with hex exit code
$c = Initialize-TrampolineCase 'crash_no_exitfile'
$out = New-Object System.Text.StringBuilder
[System.IO.File]::WriteAllText($c.Pid, '7001', [System.Text.Encoding]::ASCII)
$proc = Get-MockProcess -ExitAfterMs 30 -ExitCode ([int]-1073741819) -OnExit {
    [System.IO.File]::WriteAllText($c.Log, "before-crash`n", [System.Text.Encoding]::ASCII)
}
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 3
    PollIntervalMs     = 10
    TaskPollIntervalMs = 10
    FinalDrainMs       = 10
    WarningVariable    = 'warns'
    WarningAction      = 'SilentlyContinue'
    GetTaskState       = { param($Name) throw 'Should not query task after PID attach' }
    GetProcessById     = { param($Id) return $proc }
    LogWriter          = { param([string]$t) [void]$out.Append($t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 1 -or -not $r.ChildExited -or $r.SawExitFile -or $r.ExitReason -ne 'ProcessExitedWithoutExitFile' -or
    -not $proc._State.Disposed -or $out.ToString() -ne "before-crash`n" -or ($warns -join '; ') -notmatch '0xC0000005') {
    throw "Abnormal child crash case failed: $($r | ConvertTo-Json -Compress) warns=$($warns -join '; ')"
}

# Recycled PID mismatch before attach returns promptly without hanging
$c = Initialize-TrampolineCase 'pid_reused'
[System.IO.File]::WriteAllText($c.Pid, '8001', [System.Text.Encoding]::ASCII)
$proc = Get-MockProcess -ProcessName 'svchost' -ExitAfterMs -1
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 3
    PollIntervalMs     = 10
    TaskPollIntervalMs = 10
    FinalDrainMs       = 10
    WarningVariable    = 'warns'
    WarningAction      = 'SilentlyContinue'
    GetTaskState       = { param($Name) throw 'Should not query task when PID file already exists' }
    GetProcessById     = { param($Id) return $proc }
    LogWriter          = { param([string]$t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 1 -or -not $r.ChildExited -or $r.ExitReason -ne 'PidReused' -or
    -not $proc._State.Disposed -or ($warns -join '; ') -notmatch 'svchost') {
    throw "PID reuse guard case failed: $($r | ConvertTo-Json -Compress)"
}

# Task exits during startup before writing PID file -> fails fast and drains error output
$c = Initialize-TrampolineCase 'task_exit_before_pid'
$out = New-Object System.Text.StringBuilder
$states = @('Running', 'Ready')
$idx = 0
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 10
    PollIntervalMs     = 10
    TaskPollIntervalMs = 10
    FinalDrainMs       = 10
    GetTaskState       = {
        param($Name)
        $s = $states[[math]::Min($script:idx, $states.Count - 1)]
        if ($script:idx -eq 1) { [System.IO.File]::WriteAllText($c.Log, "parse error`n", [System.Text.Encoding]::ASCII) }
        $script:idx++
        return $s
    }
    LogWriter          = { param([string]$t) [void]$out.Append($t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 1 -or -not $r.ChildExited -or $r.ExitReason -ne 'TaskExitedBeforePid' -or $out.ToString() -ne "parse error`n") {
    throw "TaskExitedBeforePid case failed: $($r | ConvertTo-Json -Compress) out='$($out.ToString())'"
}

# Startup timeout MUST fire even after seeing Running once if PID never arrives and CIM errors begin
$c = Initialize-TrampolineCase 'start_timeout_after_running'
$threw = $false
$errMsg = ''
$pollIdx = 0
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 1
    PollIntervalMs     = 20
    TaskPollIntervalMs = 40
    FinalDrainMs       = 0
    WarningAction      = 'SilentlyContinue'
    GetTaskState       = {
        param($Name)
        $script:pollIdx++
        if ($script:pollIdx -eq 1) { return 'Running' }
        throw 'CIM boom 0x80070002'
    }
    GetTaskInfo        = { param($Name) return $null }
    LogWriter          = { param([string]$t) }
}
try {
    [void](Wait-GuestSession1Task @waitParams)
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'never started Session 1' -or
    $errMsg -notmatch 'LastTaskResult=<unavailable>' -or $errMsg -notmatch 'CIM boom 0x80070002') {
    throw "Startup timeout case failed: threw=$threw msg='$errMsg'"
}

# RunningStartTimeoutSeconds extends the startup deadline once the task enters Running
$c = Initialize-TrampolineCase 'running_extends_timeout'
$extStart = Get-Date
$proc = Get-MockProcess -ExitAfterMs 30 -ExitCode 0 -OnExit {
    [System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
}
$waitParams = @{
    TaskName                   = 'DokanCITests'
    LogPath                    = $c.Log
    PidPath                    = $c.Pid
    ExitPath                   = $c.Exit
    StartTimeoutSeconds        = 1
    RunningStartTimeoutSeconds = 3
    PollIntervalMs             = 20
    TaskPollIntervalMs         = 40
    FinalDrainMs               = 0
    GetTaskState               = {
        param($Name)
        if (((Get-Date) - $extStart).TotalMilliseconds -ge 1150) {
            [System.IO.File]::WriteAllText($c.Pid, '6262', [System.Text.Encoding]::ASCII)
        }
        return 'Running'
    }
    GetProcessById             = { param($Id) return $proc }
    LogWriter                  = { param([string]$t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 0 -or -not $r.ChildExited -or $r.ChildPid -ne 6262 -or $r.ExitReason -ne 'ExitFile') {
    throw "RunningStartTimeoutSeconds extension case failed: $($r | ConvertTo-Json -Compress)"
}

# RunningStartTimeoutSeconds does not extend the deadline while the task remains Queued
$c = Initialize-TrampolineCase 'queued_no_extend'
$threw = $false
$errMsg = ''
$waitParams = @{
    TaskName                   = 'DokanCITests'
    LogPath                    = $c.Log
    PidPath                    = $c.Pid
    ExitPath                   = $c.Exit
    StartTimeoutSeconds        = 1
    RunningStartTimeoutSeconds = 5
    PollIntervalMs             = 20
    TaskPollIntervalMs         = 40
    FinalDrainMs               = 0
    GetTaskState               = { param($Name) return 'Queued' }
    GetTaskInfo                = { param($Name) return [pscustomobject]@{ LastTaskResult = 267009 } }
    LogWriter                  = { param([string]$t) }
}
try {
    [void](Wait-GuestSession1Task @waitParams)
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'within 1s \(State=Queued, LastTaskResult=267009\)') {
    throw "Queued non-extension case failed: threw=$threw msg='$errMsg'"
}

# RunningStartTimeoutSeconds still bounds a Running task whose PID file never appears
$c = Initialize-TrampolineCase 'running_extended_timeout_fires'
$threw = $false
$errMsg = ''
$waitParams = @{
    TaskName                   = 'DokanCITests'
    LogPath                    = $c.Log
    PidPath                    = $c.Pid
    ExitPath                   = $c.Exit
    StartTimeoutSeconds        = 1
    RunningStartTimeoutSeconds = 2
    PollIntervalMs             = 20
    TaskPollIntervalMs         = 40
    FinalDrainMs               = 0
    GetTaskState               = { param($Name) return 'Running' }
    GetTaskInfo                = { param($Name) return $null }
    LogWriter                  = { param([string]$t) }
}
try {
    [void](Wait-GuestSession1Task @waitParams)
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'within 2s \(State=Running') {
    throw "Running extended timeout case failed: threw=$threw msg='$errMsg'"
}

# Disable-GuestBackgroundService & Disable-GuestNgenTasks: best-effort lookup error handling
& {
    $script:svcMode = 'running'
    $script:svcStopped = $false
    function Get-Service {
        param([string]$Name)
        if ($script:svcMode -eq 'missing') {
            $rec = New-Object System.Management.Automation.ErrorRecord (
                (New-Object System.InvalidOperationException "missing $Name"),
                'NoServiceFoundForGivenName',
                [System.Management.Automation.ErrorCategory]::ObjectNotFound,
                $Name
            )
            throw $rec
        }
        if ($script:svcMode -eq 'throw') {
            throw [System.InvalidOperationException]::new('SCM busy')
        }
        return [pscustomobject]@{ Name = $Name; Status = 'Running' }
    }
    function Set-Service {
        [CmdletBinding(SupportsShouldProcess = $true)]
        param([string]$Name, [string]$StartupType)
        if ($PSCmdlet.ShouldProcess($Name, "Set-Service $StartupType")) { $null = $Name }
    }
    function Stop-Service {
        [CmdletBinding(SupportsShouldProcess = $true)]
        param([string]$Name, [switch]$Force, [switch]$NoWait)
        if ($PSCmdlet.ShouldProcess($Name, "Stop-Service Force=$Force NoWait=$NoWait")) { $script:svcStopped = $true }
    }
    if ((Disable-GuestBackgroundService -Name 'UsoSvc') -ne 'disabled+stopping' -or -not $script:svcStopped) {
        throw 'Disable-GuestBackgroundService running case failed.'
    }
    $script:svcMode = 'missing'
    if ((Disable-GuestBackgroundService -Name 'UsoSvc') -ne 'absent') {
        throw 'Disable-GuestBackgroundService ObjectNotFound case failed.'
    }
    $script:svcMode = 'throw'
    $svcErr = Disable-GuestBackgroundService -Name 'UsoSvc'
    if ($svcErr -ne 'query-err:InvalidOperationException') {
        throw "Disable-GuestBackgroundService throwing lookup mismatch: $svcErr"
    }

    $script:ngenMode = 'throw'
    function Get-ScheduledTask {
        param([string]$TaskPath)
        if ($script:ngenMode -eq 'missing') {
            $rec = New-Object System.Management.Automation.ErrorRecord (
                (New-Object System.Exception 'folder missing'),
                'NotFound',
                [System.Management.Automation.ErrorCategory]::ObjectNotFound,
                $TaskPath
            )
            throw $rec
        }
        if ($script:ngenMode -eq 'throw') {
            throw [System.TimeoutException]::new('CIM timeout')
        }
        return @(
            [pscustomobject]@{ TaskName = '.NET Framework NGEN v4.0.30319'; State = 'Running' },
            [pscustomobject]@{ TaskName = 'OtherTask'; State = 'Ready' }
        )
    }
    function Disable-ScheduledTask { param($InputObject) }
    function Stop-ScheduledTask {
        [CmdletBinding(SupportsShouldProcess = $true)]
        param($InputObject)
        if ($PSCmdlet.ShouldProcess("$($InputObject.TaskName)", 'Stop-ScheduledTask')) { $null = $InputObject }
    }
    $ngenThrow = Disable-GuestNgenTasks
    if ($ngenThrow.Errors -ne 1 -or $ngenThrow.QueryError -ne 'TimeoutException' -or $ngenThrow.Disabled -ne 0) {
        throw "Disable-GuestNgenTasks throwing lookup mismatch: $($ngenThrow | ConvertTo-Json -Compress)"
    }
    $script:ngenMode = 'missing'
    $ngenMissing = Disable-GuestNgenTasks
    if ($ngenMissing.Errors -ne 0 -or $ngenMissing.QueryError -ne '' -or $ngenMissing.Disabled -ne 0) {
        throw "Disable-GuestNgenTasks ObjectNotFound mismatch: $($ngenMissing | ConvertTo-Json -Compress)"
    }
    $script:ngenMode = 'ok'
    $ngenOk = Disable-GuestNgenTasks
    if ($ngenOk.Disabled -ne 1 -or $ngenOk.Stopped -ne 1 -or $ngenOk.Errors -ne 0 -or $ngenOk.QueryError -ne '') {
        throw "Disable-GuestNgenTasks ok case mismatch: $($ngenOk | ConvertTo-Json -Compress)"
    }
}
$rgtText = [System.IO.File]::ReadAllText((Resolve-Path 'scripts/ci/vm/run_guest_tests.ps1').Path)
$initCallCount = ([regex]::Matches($rgtText, '(?m)^\s+Initialize-GuestRuntimeEnvironment\s*$')).Count
if ($initCallCount -ne 2 -or
    -not $rgtText.Contains("if (-not `$InSession1) {") -or
    -not $rgtText.Contains('{0CCE922B-69AE-11D9-BED3-505054503030}') -or
    -not $rgtText.Contains("'MaintenanceDisabled'")) {
    throw "run_guest_tests.ps1 runtime-init wiring check failed (calls=$initCallCount)."
}

# Write-GuestBackgroundActivitySummary: case-insensitive disk 153 (+ UTC timestamps), storahci 129, NGEN 100/102, XML fallback, and error handling
$sumNow = [DateTime]::new(2026, 12, 28, 18, 0, 0, [DateTimeKind]::Utc)
$sumBoot = $sumNow.AddMinutes(-15)
$diskTs1 = [DateTime]::new(2026, 12, 28, 17, 56, 1, [DateTimeKind]::Utc)
$diskTs2 = [DateTime]::new(2026, 12, 28, 17, 56, 2, [DateTimeKind]::Utc)
$ngenXmlEv = [pscustomobject]@{ Id = 102; Message = '' }
$ngenXmlEv | Add-Member -MemberType ScriptMethod -Name ToXml -Value {
    '<Event><EventData><Data Name="TaskName">\Microsoft\Windows\.NET Framework\.NET Framework NGEN v4.0.30319</Data></EventData></Event>'
}
$sumLines = New-Object 'System.Collections.Generic.List[string]'
$sumArgs = @{
    NowUtc      = $sumNow
    GetBootTime = { return $sumBoot }
    QueryEvents = {
        param([string]$LogName, [string]$XPath, [int]$Limit)
        if ($XPath -notlike "*2026-12-28T17:45:00.0000000Z*" -or $XPath -notlike "*2026-12-28T18:05:00.0000000Z*") {
            throw "Unexpected summary XPath: $XPath"
        }
        if ($LogName -eq 'System') {
            if ($XPath -like '*EventID=153 *') {
                return @(
                    [pscustomobject]@{ Id = 153; ProviderName = 'disk'; TimeCreated = $diskTs2 },
                    [pscustomobject]@{ Id = 153; ProviderName = 'Disk'; TimeCreated = $diskTs1.ToLocalTime() },
                    [pscustomobject]@{ Id = 153; ProviderName = 'OtherProvider'; TimeCreated = $sumNow }
                )
            }
            if ($XPath -like '*EventID=129 *') {
                return @(
                    [pscustomobject]@{ Id = 129; ProviderName = 'storahci' },
                    [pscustomobject]@{ Id = 129; ProviderName = 'StorAhci' },
                    [pscustomobject]@{ Id = 129; ProviderName = 'OtherProvider' }
                )
            }
            throw "Unexpected System XPath: $XPath"
        }
        return @(
            [pscustomobject]@{ Id = 100; Message = 'Task Scheduler started "\Microsoft\Windows\.NET Framework\.NET Framework NGEN v4.0.30319 64"' },
            [pscustomobject]@{ Id = 100; Message = 'Task Scheduler started "\DokanCITests"' },
            [pscustomobject]@{ Id = 100; Message = 'Task Scheduler started "\ChangeNotificationHelper"' },
            $ngenXmlEv
        )
    }
    WriteLine   = { param([string]$Line) $sumLines.Add($Line) }
}
Write-GuestBackgroundActivitySummary @sumArgs
$expectedSum = '=== Guest background activity summary: Disk153=2, Disk153Utc=[2026-12-28T17:56:01.0000000Z,2026-12-28T17:56:02.0000000Z], Storahci129=2, NgenStarts=1, NgenEnds=1, SinceUtc=2026-12-28T17:45:00.0000000Z ==='
if ($sumLines.Count -ne 1 -or $sumLines[0] -ne $expectedSum) {
    throw "Write-GuestBackgroundActivitySummary mismatch: $($sumLines -join ' | ')"
}
$sumLines.Clear()
$sumErrArgs = @{
    NowUtc      = $sumNow
    GetBootTime = { return $sumNow.AddMinutes(2) }
    QueryEvents = {
        param([string]$LogName, [string]$XPath, [int]$Limit)
        if ($LogName -eq 'System') {
            $rec = New-Object System.Management.Automation.ErrorRecord (
                (New-Object System.Exception 'No events were found.'),
                'NoMatchingEventsFound,Microsoft.PowerShell.Commands.GetWinEventCommand',
                [System.Management.Automation.ErrorCategory]::ObjectNotFound,
                $null
            )
            throw $rec
        }
        throw [System.InvalidOperationException]::new('channel unavailable')
    }
    WriteLine   = { param([string]$Line) $sumLines.Add($Line) }
}
Write-GuestBackgroundActivitySummary @sumErrArgs
if ($sumLines.Count -ne 1 -or $sumLines[0] -ne '=== Guest background activity summary: Disk153=0, Storahci129=0, NgenStarts=err, NgenEnds=err, SinceUtc=2026-12-28T17:00:00.0000000Z ===') {
    throw "Write-GuestBackgroundActivitySummary fallback/error mismatch: $($sumLines -join ' | ')"
}
$sumLines.Clear()
$sumPartialErrArgs = @{
    NowUtc      = $sumNow
    GetBootTime = { return $sumBoot }
    QueryEvents = {
        param([string]$LogName, [string]$XPath, [int]$Limit)
        if ($LogName -eq 'System' -and $XPath -like '*EventID=153 *') {
            throw [System.InvalidOperationException]::new('system 153 failed')
        }
        return @()
    }
    WriteLine   = { param([string]$Line) $sumLines.Add($Line) }
}
Write-GuestBackgroundActivitySummary @sumPartialErrArgs
if ($sumLines.Count -ne 1 -or $sumLines[0] -ne '=== Guest background activity summary: Disk153=err, Storahci129=0, NgenStarts=0, NgenEnds=0, SinceUtc=2026-12-28T17:45:00.0000000Z ===') {
    throw "Write-GuestBackgroundActivitySummary partial-error mismatch: $($sumLines -join ' | ')"
}
$sumLines.Clear()
$sumTruncArgs = @{
    NowUtc      = $sumNow
    MaxEvents   = 1
    GetBootTime = { return $sumNow.AddMinutes(-90) }
    QueryEvents = {
        param([string]$LogName, [string]$XPath, [int]$Limit)
        if ($LogName -eq 'System') {
            if ($XPath -like '*EventID=153 *') { return @([pscustomobject]@{ Id = 153; ProviderName = 'disk' }) }
            return @()
        }
        return @([pscustomobject]@{ Id = 100; Message = 'NGEN v4' })
    }
    WriteLine   = { param([string]$Line) $sumLines.Add($Line) }
}
Write-GuestBackgroundActivitySummary @sumTruncArgs
if ($sumLines.Count -ne 1 -or $sumLines[0] -ne '=== Guest background activity summary: Disk153=1+, Disk153Utc=[<n/a>,...], Storahci129=0, NgenStarts=1+, NgenEnds=0+, SinceUtc=2026-12-28T16:30:00.0000000Z ===') {
    throw "Write-GuestBackgroundActivitySummary truncation mismatch: $($sumLines -join ' | ')"
}
$sumLines.Clear()
$sumOtherTruncArgs = @{
    NowUtc      = $sumNow
    MaxEvents   = 1
    GetBootTime = { return $sumBoot }
    QueryEvents = {
        param([string]$LogName, [string]$XPath, [int]$Limit)
        if ($LogName -eq 'System' -and $XPath -like '*EventID=153 *') {
            return @([pscustomobject]@{ Id = 153; ProviderName = 'OtherProvider'; TimeCreated = $diskTs1 })
        }
        if ($LogName -eq 'System' -and $XPath -like '*EventID=129 *') {
            throw [System.InvalidOperationException]::new('system 129 failed')
        }
        return @()
    }
    WriteLine   = { param([string]$Line) $sumLines.Add($Line) }
}
Write-GuestBackgroundActivitySummary @sumOtherTruncArgs
if ($sumLines.Count -ne 1 -or $sumLines[0] -ne '=== Guest background activity summary: Disk153=0+, Storahci129=err, NgenStarts=0, NgenEnds=0, SinceUtc=2026-12-28T17:45:00.0000000Z ===') {
    throw "Write-GuestBackgroundActivitySummary other-provider truncation mismatch: $($sumLines -join ' | ')"
}
if ((Format-GuestEventTimestampList -Events @() -Truncated $true) -ne '') {
    throw 'Format-GuestEventTimestampList must return empty string for zero events.'
}
$manyDiskEvents = @(11..0 | ForEach-Object { [pscustomobject]@{ TimeCreated = $diskTs1.AddSeconds($_) } })
$manyFormatted = Format-GuestEventTimestampList -Events $manyDiskEvents
$manyParts = @($manyFormatted -split ',')
if ($manyParts.Count -ne 11 -or $manyParts[0] -ne '2026-12-28T17:56:01.0000000Z' -or
    $manyParts[9] -ne '2026-12-28T17:56:10.0000000Z' -or $manyParts[10] -ne '...') {
    throw "Format-GuestEventTimestampList cap mismatch: $manyFormatted"
}
$nullTsFormatted = Format-GuestEventTimestampList -Events @([pscustomobject]@{ TimeCreated = $null }, [pscustomobject]@{ TimeCreated = $diskTs1 })
if ($nullTsFormatted -ne '2026-12-28T17:56:01.0000000Z,<n/a>') {
    throw "Format-GuestEventTimestampList null TimeCreated mismatch: $nullTsFormatted"
}

# ExitFile written while child hangs on teardown -> grace timeout leaves ChildExited=$false so caller stops task
$c = Initialize-TrampolineCase 'exit_grace_timeout'
[System.IO.File]::WriteAllText($c.Pid, '9001', [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
$proc = Get-MockProcess -ExitAfterMs -1
$waitParams = @{
    TaskName           = 'DokanCITests'
    LogPath            = $c.Log
    PidPath            = $c.Pid
    ExitPath           = $c.Exit
    StartTimeoutSeconds = 3
    ExitGraceSeconds   = 1
    PollIntervalMs     = 20
    TaskPollIntervalMs = 20
    FinalDrainMs       = 0
    WarningVariable    = 'warns'
    WarningAction      = 'SilentlyContinue'
    GetTaskState       = { param($Name) throw 'Should not query task after PID attach' }
    GetProcessById     = { param($Id) return $proc }
    LogWriter          = { param([string]$t) }
}
$r = Wait-GuestSession1Task @waitParams
if ($r.ExitCode -ne 0 -or $r.ChildExited -or -not $r.SawExitFile -or $r.ExitReason -ne 'ExitFileGraceTimeout' -or
    -not $proc._State.Disposed -or $warns.Count -lt 1) {
    throw "ExitFileGraceTimeout case failed: $($r | ConvertTo-Json -Compress)"
}

foreach ($fn in @('Assert-DriverVerifierZeroScalar', 'Assert-DriverVerifierZeroPair', 'Assert-DriverVerifierUnloadedSection', 'Assert-DriverVerifierUnloadedClean', 'Invoke-DokanDriverUnload', 'Wait-DriverVerifierUnloaded', 'Get-NtDirectoryEntries', 'Test-IsDokanObjectName', 'Assert-NoLingeringDokanObjects', 'Assert-FltmcNoLingeringDokan')) {
    Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName $fn)
}

$goodUnloadOmitted = @"
Verifier Flags: 0x021209bb
    [X] 0x00000008 Pool tracking.
    [X] 0x02000000 Code integrity checks.
  Pool Allocations Failed:                         0
  Pool Allocations With No Tag:                    0
  Pool Allocations Not Tracked:               283990

  Driver Verification List

    MODULE: dokan3.sys (load: 3 / unload: 3)
"@ -replace "`r?`n", "`r`n"

$goodUnloadOmittedMulti = @"
Verifier Flags: 0x020209bb
  Pool Allocations Failed: 0
  Pool Allocations With No Tag: 0
  Pool Allocations Not Tracked: 2491234

  MODULE: other_before.sys (load: 2 / unload: 0)
    Current Pool Allocations: (9 / 4)
    Current Pool Bytes: (4096 / 1024)
    Contiguous Memory Bytes: 8192

  MODULE: dokan3.sys (load: 1 / unload: 1)

  MODULE: other_after.sys (load: 1 / unload: 0)
    Current Pool Allocations: (1 / 0)
    Current Pool Bytes: (64 / 0)
    Contiguous Memory Bytes: 0
"@

$goodUnloadWithStats = @"
Verifier Flags: 0x021209bb
  Pool Allocations Failed: 0
  Pool Allocations With No Tag: 0
  Pool Allocations Not Tracked: 808427

  MODULE: other_before.sys (load: 2 / unload: 0)
    Current Pool Allocations: (9 / 4)
    Current Pool Bytes: (4096 / 1024)
    Contiguous Memory Bytes: 8192

  MODULE: dokan3.sys (load: 3 / unload: 3)
    Pool Allocation Statistics: ( NonPaged / Paged )
      Current Pool Allocations:  (        0 /        0 )
      Current Pool Bytes:        (        0 /        0 )
      Peak Pool Allocations:     (      412 /       90 )
      Contiguous Memory Bytes:              0

  MODULE: other_after.sys (load: 1 / unload: 0)
    Current Pool Allocations: (1 / 0)
    Current Pool Bytes: (64 / 0)
    Contiguous Memory Bytes: 0
"@

Assert-DriverVerifierUnloadedClean -QueryOutput $goodUnloadOmitted
Assert-DriverVerifierUnloadedClean -QueryOutput $goodUnloadOmittedMulti
Assert-DriverVerifierUnloadedClean -QueryOutput $goodUnloadWithStats

foreach ($badUnload in @(
    @{ Name = 'empty'; Out = '' },
    @{ Name = 'missing-flags'; Out = "  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n" },
    @{ Name = 'missing-pool-tracking-bit'; Out = ($goodUnloadOmitted -replace '0x021209bb', '0x021209b3') },
    @{ Name = 'missing-failed'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n" },
    @{ Name = 'nonzero-failed'; Out = ($goodUnloadOmitted -replace 'Pool Allocations Failed:\s*0', 'Pool Allocations Failed: 2') },
    @{ Name = 'missing-no-tag'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n" },
    @{ Name = 'nonzero-no-tag'; Out = ($goodUnloadOmitted -replace 'Pool Allocations With No Tag:\s*0', 'Pool Allocations With No Tag: 1') },
    @{ Name = 'missing-module'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: other.sys (load: 1 / unload: 1)`n" },
    @{ Name = 'zero-load'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 0 / unload: 0)`n" },
    @{ Name = 'still-loaded'; Out = ($goodUnloadOmitted -replace 'load: 3 / unload: 3', 'load: 3 / unload: 2') },
    @{ Name = 'unexpected-section-text'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n    Unrecognized Warning: 1`n" },
    @{ Name = 'leaked-nonpaged-alloc'; Out = ($goodUnloadWithStats -replace 'Current Pool Allocations:\s*\(\s*0\s*/\s*0\s*\)', 'Current Pool Allocations: (1 / 0)') },
    @{ Name = 'leaked-paged-alloc'; Out = ($goodUnloadWithStats -replace 'Current Pool Allocations:\s*\(\s*0\s*/\s*0\s*\)', 'Current Pool Allocations: (0 / 1)') },
    @{ Name = 'leaked-bytes'; Out = ($goodUnloadWithStats -replace 'Current Pool Bytes:\s*\(\s*0\s*/\s*0\s*\)', 'Current Pool Bytes: (0 / 64)') },
    @{ Name = 'leaked-contiguous'; Out = ($goodUnloadWithStats -replace 'Contiguous Memory Bytes:\s+0', 'Contiguous Memory Bytes: 4096') },
    @{ Name = 'partial-stats-missing-alloc'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n    Current Pool Bytes: (0 / 0)`n    Contiguous Memory Bytes: 0`n  MODULE: other.sys (load: 1 / unload: 1)`n    Current Pool Allocations: (0 / 0)`n" },
    @{ Name = 'partial-stats-missing-bytes'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n    Current Pool Allocations: (0 / 0)`n    Contiguous Memory Bytes: 0`n" },
    @{ Name = 'partial-stats-missing-contig'; Out = "Verifier Flags: 0x021209bb`n  Pool Allocations Failed: 0`n  Pool Allocations With No Tag: 0`n  MODULE: dokan3.sys (load: 1 / unload: 1)`n    Current Pool Allocations: (0 / 0)`n    Current Pool Bytes: (0 / 0)`n" }
)) {
    $threw = $false
    try { Assert-DriverVerifierUnloadedClean -QueryOutput $badUnload.Out } catch { $threw = $true }
    if (-not $threw) { throw "Assert-DriverVerifierUnloadedClean unexpectedly accepted $($badUnload.Name)" }
}

$script:unloadAttempts = 0
$script:unloadSlept = 0
$unloadParams = @{
    DokanCtlPath   = 'dokanctl.exe'
    TimeoutSeconds = 5
    PollIntervalMs = 15
    RunUnload      = {
        param([string]$Exe)
        $script:unloadAttempts++
        if ($script:unloadAttempts -lt 3) {
            return @{ ExitCode = 1; Output = 'Driver unload failed (error = 170)' }
        }
        return @{ ExitCode = 0; Output = 'Driver unloaded successfully.' }
    }
    SleepMs        = { param([int]$Ms) $script:unloadSlept += $Ms }
}
Invoke-DokanDriverUnload @unloadParams
if ($script:unloadAttempts -ne 3 -or $script:unloadSlept -ne 30) {
    throw "Invoke-DokanDriverUnload retry failed: attempts=$($script:unloadAttempts) slept=$($script:unloadSlept)"
}

$script:unloadFailAttempts = 0
$threw = $false
$unloadFailParams = @{
    DokanCtlPath   = 'dokanctl.exe'
    TimeoutSeconds = 5
    PollIntervalMs = 15
    RunUnload      = {
        param([string]$Exe)
        $script:unloadFailAttempts++
        return @{ ExitCode = 1; Output = 'Driver unload failed (error = 5)' }
    }
    SleepMs        = { param([int]$Ms) throw 'Must not sleep on non-busy failure' }
}
try {
    Invoke-DokanDriverUnload @unloadFailParams
} catch {
    $threw = $true
}
if (-not $threw -or $script:unloadFailAttempts -ne 1) {
    throw "Invoke-DokanDriverUnload should fail fast on error = 5: threw=$threw attempts=$($script:unloadFailAttempts)"
}

$threw = $false
$unloadTimeoutParams = @{
    DokanCtlPath   = 'dokanctl.exe'
    TimeoutSeconds = 0
    PollIntervalMs = 0
    RunUnload      = { param([string]$Exe) return @{ ExitCode = 1; Output = 'Driver unload failed (error = 170)' } }
    SleepMs        = { param([int]$Ms) }
}
try {
    Invoke-DokanDriverUnload @unloadTimeoutParams
} catch {
    $threw = $true
}
if (-not $threw) {
    throw 'Invoke-DokanDriverUnload should throw when ERROR_BUSY persists past timeout'
}

$script:dvPollCount = 0
$script:dvSlept = 0
$dvWaitParams = @{
    TimeoutSeconds = 5
    PollIntervalMs = 10
    QueryVerifier  = {
        $script:dvPollCount++
        if ($script:dvPollCount -lt 3) {
            return "  Pool Allocations Failed: 0`n  MODULE: dokan3.sys (load: 2 / unload: 1)`n"
        }
        return $goodUnloadOmitted
    }
    SleepMs        = { param([int]$Ms) $script:dvSlept += $Ms }
}
$waited = Wait-DriverVerifierUnloaded @dvWaitParams
if ($script:dvPollCount -ne 3 -or $script:dvSlept -ne 20 -or $waited -notmatch 'load: 3 / unload: 3') {
    throw "Wait-DriverVerifierUnloaded retry failed: polls=$($script:dvPollCount) slept=$($script:dvSlept)"
}

$threw = $false
$errMsg = ''
$dvTimeoutParams = @{
    TimeoutSeconds = 0
    PollIntervalMs = 0
    QueryVerifier  = { return "  MODULE: dokan3.sys (load: 1 / unload: 0)`n" }
    SleepMs        = { param([int]$Ms) }
}
try {
    [void](Wait-DriverVerifierUnloaded @dvTimeoutParams)
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'Timed out') {
    throw "Wait-DriverVerifierUnloaded timeout case failed: threw=$threw msg='$errMsg'"
}

# Get-NtDirectoryEntries unit tests
$ntList = @(Get-NtDirectoryEntries -DirectoryPath '\Device' -DriverTestExe '/fake/dokan_driver_test.exe' -RunHelper {
    param([string]$Exe, [string]$Dir)
    if ($Exe -ne '/fake/dokan_driver_test.exe' -or $Dir -ne '\Device') {
        throw "Unexpected args: exe=$Exe dir=$Dir"
    }
    return @{ ExitCode = 0; Lines = @('Mup', '', '  ', 'C: -> \Device\HarddiskVolume1') }
})
if ($ntList.Count -ne 2 -or $ntList[0] -ne 'Mup' -or $ntList[1] -ne 'C: -> \Device\HarddiskVolume1') {
    throw "Get-NtDirectoryEntries returned unexpected entries: $($ntList -join ', ')"
}
$threw = $false
try {
    Get-NtDirectoryEntries -DirectoryPath '\Device' -RunHelper { return @{ ExitCode = 1; Lines = @('NtOpenDirectoryObject failed') } } | Out-Null
} catch { $threw = $true }
if (-not $threw) { throw 'Get-NtDirectoryEntries unexpectedly accepted non-zero helper exit' }
$threw = $false
$errMsg = ''
try {
    Get-NtDirectoryEntries -DirectoryPath '\Device' -DriverTestExe (Join-Path -Path $workDir -ChildPath 'nonexistent_dokan_driver_test.exe') | Out-Null
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'not found') {
    throw "Get-NtDirectoryEntries missing-exe case failed: threw=$threw msg='$errMsg'"
}

# Assert-NoLingeringDokanObjects unit tests (including Dokan 2.x coexistence objects)
Assert-NoLingeringDokanObjects -GetEntries {
    param([string]$Dir)
    if ($Dir -eq '\Device') {
        return @('HarddiskVolume1', 'Mup', 'Dokan_2', 'DokanFs2', 'DokanCdFs2', 'DokanRedirector2', 'DokanRedirector2{11111111-2222-3333-4444-555555555555}', 'Volume{11111111-2222-3333-4444-555555555555}')
    }
    return @('C: -> \Device\HarddiskVolume1', 'Dokan_2 -> \Device\Dokan_2', 'N: -> \Device\Dokan_2{11111111-2222-3333-4444-555555555555}', 'O: -> \Device\DokanRedirector2{11111111-2222-3333-4444-555555555555}', 'MountPointManager', 'Volume{11111111-2222-3333-4444-555555555555}')
}
foreach ($badObj in @(
    @{ Name = 'empty-device-dir'; Dev = @(); Sym = @('C:') },
    @{ Name = 'empty-global-dir'; Dev = @('Mup'); Sym = @() },
    @{ Name = 'lingering-dokan-control'; Dev = @('Mup', 'Dokan_3'); Sym = @('C:') },
    @{ Name = 'lingering-dokan-fs'; Dev = @('Mup', 'DokanFs3'); Sym = @('C:') },
    @{ Name = 'lingering-dokan-cdfs'; Dev = @('Mup', 'DokanCdFs3'); Sym = @('C:') },
    @{ Name = 'lingering-dokan-symlink'; Dev = @('Mup'); Sym = @('C:', 'DokanRedirector3') },
    @{ Name = 'lingering-dokan-redirector-guid-device'; Dev = @('Mup', 'DokanRedirector3{9819c768-1234-abcd-90f4-fdb87add2fdd}'); Sym = @('C:') },
    @{ Name = 'lingering-dokan-redirector-guid-target'; Dev = @('Mup'); Sym = @('C: -> \Device\HarddiskVolume1', 'M: -> \Device\DokanRedirector3{9819c768-1234-abcd-90f4-fdb87add2fdd}') },
    @{ Name = 'lingering-dokan-volume-device'; Dev = @('Mup', 'Volume{9819c768-1234-abcd-90f4-fdb87add2fdd}'); Sym = @('C:') },
    @{ Name = 'lingering-dokan-volume-symlink'; Dev = @('Mup'); Sym = @('C:', 'Volume{9819C768-44BA-4BE7-90F4-FDB87ADD2FDD}') },
    @{ Name = 'lingering-drive-letter-volume-target'; Dev = @('Mup'); Sym = @('C: -> \Device\HarddiskVolume1', 'M: -> \Device\Volume{9819c768-1234-abcd-90f4-fdb87add2fdd}') },
    @{ Name = 'lingering-drive-letter-dokan-target'; Dev = @('Mup'); Sym = @('C: -> \Device\HarddiskVolume1', 'M: -> \Device\Dokan_3{9819c768-1234-abcd-90f4-fdb87add2fdd}') }
)) {
    $threw = $false
    try {
        Assert-NoLingeringDokanObjects -GetEntries {
            param([string]$Dir)
            if ($Dir -eq '\Device') { return $badObj.Dev }
            return $badObj.Sym
        }
    } catch { $threw = $true }
    if (-not $threw) { throw "Assert-NoLingeringDokanObjects unexpectedly accepted $($badObj.Name)" }
}

# Assert-FltmcNoLingeringDokan unit tests
$cleanFltmc = "Filter                Volume Name`r`n--------------------  -----------`r`nFileInfo              C:`r`nWdFilter              \Device\Mup`r`n"
Assert-FltmcNoLingeringDokan -RunFltmc { return @{ ExitCode = 0; Output = $cleanFltmc } }
foreach ($badFltmc in @(
    @{ Name = 'nonzero-exit'; Res = @{ ExitCode = 1; Output = $cleanFltmc } },
    @{ Name = 'empty-output'; Res = @{ ExitCode = 0; Output = '' } },
    @{ Name = 'lingering-dokan-name'; Res = @{ ExitCode = 0; Output = ($cleanFltmc + "WdFilter              \Device\Dokan_3`r`n") } },
    @{ Name = 'lingering-dokan-guid'; Res = @{ ExitCode = 0; Output = ($cleanFltmc + "WdFilter              \Device\Volume{9819c768-beef-cafe-90f4-fdb87add2fdd}`r`n") } }
)) {
    $threw = $false
    try { Assert-FltmcNoLingeringDokan -RunFltmc { return $badFltmc.Res } } catch { $threw = $true }
    if (-not $threw) { throw "Assert-FltmcNoLingeringDokan unexpectedly accepted $($badFltmc.Name)" }
}

# Import-GuestNativeHelpers, GuestNativeHelpers.cs (C# 5 compile check) & collect_guest_diagnostics.ps1 -MissingDumpOnly checks
Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName 'Import-GuestNativeHelpers')
$guestRunText = Get-Content -LiteralPath (Resolve-Path 'scripts/ci/vm/run_guest_tests.ps1').Path -Raw
if ($guestRunText -match 'Add-Type\s+-TypeDefinition') {
    throw 'run_guest_tests.ps1 must not embed inline C# via Add-Type -TypeDefinition; keep native helpers in GuestNativeHelpers.cs.'
}
$threw = $false
$errMsg = ''
try {
    Import-GuestNativeHelpers -Path (Join-Path -Path $workDir -ChildPath 'nonexistent_GuestNativeHelpers.cs')
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'not found') {
    throw "Import-GuestNativeHelpers missing-file case failed: threw=$threw msg='$errMsg'"
}
$nativeHelpersPath = (Resolve-Path 'scripts/ci/vm/GuestNativeHelpers.cs').Path
if (-not ('TokenPrivileges' -as [type]) -or
    -not ('CrashTrigger' -as [type]) -or
    -not ('KernelModules' -as [type]) -or
    -not ('PrivilegeRestoreException' -as [type])) {
    Add-Type -LiteralPath $nativeHelpersPath -CompilerOptions '-langversion:5'
}
foreach ($className in @('CrashTrigger', 'TokenPrivileges', 'KernelModules', 'PrivilegeRestoreException')) {
    if (-not ($className -as [type])) {
        throw "GuestNativeHelpers.cs failed to compile/expose expected type $className under -langversion:5."
    }
}
if ($null -eq ([KernelModules].GetMethod('GetLoadedModules', [Type]::EmptyTypes))) {
    throw 'KernelModules must expose static GetLoadedModules().'
}
# Calling Import-GuestNativeHelpers once loaded is an idempotent no-op.
Import-GuestNativeHelpers -Path $nativeHelpersPath

Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName 'Test-IsPrivilegeRestoreException')
Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName 'Write-KernelModuleSnapshot')
$modLines = New-Object 'System.Collections.Generic.List[string]'
$modWriter = { param([string]$Line) $modLines.Add($Line) }
$singleSnap = @(Write-KernelModuleSnapshot -Label 'single' -GetModules { @('0xfffff80001000000 0x00800000 0x12345678 ntoskrnl.exe \SystemRoot\system32\ntoskrnl.exe') } -WriteLine $modWriter)
if ($singleSnap.Count -ne 1 -or $singleSnap[0] -notmatch 'ntoskrnl\.exe') {
    throw "Write-KernelModuleSnapshot single-entry result mismatch: count=$($singleSnap.Count)"
}
$modLines.Clear()
$snap1 = @(Write-KernelModuleSnapshot -Label 'post-install' -GetModules {
    @(
        '0xfffff80001000000 0x00800000 0x12345678 ntoskrnl.exe \SystemRoot\system32\ntoskrnl.exe',
        '0xfffff80100010000 0x0007e000 0xabcdef01 dokan3.sys \SystemRoot\System32\drivers\dokan3.sys'
    )
} -WriteLine $modWriter)
if ($snap1.Count -ne 2 -or $modLines.Count -ne 4 -or $modLines[0] -notmatch 'post-install, count=2') {
    throw "Write-KernelModuleSnapshot initial output mismatch: snap=$($snap1.Count) lines=$($modLines -join ' | ')"
}
$modLines.Clear()
$snapSame = @(Write-KernelModuleSnapshot -Label 'same' -Previous $snap1 -GetModules { $snap1 } -WriteLine $modWriter)
if ($snapSame.Count -ne 2 -or $modLines.Count -ne 1 -or $modLines[0] -notmatch 'unchanged \(count=2\)') {
    throw "Write-KernelModuleSnapshot unchanged output mismatch: $($modLines -join ' | ')"
}
$modLines.Clear()
$snap2 = @(Write-KernelModuleSnapshot -Label 'post-driver_test' -Previous $snap1 -GetModules {
    @(
        '0xfffff80001000000 0x00800000 0x12345678 ntoskrnl.exe \SystemRoot\system32\ntoskrnl.exe',
        '0xfffff80100090000 0x0007e000 0xabcdef01 dokan3.sys \SystemRoot\System32\drivers\dokan3.sys'
    )
} -WriteLine $modWriter)
if ($snap2.Count -ne 2 -or $modLines.Count -ne 3 -or $modLines[0] -notmatch '-1/\+1' -or
    $modLines[1] -notmatch '^- 0xfffff80100010000' -or $modLines[2] -notmatch '^\+ 0xfffff80100090000') {
    throw "Write-KernelModuleSnapshot delta output mismatch: $($modLines -join ' | ')"
}
$modWarn = @()
$snapErr = @(Write-KernelModuleSnapshot -Label 'err' -Previous $snap2 -GetModules { throw 'access denied' } -WriteLine $modWriter -WarningVariable modWarn -WarningAction SilentlyContinue)
if ($snapErr.Count -ne 2 -or $modWarn.Count -ne 1 -or "$($modWarn[0])" -notmatch 'access denied') {
    throw "Write-KernelModuleSnapshot error fallback mismatch: count=$($snapErr.Count) warn=$($modWarn -join '; ')"
}
$modWarn = @()
$snapEmpty = @(Write-KernelModuleSnapshot -Label 'empty' -Previous $snap2 -GetModules { @() } -WriteLine $modWriter -WarningVariable modWarn -WarningAction SilentlyContinue)
if ($snapEmpty.Count -ne 2 -or $modWarn.Count -ne 1 -or "$($modWarn[0])" -notmatch 'zero entries') {
    throw "Write-KernelModuleSnapshot empty fallback mismatch: count=$($snapEmpty.Count) warn=$($modWarn -join '; ')"
}
foreach ($wrapRestore in @($false, $true)) {
    $modWarn = @()
    $restoreThrew = $false
    $restoreMsg = ''
    try {
        $null = @(Write-KernelModuleSnapshot -Label 'restore-fail' -Previous $snap2 -GetModules {
            $inner = [PrivilegeRestoreException]::new('Failed to restore SeDebugPrivilege.', [System.ComponentModel.Win32Exception]::new(1300))
            if ($wrapRestore) {
                throw [System.Management.Automation.MethodInvocationException]::new('Exception calling "GetLoadedModules": restore failed', $inner)
            }
            throw $inner
        } -WriteLine $modWriter -WarningVariable modWarn -WarningAction SilentlyContinue)
    } catch {
        $restoreThrew = $true
        $restoreMsg = $_.Exception.Message
    }
    if (-not $restoreThrew -or $modWarn.Count -ne 0 -or $restoreMsg -notmatch 'restore') {
        throw "Write-KernelModuleSnapshot must rethrow PrivilegeRestoreException (wrapped=$wrapRestore): threw=$restoreThrew warn=$($modWarn.Count) msg='$restoreMsg'"
    }
}

$diagPath = (Resolve-Path 'scripts/ci/vm/collect_guest_diagnostics.ps1').Path
$diagText = Get-Content -LiteralPath $diagPath -Raw
$diagAst = [System.Management.Automation.Language.Parser]::ParseFile($diagPath, [ref]$null, [ref]$null)
$hasMissingDumpSwitch = $null -ne $diagAst.ParamBlock -and ($diagAst.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -eq 'MissingDumpOnly' })
if (-not $hasMissingDumpSwitch) {
    throw 'collect_guest_diagnostics.ps1 must declare the -MissingDumpOnly switch parameter.'
}
$missingDumpFn = $diagAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
    $n.Name -eq 'Write-MissingDumpDiagnostics'
}, $true)
if ($null -eq $missingDumpFn) {
    throw 'collect_guest_diagnostics.ps1 must define Write-MissingDumpDiagnostics.'
}
$ccNamesAssign = $missingDumpFn.Find({
    param($n)
    $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
    $n.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
    $n.Left.VariablePath.UserPath -eq 'ccNames'
}, $true)
$ccNameValues = @()
if ($null -ne $ccNamesAssign) {
    $ccNameValues = @($ccNamesAssign.Right.FindAll({
        param($n)
        $n -is [System.Management.Automation.Language.StringConstantExpressionAst]
    }, $true) | ForEach-Object { $_.Value })
}
foreach ($requiredCcName in @('DisplayDisabled', 'EnableLogFile', 'DumpLogLevel')) {
    if ($requiredCcName -notin $ccNameValues) {
        throw "Write-MissingDumpDiagnostics ccNames must include '$requiredCcName'."
    }
}
if ($diagText -match "['""]SaveDump['""]") {
    throw "collect_guest_diagnostics.ps1 must not query unregistered 'SaveDump' (use 'Save Dump')."
}
$hasProviderHashtable = $null -ne $diagAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.HashtableAst] -and
    $n.Extent.Text -match '\bProviderName\b'
}, $true)
if ($hasProviderHashtable) {
    throw 'collect_guest_diagnostics.ps1 must query providers via -FilterXPath, not -FilterHashtable ProviderName.'
}
$dumpStackFn = $diagAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
    $n.Name -eq 'Write-DumpStackLogs'
}, $true)
if ($null -eq $dumpStackFn -or
    $dumpStackFn.Extent.Text -notmatch 'Get-ChildItem\s+-LiteralPath\b[^\r\n]*-Filter\b') {
    throw 'Write-DumpStackLogs must enumerate with Get-ChildItem -LiteralPath ... -Filter so PS 5.1 finds locked DumpStack.log.tmp.'
}

foreach ($diagFn in @(
    'Format-KernelPower41EventData',
    'Write-FormattedDiagEvent',
    'Format-RegistryValue',
    'Write-RegistryValuesSummary',
    'Read-BoundedTextFile',
    'Write-MinidumpDirListing',
    'Write-DumpStackLogs',
    'Write-CrashDumpSystemEvents',
    'Get-CrashdumpChannelEvents',
    'Write-CrashdumpOperationalEvents',
    'Write-DiagSection',
    'ConvertTo-DiagSinceBootUtc',
    'Resolve-DiagTimeWindow',
    'Get-DiagEventXPath',
    'Protect-IfsTestCommandLine',
    'Get-EventDataMap',
    'Format-IfsTest4688Event',
    'Write-IfsTestProcessCreationEvents',
    'Write-MatchingDiagEvents',
    'Write-DiagEvents'
)) {
    Invoke-Expression (Import-AstFunction -FilePath $diagPath -FunctionName $diagFn)
}

$kp41 = [pscustomobject]@{
    TimeCreated      = [DateTime]::SpecifyKind([DateTime]'2026-12-25T02:40:18Z', [DateTimeKind]::Utc)
    Id               = 41
    LevelDisplayName = 'Critical'
    ProviderName     = 'Microsoft-Windows-Kernel-Power'
    Message          = 'Unexpected reboot.'
}
$kp41 | Add-Member -MemberType ScriptMethod -Name ToXml -Value {
    '<Event xmlns="http://schemas.microsoft.com/win/2004/08/events/event"><EventData><Data Name="BugcheckCode">209</Data><Data Name="BugcheckParameter1">0xffffad0da0c8f318</Data></EventData></Event>'
}
$kp41Out = @(Write-FormattedDiagEvent -EventRecord $kp41)
if ($kp41Out.Count -ne 2 -or $kp41Out[1] -ne '  EventData: BugcheckCode=209 BugcheckParameter1=0xffffad0da0c8f318') {
    throw "Kernel-Power 41 EventData formatting mismatch: $($kp41Out -join ' | ')"
}
$kp41Bad = [pscustomobject]@{ Id = 41; ProviderName = 'Microsoft-Windows-Kernel-Power' }
$kp41Bad | Add-Member -MemberType ScriptMethod -Name ToXml -Value { '<not-xml' }
if ((Format-KernelPower41EventData -EventRecord $kp41Bad) -notmatch 'EventData parse error') {
    throw 'Format-KernelPower41EventData must report malformed XML without throwing.'
}
$kp41NoData = [pscustomobject]@{ Id = 41; ProviderName = 'Microsoft-Windows-Kernel-Power' }
$kp41NoData | Add-Member -MemberType ScriptMethod -Name ToXml -Value { '<Event xmlns="http://schemas.microsoft.com/win/2004/08/events/event"><System/></Event>' }
if ((Format-KernelPower41EventData -EventRecord $kp41NoData) -ne '') {
    throw 'Format-KernelPower41EventData must return empty string when EventData is absent.'
}
$otherEv = [pscustomobject]@{
    TimeCreated      = [DateTime]::SpecifyKind([DateTime]'2026-12-25T02:40:19Z', [DateTimeKind]::Utc)
    Id               = 46
    LevelDisplayName = 'Error'
    ProviderName     = 'volmgr'
    Message          = 'Crash dump initialization failed.'
}
if ((Format-KernelPower41EventData -EventRecord $otherEv) -ne '') {
    throw 'Format-KernelPower41EventData must ignore non-Kernel-Power-41 events.'
}

$seenXPaths = New-Object 'System.Collections.Generic.List[string]'
$sysEvOut = @(Write-CrashDumpSystemEvents -Providers @('volmgr', 'Save Dump', 'BrokenProv', 'Microsoft-Windows-Kernel-Power') -QueryEvents {
    param([string]$LogName, [string]$XPath, [int]$Limit)
    $seenXPaths.Add("$LogName|$XPath|$Limit")
    if ($XPath -like "*'volmgr'*") { return $otherEv }
    if ($XPath -like "*'Save Dump'*") {
        $rec = New-Object System.Management.Automation.ErrorRecord (
            (New-Object System.Exception 'No events were found.'),
            'NoMatchingEventsFound,Microsoft.PowerShell.Commands.GetWinEventCommand',
            [System.Management.Automation.ErrorCategory]::ObjectNotFound,
            $null
        )
        throw $rec
    }
    if ($XPath -like "*'BrokenProv'*") { throw [System.InvalidOperationException]::new('boom') }
    return $kp41
})
if ($seenXPaths.Count -ne 4 -or $seenXPaths[1] -ne "System|*[System[Provider[@Name='Save Dump']]]|25") {
    throw "Write-CrashDumpSystemEvents XPath mismatch: $($seenXPaths -join ' ; ')"
}
$sysEvJoined = $sysEvOut -join "`n"
if ($sysEvJoined -notmatch '\[event query error\] Provider=BrokenProv: boom' -or
    $sysEvJoined -match 'Save Dump' -or
    $sysEvOut.Count -ne 4 -or
    $sysEvOut[1] -notmatch 'Id=46' -or
    $sysEvOut[2] -notmatch 'Id=41' -or
    $sysEvOut[3] -notmatch 'BugcheckCode=209') {
    throw "Write-CrashDumpSystemEvents output mismatch: $sysEvJoined"
}
$defaultXPaths = New-Object 'System.Collections.Generic.List[string]'
$sysEvNone = @(Write-CrashDumpSystemEvents -QueryEvents {
    param($L, $X, $N)
    $defaultXPaths.Add("$L|$X|$N")
    @()
})
$expectedDefaultXPaths = @(
    "System|*[System[Provider[@Name='volmgr']]]|25",
    "System|*[System[Provider[@Name='Save Dump']]]|25",
    "System|*[System[Provider[@Name='Microsoft-Windows-WER-SystemErrorReporting']]]|25",
    "System|*[System[Provider[@Name='Microsoft-Windows-Kernel-Power']]]|25"
)
if (($defaultXPaths -join ';') -ne ($expectedDefaultXPaths -join ';')) {
    throw "Write-CrashDumpSystemEvents default providers mismatch: $($defaultXPaths -join ' ; ')"
}
if ($sysEvNone.Count -ne 1 -or $sysEvNone[0] -ne 'Crash-dump System events: (none)') {
    throw "Write-CrashDumpSystemEvents empty mismatch: $($sysEvNone -join ' | ')"
}

$opMissing = @(Write-CrashdumpOperationalEvents -GetLogInfo {
    $rec = New-Object System.Management.Automation.ErrorRecord (
        (New-Object System.Exception 'Not found'),
        'NoMatchingLogsFound,Microsoft.PowerShell.Commands.GetWinEventCommand',
        [System.Management.Automation.ErrorCategory]::ObjectNotFound,
        $null
    )
    throw $rec
})
if ($opMissing[0] -ne 'Microsoft-Windows-Crashdump/Operational: (not present)') {
    throw "Write-CrashdumpOperationalEvents missing mismatch: $($opMissing -join ' | ')"
}
$opDisabled = @(Write-CrashdumpOperationalEvents -GetLogInfo { [pscustomobject]@{ IsEnabled = $false } })
if ($opDisabled[0] -ne 'Microsoft-Windows-Crashdump/Operational: (disabled)') {
    throw "Write-CrashdumpOperationalEvents disabled mismatch: $($opDisabled -join ' | ')"
}
$opEvents = @(Write-CrashdumpOperationalEvents -GetLogInfo { [pscustomobject]@{ IsEnabled = $true } } -QueryEvents { param($N, $L) @($otherEv) })
if ($opEvents.Count -ne 2 -or $opEvents[0] -notmatch '\(1 event\(s\)\)' -or $opEvents[1] -notmatch 'Id=46') {
    throw "Write-CrashdumpOperationalEvents events mismatch: $($opEvents -join ' | ')"
}
$opNone = @(Write-CrashdumpOperationalEvents -GetLogInfo { [pscustomobject]@{ IsEnabled = $true } } -QueryEvents {
    $rec = New-Object System.Management.Automation.ErrorRecord (
        (New-Object System.Exception 'No events'),
        'NoMatchingEventsFound,Microsoft.PowerShell.Commands.GetWinEventCommand',
        [System.Management.Automation.ErrorCategory]::ObjectNotFound,
        $null
    )
    throw $rec
})
if ($opNone[0] -ne 'Microsoft-Windows-Crashdump/Operational: (none)') {
    throw "Write-CrashdumpOperationalEvents empty mismatch: $($opNone -join ' | ')"
}
$opErr = @(Write-CrashdumpOperationalEvents -GetLogInfo { [pscustomobject]@{ IsEnabled = $true } } -QueryEvents { throw 'denied' })
if ($opErr[0] -ne 'Microsoft-Windows-Crashdump/Operational: (query error: denied)') {
    throw "Write-CrashdumpOperationalEvents error mismatch: $($opErr -join ' | ')"
}
foreach ($ltCase in @(
    @{ Name = 'analytical'; HasProp = $true; LogType = 'Analytical'; ExpectOldest = $true },
    @{ Name = 'debug'; HasProp = $true; LogType = 'Debug'; ExpectOldest = $true },
    @{ Name = 'operational'; HasProp = $true; LogType = 'Operational'; ExpectOldest = $false },
    @{ Name = 'administrative'; HasProp = $true; LogType = 'Administrative'; ExpectOldest = $false },
    @{ Name = 'null'; HasProp = $true; LogType = $null; ExpectOldest = $false },
    @{ Name = 'missing'; HasProp = $false; LogType = $null; ExpectOldest = $false }
)) {
    $seenOpArgs = New-Object 'System.Collections.Generic.List[object]'
    $ltInfo = if ($ltCase.HasProp) {
        [pscustomobject]@{ IsEnabled = $true; LogType = $ltCase.LogType }
    } else {
        [pscustomobject]@{ IsEnabled = $true }
    }
    $ltOut = @(Write-CrashdumpOperationalEvents -MaxEvents 7 -GetLogInfo { $ltInfo } -QueryEvents {
        param([string]$N, [int]$L, [bool]$O)
        $seenOpArgs.Add([pscustomobject]@{ Name = $N; Limit = $L; Oldest = $O })
        @()
    })
    if ($seenOpArgs.Count -ne 1 -or
        $seenOpArgs[0].Name -ne 'Microsoft-Windows-Crashdump/Operational' -or
        $seenOpArgs[0].Limit -ne 7 -or
        $seenOpArgs[0].Oldest -ne $ltCase.ExpectOldest -or
        $ltOut[0] -ne 'Microsoft-Windows-Crashdump/Operational: (none)') {
        throw "Write-CrashdumpOperationalEvents LogType ($($ltCase.Name)) mismatch: args=$($seenOpArgs | ConvertTo-Json -Compress) out=$($ltOut -join ' | ')"
    }
}
& {
    $calls = New-Object 'System.Collections.Generic.List[object]'
    $mode = 'many'
    $mkEv = {
        param([int]$Id)
        [pscustomobject]@{
            TimeCreated      = [DateTime]::SpecifyKind(([DateTime]'2026-12-25T02:40:00Z').AddSeconds($Id), [DateTimeKind]::Utc)
            Id               = $Id
            LevelDisplayName = 'Information'
            ProviderName     = 'Microsoft-Windows-Crashdump'
            Message          = "ev $Id"
        }
    }
    function Get-WinEvent {
        [CmdletBinding()]
        [OutputType([object[]])]
        param(
            [string]$LogName,
            [int]$MaxEvents,
            [switch]$Oldest
        )
        $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
        $calls.Add([pscustomobject]@{
            LogName      = $LogName
            HasMaxEvents = $PSBoundParameters.ContainsKey('MaxEvents')
            MaxEvents    = $MaxEvents
            Oldest       = $Oldest.IsPresent
            ErrorAction  = $ea
        })
        if ($mode -eq 'empty') {
            $rec = New-Object System.Management.Automation.ErrorRecord (
                (New-Object System.Exception 'No events'),
                'NoMatchingEventsFound,Microsoft.PowerShell.Commands.GetWinEventCommand',
                [System.Management.Automation.ErrorCategory]::ObjectNotFound,
                $null
            )
            throw $rec
        }
        if ($mode -eq 'one') {
            return @((& $mkEv 7))
        }
        if ($mode -eq 'op') {
            return @((& $mkEv 9), (& $mkEv 8))
        }
        return @((& $mkEv 1), (& $mkEv 2), (& $mkEv 3), (& $mkEv 4))
    }

    $anMany = @(Write-CrashdumpOperationalEvents -MaxEvents 2 -GetLogInfo { [pscustomobject]@{ IsEnabled = $true; LogType = 'Analytical' } })
    if ($calls.Count -ne 1 -or -not $calls[0].Oldest -or $calls[0].HasMaxEvents -or $calls[0].ErrorAction -ne 'Stop' -or
        $anMany.Count -ne 3 -or $anMany[0] -notmatch '\(2 event\(s\)\)' -or $anMany[1] -notmatch 'Id=4\b' -or $anMany[2] -notmatch 'Id=3\b') {
        throw "Default QueryEvents Analytical tail/order mismatch: calls=$($calls | ConvertTo-Json -Compress) out=$($anMany -join ' | ')"
    }

    $calls.Clear()
    $mode = 'one'
    $anOne = @(Write-CrashdumpOperationalEvents -MaxEvents 2 -GetLogInfo { [pscustomobject]@{ IsEnabled = $true; LogType = 'Debug' } })
    if ($calls.Count -ne 1 -or -not $calls[0].Oldest -or $calls[0].HasMaxEvents -or
        $anOne.Count -ne 2 -or $anOne[0] -notmatch '\(1 event\(s\)\)' -or $anOne[1] -notmatch 'Id=7\b') {
        throw "Default QueryEvents Debug single-event mismatch: out=$($anOne -join ' | ')"
    }

    $calls.Clear()
    $mode = 'empty'
    $anEmpty = @(Write-CrashdumpOperationalEvents -MaxEvents 2 -GetLogInfo { [pscustomobject]@{ IsEnabled = $true; LogType = 'Analytical' } })
    if ($calls.Count -ne 1 -or -not $calls[0].Oldest -or $anEmpty.Count -ne 1 -or
        $anEmpty[0] -ne 'Microsoft-Windows-Crashdump/Operational: (none)') {
        throw "Default QueryEvents Analytical empty mismatch: out=$($anEmpty -join ' | ')"
    }

    $calls.Clear()
    $mode = 'op'
    $opDefault = @(Write-CrashdumpOperationalEvents -MaxEvents 2 -GetLogInfo { [pscustomobject]@{ IsEnabled = $true; LogType = 'Operational' } })
    if ($calls.Count -ne 1 -or $calls[0].Oldest -or -not $calls[0].HasMaxEvents -or $calls[0].MaxEvents -ne 2 -or $calls[0].ErrorAction -ne 'Stop' -or
        $opDefault.Count -ne 3 -or $opDefault[1] -notmatch 'Id=9\b' -or $opDefault[2] -notmatch 'Id=8\b') {
        throw "Default QueryEvents Operational mismatch: calls=$($calls | ConvertTo-Json -Compress) out=$($opDefault -join ' | ')"
    }
}

$longBytes = New-Object byte[] 40
$longBytes[0] = 0xAB
$longBytes[1] = 0x0F
$fakeReg = [pscustomobject]@{
    CrashDumpEnabled = 2
    PagingFiles      = [string[]]@('C:\pagefile.sys 2048 4096')
    DumpFilters      = @('dumpfve.sys', 'custom.sys')
    EmptyMulti       = @()
    RawBin           = $longBytes
    EmptyBin         = [byte[]]@()
    PSPath           = 'ignored'
}
$regNamed = @(Write-RegistryValuesSummary -Label 'CrashControl' -Path 'HKLM:\fake' -Names @('CrashDumpEnabled', 'PagingFiles', 'DumpFilters', 'EmptyMulti', 'RawBin', 'EmptyBin', 'Missing') -GetProps { $fakeReg })
if ($regNamed[0] -notmatch 'CrashDumpEnabled=2 PagingFiles=\[C:\\pagefile\.sys 2048 4096\] DumpFilters=\[dumpfve\.sys; custom\.sys\] EmptyMulti=\[\] RawBin=0xab0f0{60}\.\.\.\(40B\) EmptyBin=<empty> Missing=<unset>') {
    throw "Write-RegistryValuesSummary named mismatch: $($regNamed[0])"
}
$regSingle = @(Write-RegistryValuesSummary -Label 'One' -Path 'HKLM:\fake' -Names @('CrashDumpEnabled') -GetProps { $fakeReg })
if ($regSingle[0] -ne 'One: CrashDumpEnabled=2') {
    throw "Write-RegistryValuesSummary single-key mismatch: $($regSingle[0])"
}
$regAll = @(Write-RegistryValuesSummary -Label 'LastCrashdump' -Path 'HKLM:\fake' -GetProps { [pscustomobject]@{ Z = 1; A = 2; PSPath = 'x'; PSProvider = 'y' } })
if ($regAll[0] -ne 'LastCrashdump: A=2 Z=1') {
    throw "Write-RegistryValuesSummary all-keys mismatch: $($regAll[0])"
}
$regNone = @(Write-RegistryValuesSummary -Label 'LastCrashdump' -Path 'HKLM:\fake' -GetProps { $null })
if ($regNone[0] -ne 'LastCrashdump: (none)') {
    throw "Write-RegistryValuesSummary missing mismatch: $($regNone[0])"
}

$miniDir = Join-Path -Path $workDir -ChildPath 'Minidump'
New-Item -ItemType Directory -Force -Path $miniDir | Out-Null
[System.IO.File]::WriteAllBytes((Join-Path -Path $miniDir -ChildPath '122526-01.dmp'), [byte[]]@(1, 2, 3, 4))
$dsLog = Join-Path -Path $workDir -ChildPath 'DumpStack.log'
$dsLines = (1..65 | ForEach-Object { "line $_" }) -join "`r`n"
$dsBytes = [System.Text.Encoding]::UTF8.GetBytes($dsLines) + (New-Object byte[] 128)
[System.IO.File]::WriteAllBytes($dsLog, $dsBytes)
$dsUtf16 = Join-Path -Path $workDir -ChildPath 'DumpStack.log.u16'
$u16Bytes = [byte[]]@(0xFF, 0xFE) + [System.Text.Encoding]::Unicode.GetBytes("utf16 ok`r`n")
[System.IO.File]::WriteAllBytes($dsUtf16, $u16Bytes)
$artOut = @(
    Write-MinidumpDirListing -MinidumpDirs @($miniDir, "$miniDir/", $miniDir.ToUpperInvariant(), (Join-Path -Path $workDir -ChildPath 'NoSuchMini'))
    Write-DumpStackLogs -DumpStackDir $workDir -DumpStackFilter 'DumpStack.log*'
)
$artJoined = $artOut -join "`n"
if (@($artOut | Where-Object { $_ -match '^Minidump: .*122526-01\.dmp Size=4 ' }).Count -ne 1 -or
    @($artOut | Where-Object { $_ -match '^MinidumpDir ' }).Count -ne 1 -or
    $artJoined -notmatch 'NoSuchMini: \(none\)' -or
    $artJoined -notmatch 'showing last 60 of 65 lines read' -or
    $artJoined -match '(?m)^  line 5$' -or
    $artJoined -notmatch '(?m)^  line 6$' -or
    $artJoined -notmatch '(?m)^  line 65$' -or
    $artJoined -notmatch '(?m)^  utf16 ok$') {
    throw "Minidump/DumpStack listing output mismatch: $artJoined"
}
$dsBounded = Join-Path -Path $workDir -ChildPath 'bounded_utf8bom.log'
$boundedBytes = [byte[]]@(0xEF, 0xBB, 0xBF) + [System.Text.Encoding]::UTF8.GetBytes(('A' * 20) + "`r`nBEYOND_BYTE_CAP`r`n")
[System.IO.File]::WriteAllBytes($dsBounded, $boundedBytes)
$boundedOut = @(Read-BoundedTextFile -Path $dsBounded -MaxBytes 25 -MaxLineChars 10)
if ($boundedOut.Count -ne 2 -or
    $boundedOut[0] -ne ('  ... (read first 25 of {0} bytes)' -f $boundedBytes.Length) -or
    $boundedOut[1] -ne '  AAAAAAAAAA...' -or
    ($boundedOut -join "`n") -match 'BEYOND') {
    throw "Read-BoundedTextFile byte/char/BOM truncation mismatch: $($boundedOut -join ' | ')"
}
$artEmpty = @(Write-DumpStackLogs -DumpStackDir $workDir -DumpStackFilter 'NoDumpStack*')
if ($artEmpty.Count -ne 1 -or $artEmpty[0] -ne 'DumpStack: (none)') {
    throw "Write-DumpStackLogs empty mismatch: $($artEmpty -join ' | ')"
}

# ConvertTo-DiagSinceBootUtc & Resolve-DiagTimeWindow: clamp to initial test boot and cap future-dated bake events
$winNow = [DateTime]::new(2026, 12, 28, 18, 0, 0, [DateTimeKind]::Utc)
$parsedZ = ConvertTo-DiagSinceBootUtc -Value '2026-12-28T17:45:00.0000000Z'
$parsedOff = ConvertTo-DiagSinceBootUtc -Value '2026-12-28T09:45:00.0000000-08:00'
$parsedBare = ConvertTo-DiagSinceBootUtc -Value '2026-12-28T17:45:00'
$parsedBad = ConvertTo-DiagSinceBootUtc -Value 'not-a-timestamp'
$parsedEmpty = ConvertTo-DiagSinceBootUtc -Value ''
if ($parsedZ -ne $winNow.AddMinutes(-15) -or $parsedOff -ne $winNow.AddMinutes(-15) -or
    $parsedBare -ne $winNow.AddMinutes(-15) -or $null -ne $parsedBad -or $null -ne $parsedEmpty) {
    throw "ConvertTo-DiagSinceBootUtc mismatch: z=$parsedZ off=$parsedOff bare=$parsedBare bad=$parsedBad"
}
$wClamped = Resolve-DiagTimeWindow -NowUtc $winNow -LookbackMinutes 60 -SinceBootUtc $winNow.AddMinutes(-15)
if ($wClamped.StartUtc -ne $winNow.AddMinutes(-15) -or $wClamped.EndUtc -ne $winNow.AddMinutes(5)) {
    throw "Resolve-DiagTimeWindow clamp mismatch: $($wClamped.StartUtc.ToString('o')) .. $($wClamped.EndUtc.ToString('o'))"
}
$wOlder = Resolve-DiagTimeWindow -NowUtc $winNow -LookbackMinutes 60 -SinceBootUtc $winNow.AddHours(-3)
if ($wOlder.StartUtc -ne $winNow.AddMinutes(-60)) {
    throw "Resolve-DiagTimeWindow older boot mismatch: $($wOlder.StartUtc.ToString('o'))"
}
$wFuture = Resolve-DiagTimeWindow -NowUtc $winNow -LookbackMinutes 60 -SinceBootUtc $winNow.AddHours(8)
$wSmallSkew = Resolve-DiagTimeWindow -NowUtc $winNow -LookbackMinutes 60 -SinceBootUtc $winNow.AddMinutes(2)
if ($wFuture.StartUtc -ne $winNow.AddMinutes(-60) -or $wFuture.EndUtc -ne $winNow.AddMinutes(5) -or
    $wSmallSkew.StartUtc -ne $winNow.AddMinutes(-60)) {
    throw "Resolve-DiagTimeWindow future boot mismatch: $($wFuture.StartUtc.ToString('o')) skew=$($wSmallSkew.StartUtc.ToString('o'))"
}
$wNull = Resolve-DiagTimeWindow -NowUtc $winNow -LookbackMinutes 30 -SinceBootUtc $null
if ($wNull.StartUtc -ne $winNow.AddMinutes(-30)) {
    throw "Resolve-DiagTimeWindow null boot mismatch: $($wNull.StartUtc.ToString('o'))"
}
if ($diagText -match 'Resolve-DiagTimeWindow[^\r\n]*LastBoot') {
    throw 'collect_guest_diagnostics.ps1 must not clamp Resolve-DiagTimeWindow to current LastBootUpTime (drops pre-reboot events).'
}

# Get-DiagEventXPath & Write-DiagEvents: System Dokan3/non-Dokan3 split and TaskScheduler EventIds
$diagQueries = New-Object 'System.Collections.Generic.List[string]'
$mockDiagQuery = {
    param([string]$Name, [string]$XPath, [int]$Max)
    $diagQueries.Add("$Name|$XPath|$Max")
    if ($XPath -like "*@Name='Dokan3'*") {
        $rec = New-Object System.Management.Automation.ErrorRecord (
            (New-Object System.Exception 'No events were found.'),
            'NoMatchingEventsFound,Microsoft.PowerShell.Commands.GetWinEventCommand',
            [System.Management.Automation.ErrorCategory]::ObjectNotFound,
            $null
        )
        throw $rec
    }
    return @($otherEv)
}
$nonDokanArgs = @{
    LogName         = 'System'
    Title           = 'EventLog: System (non-Dokan3)'
    Levels          = @(1, 2, 3)
    ExcludeProvider = 'Dokan3'
    Limit           = 40
    StartUtc        = $wClamped.StartUtc
    EndUtc          = $wClamped.EndUtc
    GetLogInfo      = { param($N) [pscustomobject]@{ IsEnabled = $true } }
    QueryEvents     = $mockDiagQuery
}
$nonDokanOut = @(Write-DiagEvents @nonDokanArgs)
$dokanArgs = @{
    LogName         = 'System'
    Title           = 'EventLog: System (Dokan3)'
    Levels          = @(1, 2, 3)
    IncludeProvider = 'Dokan3'
    Limit           = 40
    StartUtc        = $wClamped.StartUtc
    EndUtc          = $wClamped.EndUtc
    GetLogInfo      = { param($N) [pscustomobject]@{ IsEnabled = $true } }
    QueryEvents     = $mockDiagQuery
}
$dokanOut = @(Write-DiagEvents @dokanArgs)
if ($diagQueries.Count -ne 2 -or
    -not $diagQueries[0].Contains("Provider[@Name!='Dokan3']") -or
    -not $diagQueries[0].Contains('(Level=1 or Level=2 or Level=3)') -or
    -not $diagQueries[0].EndsWith('|40') -or
    -not $diagQueries[1].Contains("Provider[@Name='Dokan3']") -or
    -not $diagQueries[1].EndsWith('|40') -or
    ($nonDokanOut -join "`n") -notmatch '=== EventLog: System \(non-Dokan3\) ===' -or
    ($nonDokanOut -join "`n") -notmatch 'Provider=volmgr' -or
    ($dokanOut -join "`n") -notmatch '\(no matching events in window\)') {
    throw "Write-DiagEvents split mismatch: queries=$($diagQueries -join '; ')"
}
$idXPath = Get-DiagEventXPath -StartUtc $wClamped.StartUtc -EndUtc $wClamped.EndUtc -EventIds @(100, 102)
if ($idXPath -notlike '*(EventID=100 or EventID=102)*') {
    throw "Get-DiagEventXPath EventIds mismatch: $idXPath"
}
if ($diagText -notmatch "Write-DiagEvents -LogName 'System'[^\r\n]*-Levels @\(1, 2, 3\) -ExcludeProvider 'Dokan3'" -or
    $diagText -notmatch "Write-DiagEvents -LogName 'System'[^\r\n]*-Levels @\(1, 2, 3\) -IncludeProvider 'Dokan3'") {
    throw 'collect_guest_diagnostics.ps1 must query System non-Dokan3 and Dokan3 separately.'
}
$diagCmdTexts = @($diagAst.FindAll({
    param($n)
    $n -is [System.Management.Automation.Language.CommandAst]
}, $true) | ForEach-Object { $_.Extent.Text })
foreach ($expectedDiagCmd in @(
    "Write-DiagEvents -LogName 'Microsoft-Windows-Storage-Storport/Operational' -Levels @(1, 2, 3) -Limit `$MaxEvents @diagBounds",
    "Write-DiagEvents -LogName 'Microsoft-Windows-Storage-Storport/Health' -Limit `$MaxEvents @diagBounds",
    "Write-DiagEvents -LogName 'Microsoft-Windows-Storage-ClassPnP/Operational' -Levels @(1, 2, 3) -Limit `$MaxEvents @diagBounds"
)) {
    if ($diagCmdTexts -cnotcontains $expectedDiagCmd) {
        throw "collect_guest_diagnostics.ps1 missing exact storage channel call: $expectedDiagCmd"
    }
}
$legacyStorPortStrings = @($diagAst.FindAll({
    param($n)
    $n -is [System.Management.Automation.Language.StringConstantExpressionAst] -and
    $n.Value -ieq 'Microsoft-Windows-StorPort/Operational'
}, $true))
if ($legacyStorPortStrings.Count -gt 0) {
    throw 'collect_guest_diagnostics.ps1 must not query the Analytic Microsoft-Windows-StorPort/Operational channel.'
}
$expectedStorPortRegCmd = "Write-RegistryValuesSummary -Label 'StorPort' -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\StorPort' -Names @('TelemetryDeviceHealthEnabled')"
if ($diagCmdTexts -cnotcontains $expectedStorPortRegCmd) {
    throw 'collect_guest_diagnostics.ps1 must log StorPort\TelemetryDeviceHealthEnabled.'
}
$storDeniedArgs = @{
    LogName     = 'Microsoft-Windows-Storage-Storport/Operational'
    Levels      = @(1, 2, 3)
    Limit       = 40
    StartUtc    = $wClamped.StartUtc
    EndUtc      = $wClamped.EndUtc
    GetLogInfo  = { param($N) return $null }
    QueryEvents = { param($N, $X, $M) throw [System.UnauthorizedAccessException]::new('denied') }
}
$storDeniedOut = @(Write-DiagEvents @storDeniedArgs) -join "`n"
if ($storDeniedOut -notmatch '\[event query error\] denied') {
    throw "Write-DiagEvents null-LogInfo error mismatch: $storDeniedOut"
}

# Write-DiagEvents -MessagePattern & separate Level 4 Dokan3 warning/failure scan
$dokanInfoAssign = $diagAst.Find({
    param($n)
    $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
    $n.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
    $n.Left.VariablePath.UserPath -eq 'dokanInfoArgs'
}, $true)
$dokanInfoHash = if ($null -ne $dokanInfoAssign) {
    $dokanInfoAssign.Right.Find({ param($n) $n -is [System.Management.Automation.Language.HashtableAst] }, $false)
} else {
    $null
}
if ($null -eq $dokanInfoHash -or $diagText -notmatch 'Write-DiagEvents @dokanInfoArgs @diagBounds') {
    throw 'collect_guest_diagnostics.ps1 must run a separate filtered Level 4 Dokan3 Write-DiagEvents query.'
}
$dokanInfoKv = @{}
foreach ($pair in $dokanInfoHash.KeyValuePairs) {
    $dokanInfoKv[$pair.Item1.SafeGetValue()] = $pair.Item2
}
$dokanInfoLevels = @($dokanInfoKv['Levels'].PipelineElements[0].Expression.SafeGetValue())
$dokanInfoPattern = [string]$dokanInfoKv['MessagePattern'].PipelineElements[0].Expression.SafeGetValue()
$dokanInfoScanLimit = [int]$dokanInfoKv['ScanLimit'].PipelineElements[0].Expression.SafeGetValue()
if ($dokanInfoKv['LogName'].PipelineElements[0].Expression.SafeGetValue() -ne 'System' -or
    $dokanInfoKv['IncludeProvider'].PipelineElements[0].Expression.SafeGetValue() -ne 'Dokan3' -or
    $dokanInfoKv['Limit'].Extent.Text.Trim() -ne '$MaxEvents' -or
    ($dokanInfoLevels -join ',') -ne '4' -or
    $dokanInfoScanLimit -lt 1000 -or
    [string]::IsNullOrWhiteSpace($dokanInfoPattern)) {
    throw "collect_guest_diagnostics.ps1 dokanInfoArgs mismatch: $($dokanInfoHash.Extent.Text)"
}
$makeDokanInfoEv = {
    param([int]$Sec, [AllowNull()]$Msg)
    [pscustomobject]@{
        TimeCreated      = $winNow.AddSeconds($Sec)
        Id               = 1
        LevelDisplayName = 'Information'
        ProviderName     = 'Dokan3'
        Message          = $Msg
    }
}
$dokanInfoSample = @(
    (& $makeDokanInfoEv 0 'Entered event start.'),
    $null,
    (& $makeDokanInfoEv 1 $null),
    (& $makeDokanInfoEv 2 'Warning: no matching IRPs found for reply.'),
    (& $makeDokanInfoEv 3 'Oplock request for \unfailed\failed_item.dat'),
    (& $makeDokanInfoEv 4 'Driver version check in event start failed.'),
    (& $makeDokanInfoEv 5 'Failed to resolve caller session ID.'),
    (& $makeDokanInfoEv 6 'Finished event start with status 1 and flags: 0')
)
$infoQueries = New-Object 'System.Collections.Generic.List[string]'
$infoTestArgs = @{
    LogName         = 'System'
    Title           = 'EventLog: System (Dokan3, Level 4 warnings/failures)'
    Levels          = @(4)
    IncludeProvider = 'Dokan3'
    MessagePattern  = $dokanInfoPattern
    Limit           = 3
    ScanLimit       = 20
    StartUtc        = $wClamped.StartUtc
    EndUtc          = $wClamped.EndUtc
    GetLogInfo      = { param($N) [pscustomobject]@{ IsEnabled = $true } }
    QueryEvents     = { param($N, $X, $M) $infoQueries.Add("$N|$X|$M"); return $dokanInfoSample }
}
$infoOut = @(Write-DiagEvents @infoTestArgs)
$infoJoined = $infoOut -join "`n"
if ($infoQueries.Count -ne 1 -or
    -not $infoQueries[0].Contains("Provider[@Name='Dokan3']") -or
    -not $infoQueries[0].Contains('(Level=4)') -or
    -not $infoQueries[0].EndsWith('|20') -or
    $infoJoined -notmatch 'Warning: no matching IRPs found for reply\.' -or
    $infoJoined -notmatch 'Driver version check in event start failed\.' -or
    $infoJoined -notmatch 'Failed to resolve caller session ID\.' -or
    $infoJoined -match 'Entered event start|Finished event start|unfailed|failed_item' -or
    $infoOut[-1] -ne '(scanned newest 6 events; showed 3, limit reached)') {
    throw "Write-DiagEvents Level 4 filter mismatch: q=$($infoQueries -join '; ') out=$infoJoined"
}
# Exact-count scan below ScanLimit omits the truncation footer even when matched == Limit.
$infoExactArgs = $infoTestArgs.Clone()
$infoExactArgs['Limit'] = 2
$infoExactArgs['ScanLimit'] = 10
$infoExactArgs['QueryEvents'] = {
    param($N, $X, $M)
    return @((& $makeDokanInfoEv 0 'Entered event start.'), (& $makeDokanInfoEv 1 'Warning: one'), (& $makeDokanInfoEv 2 'Mount failed.'))
}
$infoExactOut = @(Write-DiagEvents @infoExactArgs)
if ($infoExactOut.Count -ne 4 -or ($infoExactOut -join "`n") -match 'limit reached') {
    throw "Write-DiagEvents exact-fit filter mismatch: $($infoExactOut -join ' | ')"
}
# ScanLimit reached with matches, zero matches at ScanLimit, and zero matches below ScanLimit.
$infoScanCapArgs = $infoExactArgs.Clone()
$infoScanCapArgs['Limit'] = 10
$infoScanCapArgs['ScanLimit'] = 3
$infoScanCapQueries = New-Object 'System.Collections.Generic.List[int]'
$infoScanCapArgs['QueryEvents'] = {
    param($N, $X, $M)
    $infoScanCapQueries.Add($M)
    return @((& $makeDokanInfoEv 0 'Entered event start.'), (& $makeDokanInfoEv 1 'Warning: one'), (& $makeDokanInfoEv 2 'Mount failed.'))
}
$infoMaxRaisedOut = @(Write-DiagEvents @infoScanCapArgs)
if ($infoScanCapQueries.Count -ne 1 -or $infoScanCapQueries[0] -ne 10 -or ($infoMaxRaisedOut -join "`n") -match 'limit reached') {
    throw "Write-DiagEvents Limit>ScanLimit mismatch: max=$($infoScanCapQueries -join ',') out=$($infoMaxRaisedOut -join ' | ')"
}
$infoScanCapArgs['Limit'] = 2
$infoScanCapArgs['ScanLimit'] = 3
$infoScanCapOut = @(Write-DiagEvents @infoScanCapArgs)
if ($infoScanCapOut[-1] -ne '(scanned newest 3 events; showed 2, limit reached)') {
    throw "Write-DiagEvents ScanLimit truncation mismatch: $($infoScanCapOut -join ' | ')"
}
$infoZeroArgs = $infoTestArgs.Clone()
$infoZeroArgs['Limit'] = 2
$infoZeroArgs['ScanLimit'] = 2
$infoZeroArgs['QueryEvents'] = { param($N, $X, $M) return @((& $makeDokanInfoEv 0 'Entered event start.'), (& $makeDokanInfoEv 1 'Inserted new mount entry.')) }
$infoZeroCapOut = @(Write-DiagEvents @infoZeroArgs)
$infoZeroArgs['ScanLimit'] = 10
$infoZeroFullOut = @(Write-DiagEvents @infoZeroArgs)
$infoZeroArgs['Limit'] = 0
$infoZeroArgs['QueryEvents'] = { param($N, $X, $M) return @((& $makeDokanInfoEv 0 'Warning: suppressed')) }
$infoZeroLimitOut = @(Write-DiagEvents @infoZeroArgs)
$infoZeroArgs['Limit'] = 2
$infoZeroArgs['QueryEvents'] = $mockDiagQuery
$infoNoneOut = @(Write-DiagEvents @infoZeroArgs)
if ($infoZeroCapOut[-1] -ne '(no matching events among 2 scanned, limit reached)' -or
    $infoZeroFullOut[-1] -ne '(no matching events among 2 scanned)' -or
    $infoZeroLimitOut.Count -ne 3 -or
    ($infoZeroLimitOut -join "`n") -match 'Warning: suppressed' -or
    $infoZeroLimitOut[-1] -ne '(no matching events among 0 scanned, limit reached)' -or
    $infoNoneOut[-1] -ne '(no matching events in window)') {
    throw "Write-DiagEvents zero-match mismatch: cap=$($infoZeroCapOut[-1]) full=$($infoZeroFullOut[-1]) lim0=$($infoZeroLimitOut[-1]) none=$($infoNoneOut[-1])"
}

# Protect-IfsTestCommandLine: case-sensitive /U redaction preserving /u username
$redactCases = @(
    @{ In = 'ifstest.exe /u dokan_ifstest /U Pa$$w0rd! /g Security M:\'; Out = 'ifstest.exe /u dokan_ifstest /U <redacted> /g Security M:\' },
    @{ In = 'ifstest.exe /u dokan_ifstest /U "s3cr3t pass" M:\'; Out = 'ifstest.exe /u dokan_ifstest /U <redacted> M:\' },
    @{ In = 'ifstest.exe /U "p\"q" /u alice'; Out = 'ifstest.exe /U <redacted> /u alice' },
    @{ In = 'ifstest.exe /U "p\\" /u alice'; Out = 'ifstest.exe /U <redacted> /u alice' },
    @{ In = 'ifstest.exe /U "" /u alice'; Out = 'ifstest.exe /U <redacted> /u alice' },
    @{ In = 'ifstest.exe -U secret /U:secret2 /User keep'; Out = 'ifstest.exe -U <redacted> /U:<redacted> /User keep' },
    @{ In = 'ifstest.exe /U "unclosed secret'; Out = 'ifstest.exe /U <redacted>' },
    @{ In = 'ifstest.exe /x 1A4032A4 -B 6720 432'; Out = 'ifstest.exe /x 1A4032A4 -B 6720 432' },
    @{ In = $null; Out = '' }
)
foreach ($rc in $redactCases) {
    $actual = Protect-IfsTestCommandLine -CommandLine $rc.In
    if ($actual -cne $rc.Out) {
        throw "Protect-IfsTestCommandLine mismatch for '$($rc.In)': got '$actual', expected '$($rc.Out)'"
    }
}

# Write-IfsTestProcessCreationEvents: filters NewProcessName to ifstest.exe, redacts /U, bounds output
$ev4688Cmd = [pscustomobject]@{ TimeCreated = $winNow }
$ev4688Cmd | Add-Member -MemberType ScriptMethod -Name ToXml -Value {
    '<Event xmlns="http://schemas.microsoft.com/win/2004/08/events/event"><EventData><Data Name="NewProcessName">C:\Windows\System32\cmd.exe</Data><Data Name="CommandLine">cmd.exe /c ifstest.exe /U nope</Data></EventData></Event>'
}
$ev4688Parent = [pscustomobject]@{ TimeCreated = $winNow }
$ev4688Parent | Add-Member -MemberType ScriptMethod -Name ToXml -Value {
    '<Event xmlns="http://schemas.microsoft.com/win/2004/08/events/event"><EventData><Data Name="NewProcessId">0x100</Data><Data Name="ProcessId">0x80</Data><Data Name="SubjectUserName">Administrator</Data><Data Name="TargetUserName">-</Data><Data Name="NewProcessName">C:\HLK\ifstest.exe</Data><Data Name="CommandLine">ifstest.exe /u dokan_ifstest /U "top secret" M:\</Data></EventData></Event>'
}
$ev4688Child = [pscustomobject]@{ TimeCreated = $winNow.AddSeconds(1) }
$ev4688Child | Add-Member -MemberType ScriptMethod -Name ToXml -Value {
    '<Event xmlns="http://schemas.microsoft.com/win/2004/08/events/event"><EventData><Data Name="NewProcessId">0x200</Data><Data Name="ProcessId">0x100</Data><Data Name="SubjectUserName">SYSTEM</Data><Data Name="TargetUserName">dokan_ifstest</Data><Data Name="NewProcessName">C:\HLK\IFSTEST.EXE</Data><Data Name="CommandLine">ifstest.exe /x DEADBEEF -B 256 432</Data></EventData></Event>'
}
$p4688Args = @{
    StartUtc    = $wClamped.StartUtc
    EndUtc      = $wClamped.EndUtc
    MaxMatches  = 2
    ScanLimit   = 3
    QueryEvents = { param($L, $X, $M) return @($ev4688Cmd, $ev4688Parent, $ev4688Child) }
}
$p4688Out = @(Write-IfsTestProcessCreationEvents @p4688Args)
$p4688Joined = $p4688Out -join "`n"
if ($p4688Out.Count -ne 3 -or
    $p4688Joined -match 'top secret' -or
    $p4688Joined -match 'cmd\.exe' -or
    $p4688Joined -notmatch '/u dokan_ifstest /U <redacted> M:\\' -or
    $p4688Joined -notmatch 'Target=dokan_ifstest Cmd=ifstest\.exe /x DEADBEEF -B 256 432' -or
    $p4688Joined -notmatch 'scanned newest 3 Security 4688 events; showed 2, limit reached') {
    throw "Write-IfsTestProcessCreationEvents mismatch: $p4688Joined"
}
$p4688CapArgs = @{
    StartUtc    = $wClamped.StartUtc
    EndUtc      = $wClamped.EndUtc
    MaxMatches  = 1
    ScanLimit   = 10
    QueryEvents = { param($L, $X, $M) return @($ev4688Cmd, $ev4688Parent, $ev4688Child) }
}
$p4688CapOut = @(Write-IfsTestProcessCreationEvents @p4688CapArgs)
if ($p4688CapOut.Count -ne 2 -or $p4688CapOut[1] -ne '(scanned newest 2 Security 4688 events; showed 1, limit reached)') {
    throw "Write-IfsTestProcessCreationEvents MaxMatches truncation mismatch: $($p4688CapOut -join ' | ')"
}
$p4688ZeroCapArgs = @{
    StartUtc    = $wClamped.StartUtc
    EndUtc      = $wClamped.EndUtc
    MaxMatches  = 10
    ScanLimit   = 2
    QueryEvents = { param($L, $X, $M) return @($ev4688Cmd, $ev4688Cmd) }
}
$p4688ZeroCapOut = @(Write-IfsTestProcessCreationEvents @p4688ZeroCapArgs)
if ($p4688ZeroCapOut.Count -ne 1 -or $p4688ZeroCapOut[0] -ne '(no ifstest.exe 4688 events among 2 scanned, limit reached)') {
    throw "Write-IfsTestProcessCreationEvents zero-match truncation mismatch: $($p4688ZeroCapOut -join ' | ')"
}

Write-Output 'run_guest_tests.ps1 trampoline, Driver Verifier unload gate & collect_guest_diagnostics.ps1 unit tests passed.'

# provision_guest.ps1 Invoke-StorPortConfiguration unit tests
$provPath = 'scripts/ci/vm/provisioning/provision_guest.ps1'
$provAst = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $provPath).Path, [ref]$null, [ref]$null)
$storPortCalls = @($provAst.FindAll({
    param($n)
    $n -is [System.Management.Automation.Language.CommandAst] -and
    $n.GetCommandName() -eq 'Invoke-StorPortConfiguration'
}, $true))
if ($storPortCalls.Count -ne 1) {
    throw "provision_guest.ps1 must call Invoke-StorPortConfiguration once (found $($storPortCalls.Count))."
}
& {
    $logFile = Join-Path -Path $workDir -ChildPath 'storport-provisioning.log'
    $checked = New-Object 'System.Collections.Generic.List[object]'
    $created = New-Object 'System.Collections.Generic.List[object]'
    $writes = New-Object 'System.Collections.Generic.List[object]'
    $reads = New-Object 'System.Collections.Generic.List[object]'
    $store = @{}
    $keyExists = $false
    $failWrite = $false
    $overrideRead = $null
    $returnNullRead = $false

    function Test-Path {
        [CmdletBinding()]
        [OutputType([bool])]
        param([string]$LiteralPath)
        $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
        $checked.Add([pscustomobject]@{ Path = $LiteralPath; ErrorAction = $ea })
        return $keyExists
    }
    function New-Item {
        [CmdletBinding(SupportsShouldProcess = $true)]
        param([string]$Path, [switch]$Force)
        if ($PSCmdlet.ShouldProcess($Path, 'Create registry key')) {
            $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
            $created.Add([pscustomobject]@{ Path = $Path; Force = [bool]$Force; ErrorAction = $ea })
        }
    }
    function Set-ItemProperty {
        [CmdletBinding(SupportsShouldProcess = $true)]
        param([string]$LiteralPath, [string]$Name, [string]$Type, $Value)
        if ($PSCmdlet.ShouldProcess($LiteralPath, "Set $Name")) {
            if ($failWrite) { throw 'access denied' }
            $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
            $writes.Add([pscustomobject]@{
                Path        = $LiteralPath
                Name        = $Name
                Type        = $Type
                Value       = $Value
                ErrorAction = $ea
            })
            $store[$Name] = $Value
        }
    }
    function Get-ItemProperty {
        [CmdletBinding()]
        [OutputType([pscustomobject])]
        param([string]$LiteralPath)
        $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
        $reads.Add([pscustomobject]@{ Path = $LiteralPath; ErrorAction = $ea })
        if ($returnNullRead) { return $null }
        if ($null -ne $overrideRead) { return $overrideRead }
        return [pscustomobject]$store
    }

    Invoke-Expression (Import-AstFunction -FilePath $provPath -FunctionName 'Write-ProvisionLog')
    Invoke-Expression (Import-AstFunction -FilePath $provPath -FunctionName 'Invoke-StorPortConfiguration')

    $expectedKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\StorPort'
    $out = @(Invoke-StorPortConfiguration)
    if ($checked.Count -ne 1 -or $checked[0].Path -ne $expectedKey -or $checked[0].ErrorAction -ne 'Stop') {
        throw "Invoke-StorPortConfiguration Test-Path mismatch: $($checked | ConvertTo-Json -Compress)"
    }
    if ($created.Count -ne 1 -or $created[0].Path -ne $expectedKey -or $created[0].Force -or $created[0].ErrorAction -ne 'Stop') {
        throw "Invoke-StorPortConfiguration missing-key create mismatch: $($created | ConvertTo-Json -Compress)"
    }
    if ($writes.Count -ne 1 -or $writes[0].Path -ne $expectedKey -or $writes[0].Name -ne 'TelemetryDeviceHealthEnabled' -or
        $writes[0].Type -ne 'DWord' -or $writes[0].Value -isnot [int] -or $writes[0].Value -ne 0 -or $writes[0].ErrorAction -ne 'Stop') {
        throw "Invoke-StorPortConfiguration write mismatch: $($writes | ConvertTo-Json -Compress)"
    }
    if ($reads.Count -ne 1 -or $reads[0].Path -ne $expectedKey -or $reads[0].ErrorAction -ne 'Stop') {
        throw "Invoke-StorPortConfiguration read mismatch: $($reads | ConvertTo-Json -Compress)"
    }
    $expectedMsg = 'Configured StorPort: TelemetryDeviceHealthEnabled=0'
    $logText = Get-Content -LiteralPath $logFile -Raw
    if ($out.Count -ne 1 -or -not $out[0].EndsWith($expectedMsg, [System.StringComparison]::Ordinal) -or -not $logText.Contains($expectedMsg)) {
        throw "Invoke-StorPortConfiguration log mismatch: out=$($out -join ' | ') file=$logText"
    }

    # Existing key must not be recreated via New-Item (and -Force is omitted so values are never wiped).
    $created.Clear()
    $writes.Clear()
    $keyExists = $true
    $store['ExistingValue'] = 42
    [void](Invoke-StorPortConfiguration)
    if ($created.Count -ne 0 -or $writes.Count -ne 1 -or $store['ExistingValue'] -ne 42) {
        throw "Invoke-StorPortConfiguration existing-key mismatch: created=$($created.Count) writes=$($writes.Count)"
    }

    foreach ($badRead in @(
        @{ Name = 'wrong-value'; Obj = [pscustomobject]@{ TelemetryDeviceHealthEnabled = 1 }; Null = $false; Match = 'readback mismatch' },
        @{ Name = 'wrong-type'; Obj = [pscustomobject]@{ TelemetryDeviceHealthEnabled = '0' }; Null = $false; Match = 'readback mismatch.*\(String\)' },
        @{ Name = 'null-value'; Obj = [pscustomobject]@{ TelemetryDeviceHealthEnabled = $null }; Null = $false; Match = 'readback mismatch.*<null>' },
        @{ Name = 'missing-prop'; Obj = [pscustomobject]@{ ExistingValue = 42 }; Null = $false; Match = 'readback mismatch.*<missing>' },
        @{ Name = 'null-props'; Obj = $null; Null = $true; Match = 'returned no properties' }
    )) {
        $overrideRead = $badRead.Obj
        $returnNullRead = $badRead.Null
        $err = $null
        try { [void](Invoke-StorPortConfiguration) } catch { $err = $_.Exception.Message }
        if ($null -eq $err -or $err -notmatch $badRead.Match) {
            throw "Invoke-StorPortConfiguration ($($badRead.Name)) expected /$($badRead.Match)/, got '$err'"
        }
    }

    $overrideRead = $null
    $returnNullRead = $false
    $failWrite = $true
    $writeErr = $null
    try { [void](Invoke-StorPortConfiguration) } catch { $writeErr = $_.Exception.Message }
    if ($writeErr -ne 'access denied') {
        throw "Invoke-StorPortConfiguration must propagate write errors, got '$writeErr'"
    }
}
Write-Output 'provision_guest.ps1 Invoke-StorPortConfiguration unit tests passed.'

# server2016.provision.ps1 unit tests
$s2016ProvPath = 'scripts/ci/vm/os/server2016.provision.ps1'
$s2016EnvLines = @(Get-Content -LiteralPath (Resolve-Path 'scripts/ci/vm/os/server2016.env').Path)
if ('EXTRA_PROVISION_SCRIPT="os/server2016.provision.ps1"' -notin $s2016EnvLines) {
    throw 'server2016.env must set EXTRA_PROVISION_SCRIPT="os/server2016.provision.ps1".'
}
$s2016Ast = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $s2016ProvPath).Path, [ref]$null, [ref]$null)
$s2016ForbiddenStrings = @($s2016Ast.FindAll({
    param($n)
    $n -is [System.Management.Automation.Language.StringConstantExpressionAst] -and
    ($n.Value -match 'ClearPageFileAtShutdown|Memory Management')
}, $true))
if ($s2016ForbiddenStrings.Count -gt 0) {
    throw "server2016.provision.ps1 must not touch ClearPageFileAtShutdown or Memory Management: $(($s2016ForbiddenStrings | ForEach-Object { $_.Value }) -join ', ')"
}
& {
    $logFile = Join-Path -Path $workDir -ChildPath 's2016-provisioning.log'
    $writes = New-Object 'System.Collections.Generic.List[object]'
    $reads = New-Object 'System.Collections.Generic.List[object]'
    $store = @{}
    $failWrite = $false
    $overrideRead = $null
    $returnNullRead = $false

    function Set-ItemProperty {
        [CmdletBinding(SupportsShouldProcess = $true)]
        param(
            [string]$LiteralPath,
            [string]$Name,
            [string]$Type,
            $Value
        )
        if ($PSCmdlet.ShouldProcess($LiteralPath, "Set $Name")) {
            if ($failWrite) { throw 'access denied' }
            $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
            $writes.Add([pscustomobject]@{
                Path        = $LiteralPath
                Name        = $Name
                Type        = $Type
                Value       = $Value
                ErrorAction = $ea
            })
            $store[$Name] = $Value
        }
    }
    function Get-ItemProperty {
        [CmdletBinding()]
        [OutputType([pscustomobject])]
        param([string]$LiteralPath)
        $ea = if ($PSBoundParameters.ContainsKey('ErrorAction')) { "$($PSBoundParameters['ErrorAction'])" } else { '' }
        $reads.Add([pscustomobject]@{ Path = $LiteralPath; ErrorAction = $ea })
        if ($returnNullRead) { return $null }
        if ($null -ne $overrideRead) { return $overrideRead }
        return [pscustomobject]$store
    }

    Invoke-Expression (Import-AstFunction -FilePath $s2016ProvPath -FunctionName 'Write-ExtraLog')
    Invoke-Expression (Import-AstFunction -FilePath $s2016ProvPath -FunctionName 'Invoke-CrashControlConfiguration')

    $expectedCc = 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl'
    $out = @(Invoke-CrashControlConfiguration)
    $expectedNames = @('DisplayDisabled', 'EnableLogFile', 'DumpLogLevel')
    if ($writes.Count -ne 3 -or (($writes | ForEach-Object { $_.Name }) -join ',') -ne ($expectedNames -join ',')) {
        throw "server2016.provision.ps1 unexpected writes: $($writes | ConvertTo-Json -Compress)"
    }
    foreach ($w in $writes) {
        if ($w.Path -ne $expectedCc -or $w.Type -ne 'DWord' -or $w.Value -isnot [int] -or $w.Value -ne 1 -or $w.ErrorAction -ne 'Stop') {
            throw "server2016.provision.ps1 write mismatch: $($w | ConvertTo-Json -Compress)"
        }
    }
    if ($reads.Count -ne 1 -or $reads[0].Path -ne $expectedCc -or $reads[0].ErrorAction -ne 'Stop') {
        throw "server2016.provision.ps1 read mismatch: $($reads | ConvertTo-Json -Compress)"
    }
    $expectedSummary = '[server2016] Configured CrashControl: DisplayDisabled=1 EnableLogFile=1 DumpLogLevel=1'
    $logText = Get-Content -LiteralPath $logFile -Raw
    if ($out.Count -ne 1 -or -not $out[0].EndsWith($expectedSummary, [System.StringComparison]::Ordinal) -or -not $logText.Contains($expectedSummary)) {
        throw "server2016.provision.ps1 log mismatch: out=$($out -join ' | ') file=$logText"
    }

    foreach ($badRead in @(
        @{ Name = 'wrong-value'; Obj = [pscustomobject]@{ DisplayDisabled = 0; EnableLogFile = 1; DumpLogLevel = 1 }; Null = $false; Match = 'readback mismatch' },
        @{ Name = 'wrong-type'; Obj = [pscustomobject]@{ DisplayDisabled = '1'; EnableLogFile = 1; DumpLogLevel = 1 }; Null = $false; Match = 'readback mismatch.*\(String\)' },
        @{ Name = 'null-value'; Obj = [pscustomobject]@{ DisplayDisabled = $null; EnableLogFile = 1; DumpLogLevel = 1 }; Null = $false; Match = 'readback mismatch.*<null>' },
        @{ Name = 'missing-prop'; Obj = [pscustomobject]@{ DisplayDisabled = 1; EnableLogFile = 1 }; Null = $false; Match = 'readback mismatch' },
        @{ Name = 'null-props'; Obj = $null; Null = $true; Match = 'returned no properties' }
    )) {
        $overrideRead = $badRead.Obj
        $returnNullRead = $badRead.Null
        $err = $null
        try { [void](Invoke-CrashControlConfiguration) } catch { $err = $_.Exception.Message }
        if ($null -eq $err -or $err -notmatch $badRead.Match) {
            throw "server2016.provision.ps1 ($($badRead.Name)) expected /$($badRead.Match)/, got '$err'"
        }
    }

    $overrideRead = $null
    $returnNullRead = $false
    $failWrite = $true
    $writeErr = $null
    try { [void](Invoke-CrashControlConfiguration) } catch { $writeErr = $_.Exception.Message }
    if ($writeErr -ne 'access denied') {
        throw "server2016.provision.ps1 must propagate write errors, got '$writeErr'"
    }
}
Write-Output 'server2016.provision.ps1 unit tests passed.'

# win11-26h2.provision.ps1 pure helper unit tests
$win11ProvPath = 'scripts/ci/vm/os/win11-26h2.provision.ps1'
foreach ($fnName in @(
    'Write-OobeNetLog',
    'Invoke-NativeCapture',
    'Assert-ComputerName',
    'Test-IsZeroInteger',
    'Test-IsEmptyZeroTouchField',
    'ConvertFrom-JsonObjectOrNull',
    'Test-IsEmptyAadServerData',
    'Test-IsUnassignedAutopilotPolicyField',
    'Test-IsUnassignedAutopilotPolicyJson',
    'Format-AutopilotJsonField',
    'Format-PolicyJsonSummary',
    'Test-IsEmptyAutopilotCacheValue',
    'Format-AutopilotCacheSummary',
    'Get-UnexpectedAutopilotCacheKeys',
    'Assert-NoAutopilotProfile',
    'ConvertFrom-CiToolJson',
    'Test-IsSmartAppControlPolicy',
    'Test-IsPolicyActive',
    'Format-PolicyLabel',
    'Assert-SmartAppControlPoliciesInactive',
    'Test-WindowsEvaluationLicensed',
    'Format-DriveLetter',
    'Get-DirectoryChildrenSafe',
    'Get-DirectorySizeSummary'
)) {
    Invoke-Expression (Import-AstFunction -FilePath $win11ProvPath -FunctionName $fnName)
}

$global:LASTEXITCODE = 0
$missingCmdRes = Invoke-NativeCapture -FilePath (Join-Path -Path $workDir -ChildPath 'definitely_missing_binary')
if ($missingCmdRes.ExitCode -ne 1 -or [string]::IsNullOrWhiteSpace($missingCmdRes.Output)) {
    throw "Invoke-NativeCapture must return ExitCode=1 on missing command, got: $($missingCmdRes | ConvertTo-Json -Compress)"
}
$shOk = Invoke-NativeCapture -FilePath '/bin/sh' -Arguments @('-c', 'printf ok')
if ($shOk.ExitCode -ne 0 -or $shOk.Output -ne 'ok') {
    throw "Invoke-NativeCapture ok case mismatch: $($shOk | ConvertTo-Json -Compress)"
}
$shErr = Invoke-NativeCapture -FilePath '/bin/sh' -Arguments @('-c', 'printf boom >&2; exit 7')
if ($shErr.ExitCode -ne 7 -or $shErr.Output -ne 'boom') {
    throw "Invoke-NativeCapture stderr/exit case mismatch: $($shErr | ConvertTo-Json -Compress)"
}

Assert-ComputerName -EnvName 'DOKAN-CI' -ActiveName 'dokan-ci' -PendingName 'DOKAN-CI'
foreach ($badName in @(
    @{ Env = 'W-'; Act = 'DOKAN-CI'; Pen = 'DOKAN-CI' },
    @{ Env = 'DOKAN-CI'; Act = 'W-'; Pen = 'DOKAN-CI' },
    @{ Env = 'DOKAN-CI'; Act = 'DOKAN-CI'; Pen = 'W-' }
)) {
    $threw = $false
    try { Assert-ComputerName -EnvName $badName.Env -ActiveName $badName.Act -PendingName $badName.Pen } catch { $threw = $true }
    if (-not $threw) { throw "Assert-ComputerName unexpectedly accepted $($badName | ConvertTo-Json -Compress)" }
}

$script:oobeNetLog = Join-Path -Path $workDir -ChildPath 'missing_parent/ci-oobe-net.log'
$oobeOut = Write-OobeNetLog 'best-effort-check'
if ($oobeOut -notlike '*best-effort-check*') {
    throw "Write-OobeNetLog must emit message even when log file cannot be written, got: $oobeOut"
}

$offlineStubJson = '{"AutopilotCorrelationVector":"abcdefghijklmnopqr","AutopilotCreationDate":"2026-12-25T17:36:00Z","AutopilotUpdateTimeout":1800000,"CloudAssignedAadServerData":"{\"ZeroTouchConfig\":{\"CloudAssignedTenantUpn\":\"\",\"CloudAssignedTenantDomain\":\"\",\"ForcedEnrollment\":0}}"}'
$unassignedModeJson = '{"AutopilotCreationDate":"2026-12-25T17:36:00Z","AutopilotMode":0,"AutopilotServiceCorrelationId":"00000000-0000-4000-8000-000000000001","CloudAssignedAadServerData":"{\"ZeroTouchConfig\":{\"CloudAssignedTenantDomain\":\"\",\"ForcedEnrollment\":0}}"}'
$unregisteredDdsJson = '{"ErrorCode":807,"ErrorReason":"ZtdDeviceIsNotRegistered","PolicyDownloadCorrelationVector":"00000000-0000-4000-8000-000000000002","PolicyDownloadDate":"2026-12-25T18:31:15Z"}'
$unregisteredCacheJson = '{"AutopilotCorrelationVector":"abcdefghijklmnopqr","AutopilotCreationDate":"2026-12-25T18:30:00Z","AutopilotUpdateTimeout":1800000,"CloudAssignedAadServerData":"{\"ZeroTouchConfig\":{\"CloudAssignedTenantUpn\":\"\",\"CloudAssignedTenantDomain\":\"\",\"ForcedEnrollment\":0}}","ErrorCode":807,"ErrorReason":"ZtdDeviceIsNotRegistered","PolicyDownloadCorrelationVector":"00000000-0000-4000-8000-000000000002","PolicyDownloadDate":"2026-12-25T18:31:15Z","TagDownloadDisposition":1,"TagDownloadFailureCode":2164506628}'
Assert-NoAutopilotProfile -Exists $false
Assert-NoAutopilotProfile -Exists $true -Values @{} -SubKeyNames @()
Assert-NoAutopilotProfile -Exists $true -Values @{ ProfileAvailable = 0; PolicyJsonCache = '' } -SubKeyNames @()
Assert-NoAutopilotProfile -Exists $true -Values @{ ProfileAvailable = 0; PolicyJsonCache = '{}' } -SubKeyNames @()
Assert-NoAutopilotProfile -Exists $true -Values @{ ProfileAvailable = [int64]0; PolicyJsonCache = ' { } ' } -SubKeyNames @()
Assert-NoAutopilotProfile -Exists $true -Values @{ ProfileAvailable = 0; PolicyJsonCache = $offlineStubJson } -SubKeyNames @()
Assert-NoAutopilotProfile -Exists $true -Values @{ ProfileAvailable = 0; PolicyJsonCache = $unassignedModeJson } -SubKeyNames @() -DdsFileExists $true -DdsFileContent $null
Assert-NoAutopilotProfile -Exists $true -Values @{ ProfileAvailable = 0; PolicyJsonCache = $unregisteredCacheJson } -SubKeyNames @() -DdsFileExists $true -DdsFileContent $unregisteredDdsJson
Assert-NoAutopilotProfile -Exists $false -DdsFileExists $true -DdsFileContent '{}'
$unregSummary = Format-PolicyJsonSummary -Value $unregisteredDdsJson
if ($unregSummary -notlike '*ErrorCode=807*' -or $unregSummary -notlike '*ErrorReason=ZtdDeviceIsNotRegistered*') {
    throw "Format-PolicyJsonSummary should show fixed 807/ZtdDeviceIsNotRegistered sentinel, got: $unregSummary"
}
foreach ($badAp in @(
    @{ Name = 'profile-available-1'; Exists = $true; Vals = @{ ProfileAvailable = 1; PolicyJsonCache = $offlineStubJson }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'profile-available-str'; Exists = $true; Vals = @{ ProfileAvailable = '0' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'profile-available-str-sentinel'; Exists = $true; Vals = @{ ProfileAvailable = 'secret-tenant.example' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'profile-available-null'; Exists = $true; Vals = @{ ProfileAvailable = $null }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-populated'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"CloudAssignedTenantDomain":"secret-tenant.example","CloudAssignedOobeConfig":284}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-ztd-id'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ZtdRegistrationId":"secret-tenant.example"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-mode-nonzero'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"AutopilotMode":1}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-0'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":0}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-806'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":806,"ErrorReason":"ZtdDeviceAlreadyAssigned"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-808'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":808,"ErrorReason":"ZtdDeviceAssignedToOtherTenant"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-809'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":809,"ErrorReason":"ZtdDeviceHasNoAssignedProfile"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-str'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":"807","ErrorReason":"ZtdDeviceIsNotRegistered"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-reason-other'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":807,"ErrorReason":"secret-tenant.example"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-reason-case'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":807,"ErrorReason":"ztddeviceisnotregistered"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-error-807-plus-tenant'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"ErrorCode":807,"ErrorReason":"ZtdDeviceIsNotRegistered","CloudAssignedTenantDomain":"secret-tenant.example"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'aad-data-tenant-domain'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"CloudAssignedAadServerData":"{\"ZeroTouchConfig\":{\"CloudAssignedTenantUpn\":\"\",\"CloudAssignedTenantDomain\":\"secret-tenant.example\",\"ForcedEnrollment\":0}}"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'aad-data-forced-enroll'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"CloudAssignedAadServerData":"{\"ZeroTouchConfig\":{\"CloudAssignedTenantUpn\":\"\",\"CloudAssignedTenantDomain\":\"\",\"ForcedEnrollment\":1}}"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'aad-data-extra-key'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '{"CloudAssignedAadServerData":"{\"ZeroTouchConfig\":{\"Extra\":\"secret-tenant.example\"}}"}' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-array'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = '[{"a":1}]' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-null-literal'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = 'null' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-invalid'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = 'not-json' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'policy-json-int'; Exists = $true; Vals = @{ ProfileAvailable = 0; PolicyJsonCache = 0 }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'named-value'; Exists = $true; Vals = @{ CloudAssignedTenantId = 'secret-tenant.example' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'default-value'; Exists = $true; Vals = @{ '' = 'x' }; Subs = @(); Dds = $false; DdsRaw = $null },
    @{ Name = 'subkey'; Exists = $true; Vals = @{ ProfileAvailable = 0 }; Subs = @('Profile'); Dds = $false; DdsRaw = $null },
    @{ Name = 'dds-file-populated'; Exists = $false; Vals = @{}; Subs = @(); Dds = $true; DdsRaw = '{"CloudAssignedTenantDomain":"secret-tenant.example","CloudAssignedForcedEnrollment":1}' },
    @{ Name = 'dds-file-error-808'; Exists = $false; Vals = @{}; Subs = @(); Dds = $true; DdsRaw = '{"ErrorCode":808,"ErrorReason":"secret-tenant.example"}' }
)) {
    $apErr = ''
    try {
        Assert-NoAutopilotProfile -Exists $badAp.Exists -Values $badAp.Vals -SubKeyNames $badAp.Subs -DdsFileExists $badAp.Dds -DdsFileContent $badAp.DdsRaw
    } catch {
        $apErr = $_.Exception.Message
    }
    if ([string]::IsNullOrEmpty($apErr)) { throw "Assert-NoAutopilotProfile unexpectedly accepted $($badAp.Name)" }
    if ($apErr -like '*secret-tenant.example*') { throw "Assert-NoAutopilotProfile leaked string value for $($badAp.Name): $apErr" }
}

[void](ConvertFrom-CiToolJson -Label 'CiTool.exe -r -json' -ExitCode 0 -Output '{"OperationResult":0}')
foreach ($badCi in @(
    @{ Name = 'nonzero-exit'; Rc = 1; Out = '{"OperationResult":0}' },
    @{ Name = 'empty'; Rc = 0; Out = '   ' },
    @{ Name = 'bad-json'; Rc = 0; Out = 'not-json' },
    @{ Name = 'array-json'; Rc = 0; Out = '[1,2]' },
    @{ Name = 'missing-op'; Rc = 0; Out = '{}' },
    @{ Name = 'string-op'; Rc = 0; Out = '{"OperationResult":"0"}' },
    @{ Name = 'nonzero-op'; Rc = 0; Out = '{"OperationResult":5}' }
)) {
    $threw = $false
    try { [void](ConvertFrom-CiToolJson -Label 'CiTool.exe -r -json' -ExitCode $badCi.Rc -Output $badCi.Out) } catch { $threw = $true }
    if (-not $threw) { throw "ConvertFrom-CiToolJson unexpectedly accepted $($badCi.Name)" }
}

$inactivePoliciesJson = '{"Policies":[{"PolicyID":"1283ac0f-fff1-49ae-ada1-8a933130cad6","BasePolicyID":"1283ac0f-fff1-49ae-ada1-8a933130cad6","FriendlyName":"VerifiedAndReputableDesktopEvaluation","IsEnforced":false,"IsAuthorized":false},{"PolicyID":"1939ed82-bfd5-4d32-b58e-d31d3c49715a","BasePolicyID":"1283ac0f-fff1-49ae-ada1-8a933130cad6","FriendlyName":"VerifiedAndReputableDesktopEvaluationTestSupplemental","IsEnforced":false,"IsAuthorized":false},{"PolicyID":"d2bda982-ccf6-4344-ac5b-0b44427b6816","BasePolicyID":"d2bda982-ccf6-4344-ac5b-0b44427b6816","FriendlyName":"Microsoft Windows Driver Policy","IsEnforced":true,"IsAuthorized":true}],"OperationResult":0}'
Assert-SmartAppControlPoliciesInactive -ExitCode 0 -Output $inactivePoliciesJson
foreach ($badLp in @(
    @{ Name = 'missing-policies'; Out = '{"OperationResult":0}' },
    @{ Name = 'null-policies'; Out = '{"Policies":null,"OperationResult":0}' },
    @{ Name = 'non-array-policies'; Out = '{"Policies":{},"OperationResult":0}' },
    @{ Name = 'sac-enforced'; Out = '{"Policies":[{"PolicyID":"1939ed82-bfd5-4d32-b58e-d31d3c49715a","FriendlyName":"VerifiedAndReputableDesktopEvaluationTestSupplemental","IsEnforced":true,"IsAuthorized":false}],"OperationResult":0}' },
    @{ Name = 'sac-base-authorized-no-name'; Out = '{"Policies":[{"BasePolicyID":"1283AC0F-FFF1-49AE-ADA1-8A933130CAD6","IsEnforced":false,"IsAuthorized":true}],"OperationResult":0}' },
    @{ Name = 'sac-missing-is-enforced'; Out = '{"Policies":[{"FriendlyName":"VerifiedAndReputableDesktopEvaluation","IsAuthorized":false}],"OperationResult":0}' },
    @{ Name = 'sac-string-is-authorized'; Out = '{"Policies":[{"FriendlyName":"VerifiedAndReputableDesktopEvaluation","IsEnforced":false,"IsAuthorized":"false"}],"OperationResult":0}' },
    @{ Name = 'nonzero-op'; Out = '{"Policies":[],"OperationResult":1}' }
)) {
    $threw = $false
    try { Assert-SmartAppControlPoliciesInactive -ExitCode 0 -Output $badLp.Out } catch { $threw = $true }
    if (-not $threw) { throw "Assert-SmartAppControlPoliciesInactive unexpectedly accepted $($badLp.Name)" }
}

if (Test-WindowsEvaluationLicensed -Products @()) { throw 'Empty license list must not be licensed' }
if (Test-WindowsEvaluationLicensed -Products @([pscustomobject]@{ Name = 'Windows(R), EnterpriseEval edition'; LicenseStatus = 5 })) {
    throw 'LicenseStatus=5 must not be treated as licensed'
}
if (Test-WindowsEvaluationLicensed -Products @([pscustomobject]@{ Name = 'Office'; LicenseStatus = 1 })) {
    throw 'Non-Windows product must not satisfy Windows license check'
}
if (Test-WindowsEvaluationLicensed -Products @(
    [pscustomobject]@{ Name = 'Windows(R), EnterpriseEval edition'; LicenseStatus = 5 },
    [pscustomobject]@{ Name = 'Windows(R), Enterprise edition'; LicenseStatus = 1 }
)) {
    throw 'Licensed non-evaluation Windows edition must not mask unlicensed EnterpriseEval'
}
if (-not (Test-WindowsEvaluationLicensed -Products @(
    [pscustomobject]@{ Name = 'Other'; LicenseStatus = 0 },
    [pscustomobject]@{ Name = 'Windows(R), EnterpriseEval edition'; LicenseStatus = 1 }
))) {
    throw 'Windows product with LicenseStatus=1 must be treated as licensed'
}

if ((Format-DriveLetter -Letter ([char]0)) -ne '-' -or (Format-DriveLetter -Letter $null) -ne '-' -or (Format-DriveLetter -Letter 'C') -ne 'C') {
    throw 'Format-DriveLetter failed NUL/null/letter checks'
}

$sizeRoot = Join-Path -Path $workDir -ChildPath 'size_test'
$sizeSub = Join-Path -Path $sizeRoot -ChildPath 'sub'
New-Item -ItemType Directory -Force -Path $sizeSub | Out-Null
[System.IO.File]::WriteAllBytes((Join-Path -Path $sizeRoot -ChildPath 'a.bin'), [byte[]](1..10))
[System.IO.File]::WriteAllBytes((Join-Path -Path $sizeSub -ChildPath 'b.bin'), [byte[]](1..5))
$sizeMissing = Get-DirectorySizeSummary -Path (Join-Path -Path $workDir -ChildPath 'no_such_dir')
if ($sizeMissing.Exists) { throw 'Get-DirectorySizeSummary must report Exists=false for missing dir' }
if ((Get-DirectoryChildrenSafe -Path (Join-Path -Path $workDir -ChildPath 'no_such_dir')).Ok) {
    throw 'Get-DirectoryChildrenSafe must return Ok=false for missing dir'
}
$sizeSum = Get-DirectorySizeSummary -Path $sizeRoot
if (-not $sizeSum.Exists -or $sizeSum.Bytes -ne 15 -or $sizeSum.Files -ne 2 -or $sizeSum.Skipped -ne 0) {
    throw "Get-DirectorySizeSummary mismatch: $($sizeSum | ConvertTo-Json -Compress)"
}
$win11ProvText = Get-Content -LiteralPath (Resolve-Path $win11ProvPath).Path -Raw
if ($win11ProvText -match 'Add-MpPreference') {
    throw 'win11-26h2.provision.ps1 must not add extra Defender path exclusions (keep C:\Program Files\Dokan scanned).'
}
if ($win11ProvText -match 'CiTool\.exe' -and $win11ProvText -notmatch "'-r',\s*'-json'") {
    throw 'win11-26h2.provision.ps1 must invoke CiTool.exe -r with -json so it never blocks on stdin.'
}
Write-Output 'win11-26h2.provision.ps1 helper unit tests passed.'
} finally {
    Pop-Location
    Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
}
