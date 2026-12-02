# Shared PowerShell 5.1+ / PowerShell 7 helpers for parsing HLK IFSTest output,
# resolving xfail baseline manifests, evaluating regressions/XPASSes, and
# emitting console and JSON scorecards.

Set-StrictMode -Version 2

$script:IfsTestAllowedTopLevelKeys = @('schema_version', 'description', 'targets')
$script:IfsTestAllowedTargetKeys = @('abstract', 'description', 'extends', 'extends_file', 'xfails', 'remove_xfails')
$script:IfsTestAllowedEntryKeys = @('reason', 'expected_statuses', 'os_min_build', 'os_max_build', 'arch', 'allow_xpass')
$script:IfsTestAllowedArches = @('x64', 'x86', 'arm64')
$script:IfsTestGuardedCreateProcTests = @('SetOwnerSecurityTest', 'DirectoryTraverseTest')

function New-OrdinalOrderedDictionary {
    return [System.Collections.Specialized.OrderedDictionary]::new([System.StringComparer]::Ordinal)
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
                'baseline' {
                    $baseline = if ($null -ne $val) { [string]$val } else { '' }
                }
                'baselinetarget' {
                    $baselineTarget = if ($null -ne $val) { [string]$val } else { '' }
                }
                'arch' {
                    $arch = if ($null -ne $val) { [string]$val } else { '' }
                }
                'jsonout' {
                    $jsonOut = if ($null -ne $val) { [string]$val } else { '' }
                }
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
                        foreach ($a in @($val)) {
                            $explicitIfsArgs.Add([string]$a)
                        }
                    }
                }
            }
            continue
        }

        if ($null -ne $tok) {
            foreach ($a in @($tok)) {
                $passthroughArgs.Add([string]$a)
            }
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

function Get-IfsTestInvocationMeta {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()][string[]]$IfsTestArgs = @()
    )

    $argsArr = if ($null -eq $IfsTestArgs) { @() } else { @($IfsTestArgs) }
    $valueSwitches = @('-t', '-g', '+t', '+g', '/d', '/r', '/u', '/f', '/n', '/p')
    $isFilteredRun = $false
    foreach ($tok in $argsArr) {
        if ($tok -eq '+t' -or $tok -eq '+g') {
            $isFilteredRun = $true
            break
        }
    }

    $rootPath = ''
    for ($i = $argsArr.Count - 1; $i -ge 0; $i--) {
        $arg = [string]$argsArr[$i]
        if ([string]::IsNullOrWhiteSpace($arg) -or $arg.StartsWith('-') -or $arg.StartsWith('/') -or $arg.StartsWith('+')) {
            continue
        }
        if ($i -gt 0 -and ($valueSwitches -contains [string]$argsArr[$i - 1])) {
            continue
        }
        $rootPath = $arg
        break
    }

    return @{
        RootPath      = $rootPath
        IsFilteredRun = $isFilteredRun
    }
}

function ConvertTo-IfsTestNormalizedArch {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [AllowEmptyString()]
        [string]$Arch = ''
    )

    $candidate = $Arch
    if ([string]::IsNullOrWhiteSpace($candidate)) {
        $candidate = if ($env:PROCESSOR_ARCHITECTURE) { $env:PROCESSOR_ARCHITECTURE } else { '' }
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
        $dict = New-OrdinalOrderedDictionary
        foreach ($prop in $Value.PSObject.Properties) {
            $dict[$prop.Name] = ConvertFrom-IfsTestJsonValue -Value $prop.Value
        }
        return $dict
    }
    if ($Value -is [System.Collections.IDictionary]) {
        $dict = New-OrdinalOrderedDictionary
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
    [CmdletBinding()]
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

# --- Unmaskable CreateProcessWithLogonW (C0000095) detector ---

function Find-IfsTestCreateProcFailure {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()]
        [AllowEmptyCollection()]
        $OutputLines
    )

    $guardedTests = $script:IfsTestGuardedCreateProcTests
    $guarded = New-OrdinalOrderedDictionary
    $other = New-OrdinalOrderedDictionary
    $currentTest = $null

    foreach ($item in $OutputLines) {
        if ($item -isnot [string]) {
            continue
        }
        $subLines = if ($item.IndexOf("`n") -ge 0) { $item -split "`r?`n" } else { @($item) }
        foreach ($line in $subLines) {
            if ([string]::IsNullOrWhiteSpace($line)) {
                $currentTest = $null
                continue
            }
            if ($line -match '^\s*(-{10,}|\+{3})') {
                $currentTest = $null
                continue
            }
            if (($null -eq $currentTest -and $line -match '^\s*\d*Test\s*:(.*)$') -or
                ($line -match '^\d*Test\s*:(.*)$')) {
                $candidateTest = $Matches[1].Trim()
                $currentTest = if ($candidateTest -match '^(\S+)') { $Matches[1] } else { $null }
                continue
            }
            if ($line -match 'IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE' -or
                $line -match '^\s*Status\s*:\s*C0000095\b') {
                $testName = if ($null -ne $currentTest) { $currentTest } else { '<unknown>' }
                $entry = "${testName}: $($line.Trim())"
                $bucket = if ($null -eq $currentTest -or ($guardedTests -contains $testName)) { $guarded } else { $other }
                if (-not $bucket.Contains($testName)) {
                    $bucket[$testName] = $entry
                }
            }
        }
    }

    return @{
        Guarded = @($guarded.Values)
        Other   = @($other.Values)
    }
}

# --- HLK IFSTest verbose output parser ---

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
    if ($FieldMap.ContainsKey('SystemText') -and -not [string]::IsNullOrWhiteSpace($FieldMap['SystemText'])) {
        $parts.Add("SystemText=$($FieldMap['SystemText'])")
    }
    if ($FieldMap.ContainsKey('WSystemText') -and -not [string]::IsNullOrWhiteSpace($FieldMap['WSystemText'])) {
        $parts.Add("WSystemText=$($FieldMap['WSystemText'])")
    }
    if ($FieldMap.ContainsKey('Description') -and -not [string]::IsNullOrWhiteSpace($FieldMap['Description'])) {
        $parts.Add($FieldMap['Description'])
    }
    return ($parts.ToArray() -join ' | ')
}

