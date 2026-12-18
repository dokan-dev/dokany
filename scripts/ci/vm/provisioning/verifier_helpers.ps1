# Shared Driver Verifier configuration and assertions used by VM provisioning
# (provision_guest.ps1) and runtime test execution (run_guest_tests.ps1).

$script:VerifierCommonFloorMask = [uint32]0x020209bb
$script:VerifierCheckedAdditionalFlags = @(
    [uint32]0x00000200,
    [uint32]0x00004000,
    [uint32]0x00080000,
    [uint32]0x02000000
)

function ConvertTo-VerifierUInt32 {
    param(
        [AllowEmptyString()][Parameter(Mandatory = $true)][string]$Value,
        [Parameter(Mandatory = $true)][string]$FieldName
    )
    $trimmed = $Value.Trim()
    if ($trimmed -notmatch '^0x[0-9a-fA-F]{1,8}$') {
        throw "Invalid hex mask for ${FieldName}: '$Value' (expected 0xXXXXXXXX)."
    }
    return [Convert]::ToUInt32($trimmed.Substring(2), 16)
}

function ConvertTo-VerifierRuleClassList {
    param(
        [AllowEmptyString()][string]$Value,
        [Parameter(Mandatory = $true)][string]$FieldName
    )
    if ([string]::IsNullOrWhiteSpace($Value)) {
        return @()
    }
    $result = @()
    foreach ($tok in ($Value.Trim() -split '\s+')) {
        if ($tok -notmatch '^\d+$') {
            throw "Invalid rule class token '$tok' in ${FieldName}."
        }
        $rc = [int]$tok
        if ($rc -lt 1 -or $rc -gt 64) {
            throw "Rule class $rc in ${FieldName} is out of range (expected 1..64)."
        }
        $result += $rc
    }
    return @($result)
}

$script:VerifierKnownKeys = @(
    'VERIFIER_MODE',
    'VERIFIER_EXTRA_FLAGS',
    'VERIFIER_RULE_CLASSES',
    'VERIFIER_REQUIRED_MASK',
    'VERIFIER_REQUIRED_RULE_CLASSES'
)

function Get-DefaultDriverVerifierConfig {
    return @{
        Mode                = 'standard_plus_flags'
        ExtraFlags          = [uint32]0x02000000
        RuleClasses         = @()
        RequiredMask        = $script:VerifierCommonFloorMask
        RequiredRuleClasses = @(26)
    }
}

function Read-VerifierEnvKeyValues {
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )
    $raw = @{}
    foreach ($line in (Get-Content -LiteralPath $Path)) {
        $trimmed = $line.Trim()
        $m = [regex]::Match($trimmed, '^(VERIFIER_[A-Z0-9_]+)=(.*)$')
        if (-not $m.Success) {
            continue
        }
        $key = $m.Groups[1].Value
        if ($key -notin $script:VerifierKnownKeys) {
            throw "Unknown Driver Verifier config key '$key' in $Path."
        }
        if ($raw.ContainsKey($key)) {
            throw "Duplicate Driver Verifier config key '$key' in $Path."
        }
        $val = $m.Groups[2].Value.Trim()
        if ($val -match '^"(.*)"$' -or $val -match "^'(.*)'$") {
            $val = $Matches[1]
        }
        $raw[$key] = $val
    }
    return $raw
}

function Get-RequiredVerifierRawValue {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Raw,
        [Parameter(Mandatory = $true)][string]$Key,
        [Parameter(Mandatory = $true)][string]$Path
    )
    if (-not $Raw.ContainsKey($Key)) {
        throw "Missing required key '$Key' in $Path."
    }
    return $Raw[$Key]
}

function ConvertTo-VerifierRuleClassMask {
    param(
        [Parameter(Mandatory = $true)][int[]]$RuleClasses
    )
    $mask = [uint32]0
    foreach ($rc in $RuleClasses) {
        if ($rc -le 32) {
            $mask = $mask -bor [uint32]([uint64]1 -shl ($rc - 1))
        } else {
            $mask = $mask -bor [uint32]0x00100000
        }
    }
    return $mask
}

