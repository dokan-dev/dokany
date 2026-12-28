# Shared PowerShell 5.1+ / PowerShell 7 helpers for parsing HLK IFSTest output,
# resolving xfail baseline manifests, evaluating regressions/XPASSes/group
# coverage, and emitting console and JSON scorecards.

Set-StrictMode -Version 2

$script:IfsTestAllowedTopLevelKeys = @('schema_version', 'description', 'targets')
$script:IfsTestAllowedTargetKeys = @('abstract', 'description', 'extends', 'extends_file', 'expected_groups', 'xfails', 'remove_xfails')
$script:IfsTestAllowedEntryKeys = @('reason', 'expected_statuses', 'expected_variants', 'os_min_build', 'os_max_build', 'arch', 'allow_xpass')
$script:IfsTestAllowedArches = @('x64', 'x86', 'arm64')
$script:IfsTestGuardedCreateProcTests = @('SetOwnerSecurityTest', 'DirectoryTraverseTest')

function Get-IfsTestOrdinalDictionary {
    return [System.Collections.Specialized.OrderedDictionary]::new([System.StringComparer]::Ordinal)
}

function Test-IfsTestOrdinalContains {
    param(
        [AllowNull()][AllowEmptyCollection()][string[]]$Items,
        [AllowEmptyString()][string]$Value
    )

    if ($null -eq $Items) {
        return $false
    }
    foreach ($item in $Items) {
        if ($item -ceq $Value) {
            return $true
        }
    }
    return $false
}

function Resolve-IfsTestFullPath {
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    if ([System.IO.Path]::IsPathRooted($Path)) {
        if ([System.IO.Path]::DirectorySeparatorChar -eq '\' -and
            $Path.Length -ge 1 -and ($Path[0] -eq '\' -or $Path[0] -eq '/') -and
            -not ($Path.Length -ge 2 -and ($Path[1] -eq '\' -or $Path[1] -eq '/'))) {
            $driveRoot = [System.IO.Path]::GetPathRoot($ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath)
            if (-not [string]::IsNullOrEmpty($driveRoot)) {
                return [System.IO.Path]::GetFullPath((Join-Path -Path $driveRoot -ChildPath $Path.TrimStart('\', '/')))
            }
        }
        return [System.IO.Path]::GetFullPath($Path)
    }
    $baseDir = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
    return [System.IO.Path]::GetFullPath((Join-Path -Path $baseDir -ChildPath $Path))
}

function Sort-IfsTestStringsOrdinal {
    param(
        [AllowNull()][AllowEmptyCollection()]$Values
    )

    $list = [System.Collections.Generic.List[string]]::new()
    if ($null -ne $Values) {
        foreach ($v in @($Values)) {
            $list.Add([string]$v)
        }
    }
    if ($list.Count -gt 1) {
        $list.Sort([System.StringComparer]::Ordinal)
    }
    return , $list.ToArray()
}

function Sort-IfsTestRecordsById {
    param(
        [AllowNull()][AllowEmptyCollection()]$Records
    )

    if ($null -eq $Records) {
        return , @()
    }
    $list = @($Records)
    if ($list.Count -le 1) {
        return , $list
    }
    $byId = [System.Collections.Generic.Dictionary[string, object]]::new([System.StringComparer]::Ordinal)
    $keys = [System.Collections.Generic.List[string]]::new()
    foreach ($rec in $list) {
        $id = [string]$rec.Id
        if (-not $byId.ContainsKey($id)) {
            $byId[$id] = [System.Collections.Generic.List[object]]::new()
            $keys.Add($id)
        }
        $byId[$id].Add($rec)
    }
    if ($keys.Count -gt 1) {
        $keys.Sort([System.StringComparer]::Ordinal)
    }
    $sorted = [System.Collections.Generic.List[object]]::new($list.Count)
    foreach ($k in $keys) {
        foreach ($item in $byId[$k]) {
            $sorted.Add($item)
        }
    }
    return , $sorted.ToArray()
}

# --- Runner option and invocation metadata helpers ---

function Split-IfsTestRunnerArgs {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()][object[]]$RawArgs = @()
    )

    $baseline = ''
    $baselineTarget = ''
    $arch = ''
    $jsonOut = ''
    $xpassPolicy = 'fail'
    $failurePolicy = 'enforce'
    $explicitIfsArgs = [System.Collections.Generic.List[string]]::new()
    $passthroughArgs = [System.Collections.Generic.List[string]]::new()

    $items = if ($null -eq $RawArgs) { @() } else { @($RawArgs) }
    $optRegex = '\A-(Baseline|BaselineTarget|Arch|JsonOut|XpassPolicy|FailurePolicy|IfsTestArgs)(?::(.*))?\z'

    for ($i = 0; $i -lt $items.Count; $i++) {
        $tok = $items[$i]
        if (($tok -is [string]) -and ($tok -match $optRegex)) {
            $optCanonical = $Matches[1]
            $optKey = $optCanonical.ToLowerInvariant()
            $hasColon = ($tok.IndexOf(':') -ge 0)
            $inlineVal = if ($Matches.ContainsKey(2) -and $null -ne $Matches[2]) { $Matches[2] } else { '' }
            # PowerShell decomposes both @hashtable splatting and explicit
            # -Option:'' / -Option: value into two $args tokens ('-Option:',
            # <value>), so a trailing colon with empty $inlineVal must consume
            # the following token as the option value.
            if ($hasColon -and $inlineVal.Length -gt 0) {
                $val = $inlineVal
            } else {
                if (($i + 1) -ge $items.Count) {
                    throw "Missing value for runner option '-$optCanonical'."
                }
                $i++
                $val = $items[$i]
            }

            switch ($optKey) {
                'baseline'       { $baseline = if ($null -ne $val) { [string]$val } else { '' } }
                'baselinetarget' { $baselineTarget = if ($null -ne $val) { [string]$val } else { '' } }
                'arch'           { $arch = if ($null -ne $val) { [string]$val } else { '' } }
                'jsonout'        { $jsonOut = if ($null -ne $val) { [string]$val } else { '' } }
                'xpasspolicy' {
                    $s = if ($null -ne $val) { [string]$val } else { '' }
                    if ($s -ne 'fail' -and $s -ne 'warn') {
                        throw "Invalid -XpassPolicy '$s' (expected 'fail' or 'warn')."
                    }
                    $xpassPolicy = $s.ToLowerInvariant()
                }
                'failurepolicy' {
                    $s = if ($null -ne $val) { [string]$val } else { '' }
                    if ($s -ne 'enforce' -and $s -ne 'warn') {
                        throw "Invalid -FailurePolicy '$s' (expected 'enforce' or 'warn')."
                    }
                    $failurePolicy = $s.ToLowerInvariant()
                }
                'ifstestargs' {
                    if ($null -ne $val) {
                        foreach ($a in @($val)) { $explicitIfsArgs.Add([string]$a) }
                    }
                }
            }
            continue
        }

        if ($null -ne $tok) {
            foreach ($a in @($tok)) { $passthroughArgs.Add([string]$a) }
        }
    }

    $useBaseline = -not [string]::IsNullOrWhiteSpace($baseline)
    if (-not $useBaseline -and -not [string]::IsNullOrWhiteSpace($baselineTarget)) {
        throw '-BaselineTarget requires -Baseline.'
    }
    if (-not $useBaseline -and -not [string]::IsNullOrWhiteSpace($jsonOut)) {
        throw '-JsonOut requires -Baseline.'
    }

    $combined = [System.Collections.Generic.List[string]]::new($explicitIfsArgs.Count + $passthroughArgs.Count)
    foreach ($a in $explicitIfsArgs) { $combined.Add($a) }
    foreach ($a in $passthroughArgs) { $combined.Add($a) }

    return @{
        UseBaseline    = $useBaseline
        Baseline       = $baseline
        BaselineTarget = $baselineTarget
        Arch           = $arch
        JsonOut        = $jsonOut
        XpassPolicy    = $xpassPolicy
        FailurePolicy  = $failurePolicy
        IfsTestArgs    = $combined.ToArray()
    }
}

function Add-IfsTestUniqueArg {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$List,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.HashSet[string]]$Seen,
        [AllowEmptyString()][string]$Value
    )

    if (-not [string]::IsNullOrWhiteSpace($Value) -and $Seen.Add($Value)) {
        $List.Add($Value)
    }
}

function Find-IfsTestRootPathArg {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][string[]]$ArgsArr,
        [Parameter(Mandatory = $true)][string[]]$ValueSwitches
    )

    for ($i = $ArgsArr.Count - 1; $i -ge 0; $i--) {
        $arg = [string]$ArgsArr[$i]
        if ([string]::IsNullOrWhiteSpace($arg) -or $arg.StartsWith('-') -or $arg.StartsWith('/') -or $arg.StartsWith('+')) {
            continue
        }
        if ($i -gt 0 -and ($ValueSwitches -contains [string]$ArgsArr[$i - 1])) {
            continue
        }
        return $arg
    }
    return ''
}

function Get-IfsTestInvocationMeta {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()][string[]]$IfsTestArgs = @()
    )

    $argsArr = @(if ($null -ne $IfsTestArgs) { $IfsTestArgs })
    $valueSwitches = @('-t', '-g', '+t', '+g', '/t', '/g', '/d', '/r', '/u', '/f', '/n', '/p')
    $isFilteredRun = $false
    $hasTestFilter = $false
    $excludedGroups = [System.Collections.Generic.List[string]]::new()
    $excludedTests = [System.Collections.Generic.List[string]]::new()
    $seenGroups = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $seenTests = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    for ($i = 0; $i -lt $argsArr.Count; $i++) {
        $tok = [string]$argsArr[$i]
        if ($tok -in @('+t', '/t')) {
            $isFilteredRun = $true
            $hasTestFilter = $true
        } elseif ($tok -in @('+g', '/g')) {
            $isFilteredRun = $true
        } elseif ($tok -eq '-g' -and ($i + 1) -lt $argsArr.Count) {
            Add-IfsTestUniqueArg -List $excludedGroups -Seen $seenGroups -Value ([string]$argsArr[$i + 1])
            $i++
        } elseif ($tok -eq '-t' -and ($i + 1) -lt $argsArr.Count) {
            Add-IfsTestUniqueArg -List $excludedTests -Seen $seenTests -Value ([string]$argsArr[$i + 1])
            $i++
        }
    }

    return @{
        RootPath       = (Find-IfsTestRootPathArg -ArgsArr $argsArr -ValueSwitches $valueSwitches)
        IsFilteredRun  = $isFilteredRun
        HasTestFilter  = $hasTestFilter
        ExcludedGroups = $excludedGroups.ToArray()
        ExcludedTests  = $excludedTests.ToArray()
    }
}

function ConvertTo-IfsTestNormalizedArch {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [AllowEmptyString()][string]$Arch = ''
    )

    $candidate = if ([string]::IsNullOrWhiteSpace($Arch)) {
        if ($env:PROCESSOR_ARCHITECTURE) { $env:PROCESSOR_ARCHITECTURE } else { '' }
    } else {
        $Arch
    }
    switch ($candidate.Trim().ToLowerInvariant()) {
        'amd64' { return 'x64' }
        'x64'   { return 'x64' }
        'x86'   { return 'x86' }
        'win32' { return 'x86' }
        'arm64' { return 'arm64' }
        default {
            throw "Unsupported architecture '$candidate' (expected one of: x64, x86, arm64)."
        }
    }
}

# --- JSON normalization helpers (identical OrderedDictionary shape on PS 5.1 and PS 7) ---

function ConvertFrom-IfsTestJsonValue {
    param(
        [AllowNull()]$Value
    )

    if ($null -eq $Value) {
        return $null
    }
    if ($Value -is [System.Management.Automation.PSCustomObject]) {
        $dict = Get-IfsTestOrdinalDictionary
        foreach ($prop in $Value.PSObject.Properties) {
            $dict[$prop.Name] = ConvertFrom-IfsTestJsonValue -Value $prop.Value
        }
        return $dict
    }
    if ($Value -is [System.Collections.IDictionary]) {
        $dict = Get-IfsTestOrdinalDictionary
        foreach ($k in @($Value.Keys)) {
            $dict[[string]$k] = ConvertFrom-IfsTestJsonValue -Value $Value[$k]
        }
        return $dict
    }
    if ($Value -is [System.Array] -or ($Value -is [System.Collections.IList])) {
        $list = [System.Collections.Generic.List[object]]::new()
        foreach ($elem in $Value) {
            $list.Add((ConvertFrom-IfsTestJsonValue -Value $elem))
        }
        return , $list.ToArray()
    }
    return $Value
}

function ConvertFrom-IfsTestJson {
    param(
        [Parameter(Mandatory = $true)]
        [AllowEmptyString()]
        [string]$Json
    )

    if ($Json.Length -gt 0 -and [int][char]$Json[0] -eq 0xFEFF) {
        throw 'Invalid JSON: UTF-8 BOM is not permitted.'
    }
    if ([string]::IsNullOrWhiteSpace($Json)) {
        throw 'Invalid JSON: input is empty.'
    }
    try {
        if ($PSVersionTable.PSVersion.Major -ge 7) {
            $raw = ConvertFrom-Json -InputObject $Json -NoEnumerate -ErrorAction Stop
        } else {
            $raw = ConvertFrom-Json -InputObject $Json -ErrorAction Stop
        }
    } catch {
        throw "Invalid JSON: $($_.Exception.Message)"
    }
    $normalized = ConvertFrom-IfsTestJsonValue -Value $raw
    if ($normalized -is [System.Array]) {
        return , $normalized
    }
    return $normalized
}

# --- Single-pass HLK IFSTest verbose output parser ---