function Invoke-IfsTestRecordFlush {
    param(
        [AllowNull()][hashtable]$Block,
        [Parameter(Mandatory = $true)][hashtable]$State
    )

    if ($null -eq $Block) {
        return
    }

    $fieldMap = @{}
    foreach ($pair in $Block.Fields) {
        $fieldMap[$pair[0]] = $pair[1]
    }

    $testName = $Block.TestName
    $group = if ($fieldMap.ContainsKey('Group')) { $fieldMap['Group'].Trim() } else { '' }
    $statusRaw = if ($fieldMap.ContainsKey('Status')) { $fieldMap['Status'].Trim() } else { '' }

    $statusCode = ''
    $statusName = ''
    $statusMalformed = $false
    if ($statusRaw -match '\A([0-9A-Fa-f]{8})\s*(?:\(([^)]*)\))?\z') {
        $statusCode = $Matches[1].ToUpperInvariant()
        $statusName = if ($Matches.ContainsKey(2) -and $null -ne $Matches[2]) { $Matches[2].Trim() } else { '' }
    } else {
        $statusCode = 'UNKNOWN'
        $statusName = $statusRaw
        $statusMalformed = $true
    }

    # Cleanup warning: empty Test name + Group IfsTestRtl + 4000000C
    if ($testName -eq '' -and $group -ceq 'IfsTestRtl' -and $statusCode -ceq '4000000C') {
        $warnObj = New-OrdinalOrderedDictionary
        $warnObj['group'] = $group
        $warnObj['status_code'] = $statusCode
        $warnObj['status_name'] = $statusName
        $warnObj['last_nt_status'] = if ($fieldMap.ContainsKey('LastNtStatus')) { $fieldMap['LastNtStatus'] } else { '' }
        $warnObj['expected_nt_status'] = if ($fieldMap.ContainsKey('ExpectedNtStatus')) { $fieldMap['ExpectedNtStatus'] } else { '' }
        $warnObj['description'] = if ($fieldMap.ContainsKey('Description')) { $fieldMap['Description'] } else { '' }
        $State.CleanupWarnings.Add($warnObj)
        return
    }

    # Group end trailer: ONLY when status is 40000006 (IFSTEST_INFO_END_OF_GROUP).
    # Never skip Test == Group generically because group-setup failures such as
    # FileInformation.FileInformation (C0000012) are real failures.
    if ($statusCode -ceq '40000006') {
        if (-not [string]::IsNullOrWhiteSpace($group)) {
            $State.CompletedGroups[$group] = $true
        } else {
            $State.MalformedBlocks.Add("End-of-group trailer 40000006 missing Group field (Test='$testName').")
        }
        return
    }

    $effectiveGroup = if (-not [string]::IsNullOrWhiteSpace($group)) { $group } else { '<unknown>' }
    $effectiveTest = if (-not [string]::IsNullOrWhiteSpace($testName)) { $testName } else { '<unknown>' }
    $testId = "${effectiveGroup}.${effectiveTest}"

    if ($statusMalformed) {
        $State.MalformedBlocks.Add("${testId}: malformed or missing Status field ('$statusRaw').")
    } elseif ($effectiveGroup -eq '<unknown>' -or $effectiveTest -eq '<unknown>') {
        $State.MalformedBlocks.Add("${testId}: record missing Group or Test name (Status=$statusRaw).")
    }

    if ($effectiveGroup -ne '<unknown>' -and -not $State.ActiveGroups.Contains($effectiveGroup)) {
        $State.ActiveGroups[$effectiveGroup] = $true
    }

    $isPassBlock = ($statusCode -ceq '00000000')
    $isGroupFailure = (-not $isPassBlock -and $effectiveTest -ceq $effectiveGroup -and $effectiveGroup -ne '<unknown>')
    if ($isGroupFailure) {
        $State.GroupLevelFailedGroups[$effectiveGroup] = $true
    }

    if (-not $State.TestsById.Contains($testId)) {
        $State.TestsById[$testId] = @{
            Id               = $testId
            Group            = $effectiveGroup
            TestName         = $effectiveTest
            BlockCount       = 0
            FailedBlockCount = 0
            Passed           = $true
            Statuses         = [System.Collections.Generic.List[string]]::new()
            FailureStatuses  = [System.Collections.Generic.List[string]]::new()
            Diagnostics      = [System.Collections.Generic.List[string]]::new()
        }
    }

    $rec = $State.TestsById[$testId]
    $rec.BlockCount++
    if (-not $rec.Statuses.Contains($statusCode)) {
        $rec.Statuses.Add($statusCode)
    }
    if (-not $isPassBlock) {
        $rec.FailedBlockCount++
        $rec.Passed = $false
        if (-not $rec.FailureStatuses.Contains($statusCode)) {
            $rec.FailureStatuses.Add($statusCode)
        }
        $rec.Diagnostics.Add((Format-IfsTestBlockDiagnostic -StatusRaw $statusRaw -FieldMap $fieldMap))
    }
}