function Assert-DriverVerifierConfigValid {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Config,
        [Parameter(Mandatory = $true)][hashtable]$Raw,
        [Parameter(Mandatory = $true)][string]$Path
    )
    if (($Config.RequiredMask -band $script:VerifierCommonFloorMask) -ne $script:VerifierCommonFloorMask) {
        throw ("VERIFIER_REQUIRED_MASK 0x{0:x8} in $Path is weaker than common floor 0x{1:x8}." -f $Config.RequiredMask, $script:VerifierCommonFloorMask)
    }
    if ($Config.Mode -eq 'ruleclasses') {
        if ($Raw.ContainsKey('VERIFIER_EXTRA_FLAGS')) {
            throw "VERIFIER_EXTRA_FLAGS is not valid when VERIFIER_MODE='ruleclasses' in $Path."
        }
        if ($Config.RuleClasses.Count -eq 0) {
            throw "VERIFIER_MODE='ruleclasses' in $Path requires non-empty VERIFIER_RULE_CLASSES."
        }
        $missingRcs = @($Config.RequiredRuleClasses | Where-Object { $Config.RuleClasses -notcontains $_ })
        if ($missingRcs.Count -gt 0) {
            throw "VERIFIER_REQUIRED_RULE_CLASSES entry $($missingRcs[0]) is missing from VERIFIER_RULE_CLASSES in $Path."
        }
        $impliedMask = ConvertTo-VerifierRuleClassMask -RuleClasses $Config.RuleClasses
        if ($impliedMask -ne $Config.RequiredMask) {
            throw ("VERIFIER_RULE_CLASSES implied mask 0x{0:x8} does not match VERIFIER_REQUIRED_MASK 0x{1:x8} in $Path." -f $impliedMask, $Config.RequiredMask)
        }
        return
    }
    if ($Raw.ContainsKey('VERIFIER_RULE_CLASSES')) {
        throw "VERIFIER_RULE_CLASSES is not valid when VERIFIER_MODE='standard_plus_flags' in $Path."
    }
    if (($Config.RequiredMask -band $Config.ExtraFlags) -ne $Config.ExtraFlags) {
        throw ("VERIFIER_REQUIRED_MASK 0x{0:x8} does not cover VERIFIER_EXTRA_FLAGS 0x{1:x8} in $Path." -f $Config.RequiredMask, $Config.ExtraFlags)
    }
    $extendedRcs = @($Config.RequiredRuleClasses | Where-Object { $_ -gt 32 })
    if ($extendedRcs.Count -gt 0) {
        throw "VERIFIER_REQUIRED_RULE_CLASSES entry $($extendedRcs[0]) (> 32) is not supported when VERIFIER_MODE='standard_plus_flags' in $Path."
    }
}

function Import-DriverVerifierConfig {
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )
    if ([string]::IsNullOrWhiteSpace($Path) -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Required Driver Verifier config not found at '$Path'."
    }
    $raw = Read-VerifierEnvKeyValues -Path $Path
    if ($raw.Count -eq 0) {
        throw "Driver Verifier config at '$Path' contained no VERIFIER_* settings."
    }
    $mode = (Get-RequiredVerifierRawValue -Raw $raw -Key 'VERIFIER_MODE' -Path $Path).Trim()
    if ($mode -notin @('standard_plus_flags', 'ruleclasses')) {
        throw "Unsupported VERIFIER_MODE '$mode' in $Path."
    }
    $requiredMask = ConvertTo-VerifierUInt32 -Value (Get-RequiredVerifierRawValue -Raw $raw -Key 'VERIFIER_REQUIRED_MASK' -Path $Path) -FieldName 'VERIFIER_REQUIRED_MASK'
    $requiredRcs = @(ConvertTo-VerifierRuleClassList -Value (Get-RequiredVerifierRawValue -Raw $raw -Key 'VERIFIER_REQUIRED_RULE_CLASSES' -Path $Path) -FieldName 'VERIFIER_REQUIRED_RULE_CLASSES')
    $cfg = @{
        Mode                = $mode
        ExtraFlags          = [uint32]0
        RuleClasses         = @()
        RequiredMask        = $requiredMask
        RequiredRuleClasses = $requiredRcs
    }
    if ($mode -eq 'ruleclasses') {
        $cfg.RuleClasses = @(ConvertTo-VerifierRuleClassList -Value (Get-RequiredVerifierRawValue -Raw $raw -Key 'VERIFIER_RULE_CLASSES' -Path $Path) -FieldName 'VERIFIER_RULE_CLASSES')
    } else {
        $cfg.ExtraFlags = ConvertTo-VerifierUInt32 -Value (Get-RequiredVerifierRawValue -Raw $raw -Key 'VERIFIER_EXTRA_FLAGS' -Path $Path) -FieldName 'VERIFIER_EXTRA_FLAGS'
    }
    Assert-DriverVerifierConfigValid -Config $cfg -Raw $raw -Path $Path
    return $cfg
}