function Format-IfsTestBlockDiagnostic {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$StatusRaw,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][hashtable]$FieldMap
    )

    $parts = [System.Collections.Generic.List[string]]::new()
    $parts.Add("Status=$StatusRaw")
    if ($FieldMap.ContainsKey('TestVariant') -and -not [string]::IsNullOrWhiteSpace($FieldMap['TestVariant'])) {
        $parts.Add("Variant=$($FieldMap['TestVariant'])")
    }
    if ($FieldMap.ContainsKey('LastNtStatus') -and -not [string]::IsNullOrWhiteSpace($FieldMap['LastNtStatus'])) {
        $ntPart = "LastNtStatus=$($FieldMap['LastNtStatus'])"
        if ($FieldMap.ContainsKey('ExpectedNtStatus') -and -not [string]::IsNullOrWhiteSpace($FieldMap['ExpectedNtStatus'])) {
            $ntPart += " (Expected $($FieldMap['ExpectedNtStatus']))"
        }
        $parts.Add($ntPart)
    }
    foreach ($extraKey in @('SystemText', 'WSystemText')) {
        if ($FieldMap.ContainsKey($extraKey) -and -not [string]::IsNullOrWhiteSpace($FieldMap[$extraKey])) {
            $parts.Add("$extraKey=$($FieldMap[$extraKey])")
        }
    }
    if ($FieldMap.ContainsKey('Description') -and -not [string]::IsNullOrWhiteSpace($FieldMap['Description'])) {
        $parts.Add($FieldMap['Description'])
    }
    return ($parts.ToArray() -join ' | ')
}

function Add-IfsTestCreateProcHit {
    param(
        [Parameter(Mandatory = $true)][hashtable]$State,
        [AllowNull()][AllowEmptyString()][string]$TestToken,
        [Parameter(Mandatory = $true)][string]$TrimmedLine
    )

    $hasToken = -not [string]::IsNullOrWhiteSpace($TestToken)
    $testName = if ($hasToken) { $TestToken } else { '<unknown>' }
    $entry = "${testName}: $TrimmedLine"
    $isGuarded = (-not $hasToken) -or ($script:IfsTestGuardedCreateProcTests -contains $testName)
    $bucket = if ($isGuarded) { $State.CreateProcGuarded } else { $State.CreateProcOther }
    if (-not $bucket.Contains($testName)) {
        $bucket[$testName] = $entry
    }
}

function Get-IfsTestNormalizedVariant {
    param(
        [AllowEmptyString()][string]$RawVariant = ''
    )

    $trimmed = $RawVariant.Trim()
    if ([string]::IsNullOrEmpty($trimmed)) {
        return '<none>'
    }
    if ($trimmed -match '\A([0-9A-Fa-f]{8})(?:\s+.*)?\z') {
        return $Matches[1].ToUpperInvariant()
    }
    return $trimmed
}

function ConvertFrom-IfsTestBlockFields {
    param(
        [AllowNull()][AllowEmptyCollection()]$Fields
    )

    $fieldMap = @{}
    $duplicateErrors = [System.Collections.Generic.List[string]]::new()
    $uniqueKeys = @('Status', 'Group', 'TestVariant')
    foreach ($pair in @(if ($null -ne $Fields) { $Fields })) {
        $key = [string]$pair[0]
        $val = [string]$pair[1]
        if ($fieldMap.ContainsKey($key) -and ($uniqueKeys -contains $key)) {
            $duplicateErrors.Add("duplicate $key field ('$($fieldMap[$key])' and '$val')")
            # Never allow a trailing 00000000 Status to mask an earlier failure.
            if ($key -eq 'Status' -and $fieldMap['Status'] -notmatch '\A00000000\b') {
                continue
            }
        }
        $fieldMap[$key] = $val
    }
    return @{
        FieldMap        = $fieldMap
        DuplicateErrors = $duplicateErrors.ToArray()
    }
}

function Add-IfsTestRecordFailureDetails {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [Parameter(Mandatory = $true)][string]$StatusCode,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$StatusRaw,
        [Parameter(Mandatory = $true)][hashtable]$FieldMap
    )

    $Record.FailedBlockCount++
    $Record.Passed = $false
    if (-not $Record.FailureStatuses.Contains($StatusCode)) {
        $Record.FailureStatuses.Add($StatusCode)
    }
    $rawVariant = if ($FieldMap.ContainsKey('TestVariant')) { [string]$FieldMap['TestVariant'] } else { '' }
    $normVariant = Get-IfsTestNormalizedVariant -RawVariant $rawVariant
    if (-not $Record.FailureVariants.Contains($normVariant)) {
        $Record.FailureVariants.Add($normVariant)
    }
    $Record.Diagnostics.Add((Format-IfsTestBlockDiagnostic -StatusRaw $StatusRaw -FieldMap $FieldMap))
}

function ConvertFrom-IfsTestStatusField {
    param(
        [AllowEmptyString()][string]$StatusRaw = ''
    )

    if ($StatusRaw -match '\A([0-9A-Fa-f]{8})\s*(?:\(([^)]*)\))?\z') {
        $name = if ($Matches.ContainsKey(2) -and $null -ne $Matches[2]) { $Matches[2].Trim() } else { '' }
        return @{
            Code      = $Matches[1].ToUpperInvariant()
            Name      = $name
            Malformed = $false
        }
    }
    return @{
        Code      = 'UNKNOWN'
        Name      = $StatusRaw
        Malformed = $true
    }
}

function Add-IfsTestCleanupWarning {
    param(
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][string]$Group,
        [Parameter(Mandatory = $true)][hashtable]$StatusInfo,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][hashtable]$FieldMap
    )

    $warnObj = Get-IfsTestOrdinalDictionary
    $warnObj['group'] = $Group
    $warnObj['status_code'] = $StatusInfo.Code
    $warnObj['status_name'] = $StatusInfo.Name
    $warnObj['last_nt_status'] = if ($FieldMap.ContainsKey('LastNtStatus')) { $FieldMap['LastNtStatus'] } else { '' }
    $warnObj['expected_nt_status'] = if ($FieldMap.ContainsKey('ExpectedNtStatus')) { $FieldMap['ExpectedNtStatus'] } else { '' }
    $warnObj['description'] = if ($FieldMap.ContainsKey('Description')) { $FieldMap['Description'] } else { '' }
    $State.CleanupWarnings.Add($warnObj)
}

$script:IfsTestReservedSyntheticStatuses = @('E0000018')

function Add-IfsTestBlockValidationErrors {
    param(
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][string]$TestId,
        [Parameter(Mandatory = $true)][string]$EffectiveGroup,
        [Parameter(Mandatory = $true)][string]$EffectiveTest,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$StatusRaw,
        [Parameter(Mandatory = $true)][bool]$StatusMalformed,
        [Parameter(Mandatory = $true)][string]$StatusCode,
        [bool]$IsSyntheticStatus = $false,
        [AllowNull()][AllowEmptyCollection()][string[]]$DuplicateErrors = @()
    )

    foreach ($dupErr in @(if ($null -ne $DuplicateErrors) { $DuplicateErrors })) {
        $State.MalformedBlocks.Add("${TestId}: ${dupErr}.")
    }
    if ($StatusMalformed) {
        $State.MalformedBlocks.Add("${TestId}: malformed or missing Status field ('$StatusRaw').")
    } elseif (-not $IsSyntheticStatus -and ($script:IfsTestReservedSyntheticStatuses -ccontains $StatusCode)) {
        $State.MalformedBlocks.Add("${TestId}: raw block uses reserved synthetic status '$StatusCode' (Status=$StatusRaw).")
    } elseif ($EffectiveGroup -eq '<unknown>' -or $EffectiveTest -eq '<unknown>') {
        $State.MalformedBlocks.Add("${TestId}: record missing Group or Test name (Status=$StatusRaw).")
    } elseif ($EffectiveTest -cnotmatch '\A[A-Za-z0-9_]+\z') {
        $State.MalformedBlocks.Add("${TestId}: malformed Test name '$EffectiveTest' (Status=$StatusRaw).")
    }
}

function Get-IfsTestOrCreateRecord {
    param(
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][string]$TestId,
        [Parameter(Mandatory = $true)][string]$EffectiveGroup,
        [Parameter(Mandatory = $true)][string]$EffectiveTest,
        [Parameter(Mandatory = $true)][string]$EffectiveToken
    )

    if (-not $State.TestsById.Contains($TestId)) {
        $State.TestsById[$TestId] = @{
            Id               = $TestId
            Group            = $EffectiveGroup
            TestName         = $EffectiveTest
            TestToken        = $EffectiveToken
            BlockCount       = 0
            FailedBlockCount = 0
            Passed           = $true
            HasCreateProcHit = $false
            CreateProcLine   = ''
            Statuses         = [System.Collections.Generic.List[string]]::new()
            FailureStatuses  = [System.Collections.Generic.List[string]]::new()
            FailureVariants  = [System.Collections.Generic.List[string]]::new()
            Diagnostics      = [System.Collections.Generic.List[string]]::new()
        }
    }
    return $State.TestsById[$TestId]
}

function Add-IfsTestRecordCreateProcHit {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [Parameter(Mandatory = $true)][hashtable]$Block,
        [Parameter(Mandatory = $true)][string]$TestId,
        [Parameter(Mandatory = $true)][string]$EffectiveTest
    )

    $Record.HasCreateProcHit = $true
    if (-not [string]::IsNullOrEmpty($Record.CreateProcLine)) {
        return
    }
    if (-not [string]::IsNullOrEmpty($Block.CreateProcLine)) {
        $Record.CreateProcLine = "${EffectiveTest}: $($Block.CreateProcLine)"
    } else {
        $Record.CreateProcLine = "${TestId}: C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)"
    }
}

function Test-IfsTestSpecialBlockHandled {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$TestName,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Group,
        [Parameter(Mandatory = $true)][hashtable]$StatusInfo,
        [Parameter(Mandatory = $true)][bool]$HasDupErrors,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][hashtable]$FieldMap,
        [Parameter(Mandatory = $true)][hashtable]$State
    )

    if ($HasDupErrors) {
        return $false
    }
    # Cleanup warning: empty Test name + Group IfsTestRtl + 4000000C
    if ($TestName -eq '' -and $Group -ceq 'IfsTestRtl' -and $StatusInfo.Code -ceq '4000000C') {
        Add-IfsTestCleanupWarning -State $State -Group $Group -StatusInfo $StatusInfo -FieldMap $FieldMap
        return $true
    }
    # Group end trailer: ONLY when status is 40000006 (IFSTEST_INFO_END_OF_GROUP).
    # Never skip Test == Group generically because group-setup failures such as
    # FileInformation.FileInformation (C0000012) are real failures.
    if ($StatusInfo.Code -ceq '40000006') {
        if (-not [string]::IsNullOrWhiteSpace($Group)) {
            $State.CompletedGroups[$Group] = $true
        } else {
            $State.MalformedBlocks.Add("End-of-group trailer 40000006 missing Group field (Test='$TestName').")
        }
        return $true
    }
    return $false
}

function Add-IfsTestRecordStatusAndDetails {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [Parameter(Mandatory = $true)][hashtable]$Block,
        [Parameter(Mandatory = $true)][string]$TestId,
        [Parameter(Mandatory = $true)][string]$EffectiveTest,
        [Parameter(Mandatory = $true)][string]$StatusCode,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$StatusRaw,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][hashtable]$FieldMap,
        [Parameter(Mandatory = $true)][bool]$IsPassBlock
    )

    $Record.BlockCount++
    if (-not $Record.Statuses.Contains($StatusCode)) {
        $Record.Statuses.Add($StatusCode)
    }
    if ($Block.HasCreateProcHit -or $StatusCode -ceq 'C0000095') {
        Add-IfsTestRecordCreateProcHit -Record $Record -Block $Block -TestId $TestId -EffectiveTest $EffectiveTest
    }
    if (-not $IsPassBlock) {
        Add-IfsTestRecordFailureDetails -Record $Record -StatusCode $StatusCode -StatusRaw $StatusRaw -FieldMap $FieldMap
    }
}

function Get-IfsTestRecordIdentity {
    param(
        [AllowNull()][AllowEmptyString()][string]$Group,
        [AllowNull()][AllowEmptyString()][string]$TestName,
        [AllowNull()][AllowEmptyString()][string]$TestToken
    )

    $effectiveGroup = if (-not [string]::IsNullOrWhiteSpace($Group)) { $Group } else { '<unknown>' }
    $effectiveTest = if (-not [string]::IsNullOrWhiteSpace($TestName)) { $TestName } else { '<unknown>' }
    $effectiveToken = if (-not [string]::IsNullOrWhiteSpace($TestToken)) { $TestToken } else { '<unknown>' }
    return @{
        EffectiveGroup = $effectiveGroup
        EffectiveTest  = $effectiveTest
        EffectiveToken = $effectiveToken
        TestId         = "${effectiveGroup}.${effectiveTest}"
    }
}

function Add-IfsTestGroupTracking {
    param(
        [Parameter(Mandatory = $true)][hashtable]$State,
        [Parameter(Mandatory = $true)][string]$EffectiveGroup,
        [Parameter(Mandatory = $true)][string]$EffectiveTest,
        [Parameter(Mandatory = $true)][bool]$IsPassBlock
    )

    if ($EffectiveGroup -eq '<unknown>') {
        return
    }
    if (-not $State.ActiveGroups.Contains($EffectiveGroup)) {
        $State.ActiveGroups[$EffectiveGroup] = $true
    }
    if (-not $IsPassBlock -and $EffectiveTest -ceq $EffectiveGroup) {
        $State.GroupLevelFailedGroups[$EffectiveGroup] = $true
    }
}