function ConvertFrom-IfsTestOutput {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()]
        [AllowEmptyCollection()]
        $OutputLines
    )

    $parseState = @{
        TestsById              = New-OrdinalOrderedDictionary
        ActiveGroups           = New-OrdinalOrderedDictionary
        CompletedGroups        = New-OrdinalOrderedDictionary
        GroupLevelFailedGroups = New-OrdinalOrderedDictionary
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
            if ([string]::IsNullOrWhiteSpace($line)) {
                if ($null -ne $currentBlock) {
                    Invoke-IfsTestRecordFlush -Block $currentBlock -State $parseState
                    $currentBlock = $null
                }
                continue
            }
            if ($line -match '^\s*(-{10,}|\+{3})') {
                if ($null -ne $currentBlock) {
                    Invoke-IfsTestRecordFlush -Block $currentBlock -State $parseState
                    $currentBlock = $null
                }
                continue
            }
            if (($null -eq $currentBlock -and $line -match '^\s*\d*Test\s*:(.*)$') -or
                ($line -match '^\d*Test\s*:(.*)$')) {
                if ($null -ne $currentBlock) {
                    Invoke-IfsTestRecordFlush -Block $currentBlock -State $parseState
                }
                $currentBlock = @{
                    TestName = $Matches[1].Trim()
                    Fields   = [System.Collections.Generic.List[object]]::new()
                }
                continue
            }
            if ($null -ne $currentBlock) {
                if ($line -match '^([A-Za-z][A-Za-z0-9_]*)\s*:(.*)$') {
                    $currentBlock.Fields.Add(@($Matches[1], $Matches[2].Trim()))
                } elseif ($currentBlock.Fields.Count -gt 0) {
                    $lastIdx = $currentBlock.Fields.Count - 1
                    $trimmed = $line.Trim()
                    if ($trimmed.Length -gt 0) {
                        $prev = $currentBlock.Fields[$lastIdx][1]
                        if ($prev.Length -gt 0) {
                            $currentBlock.Fields[$lastIdx][1] = "$prev $trimmed"
                        } else {
                            $currentBlock.Fields[$lastIdx][1] = $trimmed
                        }
                    }
                }
            }
        }
    }
    if ($null -ne $currentBlock) {
        Invoke-IfsTestRecordFlush -Block $currentBlock -State $parseState
        $currentBlock = $null
    }

    # Freeze Lists on each test record into string[] for clean StrictMode access.
    foreach ($tid in @($parseState.TestsById.Keys)) {
        $r = $parseState.TestsById[$tid]
        $r.Statuses = $r.Statuses.ToArray()
        $r.FailureStatuses = $r.FailureStatuses.ToArray()
        $r.Diagnostics = $r.Diagnostics.ToArray()
    }

    $incompleteGroups = [System.Collections.Generic.List[string]]::new()
    foreach ($g in @($parseState.ActiveGroups.Keys)) {
        if (-not $parseState.CompletedGroups.Contains($g) -and -not $parseState.GroupLevelFailedGroups.Contains($g)) {
            $incompleteGroups.Add($g)
        }
    }

    $createProcFailures = Find-IfsTestCreateProcFailure -OutputLines $OutputLines

    return @{
        Tests              = @($parseState.TestsById.Values)
        TestsById          = $parseState.TestsById
        Groups             = @($parseState.ActiveGroups.Keys)
        IncompleteGroups   = $incompleteGroups.ToArray()
        CleanupWarnings    = $parseState.CleanupWarnings.ToArray()
        CreateProcFailures = $createProcFailures
        MalformedBlocks    = $parseState.MalformedBlocks.ToArray()
    }
}

# --- Baseline schema validation and target inheritance resolver ---

function Test-IfsTestId {
    param(
        [AllowEmptyString()][string]$TestId
    )

    if ([string]::IsNullOrEmpty($TestId)) {
        return $false
    }
    if ($TestId.IndexOf([char]0) -ge 0) {
        return $false
    }
    return ($TestId -cmatch '\A[A-Za-z0-9_]+\.[A-Za-z0-9_]+\z')
}

