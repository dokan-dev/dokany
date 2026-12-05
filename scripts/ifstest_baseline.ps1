# Shared PowerShell 5.1+ / PowerShell 7 helpers for parsing HLK IFSTest output,
# resolving xfail baseline manifests, evaluating regressions/XPASSes/group
# coverage, and emitting console and JSON scorecards.

Set-StrictMode -Version 2

$script:IfsTestAllowedTopLevelKeys = @('schema_version', 'description', 'targets')
$script:IfsTestAllowedTargetKeys = @('abstract', 'description', 'extends', 'extends_file', 'expected_groups', 'xfails', 'remove_xfails')
$script:IfsTestAllowedEntryKeys = @('reason', 'expected_statuses', 'os_min_build', 'os_max_build', 'arch', 'allow_xpass')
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

function Get-IfsTestInvocationMeta {
    [CmdletBinding()]
    [OutputType([hashtable])]
    param(
        [AllowNull()][AllowEmptyCollection()][string[]]$IfsTestArgs = @()
    )

    $argsArr = if ($null -eq $IfsTestArgs) { @() } else { @($IfsTestArgs) }
    $valueSwitches = @('-t', '-g', '+t', '+g', '/d', '/r', '/u', '/f', '/n', '/p')
    $isFilteredRun = $false
    $excludedGroups = [System.Collections.Generic.List[string]]::new()
    $excludedTests = [System.Collections.Generic.List[string]]::new()
    $seenGroups = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $seenTests = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    for ($i = 0; $i -lt $argsArr.Count; $i++) {
        $tok = [string]$argsArr[$i]
        if ($tok -eq '+t' -or $tok -eq '+g') {
            $isFilteredRun = $true
        } elseif ($tok -eq '-g' -and ($i + 1) -lt $argsArr.Count) {
            $val = [string]$argsArr[$i + 1]
            if (-not [string]::IsNullOrWhiteSpace($val) -and $seenGroups.Add($val)) {
                $excludedGroups.Add($val)
            }
            $i++
        } elseif ($tok -eq '-t' -and ($i + 1) -lt $argsArr.Count) {
            $val = [string]$argsArr[$i + 1]
            if (-not [string]::IsNullOrWhiteSpace($val) -and $seenTests.Add($val)) {
                $excludedTests.Add($val)
            }
            $i++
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
        RootPath       = $rootPath
        IsFilteredRun  = $isFilteredRun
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

    $statusCode = 'UNKNOWN'
    $statusName = $statusRaw
    $statusMalformed = $true
    if ($statusRaw -match '\A([0-9A-Fa-f]{8})\s*(?:\(([^)]*)\))?\z') {
        $statusCode = $Matches[1].ToUpperInvariant()
        $statusName = if ($Matches.ContainsKey(2) -and $null -ne $Matches[2]) { $Matches[2].Trim() } else { '' }
        $statusMalformed = $false
    }

    # Cleanup warning: empty Test name + Group IfsTestRtl + 4000000C
    if ($testName -eq '' -and $group -ceq 'IfsTestRtl' -and $statusCode -ceq '4000000C') {
        $warnObj = Get-IfsTestOrdinalDictionary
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
    $effectiveToken = if (-not [string]::IsNullOrWhiteSpace($Block.TestToken)) { $Block.TestToken } else { '<unknown>' }
    $testId = "${effectiveGroup}.${effectiveTest}"

    if ($statusMalformed) {
        $State.MalformedBlocks.Add("${testId}: malformed or missing Status field ('$statusRaw').")
    } elseif ($effectiveGroup -eq '<unknown>' -or $effectiveTest -eq '<unknown>') {
        $State.MalformedBlocks.Add("${testId}: record missing Group or Test name (Status=$statusRaw).")
    } elseif ($effectiveTest -cnotmatch '\A[A-Za-z0-9_]+\z') {
        $State.MalformedBlocks.Add("${testId}: malformed Test name '$effectiveTest' (Status=$statusRaw).")
    }

    if ($effectiveGroup -ne '<unknown>' -and -not $State.ActiveGroups.Contains($effectiveGroup)) {
        $State.ActiveGroups[$effectiveGroup] = $true
    }

    $isPassBlock = ($statusCode -ceq '00000000')
    if (-not $isPassBlock -and $effectiveTest -ceq $effectiveGroup -and $effectiveGroup -ne '<unknown>') {
        $State.GroupLevelFailedGroups[$effectiveGroup] = $true
    }

    if (-not $State.TestsById.Contains($testId)) {
        $State.TestsById[$testId] = @{
            Id               = $testId
            Group            = $effectiveGroup
            TestName         = $effectiveTest
            TestToken        = $effectiveToken
            BlockCount       = 0
            FailedBlockCount = 0
            Passed           = $true
            HasCreateProcHit = $false
            CreateProcLine   = ''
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
    if ($Block.HasCreateProcHit -or $statusCode -ceq 'C0000095') {
        $rec.HasCreateProcHit = $true
        if ([string]::IsNullOrEmpty($rec.CreateProcLine)) {
            $rec.CreateProcLine = if (-not [string]::IsNullOrEmpty($Block.CreateProcLine)) {
                "${effectiveTest}: $($Block.CreateProcLine)"
            } else {
                "${testId}: C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)"
            }
        }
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
            if ([string]::IsNullOrWhiteSpace($line) -or ($line -match '^\s*(-{10,}|\+{3})')) {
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
                $rawName = $Matches[1].Trim()
                $token = if ($rawName -match '^(\S+)') { $Matches[1] } else { $null }
                $currentBlock = @{
                    TestName         = $rawName
                    TestToken        = $token
                    HasCreateProcHit = $false
                    CreateProcLine   = ''
                    Fields           = [System.Collections.Generic.List[object]]::new()
                }
                continue
            }

            $isCreateProcLine = ($line -match 'IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE' -or
                $line -match '^\s*Status\s*:\s*C0000095\b')
            if ($isCreateProcLine) {
                $trimmedHit = $line.Trim()
                if ($null -ne $currentBlock) {
                    if (-not $currentBlock.HasCreateProcHit) {
                        $currentBlock.HasCreateProcHit = $true
                        $currentBlock.CreateProcLine = $trimmedHit
                    }
                    Add-IfsTestCreateProcHit -State $parseState -TestToken $currentBlock.TestToken -TrimmedLine $trimmedHit
                } else {
                    if (-not $parseState.CreateProcGuarded.Contains('<unknown>')) {
                        $parseState.OrphanedCreateProcHits.Add("<unknown>: $trimmedHit")
                    }
                    Add-IfsTestCreateProcHit -State $parseState -TestToken $null -TrimmedLine $trimmedHit
                }
            }

            if ($null -ne $currentBlock) {
                if ($line -match '^([A-Za-z][A-Za-z0-9_]*)\s*:(.*)$') {
                    $currentBlock.Fields.Add(@($Matches[1], $Matches[2].Trim()))
                } elseif ($currentBlock.Fields.Count -gt 0) {
                    $lastIdx = $currentBlock.Fields.Count - 1
                    $trimmed = $line.Trim()
                    if ($trimmed.Length -gt 0) {
                        $prev = $currentBlock.Fields[$lastIdx][1]
                        $currentBlock.Fields[$lastIdx][1] = if ($prev.Length -gt 0) { "$prev $trimmed" } else { $trimmed }
                    }
                }
            }
        }
    }
    if ($null -ne $currentBlock) {
        Invoke-IfsTestRecordFlush -Block $currentBlock -State $parseState
    }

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

    return @{
        Tests                  = @($parseState.TestsById.Values)
        TestsById              = $parseState.TestsById
        Groups                 = @($parseState.ActiveGroups.Keys)
        IncompleteGroups       = $incompleteGroups.ToArray()
        CleanupWarnings        = $parseState.CleanupWarnings.ToArray()
        MalformedBlocks        = $parseState.MalformedBlocks.ToArray()
        OrphanedCreateProcHits = $parseState.OrphanedCreateProcHits.ToArray()
        CreateProcFailures     = @{
            Guarded = @($parseState.CreateProcGuarded.Values)
            Other   = @($parseState.CreateProcOther.Values)
        }
    }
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

function Read-IfsTestStringArrayField {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyCollection()][System.Collections.IDictionary]$Dict,
        [Parameter(Mandatory = $true)][string]$Key,
        [Parameter(Mandatory = $true)][string]$Context,
        [switch]$NonEmpty,
        [AllowNull()][scriptblock]$ValidateItem = $null
    )

    if (-not $Dict.Contains($Key)) {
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
        if (-not ($elem -is [string])) {
            throw "Entries in '$Key' of $Context must be strings."
        }
        if ($null -ne $ValidateItem) {
            & $ValidateItem $elem $Context
        }
        if (-not $seen.Add($elem)) {
            throw "Duplicate value '$elem' in '$Key' of $Context."
        }
        $out.Add($elem)
    }
    return , $out.ToArray()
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
    $expectedStatuses = Read-IfsTestStringArrayField -Dict $RawEntry -Key 'expected_statuses' -Context $ctx -NonEmpty -ValidateItem {
        param($st, $c)
        if (-not ($st -cmatch '\A[0-9A-F]{8}\z')) {
            throw "Invalid status '$st' in 'expected_statuses' of $c (expected 8 uppercase hex digits)."
        }
        if ($st -ceq '00000000' -or $st -ceq '40000006') {
            throw "Status '$st' is not permitted in 'expected_statuses' of $c."
        }
    }

    $osMinBuild = if ($RawEntry.Contains('os_min_build')) {
        ConvertTo-StrictUInt32 -Value $RawEntry['os_min_build'] -FieldName 'os_min_build' -Context $ctx
    } else { $null }
    $osMaxBuild = if ($RawEntry.Contains('os_max_build')) {
        ConvertTo-StrictUInt32 -Value $RawEntry['os_max_build'] -FieldName 'os_max_build' -Context $ctx
    } else { $null }
    if ($null -ne $osMinBuild -and $null -ne $osMaxBuild -and $osMinBuild -gt $osMaxBuild) {
        throw "Invalid build range in ${ctx}: os_min_build ($osMinBuild) > os_max_build ($osMaxBuild)."
    }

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

function Resolve-IfsTestRecordOutcome {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Record,
        [AllowNull()][hashtable]$ActiveEntry
    )

    $recToken = if ($Record.ContainsKey('TestToken')) { $Record.TestToken } else { $Record.TestName }
    $isGuardedName = ($script:IfsTestGuardedCreateProcTests -contains $Record.TestName) -or
        ($script:IfsTestGuardedCreateProcTests -contains $recToken) -or
        ($Record.TestName -eq '<unknown>') -or
        ($recToken -eq '<unknown>')
    $isUnmaskable = $Record.HasCreateProcHit -and $isGuardedName
    $statusMismatch = $false
    $outcome = 'FAIL'

    if ($isUnmaskable) {
        $outcome = 'FAIL'
    } elseif ($Record.Passed) {
        if ($null -eq $ActiveEntry) {
            $outcome = 'PASS'
        } elseif ($ActiveEntry.AllowXpass) {
            $outcome = 'XPASS_ALLOWED'
        } else {
            $outcome = 'XPASS'
        }
    } elseif ($null -ne $ActiveEntry) {
        $expected = @($ActiveEntry.ExpectedStatuses)
        if ($expected.Count -gt 0) {
            foreach ($obsSt in @($Record.FailureStatuses)) {
                if (-not (Test-IfsTestOrdinalContains -Items $expected -Value $obsSt)) {
                    $statusMismatch = $true
                    break
                }
            }
        }
        $outcome = if ($statusMismatch) { 'FAIL' } else { 'XFAIL' }
    }

    return @{
        Outcome        = $outcome
        Unmaskable     = $isUnmaskable
        StatusMismatch = $statusMismatch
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
        [bool]$IsFilteredRun
    )

    $warnings = [System.Collections.Generic.List[string]]::new()
    $exitCode = 0
    $errorSummary = ''
    $unobservedGated = (-not $IsFilteredRun -and $UnobservedXfails.Count -gt 0)
    $warnedOnUnobserved = $false

    # Exit code precedence:
    #   1. Unmaskable C0000095 failure -> exit 1 (never downgraded)
    #   2. Zero tests / truncated group / missing expected group / malformed block -> exit 2 (never downgraded)
    #   3. Unexpected FAIL / status mismatch -> exit 1 (or 0 + warning under FailurePolicy=warn)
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
        $errorSummary = "IFSTest output incomplete or malformed ($($parts.ToArray() -join '; '))."
    } elseif ($Summary.fail -gt 0) {
        if ($FailurePolicy -eq 'warn') {
            $warnings.Add("IFSTest reported $($Summary.fail) unexpected failure(s) under FailurePolicy=warn (not failing run).")
        } else {
            $exitCode = 1
            $errorSummary = "IFSTest reported $($Summary.fail) unexpected failure(s)."
        }
    } elseif ($XpassPolicy -eq 'fail' -and ($Summary.xpass -gt 0 -or $unobservedGated)) {
        $staleParts = [System.Collections.Generic.List[string]]::new()
        if ($Summary.xpass -gt 0) {
            $staleParts.Add("$($Summary.xpass) unexpected pass(es) (XPASS)")
        }
        if ($unobservedGated) {
            $staleParts.Add("$($UnobservedXfails.Count) unobserved active baseline entry/entries ($($UnobservedXfails -join ', '))")
            $warnedOnUnobserved = $true
        }
        $staleDesc = $staleParts.ToArray() -join ' and '
        if ($FailurePolicy -eq 'warn') {
            $warnings.Add("IFSTest reported $staleDesc under FailurePolicy=warn (not failing run).")
        } else {
            $exitCode = 3
            $errorSummary = "IFSTest reported $staleDesc; update baseline manifest or check for skipped test groups."
        }
    }

    if ($UnobservedXfails.Count -gt 0 -and -not $warnedOnUnobserved) {
        $warnings.Add("IFSTest baseline has $($UnobservedXfails.Count) active entry/entries not observed in output: $($UnobservedXfails -join ', ').")
    }
    if ($CleanupWarnings.Count -gt 0) {
        $warnings.Add("IFSTest emitted $($CleanupWarnings.Count) IfsTestRtl cleanup warning(s) (4000000C).")
    }

    return @{
        ExitCode     = $exitCode
        ErrorSummary = $errorSummary
        Warnings     = $warnings.ToArray()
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

    foreach ($rec in @($ParsedOutput.Tests)) {
        $activeEntry = if ($activeEntries.Contains($rec.Id)) { $activeEntries[$rec.Id] } else { $null }
        $cls = Resolve-IfsTestRecordOutcome -Record $rec -ActiveEntry $activeEntry
        if ($cls.Unmaskable) {
            $unmaskableFailures.Add($rec.CreateProcLine)
        }
        if (-not $byGroup.Contains($rec.Group)) {
            $byGroup[$rec.Group] = Get-IfsTestEmptyCounts
        }
        Add-IfsTestOutcomeToCounts -Counts $summary -Outcome $cls.Outcome
        Add-IfsTestOutcomeToCounts -Counts $byGroup[$rec.Group] -Outcome $cls.Outcome

        $evaluatedTests.Add(@{
            Id               = $rec.Id
            Group            = $rec.Group
            TestName         = $rec.TestName
            Outcome          = $cls.Outcome
            Blocks           = [int]$rec.BlockCount
            FailedBlocks     = [int]$rec.FailedBlockCount
            Statuses         = @($rec.Statuses)
            FailureStatuses  = @($rec.FailureStatuses)
            Unmaskable       = [bool]$cls.Unmaskable
            StatusMismatch   = [bool]$cls.StatusMismatch
            XfailReason      = if ($null -ne $activeEntry) { $activeEntry.Reason } else { '' }
            ExpectedStatuses = if ($null -ne $activeEntry) { @($activeEntry.ExpectedStatuses) } else { @() }
            Diagnostics      = @($rec.Diagnostics)
        })
    }

    foreach ($orphanLine in @($ParsedOutput.OrphanedCreateProcHits)) {
        $unmaskableFailures.Add($orphanLine)
        $synthGroup = '<unknown>'
        if (-not $byGroup.Contains($synthGroup)) {
            $byGroup[$synthGroup] = Get-IfsTestEmptyCounts
        }
        Add-IfsTestOutcomeToCounts -Counts $summary -Outcome 'FAIL'
        Add-IfsTestOutcomeToCounts -Counts $byGroup[$synthGroup] -Outcome 'FAIL'
        $evaluatedTests.Add(@{
            Id               = '<unknown>.<unknown>'
            Group            = $synthGroup
            TestName         = '<unknown>'
            Outcome          = 'FAIL'
            Blocks           = 1
            FailedBlocks     = 1
            Statuses         = @('C0000095')
            FailureStatuses  = @('C0000095')
            Unmaskable       = $true
            StatusMismatch   = $false
            XfailReason      = ''
            ExpectedStatuses = @()
            Diagnostics      = @($orphanLine)
        })
    }

    $exclGroupsArr = if ($null -eq $ExcludedGroups) { @() } else { @($ExcludedGroups) }
    $exclTestsArr = if ($null -eq $ExcludedTests) { @() } else { @($ExcludedTests) }

    $unobserved = [System.Collections.Generic.List[string]]::new()
    foreach ($tid in (Sort-IfsTestStringsOrdinal -Values @($activeEntries.Keys))) {
        if (-not $ParsedOutput.TestsById.Contains($tid)) {
            $idParts = $tid.Split('.', 2)
            $isExcluded = ($idParts.Count -eq 2) -and (
                (Test-IfsTestOrdinalContains -Items $exclGroupsArr -Value $idParts[0]) -or
                (Test-IfsTestOrdinalContains -Items $exclTestsArr -Value $idParts[1])
            )
            if (-not $isExcluded) {
                $unobserved.Add($tid)
            }
        }
    }

    $missingGroups = [System.Collections.Generic.List[string]]::new()
    if (-not $IsFilteredRun -and $ResolvedBaseline.ContainsKey('ExpectedGroups')) {
        $observedGroups = @($ParsedOutput.Groups)
        foreach ($eg in (Sort-IfsTestStringsOrdinal -Values @($ResolvedBaseline.ExpectedGroups))) {
            if ((Test-IfsTestOrdinalContains -Items $exclGroupsArr -Value $eg)) {
                continue
            }
            if (-not (Test-IfsTestOrdinalContains -Items $observedGroups -Value $eg)) {
                $missingGroups.Add($eg)
            }
        }
    }

    $incompleteGroups = @($ParsedOutput.IncompleteGroups)
    $malformedBlocks = @($ParsedOutput.MalformedBlocks)
    $cleanupWarnings = @($ParsedOutput.CleanupWarnings)
    $policy = Resolve-IfsTestExitPolicy `
        -Summary $summary `
        -UnmaskableFailures $unmaskableFailures.ToArray() `
        -IncompleteGroups $incompleteGroups `
        -MissingGroups $missingGroups.ToArray() `
        -MalformedBlocks $malformedBlocks `
        -UnobservedXfails $unobserved.ToArray() `
        -CleanupWarnings $cleanupWarnings `
        -XpassPolicy $XpassPolicy `
        -FailurePolicy $FailurePolicy `
        -IsFilteredRun ([bool]$IsFilteredRun)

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
        ExitCode           = $policy.ExitCode
        ErrorSummary       = $policy.ErrorSummary
        Warnings           = $policy.Warnings
        Summary            = $summary
        ByGroup            = $byGroup
        Tests              = $evaluatedTests.ToArray()
        UnobservedXfails   = $unobserved.ToArray()
        IncompleteGroups   = $incompleteGroups
        MissingGroups      = $missingGroups.ToArray()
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
    $scoreCell = if ($null -eq $pct) { '    N/A' } else { [string]::Format($inv, '{0,6:F1}%', $pct) }
    return [string]::Format(
        $inv,
        '{0,-24} | {1,5} | {2,5} | {3,5} | {4,5} | {5,4} | {6}',
        $label, $Counts.total, $passCol, $Counts.xfail, $Counts.xpass, $Counts.fail, $scoreCell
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
    $lines.Add("HLK IFSTest Scorecard [target: $($Evaluation.Target) | arch: $($Evaluation.Arch)]")
    $metaParts = [System.Collections.Generic.List[string]]::new()
    if (-not [string]::IsNullOrWhiteSpace($Evaluation.RootPath)) { $metaParts.Add("Root: $($Evaluation.RootPath)") }
    if ($Evaluation.OsBuild -gt 0) { $metaParts.Add("OS build $($Evaluation.OsBuild)") }
    if ($Evaluation.FailurePolicy -eq 'warn') { $metaParts.Add('Policy: warn') }
    if ($metaParts.Count -gt 0) { $lines.Add(($metaParts.ToArray() -join ' | ')) }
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
    if ($Evaluation.Summary.xpass_allowed -gt 0) { $footerParts.Add("XPassAllowed: $($Evaluation.Summary.xpass_allowed) (in Pass)") }
    if (@($Evaluation.UnobservedXfails).Count -gt 0) { $footerParts.Add("UnobservedXFails: $(@($Evaluation.UnobservedXfails).Count)") }
    if (@($Evaluation.MissingGroups).Count -gt 0) { $footerParts.Add("MissingGroups: $(@($Evaluation.MissingGroups).Count)") }
    if (@($Evaluation.CleanupWarnings).Count -gt 0) { $footerParts.Add("CleanupWarnings: $(@($Evaluation.CleanupWarnings).Count)") }
    $lines.Add(($footerParts.ToArray() -join ' | '))

    $sortedTests = Sort-IfsTestRecordsById -Records $Evaluation.Tests

    $failTests = @($sortedTests | Where-Object { $_.Outcome -eq 'FAIL' })
    if ($failTests.Count -gt 0) {
        $lines.Add('')
        $lines.Add("Unexpected FAILURES ($($failTests.Count)):")
        foreach ($t in $failTests) {
            $tags = [System.Collections.Generic.List[string]]::new()
            if ($t.Unmaskable) { $tags.Add('unmaskable') }
            if ($t.StatusMismatch) { $tags.Add("status mismatch; expected: $($t.ExpectedStatuses -join ', ')") }
            $tagSuffix = if ($tags.Count -gt 0) { " ($($tags.ToArray() -join '; '))" } else { '' }
            $statusSuffix = if (@($t.FailureStatuses).Count -gt 0) { " [$($t.FailureStatuses -join ', ')]" } else { '' }
            $lines.Add("  [FAIL] $($t.Id)$statusSuffix$tagSuffix")
            if (@($t.Diagnostics).Count -gt 0) { $lines.Add("    $($t.Diagnostics[0])") }
        }
    }

    $xpassTests = @($sortedTests | Where-Object { $_.Outcome -eq 'XPASS' })
    if ($xpassTests.Count -gt 0) {
        $lines.Add('')
        $lines.Add("Unexpected PASSES / XPASS ($($xpassTests.Count)):")
        foreach ($t in $xpassTests) {
            $lines.Add("  [XPASS] $($t.Id)")
            if (-not [string]::IsNullOrWhiteSpace($t.XfailReason)) { $lines.Add("    Baseline reason: $($t.XfailReason)") }
        }
    }

    if (@($Evaluation.IncompleteGroups).Count -gt 0) {
        $lines.Add('')
        $lines.Add("Incomplete Groups ($(@($Evaluation.IncompleteGroups).Count)):")
        foreach ($ig in @($Evaluation.IncompleteGroups)) {
            $lines.Add("  [INCOMPLETE] $ig (missing 40000006 IFSTEST_INFO_END_OF_GROUP)")
        }
    }

    if (@($Evaluation.MissingGroups).Count -gt 0) {
        $lines.Add('')
        $lines.Add("Missing Expected Groups ($(@($Evaluation.MissingGroups).Count)):")
        foreach ($mg in @($Evaluation.MissingGroups)) {
            $lines.Add("  [MISSING] $mg")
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
    $root['duration_ms'] = [int64]$Evaluation.DurationMs

    $osObj = Get-IfsTestOrdinalDictionary
    $osObj['version'] = $Evaluation.OsVersion
    $osObj['build'] = [uint32]$Evaluation.OsBuild
    $root['os'] = $osObj

    $summaryObj = ConvertTo-IfsTestCountsJsonObject -Counts $Evaluation.Summary
    $summaryObj['unobserved_xfails'] = @($Evaluation.UnobservedXfails).Count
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
    [System.IO.File]::WriteAllText($fullPath, $json, [System.Text.UTF8Encoding]::new($false))
}