function Get-IfsTestKnownMalformedRecord {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$TestName,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Group,
        [Parameter(Mandatory = $true)][hashtable]$StatusInfo,
        [Parameter(Mandatory = $true)][bool]$HasDupErrors,
        [Parameter(Mandatory = $true)][bool]$HasCreateProcHit,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][hashtable]$FieldMap
    )

    if ($HasDupErrors -or $HasCreateProcHit -or $TestName -ne '' -or
        -not $FieldMap.ContainsKey('Group') -or $Group -ne '' -or
        $StatusInfo.Code -cne '00000000' -or $StatusInfo.Name -cne 'IFSTEST_SUCCESS') {
        return $null
    }
    $desc = if ($FieldMap.ContainsKey('Description')) { $FieldMap['Description'].Trim() } else { '' }
    # HLK ifstest.exe (oplocks.dll) emits blank Test/Group and Status=00000000
    # when OplockSetInfoBreakTest fails with {Msg# oplocks!stinfbrk!18}.
    # Map it back to OpLocks.OplockSetInfoBreakTest with a reserved synthetic
    # non-passing status (E0000018) so baselines pin it explicitly without
    # colliding with real HLK C00000xx status codes or aborting as malformed.
    if ($desc -cmatch '\A\{Msg#\s*oplocks!stinfbrk!18\}\s+Acknowledge of break from\s+Batch Oplock to Level 2 did not return pending\.?\z') {
        return @{
            Group      = 'OpLocks'
            TestName   = 'OplockSetInfoBreakTest'
            TestToken  = 'OplockSetInfoBreakTest'
            StatusCode = 'E0000018'
            StatusName = 'IFSTEST_MALFORMED_STINFBRK_18'
            StatusRaw  = 'E0000018 (IFSTEST_MALFORMED_STINFBRK_18)'
        }
    }
    return $null
}

function Invoke-IfsTestRecordFlush {
    param(
        [AllowNull()][hashtable]$Block,
        [Parameter(Mandatory = $true)][hashtable]$State
    )

    if ($null -eq $Block) {
        return
    }

    $parsedFields = ConvertFrom-IfsTestBlockFields -Fields $Block.Fields
    $fieldMap = $parsedFields.FieldMap
    $testName = $Block.TestName
    $group = if ($fieldMap.ContainsKey('Group')) { $fieldMap['Group'].Trim() } else { '' }
    $statusRaw = if ($fieldMap.ContainsKey('Status')) { $fieldMap['Status'].Trim() } else { '' }
    $statusInfo = ConvertFrom-IfsTestStatusField -StatusRaw $statusRaw
    $hasDupErrors = ($null -ne $parsedFields.DuplicateErrors -and @($parsedFields.DuplicateErrors).Count -gt 0)

    $specialArgs = @{
        TestName     = $testName
        Group        = $group
        StatusInfo   = $statusInfo
        HasDupErrors = $hasDupErrors
        FieldMap     = $fieldMap
        State        = $State
    }
    if (Test-IfsTestSpecialBlockHandled @specialArgs) {
        return
    }

    $testToken = $Block.TestToken
    $isSyntheticStatus = $false
    $malformedOverride = Get-IfsTestKnownMalformedRecord -TestName $testName -Group $group -StatusInfo $statusInfo -HasDupErrors $hasDupErrors -HasCreateProcHit ([bool]$Block.HasCreateProcHit) -FieldMap $fieldMap
    if ($null -ne $malformedOverride) {
        $group = $malformedOverride.Group
        $testName = $malformedOverride.TestName
        $testToken = $malformedOverride.TestToken
        $statusRaw = $malformedOverride.StatusRaw
        $statusInfo = @{ Code = $malformedOverride.StatusCode; Name = $malformedOverride.StatusName; Malformed = $false }
        $isSyntheticStatus = $true
    }

    $id = Get-IfsTestRecordIdentity -Group $group -TestName $testName -TestToken $testToken

    $valArgs = @{
        State             = $State
        TestId            = $id.TestId
        EffectiveGroup    = $id.EffectiveGroup
        EffectiveTest     = $id.EffectiveTest
        StatusRaw         = $statusRaw
        StatusMalformed   = $statusInfo.Malformed
        StatusCode        = $statusInfo.Code
        IsSyntheticStatus = $isSyntheticStatus
        DuplicateErrors   = $parsedFields.DuplicateErrors
    }
    Add-IfsTestBlockValidationErrors @valArgs

    $isPassBlock = ($statusInfo.Code -ceq '00000000')
    Add-IfsTestGroupTracking -State $State -EffectiveGroup $id.EffectiveGroup -EffectiveTest $id.EffectiveTest -IsPassBlock $isPassBlock

    $rec = Get-IfsTestOrCreateRecord -State $State -TestId $id.TestId -EffectiveGroup $id.EffectiveGroup -EffectiveTest $id.EffectiveTest -EffectiveToken $id.EffectiveToken
    $detailArgs = @{
        Record        = $rec
        Block         = $Block
        TestId        = $id.TestId
        EffectiveTest = $id.EffectiveTest
        StatusCode    = $statusInfo.Code
        StatusRaw     = $statusRaw
        FieldMap      = $fieldMap
        IsPassBlock   = $isPassBlock
    }
    Add-IfsTestRecordStatusAndDetails @detailArgs
}

function ConvertFrom-IfsTestBlockHeader {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line,
        [Parameter(Mandatory = $true)][bool]$HasCurrentBlock
    )

    $matched = (-not $HasCurrentBlock -and $Line -match '^\s*\d*Test\s*:(.*)$') -or ($Line -match '^\d*Test\s*:(.*)$')
    if (-not $matched) {
        return $null
    }
    $rawName = $Matches[1].Trim()
    $token = if ($rawName -match '^(\S+)') { $Matches[1] } else { $null }
    return @{
        TestName         = $rawName
        TestToken        = $token
        HasCreateProcHit = $false
        CreateProcLine   = ''
        Fields           = [System.Collections.Generic.List[object]]::new()
    }
}

function Add-IfsTestLineCreateProcIfMatch {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line,
        [AllowNull()][hashtable]$CurrentBlock,
        [Parameter(Mandatory = $true)][hashtable]$ParseState
    )

    if ($Line -notmatch 'IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE' -and $Line -notmatch '^\s*Status\s*:\s*C0000095\b') {
        return
    }
    $trimmedHit = $Line.Trim()
    if ($null -ne $CurrentBlock) {
        if (-not $CurrentBlock.HasCreateProcHit) {
            $CurrentBlock.HasCreateProcHit = $true
            $CurrentBlock.CreateProcLine = $trimmedHit
        }
        Add-IfsTestCreateProcHit -State $ParseState -TestToken $CurrentBlock.TestToken -TrimmedLine $trimmedHit
        return
    }
    if (-not $ParseState.CreateProcGuarded.Contains('<unknown>')) {
        $ParseState.OrphanedCreateProcHits.Add("<unknown>: $trimmedHit")
    }
    Add-IfsTestCreateProcHit -State $ParseState -TestToken $null -TrimmedLine $trimmedHit
}

function Add-IfsTestBlockFieldLine {
    param(
        [Parameter(Mandatory = $true)][hashtable]$CurrentBlock,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line
    )

    if ($Line -match '^([A-Za-z][A-Za-z0-9_]*)\s*:(.*)$') {
        $CurrentBlock.Fields.Add(@($Matches[1], $Matches[2].Trim()))
        return
    }
    if ($CurrentBlock.Fields.Count -eq 0) {
        return
    }
    $trimmed = $Line.Trim()
    if ($trimmed.Length -eq 0) {
        return
    }
    $lastIdx = $CurrentBlock.Fields.Count - 1
    $prev = $CurrentBlock.Fields[$lastIdx][1]
    $CurrentBlock.Fields[$lastIdx][1] = if ($prev.Length -gt 0) { "$prev $trimmed" } else { $trimmed }
}

function Invoke-IfsTestOutputLine {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Line,
        [AllowNull()][hashtable]$CurrentBlock,
        [Parameter(Mandatory = $true)][hashtable]$ParseState
    )

    if ([string]::IsNullOrWhiteSpace($Line) -or ($Line -match '^\s*(-{10,}|\+{3})')) {
        Invoke-IfsTestRecordFlush -Block $CurrentBlock -State $ParseState
        return $null
    }

    $nextBlock = ConvertFrom-IfsTestBlockHeader -Line $Line -HasCurrentBlock ($null -ne $CurrentBlock)
    if ($null -ne $nextBlock) {
        Invoke-IfsTestRecordFlush -Block $CurrentBlock -State $ParseState
        return $nextBlock
    }

    Add-IfsTestLineCreateProcIfMatch -Line $Line -CurrentBlock $CurrentBlock -ParseState $ParseState
    if ($null -ne $CurrentBlock) {
        Add-IfsTestBlockFieldLine -CurrentBlock $CurrentBlock -Line $Line
    }
    return $CurrentBlock
}

function ConvertTo-IfsTestParsedResult {
    param(
        [Parameter(Mandatory = $true)][hashtable]$ParseState
    )

    foreach ($tid in @($ParseState.TestsById.Keys)) {
        $r = $ParseState.TestsById[$tid]
        $r.Statuses = $r.Statuses.ToArray()
        $r.FailureStatuses = $r.FailureStatuses.ToArray()
        $r.FailureVariants = $r.FailureVariants.ToArray()
        $r.Diagnostics = $r.Diagnostics.ToArray()
    }

    $incompleteGroups = [System.Collections.Generic.List[string]]::new()
    foreach ($g in @($ParseState.ActiveGroups.Keys)) {
        if (-not $ParseState.CompletedGroups.Contains($g) -and -not $ParseState.GroupLevelFailedGroups.Contains($g)) {
            $incompleteGroups.Add($g)
        }
    }

    return @{
        Tests                  = @($ParseState.TestsById.Values)
        TestsById              = $ParseState.TestsById
        Groups                 = @($ParseState.ActiveGroups.Keys)
        GroupLevelFailedGroups = @($ParseState.GroupLevelFailedGroups.Keys)
        IncompleteGroups       = $incompleteGroups.ToArray()
        CleanupWarnings        = $ParseState.CleanupWarnings.ToArray()
        MalformedBlocks        = $ParseState.MalformedBlocks.ToArray()
        OrphanedCreateProcHits = $ParseState.OrphanedCreateProcHits.ToArray()
        CreateProcFailures     = @{
            Guarded = @($ParseState.CreateProcGuarded.Values)
            Other   = @($ParseState.CreateProcOther.Values)
        }
    }
}

function ConvertFrom-IfsTestOutput {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()]$OutputLines
    )

    $parseState = @{
        TestsById              = Get-IfsTestOrdinalDictionary
        ActiveGroups           = Get-IfsTestOrdinalDictionary
        CompletedGroups        = Get-IfsTestOrdinalDictionary
        GroupLevelFailedGroups = Get-IfsTestOrdinalDictionary
        CreateProcGuarded      = Get-IfsTestOrdinalDictionary
        CreateProcOther        = Get-IfsTestOrdinalDictionary
        OrphanedCreateProcHits = [System.Collections.Generic.List[string]]::new()
        CleanupWarnings        = [System.Collections.Generic.List[object]]::new()
        MalformedBlocks        = [System.Collections.Generic.List[string]]::new()
    }

    $currentBlock = $null
    foreach ($item in $OutputLines) {
        if ($item -isnot [string]) {
            continue
        }
        $subLines = if ($item.IndexOf("`n") -ge 0) { $item -split "`r?`n" } else { @($item) }
        foreach ($line in $subLines) {
            $currentBlock = Invoke-IfsTestOutputLine -Line $line -CurrentBlock $currentBlock -ParseState $parseState
        }
    }
    Invoke-IfsTestRecordFlush -Block $currentBlock -State $parseState
    return (ConvertTo-IfsTestParsedResult -ParseState $parseState)
}

function Find-IfsTestCreateProcFailure {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()]$OutputLines
    )

    return (ConvertFrom-IfsTestOutput -OutputLines $OutputLines).CreateProcFailures
}

# --- Baseline schema validation and target inheritance resolver ---

function Test-IfsTestId {
    param(
        [AllowEmptyString()][string]$TestId
    )

    return (-not [string]::IsNullOrEmpty($TestId)) -and
        ($TestId.IndexOf([char]0) -lt 0) -and
        ($TestId -cmatch '\A[A-Za-z0-9_]+\.[A-Za-z0-9_]+\z')
}

function Test-IfsTestGroupName {
    param(
        [AllowEmptyString()][string]$GroupName
    )

    return (-not [string]::IsNullOrEmpty($GroupName)) -and
        ($GroupName.IndexOf([char]0) -lt 0) -and
        ($GroupName -cmatch '\A[A-Za-z0-9_]+\z') -and
        ($GroupName -cne 'IfsTestRtl')
}

function Assert-StrictAllowedKeys {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$AllowedKeys,
        [Parameter(Mandatory = $true)][string]$Context
    )

    foreach ($k in @($Dict.Keys)) {
        if (-not (Test-IfsTestOrdinalContains -Items $AllowedKeys -Value ([string]$k))) {
            throw "Unknown field '$k' in $Context."
        }
    }
}

function ConvertTo-StrictUInt32 {
    param(
        [AllowNull()]$Value,
        [Parameter(Mandatory = $true)][string]$FieldName,
        [Parameter(Mandatory = $true)][string]$Context
    )

    if ($Value -is [bool] -or -not ($Value -is [int64] -or $Value -is [int32] -or $Value -is [uint32])) {
        throw "Field '$FieldName' in $Context must be an unsigned 32-bit integer."
    }
    $n = [int64]$Value
    if ($n -lt 0 -or $n -gt [int64][uint32]::MaxValue) {
        throw "Field '$FieldName' in $Context must be between 0 and $([uint32]::MaxValue)."
    }
    return [uint32]$n
}