function Assert-StrictAllowedKeys {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$AllowedKeys,
        [Parameter(Mandatory = $true)][string]$Context
    )

    foreach ($k in @($Dict.Keys)) {
        $matched = $false
        foreach ($allowed in $AllowedKeys) {
            if ($k -ceq $allowed) {
                $matched = $true
                break
            }
        }
        if (-not $matched) {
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

    if (-not $RawEntry.Contains('reason')) {
        throw "Missing required field 'reason' in $ctx."
    }
    $reason = $RawEntry['reason']
    if (-not ($reason -is [string]) -or [string]::IsNullOrWhiteSpace($reason) -or $reason.IndexOf([char]0) -ge 0) {
        throw "Field 'reason' in $ctx must be a non-empty string without NUL characters."
    }

    $expectedStatuses = @()
    if ($RawEntry.Contains('expected_statuses')) {
        $rawStatuses = $RawEntry['expected_statuses']
        if (-not ($rawStatuses -is [System.Array]) -or $rawStatuses.Count -eq 0) {
            throw "Field 'expected_statuses' in $ctx must be a non-empty array of 8-digit uppercase hex status codes."
        }
        $seenStatuses = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
        $statusList = [System.Collections.Generic.List[string]]::new()
        foreach ($st in $rawStatuses) {
            if (-not ($st -is [string]) -or -not ($st -cmatch '\A[0-9A-F]{8}\z')) {
                throw "Invalid status '$st' in 'expected_statuses' of $ctx (expected 8 uppercase hex digits)."
            }
            if ($st -ceq '00000000' -or $st -ceq '40000006') {
                throw "Status '$st' is not permitted in 'expected_statuses' of $ctx."
            }
            if (-not $seenStatuses.Add($st)) {
                throw "Duplicate status '$st' in 'expected_statuses' of $ctx."
            }
            $statusList.Add($st)
        }
        $expectedStatuses = $statusList.ToArray()
    }

    $osMinBuild = $null
    if ($RawEntry.Contains('os_min_build')) {
        $osMinBuild = ConvertTo-StrictUInt32 -Value $RawEntry['os_min_build'] -FieldName 'os_min_build' -Context $ctx
    }
    $osMaxBuild = $null
    if ($RawEntry.Contains('os_max_build')) {
        $osMaxBuild = ConvertTo-StrictUInt32 -Value $RawEntry['os_max_build'] -FieldName 'os_max_build' -Context $ctx
    }
    if ($null -ne $osMinBuild -and $null -ne $osMaxBuild -and $osMinBuild -gt $osMaxBuild) {
        throw "Invalid build range in ${ctx}: os_min_build ($osMinBuild) > os_max_build ($osMaxBuild)."
    }

    $archList = @()
    if ($RawEntry.Contains('arch')) {
        $rawArch = $RawEntry['arch']
        if (-not ($rawArch -is [System.Array]) -or $rawArch.Count -eq 0) {
            throw "Field 'arch' in $ctx must be a non-empty array of arch strings."
        }
        $seenArch = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
        $parsedArch = [System.Collections.Generic.List[string]]::new()
        foreach ($a in $rawArch) {
            if (-not ($a -is [string])) {
                throw "Field 'arch' in $ctx must contain only strings."
            }
            $validArch = $false
            foreach ($allowed in $script:IfsTestAllowedArches) {
                if ($a -ceq $allowed) {
                    $validArch = $true
                    break
                }
            }
            if (-not $validArch) {
                throw "Invalid arch '$a' in $ctx (expected one of: x64, x86, arm64)."
            }
            if (-not $seenArch.Add($a)) {
                throw "Duplicate arch '$a' in $ctx."
            }
            $parsedArch.Add($a)
        }
        $archList = $parsedArch.ToArray()
    }

    $allowXpass = $false
    if ($RawEntry.Contains('allow_xpass')) {
        $rawAllow = $RawEntry['allow_xpass']
        if (-not ($rawAllow -is [bool])) {
            throw "Field 'allow_xpass' in $ctx must be a boolean."
        }
        $allowXpass = $rawAllow
    }

    return @{
        TestId           = $TestId
        Reason           = $reason
        ExpectedStatuses = $expectedStatuses
        OsMinBuild       = $osMinBuild
        OsMaxBuild       = $osMaxBuild
        Arch             = $archList
        AllowXpass       = $allowXpass
    }
}

function Read-IfsTestBaselineManifest {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $fullPath = Resolve-IfsTestFullPath -Path $Path
    if (-not [System.IO.File]::Exists($fullPath)) {
        throw "Baseline manifest file not found: $Path"
    }
    $rawBytes = [System.IO.File]::ReadAllBytes($fullPath)
    if ($rawBytes.Length -ge 3 -and $rawBytes[0] -eq 0xEF -and $rawBytes[1] -eq 0xBB -and $rawBytes[2] -eq 0xBF) {
        throw "Invalid JSON in '$Path': UTF-8 BOM is not permitted."
    }
    $utf8Strict = [System.Text.UTF8Encoding]::new($false, $true)
    $rawText = $utf8Strict.GetString($rawBytes)
    $root = ConvertFrom-IfsTestJson -Json $rawText

    if ($null -eq $root -or -not ($root -is [System.Collections.IDictionary])) {
        throw "Baseline manifest '$Path' root must be a JSON object."
    }
    Assert-StrictAllowedKeys -Dict $root -AllowedKeys $script:IfsTestAllowedTopLevelKeys -Context "manifest '$Path'"

    if (-not $root.Contains('schema_version')) {
        throw "Missing required field 'schema_version' in manifest '$Path'."
    }
    $schemaVer = $root['schema_version']
    if ($schemaVer -is [bool] -or -not ($schemaVer -is [int64] -or $schemaVer -is [int32]) -or [int64]$schemaVer -ne 1) {
        throw "Unsupported 'schema_version' in manifest '$Path' (expected integer 1)."
    }

    $description = ''
    if ($root.Contains('description')) {
        $rawDesc = $root['description']
        if (-not ($rawDesc -is [string]) -or $rawDesc.IndexOf([char]0) -ge 0) {
            throw "Field 'description' in manifest '$Path' must be a string without NUL characters."
        }
        $description = $rawDesc
    }

    if (-not $root.Contains('targets')) {
        throw "Missing required field 'targets' in manifest '$Path'."
    }
    $rawTargets = $root['targets']
    if ($null -eq $rawTargets -or -not ($rawTargets -is [System.Collections.IDictionary]) -or @($rawTargets.Keys).Count -eq 0) {
        throw "Field 'targets' in manifest '$Path' must be a non-empty JSON object."
    }

    $targets = New-OrdinalOrderedDictionary
    foreach ($tName in @($rawTargets.Keys)) {
        if ([string]::IsNullOrWhiteSpace($tName) -or $tName.IndexOf([char]0) -ge 0) {
            throw "Invalid target name '$tName' in manifest '$Path'."
        }
        $rawTarget = $rawTargets[$tName]
        if ($null -eq $rawTarget -or -not ($rawTarget -is [System.Collections.IDictionary])) {
            throw "Target '$tName' in manifest '$Path' must be a JSON object."
        }
        $tCtx = "target '$tName' in manifest '$Path'"
        Assert-StrictAllowedKeys -Dict $rawTarget -AllowedKeys $script:IfsTestAllowedTargetKeys -Context $tCtx

        $isAbstract = $false
        if ($rawTarget.Contains('abstract')) {
            if (-not ($rawTarget['abstract'] -is [bool])) {
                throw "Field 'abstract' in $tCtx must be a boolean."
            }
            $isAbstract = [bool]$rawTarget['abstract']
        }

        $tDesc = ''
        if ($rawTarget.Contains('description')) {
            if (-not ($rawTarget['description'] -is [string]) -or $rawTarget['description'].IndexOf([char]0) -ge 0) {
                throw "Field 'description' in $tCtx must be a string without NUL characters."
            }
            $tDesc = $rawTarget['description']
        }

        $extends = ''
        if ($rawTarget.Contains('extends')) {
            $e = $rawTarget['extends']
            if (-not ($e -is [string]) -or [string]::IsNullOrWhiteSpace($e) -or $e.IndexOf([char]0) -ge 0) {
                throw "Field 'extends' in $tCtx must be a non-empty string."
            }
            $extends = $e
        }

        $extendsFile = ''
        if ($rawTarget.Contains('extends_file')) {
            $ef = $rawTarget['extends_file']
            if (-not ($ef -is [string]) -or [string]::IsNullOrWhiteSpace($ef) -or $ef.IndexOf([char]0) -ge 0) {
                throw "Field 'extends_file' in $tCtx must be a non-empty string."
            }
            $extendsFile = $ef
        }

        $xfails = New-OrdinalOrderedDictionary
        if ($rawTarget.Contains('xfails')) {
            $rawXfails = $rawTarget['xfails']
            if ($null -eq $rawXfails -or -not ($rawXfails -is [System.Collections.IDictionary])) {
                throw "Field 'xfails' in $tCtx must be a JSON object."
            }
            foreach ($tid in @($rawXfails.Keys)) {
                $xfails[$tid] = Read-IfsTestXfailEntry -TargetName $tName -TestId $tid -RawEntry $rawXfails[$tid]
            }
        }

        $removeXfails = @()
        if ($rawTarget.Contains('remove_xfails')) {
            $rawRem = $rawTarget['remove_xfails']
            if (-not ($rawRem -is [System.Array])) {
                throw "Field 'remove_xfails' in $tCtx must be a JSON array."
            }
            $seenRem = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
            $remList = [System.Collections.Generic.List[string]]::new()
            foreach ($rid in $rawRem) {
                if (-not ($rid -is [string])) {
                    throw "Entries in 'remove_xfails' of $tCtx must be strings."
                }
                if (-not (Test-IfsTestId -TestId $rid)) {
                    throw "Invalid test ID '$rid' in 'remove_xfails' of $tCtx."
                }
                if (-not $seenRem.Add($rid)) {
                    throw "Duplicate test ID '$rid' in 'remove_xfails' of $tCtx."
                }
                $remList.Add($rid)
            }
            $removeXfails = $remList.ToArray()
        }

        if (-not [string]::IsNullOrEmpty($extendsFile) -and [string]::IsNullOrEmpty($extends)) {
            throw "Target '$tName' in manifest '$Path' specifies 'extends_file' without 'extends'."
        }
        if ($removeXfails.Count -gt 0 -and [string]::IsNullOrEmpty($extends)) {
            throw "Target '$tName' in manifest '$Path' specifies 'remove_xfails' without 'extends'."
        }
        foreach ($rid in $removeXfails) {
            if ($xfails.Contains($rid)) {
                throw "Test ID '$rid' cannot appear in both 'remove_xfails' and 'xfails' of target '$tName'."
            }
        }

        $targets[$tName] = @{
            Name         = $tName
            IsAbstract   = $isAbstract
            Description  = $tDesc
            Extends      = $extends
            ExtendsFile  = $extendsFile
            Xfails       = $xfails
            RemoveXfails = $removeXfails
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

function Resolve-IfsTestTargetEntriesRecursive {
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
        $resolved = New-OrdinalOrderedDictionary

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
            $parentEntries = Resolve-IfsTestTargetEntriesRecursive `
                -FilePath $parentFile `
                -TargetName $targetDef.Extends `
                -ManifestCache $ManifestCache `
                -VisitStack $VisitStack

            foreach ($k in @($parentEntries.Keys)) {
                $resolved[$k] = $parentEntries[$k]
            }
            foreach ($remId in $targetDef.RemoveXfails) {
                if (-not $resolved.Contains($remId)) {
                    throw "Target '$TargetName' remove_xfails entry '$remId' does not exist in resolved parent '$($targetDef.Extends)'."
                }
                $resolved.Remove($remId)
            }
        }

        foreach ($tid in @($targetDef.Xfails.Keys)) {
            $resolved[$tid] = $targetDef.Xfails[$tid]
        }

        return $resolved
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
    if (@($Entry.Arch).Count -gt 0) {
        $matched = $false
        foreach ($a in $Entry.Arch) {
            if ($a -ceq $Arch) {
                $matched = $true
                break
            }
        }
        if (-not $matched) {
            return $false
        }
    }
    return $true
}

function Resolve-IfsTestBaselineTarget {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [AllowEmptyString()]
        [string]$Target = '',
        [Parameter(Mandatory = $true)]
        [uint32]$OsBuild,
        [Parameter(Mandatory = $true)]
        [string]$Arch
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
    $allEntries = Resolve-IfsTestTargetEntriesRecursive `
        -FilePath $fullPath `
        -TargetName $selectedTarget `
        -ManifestCache $cache `
        -VisitStack $stack

    $activeEntries = New-OrdinalOrderedDictionary
    foreach ($tid in @($allEntries.Keys)) {
        $entry = $allEntries[$tid]
        if (Test-IfsTestEntryMatchesHost -Entry $entry -OsBuild $OsBuild -Arch $normalizedArch) {
            $activeEntries[$tid] = $entry
        }
    }

    return @{
        ManifestPath  = $Path
        FullPath      = $fullPath
        Target        = $selectedTarget
        OsBuild       = $OsBuild
        Arch          = $normalizedArch
        AllEntries    = $allEntries
        ActiveEntries = $activeEntries
    }
}

function Test-IfsTestBaselineManifest {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $fullPath = Resolve-IfsTestFullPath -Path $Path
    $manifest = Read-IfsTestBaselineManifest -Path $fullPath
    $cache = @{}
    $cache[(Get-IfsTestNormalizedFileKey -FilePath $fullPath)] = $manifest

    $concreteCount = 0
    foreach ($tName in @($manifest.Targets.Keys)) {
        $stack = [System.Collections.Generic.List[string]]::new()
        [void](Resolve-IfsTestTargetEntriesRecursive `
            -FilePath $fullPath `
            -TargetName $tName `
            -ManifestCache $cache `
            -VisitStack $stack)
        if (-not $manifest.Targets[$tName].IsAbstract) {
            $concreteCount++
        }
    }
    if ($concreteCount -eq 0) {
        throw "Baseline manifest '$Path' contains no non-abstract targets."
    }
    return @{
        Path          = $fullPath
        TargetCount   = @($manifest.Targets.Keys).Count
        ConcreteCount = $concreteCount
    }
}

# --- Evaluation engine ---

function New-IfsTestCountsObject {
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
        [switch]$IsFilteredRun
    )

    $effectiveBuild = if ($OsBuild -gt 0) { $OsBuild } else { [uint32]$ResolvedBaseline.OsBuild }
    $effectiveArch = if (-not [string]::IsNullOrWhiteSpace($Arch)) {
        ConvertTo-IfsTestNormalizedArch -Arch $Arch
    } else {
        $ResolvedBaseline.Arch
    }
    $activeEntries = $ResolvedBaseline.ActiveEntries
    $guardedNames = $script:IfsTestGuardedCreateProcTests

    $evaluatedTests = [System.Collections.Generic.List[object]]::new()
    $summary = New-IfsTestCountsObject
    $byGroup = New-OrdinalOrderedDictionary
    $unmaskableFailures = [System.Collections.Generic.List[string]]::new()
    $guardedSeen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $guardedLineByName = New-OrdinalOrderedDictionary
    if ($ParsedOutput.ContainsKey('CreateProcFailures') -and $null -ne $ParsedOutput.CreateProcFailures) {
        foreach ($gLine in @($ParsedOutput.CreateProcFailures.Guarded)) {
            $gName = if ($gLine -match '^([^:]+):') { $Matches[1].Trim() } else { '<unknown>' }
            if (-not $guardedLineByName.Contains($gName)) {
                $guardedLineByName[$gName] = $gLine
            }
        }
    }

    foreach ($rec in @($ParsedOutput.Tests)) {
        $testId = $rec.Id
        $group = $rec.Group
        $testName = $rec.TestName
        $activeEntry = if ($activeEntries.Contains($testId)) { $activeEntries[$testId] } else { $null }

        $isUnmaskable = $false
        $hasC0000095 = $false
        foreach ($st in @($rec.FailureStatuses)) {
            if ($st -ceq 'C0000095') {
                $hasC0000095 = $true
                break
            }
        }
        $hasGuardedCreateProcHit = $guardedLineByName.Contains($testName)
        if (($hasC0000095 -or $hasGuardedCreateProcHit) -and (($guardedNames -contains $testName) -or $testName -eq '<unknown>')) {
            $isUnmaskable = $true
            [void]$guardedSeen.Add($testName)
            $unmaskDetail = if ($hasGuardedCreateProcHit) { $guardedLineByName[$testName] } else { "${testId}: C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)" }
            $unmaskableFailures.Add($unmaskDetail)
        }

        $statusMismatch = $false
        $outcome = 'FAIL'
        if ($isUnmaskable) {
            $outcome = 'FAIL'
        } elseif ($rec.Passed) {
            if ($null -eq $activeEntry) {
                $outcome = 'PASS'
            } elseif ($activeEntry.AllowXpass) {
                $outcome = 'XPASS_ALLOWED'
            } else {
                $outcome = 'XPASS'
            }
        } else {
            if ($null -eq $activeEntry) {
                $outcome = 'FAIL'
            } else {
                $expected = @($activeEntry.ExpectedStatuses)
                if ($expected.Count -gt 0) {
                    foreach ($obsSt in @($rec.FailureStatuses)) {
                        $matched = $false
                        foreach ($expSt in $expected) {
                            if ($obsSt -ceq $expSt) {
                                $matched = $true
                                break
                            }
                        }
                        if (-not $matched) {
                            $statusMismatch = $true
                            break
                        }
                    }
                }
                if ($statusMismatch) {
                    $outcome = 'FAIL'
                } else {
                    $outcome = 'XFAIL'
                }
            }
        }

        if (-not $byGroup.Contains($group)) {
            $byGroup[$group] = New-IfsTestCountsObject
        }
        Add-IfsTestOutcomeToCounts -Counts $summary -Outcome $outcome
        Add-IfsTestOutcomeToCounts -Counts $byGroup[$group] -Outcome $outcome

        $evaluatedTests.Add(@{
            Id               = $testId
            Group            = $group
            TestName         = $testName
            Outcome          = $outcome
            Blocks           = [int]$rec.BlockCount
            FailedBlocks     = [int]$rec.FailedBlockCount
            Statuses         = @($rec.Statuses)
            FailureStatuses  = @($rec.FailureStatuses)
            Unmaskable       = $isUnmaskable
            StatusMismatch   = $statusMismatch
            XfailReason      = if ($null -ne $activeEntry) { $activeEntry.Reason } else { '' }
            ExpectedStatuses = if ($null -ne $activeEntry) { @($activeEntry.ExpectedStatuses) } else { @() }
            Diagnostics      = @($rec.Diagnostics)
        })
    }

    # Catch orphaned/unparseable guarded CreateProcessWithLogonW (C0000095) lines
    # (for example, outside any valid Test block -> '<unknown>').
    if ($ParsedOutput.ContainsKey('CreateProcFailures') -and $null -ne $ParsedOutput.CreateProcFailures) {
        foreach ($gLine in @($ParsedOutput.CreateProcFailures.Guarded)) {
            $gName = if ($gLine -match '^([^:]+):') { $Matches[1].Trim() } else { '<unknown>' }
            if (-not $guardedSeen.Contains($gName)) {
                [void]$guardedSeen.Add($gName)
                $unmaskableFailures.Add($gLine)
                $synthGroup = '<unknown>'
                $synthId = "${synthGroup}.${gName}"
                if (-not $byGroup.Contains($synthGroup)) {
                    $byGroup[$synthGroup] = New-IfsTestCountsObject
                }
                Add-IfsTestOutcomeToCounts -Counts $summary -Outcome 'FAIL'
                Add-IfsTestOutcomeToCounts -Counts $byGroup[$synthGroup] -Outcome 'FAIL'
                $evaluatedTests.Add(@{
                    Id               = $synthId
                    Group            = $synthGroup
                    TestName         = $gName
                    Outcome          = 'FAIL'
                    Blocks           = 1
                    FailedBlocks     = 1
                    Statuses         = @('C0000095')
                    FailureStatuses  = @('C0000095')
                    Unmaskable       = $true
                    StatusMismatch   = $false
                    XfailReason      = ''
                    ExpectedStatuses = @()
                    Diagnostics      = @($gLine)
                })
            }
        }
    }

    # Unobserved active baseline entries (sorted lexicographically).
    $unobserved = [System.Collections.Generic.List[string]]::new()
    $sortedActiveKeys = Sort-IfsTestStringsOrdinal -Values @($activeEntries.Keys)
    foreach ($tid in $sortedActiveKeys) {
        if (-not $ParsedOutput.TestsById.Contains($tid)) {
            $unobserved.Add($tid)
        }
    }

    $incompleteGroups = @($ParsedOutput.IncompleteGroups)
    $malformedBlocks = @($ParsedOutput.MalformedBlocks)
    $cleanupWarnings = @($ParsedOutput.CleanupWarnings)
    $warnings = [System.Collections.Generic.List[string]]::new()
    $exitCode = 0
    $errorSummary = ''

    # Exit code precedence:
    #   1. Unmaskable C0000095 failure -> exit 1 (even under FailurePolicy=warn)
    #   2. Zero tests / truncated group / malformed block -> exit 2 (even under FailurePolicy=warn)
    #   3. Unexpected FAIL / status mismatch -> exit 1 (or 0 + warning under FailurePolicy=warn)
    #   4. Disallowed XPASS or unfiltered unobserved active baseline entries under xpass_policy=fail
    #      -> exit 3 (or 0 + warning under FailurePolicy=warn)
    #   5. Otherwise -> exit 0
    $unobservedGated = (-not $IsFilteredRun -and $unobserved.Count -gt 0)
    $warnedOnUnobserved = $false
    if ($unmaskableFailures.Count -gt 0) {
        $exitCode = 1
        $errorSummary = "IFSTest CreateProcessWithLogonW regression detected ($($unmaskableFailures.ToArray() -join '; '))."
    } elseif ($summary.total -eq 0) {
        $exitCode = 2
        $errorSummary = 'IFSTest produced zero parsed test results.'
    } elseif ($incompleteGroups.Count -gt 0 -or $malformedBlocks.Count -gt 0) {
        $exitCode = 2
        $parts = [System.Collections.Generic.List[string]]::new()
        if ($incompleteGroups.Count -gt 0) {
            $parts.Add("truncated group(s) missing IFSTEST_INFO_END_OF_GROUP: $($incompleteGroups -join ', ')")
        }
        if ($malformedBlocks.Count -gt 0) {
            $parts.Add("malformed record(s): $($malformedBlocks -join '; ')")
        }
        $errorSummary = "IFSTest output incomplete or malformed ($($parts.ToArray() -join '; '))."
    } elseif ($summary.fail -gt 0) {
        if ($FailurePolicy -eq 'warn') {
            $exitCode = 0
            $warnings.Add("IFSTest reported $($summary.fail) unexpected failure(s) under FailurePolicy=warn (not failing run).")
        } else {
            $exitCode = 1
            $errorSummary = "IFSTest reported $($summary.fail) unexpected failure(s)."
        }
    } elseif ($XpassPolicy -eq 'fail' -and ($summary.xpass -gt 0 -or $unobservedGated)) {
        $staleParts = [System.Collections.Generic.List[string]]::new()
        if ($summary.xpass -gt 0) {
            $staleParts.Add("$($summary.xpass) unexpected pass(es) (XPASS)")
        }
        if ($unobservedGated) {
            $staleParts.Add("$($unobserved.Count) unobserved active baseline entry/entries ($($unobserved.ToArray() -join ', '))")
            $warnedOnUnobserved = $true
        }
        $staleDesc = $staleParts.ToArray() -join ' and '
        if ($FailurePolicy -eq 'warn') {
            $exitCode = 0
            $warnings.Add("IFSTest reported $staleDesc under FailurePolicy=warn (not failing run).")
        } else {
            $exitCode = 3
            $errorSummary = "IFSTest reported $staleDesc; update baseline manifest or check for skipped test groups."
        }
    }

    if ($unobserved.Count -gt 0 -and -not $warnedOnUnobserved) {
        $warnings.Add("IFSTest baseline has $($unobserved.Count) active entry/entries not observed in output: $($unobserved.ToArray() -join ', ').")
    }
    if ($cleanupWarnings.Count -gt 0) {
        $warnings.Add("IFSTest emitted $($cleanupWarnings.Count) IfsTestRtl cleanup warning(s) (4000000C).")
    }

    return @{
        Target             = $ResolvedBaseline.Target
        BaselinePath       = $ResolvedBaseline.ManifestPath
        RootPath           = $RootPath
        OsVersion          = $OsVersion
        OsBuild            = $effectiveBuild
        Arch               = $effectiveArch
        XpassPolicy        = $XpassPolicy
        FailurePolicy      = $FailurePolicy
        IsFilteredRun      = [bool]$IsFilteredRun
        DurationMs         = $DurationMs
        ExitCode           = $exitCode
        ErrorSummary       = $errorSummary
        Warnings           = $warnings.ToArray()
        Summary            = $summary
        ByGroup            = $byGroup
        Tests              = $evaluatedTests.ToArray()
        UnobservedXfails   = $unobserved.ToArray()
        IncompleteGroups   = $incompleteGroups
        MalformedBlocks    = $malformedBlocks
        CleanupWarnings    = $cleanupWarnings
        UnmaskableFailures = $unmaskableFailures.ToArray()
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
    $scoreCell = if ($null -eq $pct) {
        '    N/A'
    } else {
        [string]::Format($inv, '{0,6:F1}%', $pct)
    }
    return [string]::Format(
        $inv,
        '{0,-24} | {1,5} | {2,5} | {3,5} | {4,5} | {5,4} | {6}',
        $label,
        $Counts.total,
        $passCol,
        $Counts.xfail,
        $Counts.xpass,
        $Counts.fail,
        $scoreCell
    )
}

function Format-IfsTestScorecardTable {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)][hashtable]$Evaluation
    )

    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $bar = '=' * 73
    $sep = '-------------------------+-------+-------+-------+-------+------+--------'
    $lines = [System.Collections.Generic.List[string]]::new()

    $lines.Add('')
    $lines.Add($bar)
    $header = "HLK IFSTest Scorecard [target: $($Evaluation.Target) | arch: $($Evaluation.Arch)]"
    $lines.Add($header)
    $metaParts = [System.Collections.Generic.List[string]]::new()
    if (-not [string]::IsNullOrWhiteSpace($Evaluation.RootPath)) {
        $metaParts.Add("Root: $($Evaluation.RootPath)")
    }
    if ($Evaluation.OsBuild -gt 0) {
        $metaParts.Add("OS build $($Evaluation.OsBuild)")
    }
    if ($Evaluation.FailurePolicy -eq 'warn') {
        $metaParts.Add('Policy: warn')
    }
    if ($metaParts.Count -gt 0) {
        $lines.Add(($metaParts.ToArray() -join ' | '))
    }
    $lines.Add($bar)
    $lines.Add('Group                    | Total |  Pass | XFail | XPass | Fail |   Score')
    $lines.Add($sep)

    foreach ($gName in @($Evaluation.ByGroup.Keys)) {
        $lines.Add((Format-IfsTestScorecardRow -GroupLabel $gName -Counts $Evaluation.ByGroup[$gName]))
    }

    $lines.Add($sep)
    $lines.Add((Format-IfsTestScorecardRow -GroupLabel 'TOTAL' -Counts $Evaluation.Summary))
    $lines.Add($bar)

    $exitLabel = switch ($Evaluation.ExitCode) {
        0 { 'PASS' }
        1 { 'FAIL' }
        2 { 'ERROR' }
        3 { if ($Evaluation.Summary.xpass -gt 0) { 'XPASS' } else { 'UNOBSERVED' } }
        default { 'UNKNOWN' }
    }
    $elapsedSec = [string]::Format($inv, '{0:F2}s', ([double]$Evaluation.DurationMs / 1000.0))
    $footerParts = [System.Collections.Generic.List[string]]::new()
    $footerParts.Add("Result: $exitLabel (exit $($Evaluation.ExitCode))")
    $footerParts.Add("Elapsed: $elapsedSec")
    if ($Evaluation.Summary.xpass_allowed -gt 0) {
        $footerParts.Add("XPassAllowed: $($Evaluation.Summary.xpass_allowed) (in Pass)")
    }
    if (@($Evaluation.UnobservedXfails).Count -gt 0) {
        $footerParts.Add("UnobservedXFails: $(@($Evaluation.UnobservedXfails).Count)")
    }
    if (@($Evaluation.CleanupWarnings).Count -gt 0) {
        $footerParts.Add("CleanupWarnings: $(@($Evaluation.CleanupWarnings).Count)")
    }
    $lines.Add(($footerParts.ToArray() -join ' | '))

    $sortedTests = Sort-IfsTestRecordsById -Records $Evaluation.Tests

    $failTests = @($sortedTests | Where-Object { $_.Outcome -eq 'FAIL' })
    if ($failTests.Count -gt 0) {
        $lines.Add('')
        $lines.Add("Unexpected FAILURES ($($failTests.Count)):")
        foreach ($t in $failTests) {
            $tags = [System.Collections.Generic.List[string]]::new()
            if ($t.Unmaskable) { $tags.Add('unmaskable') }
            if ($t.StatusMismatch) {
                $tags.Add("status mismatch; expected: $($t.ExpectedStatuses -join ', ')")
            }
            $tagSuffix = if ($tags.Count -gt 0) { " ($($tags.ToArray() -join '; '))" } else { '' }
            $statusSuffix = if (@($t.FailureStatuses).Count -gt 0) { " [$($t.FailureStatuses -join ', ')]" } else { '' }
            $lines.Add("  [FAIL] $($t.Id)$statusSuffix$tagSuffix")
            if (@($t.Diagnostics).Count -gt 0) {
                $lines.Add("    $($t.Diagnostics[0])")
            }
        }
    }

    $xpassTests = @($sortedTests | Where-Object { $_.Outcome -eq 'XPASS' })
    if ($xpassTests.Count -gt 0) {
        $lines.Add('')
        $lines.Add("Unexpected PASSES / XPASS ($($xpassTests.Count)):")
        foreach ($t in $xpassTests) {
            $lines.Add("  [XPASS] $($t.Id)")
            if (-not [string]::IsNullOrWhiteSpace($t.XfailReason)) {
                $lines.Add("    Baseline reason: $($t.XfailReason)")
            }
        }
    }

    if (@($Evaluation.IncompleteGroups).Count -gt 0) {
        $lines.Add('')
        $lines.Add("Incomplete Groups ($(@($Evaluation.IncompleteGroups).Count)):")
        foreach ($ig in @($Evaluation.IncompleteGroups)) {
            $lines.Add("  [INCOMPLETE] $ig (missing 40000006 IFSTEST_INFO_END_OF_GROUP)")
        }
    }

    if (@($Evaluation.MalformedBlocks).Count -gt 0) {
        $lines.Add('')
        $lines.Add("Malformed Records ($(@($Evaluation.MalformedBlocks).Count)):")
        foreach ($mb in @($Evaluation.MalformedBlocks)) {
            $lines.Add("  [MALFORMED] $mb")
        }
    }

    if (@($Evaluation.UnobservedXfails).Count -gt 0) {
        $lines.Add('')
        $lines.Add("Unobserved Baseline Entries ($(@($Evaluation.UnobservedXfails).Count)):")
        foreach ($u in @($Evaluation.UnobservedXfails)) {
            $lines.Add("  [UNOBSERVED] $u")
        }
    }

    return ($lines.ToArray() -join "`n")
}