function Assert-DriverVerifierFlags {
    param(
        [AllowEmptyString()][string]$Output,
        [Parameter(Mandatory = $true)][string]$Context,
        [uint32]$RequiredMask = [uint32]0x020209bb
    )
    $flagsMatch = [regex]::Match($Output, 'Verifier Flags:\s*0x([0-9a-fA-F]+)', 'IgnoreCase')
    if (-not $flagsMatch.Success) {
        throw "$Context output did not contain Verifier Flags."
    }
    $flags = [Convert]::ToUInt32($flagsMatch.Groups[1].Value, 16)
    $effectiveMask = $RequiredMask -bor $script:VerifierCommonFloorMask
    if (($flags -band $effectiveMask) -ne $effectiveMask) {
        throw ("$Context flags 0x{0:x8} missing required bits 0x{1:x8}." -f $flags, $effectiveMask)
    }
    foreach ($bit in $script:VerifierCheckedAdditionalFlags) {
        if (($effectiveMask -band $bit) -eq 0) {
            continue
        }
        $hex = '0x{0:x8}' -f $bit
        if ($Output -notmatch "(?im)^\s*\[X\]\s+$hex\b") {
            throw "$Context did not show [X] $hex enabled."
        }
    }
}

function Assert-DriverVerifierSettings {
    param(
        [AllowEmptyString()][string]$QuerySettingsOutput,
        [uint32]$RequiredMask = [uint32]0x020209bb,
        [int[]]$RequiredRuleClasses = @(26)
    )
    Assert-DriverVerifierFlags -Output $QuerySettingsOutput -Context 'verifier /querysettings' -RequiredMask $RequiredMask
    $hasExtendedRc = @($RequiredRuleClasses | Where-Object { $_ -gt 32 }).Count -gt 0
    if ($QuerySettingsOutput -match '(?im)^\s*Active Rule Classes:') {
        $classesToCheck = @($RequiredRuleClasses)
        if ($classesToCheck -notcontains 26) {
            $classesToCheck += 26
        }
        foreach ($rc in $classesToCheck) {
            if ($QuerySettingsOutput -notmatch "(?im)^\s*$rc\s*-\s*") {
                throw "verifier /querysettings Active Rule Classes missing rule class $rc."
            }
        }
    } elseif ($hasExtendedRc) {
        throw 'verifier /querysettings output missing Active Rule Classes section required to verify extended rule classes (> 32).'
    }
    if ($QuerySettingsOutput -notmatch '(?im)^\s*dokan3\.sys\s*$') {
        throw 'verifier /querysettings did not list dokan3.sys under Verified Drivers.'
    }
}

function Assert-DriverVerifierActive {
    param(
        [AllowEmptyString()][string]$QueryOutput,
        [uint32]$RequiredMask = [uint32]0x020209bb
    )
    Assert-DriverVerifierFlags -Output $QueryOutput -Context 'Driver Verifier /query' -RequiredMask $RequiredMask
    if ($QueryOutput -notmatch '(?im)^\s*MODULE:\s+dokan3\.sys\b') {
        throw 'Driver Verifier is not monitoring dokan3.sys.'
    }
}