function Read-IfsTestStringField {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][string]$Key,
        [Parameter(Mandatory = $true)][string]$Context,
        [switch]$Required,
        [switch]$AllowEmpty
    )

    if (-not $Dict.Contains($Key)) {
        if ($Required) {
            throw "Missing required field '$Key' in $Context."
        }
        return ''
    }
    $val = $Dict[$Key]
    if (-not ($val -is [string]) -or $val.IndexOf([char]0) -ge 0) {
        throw "Field '$Key' in $Context must be a string without NUL characters."
    }
    if (-not $AllowEmpty -and [string]::IsNullOrWhiteSpace($val)) {
        throw "Field '$Key' in $Context must be a non-empty string."
    }
    return $val
}

function Read-IfsTestBoolField {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][string]$Key,
        [Parameter(Mandatory = $true)][string]$Context,
        [bool]$Default = $false
    )

    if (-not $Dict.Contains($Key)) {
        return $Default
    }
    $val = $Dict[$Key]
    if (-not ($val -is [bool])) {
        throw "Field '$Key' in $Context must be a boolean."
    }
    return [bool]$val
}

function Test-IfsTestStringArrayElement {
    param(
        [AllowNull()]$Element,
        [Parameter(Mandatory = $true)][string]$Key,
        [Parameter(Mandatory = $true)][string]$Context,
        [AllowNull()][scriptblock]$ValidateItem,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.HashSet[string]]$Seen
    )

    if (-not ($Element -is [string])) {
        throw "Entries in '$Key' of $Context must be strings."
    }
    if ($null -ne $ValidateItem) {
        & $ValidateItem $Element $Context
    }
    if (-not $Seen.Add($Element)) {
        throw "Duplicate value '$Element' in '$Key' of $Context."
    }
}

function Read-IfsTestStringArrayField {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][string]$Key,
        [Parameter(Mandatory = $true)][string]$Context,
        [switch]$Required,
        [switch]$NonEmpty,
        [AllowNull()][scriptblock]$ValidateItem = $null
    )

    if (-not $Dict.Contains($Key)) {
        if ($Required) {
            throw "Missing required field '$Key' in $Context."
        }
        return , @()
    }
    $raw = $Dict[$Key]
    if (-not ($raw -is [System.Array]) -or ($NonEmpty -and $raw.Count -eq 0)) {
        $qual = if ($NonEmpty) { 'non-empty ' } else { '' }
        throw "Field '$Key' in $Context must be a ${qual}JSON array."
    }
    $seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $out = [System.Collections.Generic.List[string]]::new()
    foreach ($elem in $raw) {
        Test-IfsTestStringArrayElement -Element $elem -Key $Key -Context $Context -ValidateItem $ValidateItem -Seen $seen
        $out.Add($elem)
    }
    return , $out.ToArray()
}

function Read-IfsTestBuildRange {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][string]$Context
    )

    $osMinBuild = if ($Dict.Contains('os_min_build')) {
        ConvertTo-StrictUInt32 -Value $Dict['os_min_build'] -FieldName 'os_min_build' -Context $Context
    } else { $null }
    $osMaxBuild = if ($Dict.Contains('os_max_build')) {
        ConvertTo-StrictUInt32 -Value $Dict['os_max_build'] -FieldName 'os_max_build' -Context $Context
    } else { $null }
    if ($null -ne $osMinBuild -and $null -ne $osMaxBuild -and $osMinBuild -gt $osMaxBuild) {
        throw "Invalid build range in ${Context}: os_min_build ($osMinBuild) > os_max_build ($osMaxBuild)."
    }
    return @{
        OsMinBuild = $osMinBuild
        OsMaxBuild = $osMaxBuild
    }
}

function Read-IfsTestXfailEntry {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$TargetName,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$TestId,
        [AllowNull()]$RawEntry
    )

    $ctx = "xfail entry '$TestId' of target '$TargetName'"
    if (-not (Test-IfsTestId -TestId $TestId)) {
        throw "Invalid test ID '$TestId' in target '$TargetName' (expected exact 'Group.TestName' with no wildcards)."
    }
    if ($null -eq $RawEntry -or -not ($RawEntry -is [System.Collections.IDictionary])) {
        throw "Xfail entry '$TestId' in target '$TargetName' must be a JSON object."
    }
    Assert-StrictAllowedKeys -Dict $RawEntry -AllowedKeys $script:IfsTestAllowedEntryKeys -Context $ctx

    $reason = Read-IfsTestStringField -Dict $RawEntry -Key 'reason' -Context $ctx -Required
    $expectedStatuses = Read-IfsTestStringArrayField -Dict $RawEntry -Key 'expected_statuses' -Context $ctx -Required -NonEmpty -ValidateItem {
        param($st, $c)
        if (-not ($st -cmatch '\A[0-9A-F]{8}\z')) {
            throw "Invalid status '$st' in 'expected_statuses' of $c (expected 8 uppercase hex digits)."
        }
        if ($st -ceq '00000000' -or $st -ceq '40000006') {
            throw "Status '$st' is not permitted in 'expected_statuses' of $c."
        }
    }
    $expectedVariants = Read-IfsTestStringArrayField -Dict $RawEntry -Key 'expected_variants' -Context $ctx -NonEmpty -ValidateItem {
        param($vt, $c)
        if (-not ($vt -cmatch '\A[0-9A-F]{8}\z')) {
            throw "Invalid variant '$vt' in 'expected_variants' of $c (expected 8 uppercase hex digits)."
        }
    }

    $buildRange = Read-IfsTestBuildRange -Dict $RawEntry -Context $ctx

    $archList = Read-IfsTestStringArrayField -Dict $RawEntry -Key 'arch' -Context $ctx -NonEmpty -ValidateItem {
        param($a, $c)
        if (-not (Test-IfsTestOrdinalContains -Items $script:IfsTestAllowedArches -Value $a)) {
            throw "Invalid arch '$a' in $c (expected one of: x64, x86, arm64)."
        }
    }
    $allowXpass = Read-IfsTestBoolField -Dict $RawEntry -Key 'allow_xpass' -Context $ctx -Default $false

    return @{
        TestId           = $TestId
        Reason           = $reason
        ExpectedStatuses = $expectedStatuses
        ExpectedVariants = $expectedVariants
        OsMinBuild       = $buildRange.OsMinBuild
        OsMaxBuild       = $buildRange.OsMaxBuild
        Arch             = $archList
        AllowXpass       = $allowXpass
    }
}

function Read-IfsTestBaselineManifest {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    $fullPath = Resolve-IfsTestFullPath -Path $Path
    if (-not [System.IO.File]::Exists($fullPath)) {
        throw "Baseline manifest file not found: $Path"
    }
    $rawBytes = [System.IO.File]::ReadAllBytes($fullPath)
    if ($rawBytes.Length -ge 3 -and $rawBytes[0] -eq 0xEF -and $rawBytes[1] -eq 0xBB -and $rawBytes[2] -eq 0xBF) {
        throw "Invalid JSON in '$Path': UTF-8 BOM is not permitted."
    }
    $rawText = [System.Text.UTF8Encoding]::new($false, $true).GetString($rawBytes)
    $root = ConvertFrom-IfsTestJson -Json $rawText

    $manifestCtx = "manifest '$Path'"
    if ($null -eq $root -or -not ($root -is [System.Collections.IDictionary])) {
        throw "Baseline $manifestCtx root must be a JSON object."
    }
    Assert-StrictAllowedKeys -Dict $root -AllowedKeys $script:IfsTestAllowedTopLevelKeys -Context $manifestCtx

    if (-not $root.Contains('schema_version')) {
        throw "Missing required field 'schema_version' in $manifestCtx."
    }
    $schemaVer = $root['schema_version']
    if ($schemaVer -is [bool] -or -not ($schemaVer -is [int64] -or $schemaVer -is [int32]) -or [int64]$schemaVer -ne 1) {
        throw "Unsupported 'schema_version' in $manifestCtx (expected integer 1)."
    }

    $description = Read-IfsTestStringField -Dict $root -Key 'description' -Context $manifestCtx -AllowEmpty

    if (-not $root.Contains('targets')) {
        throw "Missing required field 'targets' in $manifestCtx."
    }
    $rawTargets = $root['targets']
    if ($null -eq $rawTargets -or -not ($rawTargets -is [System.Collections.IDictionary]) -or @($rawTargets.Keys).Count -eq 0) {
        throw "Field 'targets' in $manifestCtx must be a non-empty JSON object."
    }

    $targets = Get-IfsTestOrdinalDictionary
    foreach ($tName in @($rawTargets.Keys)) {
        if ([string]::IsNullOrWhiteSpace($tName) -or $tName.IndexOf([char]0) -ge 0) {
            throw "Invalid target name '$tName' in $manifestCtx."
        }
        $rawTarget = $rawTargets[$tName]
        if ($null -eq $rawTarget -or -not ($rawTarget -is [System.Collections.IDictionary])) {
            throw "Target '$tName' in $manifestCtx must be a JSON object."
        }
        $tCtx = "target '$tName' in $manifestCtx"
        Assert-StrictAllowedKeys -Dict $rawTarget -AllowedKeys $script:IfsTestAllowedTargetKeys -Context $tCtx

        $isAbstract = Read-IfsTestBoolField -Dict $rawTarget -Key 'abstract' -Context $tCtx -Default $false
        $tDesc = Read-IfsTestStringField -Dict $rawTarget -Key 'description' -Context $tCtx -AllowEmpty
        $extends = Read-IfsTestStringField -Dict $rawTarget -Key 'extends' -Context $tCtx
        $extendsFile = Read-IfsTestStringField -Dict $rawTarget -Key 'extends_file' -Context $tCtx

        $hasExpectedGroups = $rawTarget.Contains('expected_groups')
        $expectedGroups = Read-IfsTestStringArrayField -Dict $rawTarget -Key 'expected_groups' -Context $tCtx -NonEmpty -ValidateItem {
            param($g, $c)
            if (-not (Test-IfsTestGroupName -GroupName $g)) {
                throw "Invalid group name '$g' in 'expected_groups' of $c."
            }
        }

        $xfails = Get-IfsTestOrdinalDictionary
        if ($rawTarget.Contains('xfails')) {
            $rawXfails = $rawTarget['xfails']
            if ($null -eq $rawXfails -or -not ($rawXfails -is [System.Collections.IDictionary])) {
                throw "Field 'xfails' in $tCtx must be a JSON object."
            }
            foreach ($tid in @($rawXfails.Keys)) {
                $xfails[$tid] = Read-IfsTestXfailEntry -TargetName $tName -TestId $tid -RawEntry $rawXfails[$tid]
            }
        }

        $removeXfails = Read-IfsTestStringArrayField -Dict $rawTarget -Key 'remove_xfails' -Context $tCtx -ValidateItem {
            param($rid, $c)
            if (-not (Test-IfsTestId -TestId $rid)) {
                throw "Invalid test ID '$rid' in 'remove_xfails' of $c."
            }
        }

        if (-not [string]::IsNullOrEmpty($extendsFile) -and [string]::IsNullOrEmpty($extends)) {
            throw "Target '$tName' in $manifestCtx specifies 'extends_file' without 'extends'."
        }
        if ($removeXfails.Count -gt 0 -and [string]::IsNullOrEmpty($extends)) {
            throw "Target '$tName' in $manifestCtx specifies 'remove_xfails' without 'extends'."
        }
        foreach ($rid in $removeXfails) {
            if ($xfails.Contains($rid)) {
                throw "Test ID '$rid' cannot appear in both 'remove_xfails' and 'xfails' of target '$tName'."
            }
        }

        $targets[$tName] = @{
            Name              = $tName
            IsAbstract        = $isAbstract
            Description       = $tDesc
            Extends           = $extends
            ExtendsFile       = $extendsFile
            HasExpectedGroups = $hasExpectedGroups
            ExpectedGroups    = $expectedGroups
            Xfails            = $xfails
            RemoveXfails      = $removeXfails
        }
    }

    return @{
        Path          = $fullPath
        SchemaVersion = 1
        Description   = $description
        Targets       = $targets
    }
}

function Get-IfsTestNormalizedFileKey {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath
    )

    $full = Resolve-IfsTestFullPath -Path $FilePath
    if ([System.IO.Path]::DirectorySeparatorChar -eq '\') {
        return $full.ToLowerInvariant()
    }
    return $full
}

function Resolve-IfsTestTargetRecursive {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string]$TargetName,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][hashtable]$ManifestCache,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.List[string]]$VisitStack
    )

    $fileKey = Get-IfsTestNormalizedFileKey -FilePath $FilePath
    if (-not $ManifestCache.ContainsKey($fileKey)) {
        $ManifestCache[$fileKey] = Read-IfsTestBaselineManifest -Path $FilePath
    }
    $manifest = $ManifestCache[$fileKey]
    if (-not $manifest.Targets.Contains($TargetName)) {
        throw "Baseline target '$TargetName' not found in manifest '$($manifest.Path)'."
    }

    $nodeKey = "${fileKey}::${TargetName}"
    foreach ($existing in $VisitStack) {
        if ($existing -ceq $nodeKey) {
            $chain = ($VisitStack.ToArray() + $nodeKey) -join ' -> '
            throw "Baseline inheritance cycle detected: $chain"
        }
    }

    $VisitStack.Add($nodeKey)
    try {
        $targetDef = $manifest.Targets[$TargetName]
        $resolvedEntries = Get-IfsTestOrdinalDictionary
        $resolvedGroups = @()

        if (-not [string]::IsNullOrEmpty($targetDef.Extends)) {
            $parentFile = $manifest.Path
            if (-not [string]::IsNullOrEmpty($targetDef.ExtendsFile)) {
                if ([System.IO.Path]::IsPathRooted($targetDef.ExtendsFile)) {
                    $parentFile = Resolve-IfsTestFullPath -Path $targetDef.ExtendsFile
                } else {
                    $parentDir = [System.IO.Path]::GetDirectoryName($manifest.Path)
                    $parentFile = [System.IO.Path]::GetFullPath((Join-Path -Path $parentDir -ChildPath $targetDef.ExtendsFile))
                }
            }
            $parentRes = Resolve-IfsTestTargetRecursive `
                -FilePath $parentFile `
                -TargetName $targetDef.Extends `
                -ManifestCache $ManifestCache `
                -VisitStack $VisitStack

            foreach ($k in @($parentRes.Entries.Keys)) {
                $resolvedEntries[$k] = $parentRes.Entries[$k]
            }
            $resolvedGroups = @($parentRes.ExpectedGroups)
            foreach ($remId in $targetDef.RemoveXfails) {
                if (-not $resolvedEntries.Contains($remId)) {
                    throw "Target '$TargetName' remove_xfails entry '$remId' does not exist in resolved parent '$($targetDef.Extends)'."
                }
                $resolvedEntries.Remove($remId)
            }
        }

        if ($targetDef.HasExpectedGroups) {
            $resolvedGroups = @($targetDef.ExpectedGroups)
        }
        foreach ($tid in @($targetDef.Xfails.Keys)) {
            $resolvedEntries[$tid] = $targetDef.Xfails[$tid]
        }

        return @{
            Entries        = $resolvedEntries
            ExpectedGroups = $resolvedGroups
        }
    } finally {
        $VisitStack.RemoveAt($VisitStack.Count - 1)
    }
}