# --- JSON scorecard builder and writer ---

function ConvertTo-IfsTestCountsJsonObject {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Counts
    )

    $pct = Get-IfsTestScorePercent -Counts $Counts
    $roundedPct = if ($null -ne $pct) { [math]::Round([double]$pct, 2, [System.MidpointRounding]::AwayFromZero) } else { $null }
    $obj = New-OrdinalOrderedDictionary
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

    $root = New-OrdinalOrderedDictionary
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
    $root['duration_ms'] = [int64]$Evaluation.DurationMs

    $osObj = New-OrdinalOrderedDictionary
    $osObj['version'] = $Evaluation.OsVersion
    $osObj['build'] = [uint32]$Evaluation.OsBuild
    $root['os'] = $osObj

    $summaryObj = ConvertTo-IfsTestCountsJsonObject -Counts $Evaluation.Summary
    $summaryObj['unobserved_xfails'] = @($Evaluation.UnobservedXfails).Count
    $summaryObj['cleanup_warnings'] = @($Evaluation.CleanupWarnings).Count
    $summaryObj['incomplete_groups'] = @($Evaluation.IncompleteGroups).Count
    $summaryObj['malformed_blocks'] = @($Evaluation.MalformedBlocks).Count
    $root['summary'] = $summaryObj

    $groupsObj = New-OrdinalOrderedDictionary
    foreach ($gName in @($Evaluation.ByGroup.Keys)) {
        $groupsObj[$gName] = ConvertTo-IfsTestCountsJsonObject -Counts $Evaluation.ByGroup[$gName]
    }
    $root['groups'] = $groupsObj

    $root['unobserved_xfails'] = @($Evaluation.UnobservedXfails)
    $root['incomplete_groups'] = @($Evaluation.IncompleteGroups)
    $root['malformed_blocks'] = @($Evaluation.MalformedBlocks)
    $root['cleanup_warnings'] = @($Evaluation.CleanupWarnings)

    $testsList = [System.Collections.Generic.List[object]]::new()
    $sortedTests = Sort-IfsTestRecordsById -Records $Evaluation.Tests
    foreach ($t in $sortedTests) {
        $rec = New-OrdinalOrderedDictionary
        $rec['id'] = $t.Id
        $rec['group'] = $t.Group
        $rec['test'] = $t.TestName
        $rec['outcome'] = $t.Outcome
        $rec['blocks'] = [int]$t.Blocks
        $rec['failed_blocks'] = [int]$t.FailedBlocks
        $rec['statuses'] = @($t.Statuses)
        $rec['unmaskable'] = [bool]$t.Unmaskable
        $rec['status_mismatch'] = [bool]$t.StatusMismatch
        $rec['xfail_reason'] = $t.XfailReason
        $rec['expected_statuses'] = @($t.ExpectedStatuses)
        $rec['diagnostics'] = @($t.Diagnostics)
        $testsList.Add($rec)
    }
    $root['tests'] = $testsList.ToArray()

    return $root
}

function Write-IfsTestScorecardJson {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][hashtable]$Evaluation
    )

    $fullPath = Resolve-IfsTestFullPath -Path $Path
    $parentDir = [System.IO.Path]::GetDirectoryName($fullPath)
    if (-not [string]::IsNullOrWhiteSpace($parentDir) -and -not [System.IO.Directory]::Exists($parentDir)) {
        [void][System.IO.Directory]::CreateDirectory($parentDir)
    }
    $obj = Build-IfsTestScorecardObject -Evaluation $Evaluation
    $json = (ConvertTo-Json -InputObject $obj -Depth 10) -replace "`r`n", "`n"
    if (-not $json.EndsWith("`n")) {
        $json += "`n"
    }
    $utf8NoBom = [System.Text.UTF8Encoding]::new($false)
    [System.IO.File]::WriteAllText($fullPath, $json, $utf8NoBom)
}