function Test-IfsTestEntryMatchesHost {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Entry,
        [Parameter(Mandatory = $true)][uint32]$OsBuild,
        [Parameter(Mandatory = $true)][string]$Arch
    )

    if ($null -ne $Entry.OsMinBuild -and $OsBuild -lt [uint32]$Entry.OsMinBuild) {
        return $false
    }
    if ($null -ne $Entry.OsMaxBuild -and $OsBuild -gt [uint32]$Entry.OsMaxBuild) {
        return $false
    }
    if (@($Entry.Arch).Count -gt 0 -and -not (Test-IfsTestOrdinalContains -Items @($Entry.Arch) -Value $Arch)) {
        return $false
    }
    return $true
}

function Resolve-IfsTestBaselineTarget {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [AllowEmptyString()][string]$Target = '',
        [Parameter(Mandatory = $true)][uint32]$OsBuild,
        [Parameter(Mandatory = $true)][string]$Arch
    )

    $normalizedArch = ConvertTo-IfsTestNormalizedArch -Arch $Arch
    $fullPath = Resolve-IfsTestFullPath -Path $Path
    $manifest = Read-IfsTestBaselineManifest -Path $fullPath

    $selectedTarget = ''
    if (-not [string]::IsNullOrWhiteSpace($Target)) {
        if (-not $manifest.Targets.Contains($Target)) {
            throw "Baseline target '$Target' not found in manifest '$Path'."
        }
        if ($manifest.Targets[$Target].IsAbstract) {
            throw "Baseline target '$Target' is abstract and cannot be selected directly."
        }
        $selectedTarget = $Target
    } else {
        $concrete = [System.Collections.Generic.List[string]]::new()
        foreach ($name in @($manifest.Targets.Keys)) {
            if (-not $manifest.Targets[$name].IsAbstract) {
                $concrete.Add($name)
            }
        }
        if ($concrete.Count -eq 0) {
            throw "Baseline manifest '$Path' contains no non-abstract targets."
        }
        if ($concrete.Count -gt 1) {
            throw "Multiple targets in baseline manifest '$Path'; specify -BaselineTarget (available: $($concrete.ToArray() -join ', '))."
        }
        $selectedTarget = $concrete[0]
    }

    $cache = @{}
    $cache[(Get-IfsTestNormalizedFileKey -FilePath $fullPath)] = $manifest
    $stack = [System.Collections.Generic.List[string]]::new()
    $resolved = Resolve-IfsTestTargetRecursive `
        -FilePath $fullPath `
        -TargetName $selectedTarget `
        -ManifestCache $cache `
        -VisitStack $stack

    $activeEntries = Get-IfsTestOrdinalDictionary
    foreach ($tid in @($resolved.Entries.Keys)) {
        $entry = $resolved.Entries[$tid]
        if (Test-IfsTestEntryMatchesHost -Entry $entry -OsBuild $OsBuild -Arch $normalizedArch) {
            $activeEntries[$tid] = $entry
        }
    }

    return @{
        ManifestPath   = $Path
        FullPath       = $fullPath
        Target         = $selectedTarget
        OsBuild        = $OsBuild
        Arch           = $normalizedArch
        ExpectedGroups = @($resolved.ExpectedGroups)
        AllEntries     = $resolved.Entries
        ActiveEntries  = $activeEntries
    }
}

function Test-IfsTestBaselineManifest {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [switch]$AllowAbstractOnly
    )

    $fullPath = Resolve-IfsTestFullPath -Path $Path
    $manifest = Read-IfsTestBaselineManifest -Path $fullPath
    $cache = @{}
    $cache[(Get-IfsTestNormalizedFileKey -FilePath $fullPath)] = $manifest

    $concreteCount = 0
    foreach ($tName in @($manifest.Targets.Keys)) {
        $stack = [System.Collections.Generic.List[string]]::new()
        $resolveParams = @{
            FilePath      = $fullPath
            TargetName    = $tName
            ManifestCache = $cache
            VisitStack    = $stack
        }
        [void](Resolve-IfsTestTargetRecursive @resolveParams)
        if (-not $manifest.Targets[$tName].IsAbstract) {
            $concreteCount++
        }
    }
    if ($concreteCount -eq 0 -and -not $AllowAbstractOnly) {
        throw "Baseline manifest '$Path' contains no non-abstract targets."
    }
    return @{
        Path          = $fullPath
        TargetCount   = @($manifest.Targets.Keys).Count
        ConcreteCount = $concreteCount
    }
}

# --- Evaluation engine ---

function Get-IfsTestEmptyCounts {
    return @{
        total         = 0
        pass          = 0
        xfail         = 0
        xpass         = 0
        xpass_allowed = 0
        fail          = 0
    }
}

function Get-IfsTestScorePercent {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Counts
    )

    if ($Counts.total -le 0) {
        return $null
    }
    $passing = [double]($Counts.pass + $Counts.xpass + $Counts.xpass_allowed)
    return ($passing * 100.0) / [double]$Counts.total
}

function Add-IfsTestOutcomeToCounts {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Counts,
        [Parameter(Mandatory = $true)][string]$Outcome
    )

    $Counts.total++
    switch -CaseSensitive ($Outcome) {
        'PASS'          { $Counts.pass++ }
        'XFAIL'         { $Counts.xfail++ }
        'XPASS'         { $Counts.xpass++ }
        'XPASS_ALLOWED' { $Counts.xpass_allowed++ }
        default         { $Counts.fail++ }
    }
}

function Test-IfsTestObservedMatchesExpected {
    param(
        [AllowNull()][AllowEmptyCollection()][string[]]$Observed,
        [AllowNull()][AllowEmptyCollection()][string[]]$Expected
    )

    if ($null -eq $Expected -or $Expected.Count -eq 0) {
        return $true
    }
    if ($null -eq $Observed -or $Observed.Count -eq 0) {
        return $false
    }
    foreach ($val in $Observed) {
        if (-not (Test-IfsTestOrdinalContains -Items $Expected -Value $val)) {
            return $false
        }
    }
    return $true
}

function Test-IfsTestUnmaskableCreateProc {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record
    )

    if (-not $Record.HasCreateProcHit) {
        return $false
    }
    $recToken = if ($Record.ContainsKey('TestToken')) { $Record.TestToken } else { $Record.TestName }
    return ($script:IfsTestGuardedCreateProcTests -contains $Record.TestName) -or
        ($script:IfsTestGuardedCreateProcTests -contains $recToken) -or
        ($Record.TestName -eq '<unknown>') -or
        ($recToken -eq '<unknown>')
}

function Resolve-IfsTestFailedEntryOutcome {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [Parameter(Mandatory = $true)][hashtable]$ActiveEntry
    )

    $statusMismatch = -not (Test-IfsTestObservedMatchesExpected -Observed @($Record.FailureStatuses) -Expected @($ActiveEntry.ExpectedStatuses))
    $obsVariants = @(if ($Record.ContainsKey('FailureVariants') -and $null -ne $Record.FailureVariants) { $Record.FailureVariants })
    $expVariants = @(if ($ActiveEntry.ContainsKey('ExpectedVariants') -and $null -ne $ActiveEntry.ExpectedVariants) { $ActiveEntry.ExpectedVariants })
    $variantMismatch = -not (Test-IfsTestObservedMatchesExpected -Observed $obsVariants -Expected $expVariants)
    return @{
        Outcome         = if ($statusMismatch -or $variantMismatch) { 'FAIL' } else { 'XFAIL' }
        Unmaskable      = $false
        StatusMismatch  = $statusMismatch
        VariantMismatch = $variantMismatch
    }
}

function Resolve-IfsTestRecordOutcome {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [AllowNull()][hashtable]$ActiveEntry
    )

    $isUnmaskable = Test-IfsTestUnmaskableCreateProc -Record $Record
    if ($isUnmaskable) {
        return @{ Outcome = 'FAIL'; Unmaskable = $true; StatusMismatch = $false; VariantMismatch = $false }
    }
    if ($Record.Passed) {
        $passOutcome = if ($null -eq $ActiveEntry) { 'PASS' } elseif ($ActiveEntry.AllowXpass) { 'XPASS_ALLOWED' } else { 'XPASS' }
        return @{ Outcome = $passOutcome; Unmaskable = $false; StatusMismatch = $false; VariantMismatch = $false }
    }
    if ($null -ne $ActiveEntry) {
        return (Resolve-IfsTestFailedEntryOutcome -Record $Record -ActiveEntry $ActiveEntry)
    }
    return @{ Outcome = 'FAIL'; Unmaskable = $false; StatusMismatch = $false; VariantMismatch = $false }
}

function Format-IfsTestIncompleteSummary {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$IncompleteGroups,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$MissingGroups,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$MalformedBlocks
    )

    $parts = [System.Collections.Generic.List[string]]::new()
    if ($IncompleteGroups.Count -gt 0) {
        $parts.Add("truncated group(s) missing IFSTEST_INFO_END_OF_GROUP: $($IncompleteGroups -join ', ')")
    }
    if ($MissingGroups.Count -gt 0) {
        $parts.Add("missing expected group(s): $($MissingGroups -join ', ')")
    }
    if ($MalformedBlocks.Count -gt 0) {
        $parts.Add("malformed record(s): $($MalformedBlocks -join '; ')")
    }
    return "IFSTest output incomplete or malformed ($($parts.ToArray() -join '; '))."
}

function Resolve-IfsTestStaleBaselinePolicy {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Summary,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$UnobservedXfails,
        [Parameter(Mandatory = $true)][bool]$UnobservedGated,
        [Parameter(Mandatory = $true)][string]$FailurePolicy,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.List[string]]$Warnings
    )

    $staleParts = [System.Collections.Generic.List[string]]::new()
    if ($Summary.xpass -gt 0) {
        $staleParts.Add("$($Summary.xpass) unexpected pass(es) (XPASS)")
    }
    if ($UnobservedGated) {
        $staleParts.Add("$($UnobservedXfails.Count) unobserved active baseline entry/entries ($($UnobservedXfails -join ', '))")
    }
    $staleDesc = $staleParts.ToArray() -join ' and '
    if ($FailurePolicy -eq 'warn') {
        $Warnings.Add("IFSTest reported $staleDesc under FailurePolicy=warn (not failing run).")
        return @{ ExitCode = 0; ErrorSummary = ''; WarnedOnUnobserved = $UnobservedGated }
    }
    return @{
        ExitCode           = 3
        ErrorSummary       = "IFSTest reported $staleDesc; update baseline manifest or check for skipped test groups."
        WarnedOnUnobserved = $UnobservedGated
    }
}

function Add-IfsTestPolicyWarnings {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.List[string]]$Warnings,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$UnobservedXfails,
        [Parameter(Mandatory = $true)][bool]$WarnedOnUnobserved,
        [AllowNull()][AllowEmptyCollection()][string[]]$GroupLevelFailedGroups,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][object[]]$CleanupWarnings
    )

    if ($UnobservedXfails.Count -gt 0 -and -not $WarnedOnUnobserved) {
        $Warnings.Add("IFSTest baseline has $($UnobservedXfails.Count) active entry/entries not observed in output: $($UnobservedXfails -join ', ').")
    }
    if ($null -ne $GroupLevelFailedGroups -and @($GroupLevelFailedGroups).Count -gt 0) {
        $Warnings.Add("IFSTest group setup failed for group(s) ($(@($GroupLevelFailedGroups) -join ', ')); remaining tests in those group(s) did not execute.")
    }
    if ($CleanupWarnings.Count -gt 0) {
        $Warnings.Add("IFSTest emitted $($CleanupWarnings.Count) IfsTestRtl cleanup warning(s) (4000000C).")
    }
}

function Resolve-IfsTestExitPolicy {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Summary,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$UnmaskableFailures,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$IncompleteGroups,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$MissingGroups,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$MalformedBlocks,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$UnobservedXfails,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][object[]]$CleanupWarnings,
        [Parameter(Mandatory = $true)][string]$XpassPolicy,
        [Parameter(Mandatory = $true)][string]$FailurePolicy,
        [bool]$IsFilteredRun,
        [AllowNull()][AllowEmptyCollection()][string[]]$GroupLevelFailedGroups = @()
    )

    $warnings = [System.Collections.Generic.List[string]]::new()
    $exitCode = 0
    $errorSummary = ''
    $unobservedGated = (-not $IsFilteredRun -and $UnobservedXfails.Count -gt 0)
    $warnedOnUnobserved = $false

    # Exit code precedence:
    #   1. Unmaskable C0000095 failure -> exit 1 (never downgraded)
    #   2. Zero tests / truncated group / missing expected group / malformed block -> exit 2 (never downgraded)
    #   3. Unexpected FAIL / status mismatch / variant mismatch -> exit 1 (or 0 + warning under FailurePolicy=warn)
    #   4. Disallowed XPASS or unfiltered unobserved active baseline entries under XpassPolicy=fail
    #      -> exit 3 (or 0 + warning under FailurePolicy=warn)
    #   5. Otherwise -> exit 0
    if ($UnmaskableFailures.Count -gt 0) {
        $exitCode = 1
        $errorSummary = "IFSTest CreateProcessWithLogonW regression detected ($($UnmaskableFailures -join '; '))."
    } elseif ($Summary.total -eq 0) {
        $exitCode = 2
        $errorSummary = 'IFSTest produced zero parsed test results.'
    } elseif ($IncompleteGroups.Count -gt 0 -or $MissingGroups.Count -gt 0 -or $MalformedBlocks.Count -gt 0) {
        $exitCode = 2
        $errorSummary = Format-IfsTestIncompleteSummary -IncompleteGroups $IncompleteGroups -MissingGroups $MissingGroups -MalformedBlocks $MalformedBlocks
    } elseif ($Summary.fail -gt 0) {
        if ($FailurePolicy -eq 'warn') {
            $warnings.Add("IFSTest reported $($Summary.fail) unexpected failure(s) under FailurePolicy=warn (not failing run).")
        } else {
            $exitCode = 1
            $errorSummary = "IFSTest reported $($Summary.fail) unexpected failure(s)."
        }
    } elseif ($XpassPolicy -eq 'fail' -and ($Summary.xpass -gt 0 -or $unobservedGated)) {
        $staleArgs = @{
            Summary          = $Summary
            UnobservedXfails = $UnobservedXfails
            UnobservedGated  = $unobservedGated
            FailurePolicy    = $FailurePolicy
            Warnings         = $warnings
        }
        $stale = Resolve-IfsTestStaleBaselinePolicy @staleArgs
        $exitCode = $stale.ExitCode
        $errorSummary = $stale.ErrorSummary
        $warnedOnUnobserved = $stale.WarnedOnUnobserved
    }

    $warnArgs = @{
        Warnings               = $warnings
        UnobservedXfails       = $UnobservedXfails
        WarnedOnUnobserved     = $warnedOnUnobserved
        GroupLevelFailedGroups = $GroupLevelFailedGroups
        CleanupWarnings        = $CleanupWarnings
    }
    Add-IfsTestPolicyWarnings @warnArgs

    return @{
        ExitCode     = $exitCode
        ErrorSummary = $errorSummary
        Warnings     = $warnings.ToArray()
    }
}

function Invoke-IfsTestAdHocEvaluation {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$ParsedOutput,
        [ValidateSet('enforce', 'warn')][string]$FailurePolicy = 'enforce',
        [switch]$AllowMissingGroupEnd
    )

    $warnings = [System.Collections.Generic.List[string]]::new()
    $guarded = @($ParsedOutput.CreateProcFailures.Guarded)
    $other = @($ParsedOutput.CreateProcFailures.Other)
    $groupFailed = @(if ($ParsedOutput.ContainsKey('GroupLevelFailedGroups') -and $null -ne $ParsedOutput.GroupLevelFailedGroups) { $ParsedOutput.GroupLevelFailedGroups })
    if ($other.Count -gt 0) {
        $warnings.Add("Non-guarded IFSTest C0000095 occurrence(s): $($other -join '; ')")
    }
    $warnArgs = @{
        Warnings               = $warnings
        UnobservedXfails       = @()
        WarnedOnUnobserved     = $false
        GroupLevelFailedGroups = $groupFailed
        CleanupWarnings        = @($ParsedOutput.CleanupWarnings)
    }
    Add-IfsTestPolicyWarnings @warnArgs

    $incompleteGroups = @(if (-not $AllowMissingGroupEnd -and $null -ne $ParsedOutput.IncompleteGroups) { $ParsedOutput.IncompleteGroups })
    $failedTests = @($ParsedOutput.Tests | Where-Object { -not $_.Passed })
    $exitCode = 0
    $errorSummary = ''
    if ($guarded.Count -gt 0) {
        $exitCode = 1
        $errorSummary = "IFSTest CreateProcessWithLogonW regression detected ($($guarded -join '; '))."
    } elseif (@($ParsedOutput.Tests).Count -eq 0) {
        $exitCode = 2
        $errorSummary = 'IFSTest produced zero parsed test results.'
    } elseif ($incompleteGroups.Count -gt 0 -or @($ParsedOutput.MalformedBlocks).Count -gt 0) {
        $exitCode = 2
        $errorSummary = Format-IfsTestIncompleteSummary -IncompleteGroups $incompleteGroups -MissingGroups @() -MalformedBlocks @($ParsedOutput.MalformedBlocks)
    } elseif ($failedTests.Count -gt 0) {
        $failedIds = @($failedTests | ForEach-Object { $_.Id }) -join ', '
        if ($FailurePolicy -eq 'warn') {
            $warnings.Add("IFSTest reported $($failedTests.Count) failure(s) under FailurePolicy=warn: $failedIds")
        } else {
            $exitCode = 1
            $errorSummary = "IFSTest reported $($failedTests.Count) failure(s): $failedIds"
        }
    }

    return @{
        ExitCode     = $exitCode
        ErrorSummary = $errorSummary
        Warnings     = $warnings.ToArray()
        FailedCount  = $failedTests.Count
    }
}

function ConvertTo-IfsTestEvaluatedRecord {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [Parameter(Mandatory = $true)][hashtable]$Classification,
        [AllowNull()][hashtable]$ActiveEntry
    )

    $failureVariants = @(if ($Record.ContainsKey('FailureVariants') -and $null -ne $Record.FailureVariants) { $Record.FailureVariants })
    $expectedStatuses = @(if ($null -ne $ActiveEntry) { $ActiveEntry.ExpectedStatuses })
    $expectedVariants = @(if ($null -ne $ActiveEntry -and $ActiveEntry.ContainsKey('ExpectedVariants') -and $null -ne $ActiveEntry.ExpectedVariants) { $ActiveEntry.ExpectedVariants })
    return @{
        Id               = $Record.Id
        Group            = $Record.Group
        TestName         = $Record.TestName
        Outcome          = $Classification.Outcome
        Blocks           = [int]$Record.BlockCount
        FailedBlocks     = [int]$Record.FailedBlockCount
        Statuses         = @($Record.Statuses)
        FailureStatuses  = @($Record.FailureStatuses)
        FailureVariants  = $failureVariants
        Unmaskable       = [bool]$Classification.Unmaskable
        StatusMismatch   = [bool]$Classification.StatusMismatch
        VariantMismatch  = [bool]$Classification.VariantMismatch
        XfailReason      = if ($null -ne $ActiveEntry) { $ActiveEntry.Reason } else { '' }
        ExpectedStatuses = $expectedStatuses
        ExpectedVariants = $expectedVariants
        Diagnostics      = @($Record.Diagnostics)
    }
}

function Add-IfsTestOrphanedCreateProcRecords {
    param(
        [AllowNull()][AllowEmptyCollection()][string[]]$OrphanedLines,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$ByGroup,
        [Parameter(Mandatory = $true)][hashtable]$Summary,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.List[string]]$UnmaskableFailures,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.List[object]]$EvaluatedTests
    )

    foreach ($orphanLine in @(if ($null -ne $OrphanedLines) { $OrphanedLines })) {
        $UnmaskableFailures.Add($orphanLine)
        $synthGroup = '<unknown>'
        if (-not $ByGroup.Contains($synthGroup)) {
            $ByGroup[$synthGroup] = Get-IfsTestEmptyCounts
        }
        Add-IfsTestOutcomeToCounts -Counts $Summary -Outcome 'FAIL'
        Add-IfsTestOutcomeToCounts -Counts $ByGroup[$synthGroup] -Outcome 'FAIL'
        $EvaluatedTests.Add(@{
            Id               = '<unknown>.<unknown>'
            Group            = $synthGroup
            TestName         = '<unknown>'
            Outcome          = 'FAIL'
            Blocks           = 1
            FailedBlocks     = 1
            Statuses         = @('C0000095')
            FailureStatuses  = @('C0000095')
            FailureVariants  = @('<none>')
            Unmaskable       = $true
            StatusMismatch   = $false
            VariantMismatch  = $false
            XfailReason      = ''
            ExpectedStatuses = @()
            ExpectedVariants = @()
            Diagnostics      = @($orphanLine)
        })
    }
}

function Find-IfsTestUnobservedXfails {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$ActiveEntries,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$TestsById,
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedGroups = @(),
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedTests = @()
    )

    $unobserved = [System.Collections.Generic.List[string]]::new()
    foreach ($tid in (Sort-IfsTestStringsOrdinal -Values @($ActiveEntries.Keys))) {
        if ($TestsById.Contains($tid)) {
            continue
        }
        $idParts = $tid.Split('.', 2)
        $isExcluded = ($idParts.Count -eq 2) -and (
            (Test-IfsTestOrdinalContains -Items $ExcludedGroups -Value $idParts[0]) -or
            (Test-IfsTestOrdinalContains -Items $ExcludedTests -Value $idParts[1])
        )
        if (-not $isExcluded) {
            $unobserved.Add($tid)
        }
    }
    return , $unobserved.ToArray()
}

function Find-IfsTestMissingExpectedGroups {
    param(
        [Parameter(Mandatory = $true)][bool]$IsFilteredRun,
        [Parameter(Mandatory = $true)][hashtable]$ResolvedBaseline,
        [AllowNull()][AllowEmptyCollection()][string[]]$ObservedGroups = @(),
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedGroups = @()
    )

    if ($IsFilteredRun -or -not $ResolvedBaseline.ContainsKey('ExpectedGroups')) {
        return , @()
    }
    $missing = [System.Collections.Generic.List[string]]::new()
    foreach ($eg in (Sort-IfsTestStringsOrdinal -Values @($ResolvedBaseline.ExpectedGroups))) {
        if ((Test-IfsTestOrdinalContains -Items $ExcludedGroups -Value $eg)) {
            continue
        }
        if (-not (Test-IfsTestOrdinalContains -Items $ObservedGroups -Value $eg)) {
            $missing.Add($eg)
        }
    }
    return , $missing.ToArray()
}

function Add-IfsTestEvaluatedRecords {
    param(
        [AllowNull()][AllowEmptyCollection()][object[]]$ParsedTests,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$ActiveEntries,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$ByGroup,
        [Parameter(Mandatory = $true)][hashtable]$Summary,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$UnmaskableFailures,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.Generic.List[object]]$EvaluatedTests
    )

    foreach ($rec in @(if ($null -ne $ParsedTests) { $ParsedTests })) {
        $activeEntry = if ($ActiveEntries.Contains($rec.Id)) { $ActiveEntries[$rec.Id] } else { $null }
        $cls = Resolve-IfsTestRecordOutcome -Record $rec -ActiveEntry $activeEntry
        if ($cls.Unmaskable) {
            $UnmaskableFailures.Add($rec.CreateProcLine)
        }
        if (-not $ByGroup.Contains($rec.Group)) {
            $ByGroup[$rec.Group] = Get-IfsTestEmptyCounts
        }
        Add-IfsTestOutcomeToCounts -Counts $Summary -Outcome $cls.Outcome
        Add-IfsTestOutcomeToCounts -Counts $ByGroup[$rec.Group] -Outcome $cls.Outcome
        $EvaluatedTests.Add((ConvertTo-IfsTestEvaluatedRecord -Record $rec -Classification $cls -ActiveEntry $activeEntry))
    }
}

function Invoke-IfsTestEvaluation {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$ParsedOutput,
        [Parameter(Mandatory = $true)][hashtable]$ResolvedBaseline,
        [ValidateSet('fail', 'warn')][string]$XpassPolicy = 'fail',
        [ValidateSet('enforce', 'warn')][string]$FailurePolicy = 'enforce',
        [AllowEmptyString()][string]$RootPath = '',
        [AllowEmptyString()][string]$OsVersion = '',
        [uint32]$OsBuild = 0,
        [AllowEmptyString()][string]$Arch = '',
        [int64]$DurationMs = 0,
        [switch]$IsFilteredRun,
        [switch]$AllowMissingGroupEnd,
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedGroups = @(),
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedTests = @()
    )

    $effectiveBuild = if ($OsBuild -gt 0) { $OsBuild } else { [uint32]$ResolvedBaseline.OsBuild }
    $effectiveArch = if (-not [string]::IsNullOrWhiteSpace($Arch)) {
        ConvertTo-IfsTestNormalizedArch -Arch $Arch
    } else {
        $ResolvedBaseline.Arch
    }
    $activeEntries = $ResolvedBaseline.ActiveEntries

    $evaluatedTests = [System.Collections.Generic.List[object]]::new()
    $summary = Get-IfsTestEmptyCounts
    $byGroup = Get-IfsTestOrdinalDictionary
    $unmaskableFailures = [System.Collections.Generic.List[string]]::new()

    $evalRecArgs = @{
        ParsedTests        = @($ParsedOutput.Tests)
        ActiveEntries      = $activeEntries
        ByGroup            = $byGroup
        Summary            = $summary
        UnmaskableFailures = $unmaskableFailures
        EvaluatedTests     = $evaluatedTests
    }
    Add-IfsTestEvaluatedRecords @evalRecArgs

    $orphanArgs = @{
        OrphanedLines      = @($ParsedOutput.OrphanedCreateProcHits)
        ByGroup            = $byGroup
        Summary            = $summary
        UnmaskableFailures = $unmaskableFailures
        EvaluatedTests     = $evaluatedTests
    }
    Add-IfsTestOrphanedCreateProcRecords @orphanArgs

    $exclGroupsArr = @(if ($null -ne $ExcludedGroups) { $ExcludedGroups })
    $exclTestsArr = @(if ($null -ne $ExcludedTests) { $ExcludedTests })
    $unobserved = Find-IfsTestUnobservedXfails -ActiveEntries $activeEntries -TestsById $ParsedOutput.TestsById -ExcludedGroups $exclGroupsArr -ExcludedTests $exclTestsArr
    $missingGroups = Find-IfsTestMissingExpectedGroups -IsFilteredRun ([bool]$IsFilteredRun) -ResolvedBaseline $ResolvedBaseline -ObservedGroups @($ParsedOutput.Groups) -ExcludedGroups $exclGroupsArr

    $incompleteGroups = @(if (-not $AllowMissingGroupEnd -and $null -ne $ParsedOutput.IncompleteGroups) { $ParsedOutput.IncompleteGroups })
    $malformedBlocks = @($ParsedOutput.MalformedBlocks)
    $cleanupWarnings = @($ParsedOutput.CleanupWarnings)
    $groupLevelFailedGroups = @(if ($ParsedOutput.ContainsKey('GroupLevelFailedGroups') -and $null -ne $ParsedOutput.GroupLevelFailedGroups) { $ParsedOutput.GroupLevelFailedGroups })
    $policyArgs = @{
        Summary                = $summary
        UnmaskableFailures     = $unmaskableFailures.ToArray()
        IncompleteGroups       = $incompleteGroups
        MissingGroups          = $missingGroups
        MalformedBlocks        = $malformedBlocks
        UnobservedXfails       = $unobserved
        CleanupWarnings        = $cleanupWarnings
        GroupLevelFailedGroups = $groupLevelFailedGroups
        XpassPolicy            = $XpassPolicy
        FailurePolicy          = $FailurePolicy
        IsFilteredRun          = [bool]$IsFilteredRun
    }
    $policy = Resolve-IfsTestExitPolicy @policyArgs

    return @{
        Target                 = $ResolvedBaseline.Target
        BaselinePath           = $ResolvedBaseline.ManifestPath
        RootPath               = $RootPath
        OsVersion              = $OsVersion
        OsBuild                = $effectiveBuild
        Arch                   = $effectiveArch
        XpassPolicy            = $XpassPolicy
        FailurePolicy          = $FailurePolicy
        IsFilteredRun          = [bool]$IsFilteredRun
        DurationMs             = $DurationMs
        ExitCode               = $policy.ExitCode
        ErrorSummary           = $policy.ErrorSummary
        Warnings               = $policy.Warnings
        Summary                = $summary
        ByGroup                = $byGroup
        Tests                  = $evaluatedTests.ToArray()
        UnobservedXfails       = $unobserved
        GroupLevelFailedGroups = $groupLevelFailedGroups
        IncompleteGroups       = $incompleteGroups
        MissingGroups          = $missingGroups
        MalformedBlocks        = $malformedBlocks
        CleanupWarnings        = $cleanupWarnings
        UnmaskableFailures     = $unmaskableFailures.ToArray()
    }
}

# --- Console 80-column ASCII scorecard formatter ---

function Format-IfsTestTruncatedLabel {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Label,
        [Parameter(Mandatory = $true)][int]$Width
    )

    if ($Label.Length -le $Width) {
        return $Label
    }
    if ($Width -le 3) {
        return $Label.Substring(0, $Width)
    }
    return $Label.Substring(0, $Width - 3) + '...'
}

function Format-IfsTestScorecardRow {
    param(
        [Parameter(Mandatory = $true)][string]$GroupLabel,
        [Parameter(Mandatory = $true)][hashtable]$Counts
    )

    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $label = Format-IfsTestTruncatedLabel -Label $GroupLabel -Width 24
    $passCol = $Counts.pass + $Counts.xpass_allowed
    $pct = Get-IfsTestScorePercent -Counts $Counts
    $scoreCell = if ($null -eq $pct) { '    N/A' } else { [string]::Format($inv, '{0,6:F1}%', $pct) }
    return [string]::Format(
        $inv,
        '{0,-24} | {1,5} | {2,5} | {3,5} | {4,5} | {5,4} | {6}',
        $label, $Counts.total, $passCol, $Counts.xfail, $Counts.xpass, $Counts.fail, $scoreCell
    )
}

function Add-IfsTestScorecardHeader {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$Lines,
        [Parameter(Mandatory = $true)][hashtable]$Evaluation,
        [Parameter(Mandatory = $true)][string]$Bar,
        [Parameter(Mandatory = $true)][string]$Sep
    )

    $Lines.Add('')
    $Lines.Add($Bar)
    $Lines.Add("HLK IFSTest Scorecard [target: $($Evaluation.Target) | arch: $($Evaluation.Arch)]")
    $metaParts = [System.Collections.Generic.List[string]]::new()
    if (-not [string]::IsNullOrWhiteSpace($Evaluation.RootPath)) { $metaParts.Add("Root: $($Evaluation.RootPath)") }
    if ($Evaluation.OsBuild -gt 0) { $metaParts.Add("OS build $($Evaluation.OsBuild)") }
    if ($Evaluation.FailurePolicy -eq 'warn') { $metaParts.Add('Policy: warn') }
    if ($metaParts.Count -gt 0) { $Lines.Add(($metaParts.ToArray() -join ' | ')) }
    $Lines.Add($Bar)
    $Lines.Add('Group                    | Total |  Pass | XFail | XPass | Fail |   Score')
    $Lines.Add($Sep)
}

function Get-IfsTestExitLabel {
    param([Parameter(Mandatory = $true)][hashtable]$Evaluation)

    if ($Evaluation.ContainsKey('NativeExitCode') -and $null -ne $Evaluation.NativeExitCode -and [int]$Evaluation.NativeExitCode -ne 0) {
        return 'FAIL'
    }
    switch ($Evaluation.ExitCode) {
        0 { return 'PASS' }
        1 { return 'FAIL' }
        2 { return 'ERROR' }
        3 { if ($Evaluation.Summary.xpass -gt 0) { return 'XPASS' } else { return 'UNOBSERVED' } }
        default { return 'FAIL' }
    }
}

function Add-IfsTestScorecardFooter {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$Lines,
        [Parameter(Mandatory = $true)][hashtable]$Evaluation
    )

    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $exitLabel = Get-IfsTestExitLabel -Evaluation $Evaluation
    $elapsedSec = [string]::Format($inv, '{0:F2}s', ([double]$Evaluation.DurationMs / 1000.0))
    $groupFailedCount = @(if ($Evaluation.ContainsKey('GroupLevelFailedGroups') -and $null -ne $Evaluation.GroupLevelFailedGroups) { $Evaluation.GroupLevelFailedGroups }).Count
    $footerParts = [System.Collections.Generic.List[string]]::new()
    $footerParts.Add("Result: $exitLabel (exit $($Evaluation.ExitCode))")
    $footerParts.Add("Elapsed: $elapsedSec")
    if ($Evaluation.Summary.xpass_allowed -gt 0) { $footerParts.Add("XPassAllowed: $($Evaluation.Summary.xpass_allowed) (in Pass)") }
    if (@($Evaluation.UnobservedXfails).Count -gt 0) { $footerParts.Add("UnobservedXFails: $(@($Evaluation.UnobservedXfails).Count)") }
    if ($groupFailedCount -gt 0) { $footerParts.Add("GroupSetupFailed: $groupFailedCount") }
    if (@($Evaluation.MissingGroups).Count -gt 0) { $footerParts.Add("MissingGroups: $(@($Evaluation.MissingGroups).Count)") }
    if (@($Evaluation.CleanupWarnings).Count -gt 0) { $footerParts.Add("CleanupWarnings: $(@($Evaluation.CleanupWarnings).Count)") }
    $Lines.Add(($footerParts.ToArray() -join ' | '))
}

function Format-IfsTestFailureLine {
    param(
        [Parameter(Mandatory = $true)][hashtable]$TestRecord
    )

    $tags = [System.Collections.Generic.List[string]]::new()
    if ($TestRecord.Unmaskable) { $tags.Add('unmaskable') }
    if ($TestRecord.StatusMismatch) { $tags.Add("status mismatch; expected: $($TestRecord.ExpectedStatuses -join ', ')") }
    if ($TestRecord.ContainsKey('VariantMismatch') -and $TestRecord.VariantMismatch) { $tags.Add("variant mismatch; expected: $($TestRecord.ExpectedVariants -join ', ')") }
    $tagSuffix = if ($tags.Count -gt 0) { " ($($tags.ToArray() -join '; '))" } else { '' }
    $statusSuffix = if (@($TestRecord.FailureStatuses).Count -gt 0) { " [$($TestRecord.FailureStatuses -join ', ')]" } else { '' }
    return "  [FAIL] $($TestRecord.Id)$statusSuffix$tagSuffix"
}

function Add-IfsTestFailureSection {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$Lines,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][object[]]$SortedTests
    )

    $failTests = @($SortedTests | Where-Object { $_.Outcome -eq 'FAIL' })
    if ($failTests.Count -eq 0) {
        return
    }
    $Lines.Add('')
    $Lines.Add("Unexpected FAILURES ($($failTests.Count)):")
    foreach ($t in $failTests) {
        $Lines.Add((Format-IfsTestFailureLine -TestRecord $t))
        if (@($t.Diagnostics).Count -gt 0) { $Lines.Add("    $($t.Diagnostics[0])") }
    }
}

function Add-IfsTestXpassSection {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$Lines,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][object[]]$SortedTests
    )

    $xpassTests = @($SortedTests | Where-Object { $_.Outcome -eq 'XPASS' })
    if ($xpassTests.Count -eq 0) {
        return
    }
    $Lines.Add('')
    $Lines.Add("Unexpected PASSES / XPASS ($($xpassTests.Count)):")
    foreach ($t in $xpassTests) {
        $Lines.Add("  [XPASS] $($t.Id)")
        if (-not [string]::IsNullOrWhiteSpace($t.XfailReason)) { $Lines.Add("    Baseline reason: $($t.XfailReason)") }
    }
}

function Add-IfsTestListSection {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][AllowEmptyString()][System.Collections.Generic.List[string]]$Lines,
        [Parameter(Mandatory = $true)][string]$Title,
        [AllowNull()][AllowEmptyCollection()][string[]]$Items,
        [Parameter(Mandatory = $true)][string]$Prefix,
        [AllowEmptyString()][string]$Suffix = ''
    )

    $arr = @(if ($null -ne $Items) { $Items })
    if ($arr.Count -eq 0) {
        return
    }
    $Lines.Add('')
    $Lines.Add("${Title} ($($arr.Count)):")
    foreach ($item in $arr) {
        $Lines.Add("  ${Prefix} ${item}${Suffix}")
    }
}

function Format-IfsTestScorecardTable {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$Evaluation
    )

    $bar = '=' * 73
    $sep = '-------------------------+-------+-------+-------+-------+------+--------'
    $lines = [System.Collections.Generic.List[string]]::new()

    Add-IfsTestScorecardHeader -Lines $lines -Evaluation $Evaluation -Bar $bar -Sep $sep
    foreach ($gName in @($Evaluation.ByGroup.Keys)) {
        $lines.Add((Format-IfsTestScorecardRow -GroupLabel $gName -Counts $Evaluation.ByGroup[$gName]))
    }
    $lines.Add($sep)
    $lines.Add((Format-IfsTestScorecardRow -GroupLabel 'TOTAL' -Counts $Evaluation.Summary))
    $lines.Add($bar)
    Add-IfsTestScorecardFooter -Lines $lines -Evaluation $Evaluation

    $sortedTests = Sort-IfsTestRecordsById -Records $Evaluation.Tests
    Add-IfsTestFailureSection -Lines $lines -SortedTests $sortedTests
    Add-IfsTestXpassSection -Lines $lines -SortedTests $sortedTests
    Add-IfsTestListSection -Lines $lines -Title 'Incomplete Groups' -Items $Evaluation.IncompleteGroups -Prefix '[INCOMPLETE]' -Suffix ' (missing 40000006 IFSTEST_INFO_END_OF_GROUP)'
    Add-IfsTestListSection -Lines $lines -Title 'Missing Expected Groups' -Items $Evaluation.MissingGroups -Prefix '[MISSING]'
    Add-IfsTestListSection -Lines $lines -Title 'Malformed Records' -Items $Evaluation.MalformedBlocks -Prefix '[MALFORMED]'
    Add-IfsTestListSection -Lines $lines -Title 'Unobserved Baseline Entries' -Items $Evaluation.UnobservedXfails -Prefix '[UNOBSERVED]'

    return ($lines.ToArray() -join "`n")
}

# --- JSON scorecard builder and writer ---

function ConvertTo-IfsTestCountsJsonObject {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Counts
    )

    $pct = Get-IfsTestScorePercent -Counts $Counts
    $roundedPct = if ($null -ne $pct) { [math]::Round([double]$pct, 2, [System.MidpointRounding]::AwayFromZero) } else { $null }
    $obj = Get-IfsTestOrdinalDictionary
    $obj['total'] = [int]$Counts.total
    $obj['pass'] = [int]$Counts.pass
    $obj['xfail'] = [int]$Counts.xfail
    $obj['xpass'] = [int]$Counts.xpass
    $obj['xpass_allowed'] = [int]$Counts.xpass_allowed
    $obj['fail'] = [int]$Counts.fail
    $obj['score_pct'] = $roundedPct
    return $obj
}

function Build-IfsTestScorecardObject {
    [CmdletBinding()]
    [OutputType([System.Collections.Specialized.OrderedDictionary])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$Evaluation
    )

    $root = Get-IfsTestOrdinalDictionary
    $root['schema_version'] = 1
    $root['suite'] = 'hlk_ifstest'
    $root['mode'] = 'baseline'
    $root['root_path'] = $Evaluation.RootPath
    $root['baseline_path'] = $Evaluation.BaselinePath
    $root['target'] = $Evaluation.Target
    $root['target_arch'] = $Evaluation.Arch
    $root['xpass_policy'] = $Evaluation.XpassPolicy
    $root['failure_policy'] = $Evaluation.FailurePolicy
    $root['filtered_run'] = [bool]$Evaluation.IsFilteredRun
    $root['exit_code'] = [int]$Evaluation.ExitCode
    if ($Evaluation.ContainsKey('NativeExitCode') -and $null -ne $Evaluation.NativeExitCode -and [int]$Evaluation.NativeExitCode -ne 0) {
        $root['native_exit_code'] = [int]$Evaluation.NativeExitCode
    }
    $root['duration_ms'] = [int64]$Evaluation.DurationMs

    $osObj = Get-IfsTestOrdinalDictionary
    $osObj['version'] = $Evaluation.OsVersion
    $osObj['build'] = [uint32]$Evaluation.OsBuild
    $root['os'] = $osObj

    $groupSetupFailed = @(if ($Evaluation.ContainsKey('GroupLevelFailedGroups') -and $null -ne $Evaluation.GroupLevelFailedGroups) { $Evaluation.GroupLevelFailedGroups })
    $summaryObj = ConvertTo-IfsTestCountsJsonObject -Counts $Evaluation.Summary
    $summaryObj['unobserved_xfails'] = @($Evaluation.UnobservedXfails).Count
    $summaryObj['group_setup_failed_groups'] = $groupSetupFailed.Count
    $summaryObj['cleanup_warnings'] = @($Evaluation.CleanupWarnings).Count
    $summaryObj['incomplete_groups'] = @($Evaluation.IncompleteGroups).Count
    $summaryObj['missing_groups'] = @($Evaluation.MissingGroups).Count
    $summaryObj['malformed_blocks'] = @($Evaluation.MalformedBlocks).Count
    $root['summary'] = $summaryObj

    $groupsObj = Get-IfsTestOrdinalDictionary
    foreach ($gName in @($Evaluation.ByGroup.Keys)) {
        $groupsObj[$gName] = ConvertTo-IfsTestCountsJsonObject -Counts $Evaluation.ByGroup[$gName]
    }
    $root['groups'] = $groupsObj

    $root['unobserved_xfails'] = @($Evaluation.UnobservedXfails)
    $root['group_setup_failed_groups'] = $groupSetupFailed
    $root['incomplete_groups'] = @($Evaluation.IncompleteGroups)
    $root['missing_groups'] = @($Evaluation.MissingGroups)
    $root['malformed_blocks'] = @($Evaluation.MalformedBlocks)
    $root['cleanup_warnings'] = @($Evaluation.CleanupWarnings)

    $testsList = [System.Collections.Generic.List[object]]::new()
    foreach ($t in (Sort-IfsTestRecordsById -Records $Evaluation.Tests)) {
        $rec = Get-IfsTestOrdinalDictionary
        $rec['id'] = $t.Id
        $rec['group'] = $t.Group
        $rec['test'] = $t.TestName
        $rec['outcome'] = $t.Outcome
        $rec['blocks'] = [int]$t.Blocks
        $rec['failed_blocks'] = [int]$t.FailedBlocks
        $rec['statuses'] = @($t.Statuses)
        $rec['failure_variants'] = @(if ($t.ContainsKey('FailureVariants') -and $null -ne $t.FailureVariants) { $t.FailureVariants })
        $rec['unmaskable'] = [bool]$t.Unmaskable
        $rec['status_mismatch'] = [bool]$t.StatusMismatch
        $rec['variant_mismatch'] = [bool]($t.ContainsKey('VariantMismatch') -and $t.VariantMismatch)
        $rec['xfail_reason'] = $t.XfailReason
        $rec['expected_statuses'] = @($t.ExpectedStatuses)
        $rec['expected_variants'] = @(if ($t.ContainsKey('ExpectedVariants') -and $null -ne $t.ExpectedVariants) { $t.ExpectedVariants })
        $rec['diagnostics'] = @($t.Diagnostics)
        $testsList.Add($rec)
    }
    $root['tests'] = $testsList.ToArray()

    return $root
}

function Write-IfsTestJsonFile {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][System.Collections.IDictionary]$Payload
    )

    $fullPath = Resolve-IfsTestFullPath -Path $Path
    $parentDir = [System.IO.Path]::GetDirectoryName($fullPath)
    if (-not [string]::IsNullOrWhiteSpace($parentDir) -and -not [System.IO.Directory]::Exists($parentDir)) {
        [void][System.IO.Directory]::CreateDirectory($parentDir)
    }
    $json = (ConvertTo-Json -InputObject $Payload -Depth 10) -replace "`r`n", "`n"
    if (-not $json.EndsWith("`n")) {
        $json += "`n"
    }
    [System.IO.File]::WriteAllText($fullPath, $json, [System.Text.UTF8Encoding]::new($false))
}

function ConvertTo-IfsTestSkippedScorecardObject {
    [CmdletBinding()]
    [OutputType([System.Collections.Specialized.OrderedDictionary])]
    param(
        [Parameter(Mandatory = $true)][string]$BaselinePath,
        [Parameter(Mandatory = $true)][string]$Target,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][string]$RootPath,
        [Parameter(Mandatory = $true)][string]$SkipReason,
        [ValidateSet('fail', 'warn')][string]$XpassPolicy = 'fail',
        [ValidateSet('enforce', 'warn')][string]$FailurePolicy = 'enforce',
        [AllowEmptyString()][string]$OsVersion = '',
        [uint32]$OsBuild = 0
    )

    $root = Get-IfsTestOrdinalDictionary
    $root['schema_version'] = 1
    $root['suite'] = 'hlk_ifstest'
    $root['mode'] = 'skipped'
    $root['skip_reason'] = $SkipReason
    $root['root_path'] = $RootPath
    $root['baseline_path'] = $BaselinePath
    $root['target'] = $Target
    $root['target_arch'] = $Arch
    $root['xpass_policy'] = $XpassPolicy
    $root['failure_policy'] = $FailurePolicy
    $root['filtered_run'] = $false
    $root['exit_code'] = 0
    $root['duration_ms'] = [int64]0

    $osObj = Get-IfsTestOrdinalDictionary
    $osObj['version'] = $OsVersion
    $osObj['build'] = [uint32]$OsBuild
    $root['os'] = $osObj

    $summaryObj = ConvertTo-IfsTestCountsJsonObject -Counts (Get-IfsTestEmptyCounts)
    $summaryObj['unobserved_xfails'] = 0
    $summaryObj['group_setup_failed_groups'] = 0
    $summaryObj['cleanup_warnings'] = 0
    $summaryObj['incomplete_groups'] = 0
    $summaryObj['missing_groups'] = 0
    $summaryObj['malformed_blocks'] = 0
    $root['summary'] = $summaryObj

    $root['groups'] = Get-IfsTestOrdinalDictionary
    $root['unobserved_xfails'] = @()
    $root['group_setup_failed_groups'] = @()
    $root['incomplete_groups'] = @()
    $root['missing_groups'] = @()
    $root['malformed_blocks'] = @()
    $root['cleanup_warnings'] = @()
    $root['tests'] = @()
    return $root
}

function Write-IfsTestScorecardJson {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][hashtable]$Evaluation
    )

    $obj = Build-IfsTestScorecardObject -Evaluation $Evaluation
    Write-IfsTestJsonFile -Path $Path -Payload $obj
}

function Write-IfsTestSkippedScorecardJson {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$BaselinePath,
        [Parameter(Mandatory = $true)][string]$Target,
        [Parameter(Mandatory = $true)][string]$Arch,
        [Parameter(Mandatory = $true)][string]$RootPath,
        [Parameter(Mandatory = $true)][string]$SkipReason,
        [ValidateSet('fail', 'warn')][string]$XpassPolicy = 'fail',
        [ValidateSet('enforce', 'warn')][string]$FailurePolicy = 'enforce',
        [AllowEmptyString()][string]$OsVersion = '',
        [uint32]$OsBuild = 0
    )

    $buildArgs = @{
        BaselinePath  = $BaselinePath
        Target        = $Target
        Arch          = $Arch
        RootPath      = $RootPath
        SkipReason    = $SkipReason
        XpassPolicy   = $XpassPolicy
        FailurePolicy = $FailurePolicy
        OsVersion     = $OsVersion
        OsBuild       = $OsBuild
    }
    $obj = ConvertTo-IfsTestSkippedScorecardObject @buildArgs
    Write-IfsTestJsonFile -Path $Path -Payload $obj
}

function Format-IfsTestStderrSummary {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [AllowEmptyCollection()][object[]]$StderrRecords = @(),
        [int]$MaxPreviewLines = 5,
        [int]$MaxLineChars = 200
    )

    $nonEmpty = @($StderrRecords | ForEach-Object {
        if ($_ -is [System.Management.Automation.ErrorRecord]) {
            [string]$_.Exception.Message
        } else {
            [string]$_
        }
    } | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    $preview = @($nonEmpty | Select-Object -First $MaxPreviewLines | ForEach-Object {
        $trimmed = $_.Trim()
        if ($trimmed.Length -gt $MaxLineChars) {
            $trimmed.Substring(0, $MaxLineChars) + '...'
        } else {
            $trimmed
        }
    })
    $msg = "IFSTest printed error ($($StderrRecords.Count) stderr line(s))"
    if ($preview.Count -gt 0) {
        $msg += ": $($preview -join ' | ')"
    }
    return $msg
}

function Resolve-IfsTestRunnerOutcome {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [int]$EvalExitCode,
        [AllowEmptyString()][string]$EvalErrorSummary = '',
        [AllowEmptyCollection()][object[]]$StderrRecords = @(),
        [int]$NativeExitCode = 0
    )

    $errors = [System.Collections.Generic.List[string]]::new()
    if ($EvalExitCode -ne 0 -and -not [string]::IsNullOrWhiteSpace($EvalErrorSummary)) {
        $errors.Add($EvalErrorSummary)
    }
    if ($StderrRecords.Count -gt 0) {
        $errors.Add((Format-IfsTestStderrSummary -StderrRecords $StderrRecords))
    }
    if ($NativeExitCode -ne 0) {
        $errors.Add("Non-zero exit-code: $NativeExitCode")
    }
    $finalExit = $EvalExitCode
    if ($StderrRecords.Count -gt 0) {
        $finalExit = 1
    } elseif ($NativeExitCode -ne 0) {
        $finalExit = $NativeExitCode
    }
    return @{ ExitCode = $finalExit; Errors = $errors.ToArray() }
}

function Complete-IfsTestRun {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()][object[]]$AllOutput = @(),
        [int]$NativeExitCode = 0,
        [bool]$UseBaseline = $false,
        [AllowNull()][hashtable]$ResolvedBaseline = $null,
        [ValidateSet('fail', 'warn')][string]$XpassPolicy = 'fail',
        [ValidateSet('enforce', 'warn')][string]$FailurePolicy = 'enforce',
        [AllowEmptyString()][string]$RootPath = '',
        [AllowEmptyString()][string]$OsVersion = '',
        [uint32]$OsBuild = 0,
        [AllowEmptyString()][string]$Arch = '',
        [int64]$DurationMs = 0,
        [bool]$IsFilteredRun = $false,
        [bool]$AllowMissingGroupEnd = $false,
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedGroups = @(),
        [AllowNull()][AllowEmptyCollection()][string[]]$ExcludedTests = @(),
        [AllowEmptyString()][string]$JsonOut = ''
    )

    $stderr = @($AllOutput | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] })
    $stdoutLines = @($AllOutput | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] })
    $parsed = ConvertFrom-IfsTestOutput -OutputLines $stdoutLines

    if (-not $UseBaseline) {
        # Ad-hoc runs without -Baseline still fail closed on recorded test failures,
        # guarded C0000095 setup regressions, zero parsed tests, truncated groups,
        # and malformed records; pass -FailurePolicy warn to downgrade non-unmaskable
        # test failures to warnings.
        $evaluation = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsed -FailurePolicy $FailurePolicy -AllowMissingGroupEnd:$AllowMissingGroupEnd
    } else {
        $evalArgs = @{
            ParsedOutput         = $parsed
            ResolvedBaseline     = $ResolvedBaseline
            XpassPolicy          = $XpassPolicy
            FailurePolicy        = $FailurePolicy
            RootPath             = $RootPath
            OsVersion            = $OsVersion
            OsBuild              = $OsBuild
            Arch                 = $Arch
            DurationMs           = $DurationMs
            IsFilteredRun        = $IsFilteredRun
            AllowMissingGroupEnd = $AllowMissingGroupEnd
            ExcludedGroups       = $ExcludedGroups
            ExcludedTests        = $ExcludedTests
        }
        $evaluation = Invoke-IfsTestEvaluation @evalArgs
    }

    $outcomeArgs = @{
        EvalExitCode     = $evaluation.ExitCode
        EvalErrorSummary = $evaluation.ErrorSummary
        StderrRecords    = $stderr
        NativeExitCode   = $NativeExitCode
    }
    $outcome = Resolve-IfsTestRunnerOutcome @outcomeArgs
    # Propagate stderr or native exit failures into the evaluation before
    # formatting and writing JSON so callers and summaries never report PASS.
    $evaluation.ExitCode = $outcome.ExitCode
    if ($NativeExitCode -ne 0) {
        $evaluation.NativeExitCode = $NativeExitCode
    }

    $table = $null
    if ($UseBaseline) {
        $table = Format-IfsTestScorecardTable -Evaluation $evaluation
        if (-not [string]::IsNullOrWhiteSpace($JsonOut)) {
            Write-IfsTestScorecardJson -Path $JsonOut -Evaluation $evaluation
        }
    }
    return @{
        ExitCode   = $outcome.ExitCode
        Table      = $table
        Warnings   = @($evaluation.Warnings)
        Errors     = @($outcome.Errors)
        Evaluation = $evaluation
    }
}
