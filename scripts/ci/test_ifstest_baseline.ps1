# Standalone PowerShell 5.1+ / PowerShell 7 unit and AST contract tests for:
#   - scripts/ifstest_baseline.ps1 (parser, baseline resolver, evaluator, scorecard)
#   - scripts/run_ifstest.ps1 (no param() block guard, runner arg splitting)
#   - scripts/fstest_common.ps1 (Resolve-DokanIfsTestPaths, Invoke-DokanIfsTest)
#   - tests/ifstest/baselines/dokan_*.json (schema, inheritance, expected_groups,
#     and PowerShell AST -t/-g/$Configs cross-check against samples/*_test.ps1)
# Pass -EmitScorecardDir <dir> to emit real JSON scorecards for cross-language
# contract verification in scripts/ci/test_summarize_vm_results.py.

param(
    [AllowEmptyString()]
    [string]$EmitScorecardDir = ''
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$emitDirFull = ''
if (-not [string]::IsNullOrWhiteSpace($EmitScorecardDir)) {
    $emitDirFull = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($EmitScorecardDir)
}

function Write-Utf8File {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Content
    )

    [System.IO.File]::WriteAllText($Path, $Content, [System.Text.UTF8Encoding]::new($false))
}

function Get-AstStringTokens {
    param(
        [AllowNull()]$Node
    )

    $tokens = [System.Collections.Generic.List[hashtable]]::new()
    if ($null -eq $Node) {
        return , $tokens.ToArray()
    }
    if ($Node -is [System.Management.Automation.Language.StringConstantExpressionAst]) {
        $tokens.Add(@{ Text = $Node.Value; IsDynamic = $false })
    } elseif ($Node -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) {
        $hasNested = ($null -ne $Node.NestedExpressions) -and ($Node.NestedExpressions.Count -gt 0)
        $tokens.Add(@{ Text = $Node.Value; IsDynamic = $hasNested })
    } elseif ($Node -is [System.Management.Automation.Language.VariableExpressionAst]) {
        $tokens.Add(@{ Text = ('$' + $Node.VariablePath.UserPath); IsDynamic = $true })
    } elseif ($Node -is [System.Management.Automation.Language.ArrayLiteralAst]) {
        foreach ($elem in $Node.Elements) {
            foreach ($t in (Get-AstStringTokens -Node $elem)) { $tokens.Add($t) }
        }
    } elseif ($Node -is [System.Management.Automation.Language.ArrayExpressionAst]) {
        foreach ($stmt in $Node.SubExpression.Statements) {
            foreach ($t in (Get-AstStringTokens -Node $stmt)) { $tokens.Add($t) }
        }
    } elseif ($Node -is [System.Management.Automation.Language.PipelineAst]) {
        foreach ($pe in $Node.PipelineElements) {
            foreach ($t in (Get-AstStringTokens -Node $pe)) { $tokens.Add($t) }
        }
    } elseif ($Node -is [System.Management.Automation.Language.CommandExpressionAst]) {
        foreach ($t in (Get-AstStringTokens -Node $Node.Expression)) { $tokens.Add($t) }
    } elseif ($Node -is [System.Management.Automation.Language.ParenExpressionAst]) {
        foreach ($t in (Get-AstStringTokens -Node $Node.Pipeline)) { $tokens.Add($t) }
    } else {
        # Emit a dynamic placeholder for any other expression node so array
        # element positions (and subsequent -t/-g value pairings) never shift.
        $tokens.Add(@{ Text = $Node.Extent.Text; IsDynamic = $true })
    }
    return , $tokens.ToArray()
}

function Get-SampleIfsTestContract {
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )

    $resolved = (Resolve-Path -LiteralPath $Path).Path
    $parseErrors = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($resolved, [ref]$null, [ref]$parseErrors)
    if ($parseErrors.Count -gt 0) {
        throw "Parse error(s) in ${Path}: $(($parseErrors | ForEach-Object { $_.Message }) -join '; ')"
    }

    $paramsAssign = $ast.Find({
        param($n)
        $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $n.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
        $n.Left.VariablePath.UserPath -eq 'ifstestParameters'
    }, $true)
    if ($null -eq $paramsAssign) {
        throw "Failed to find `$ifstestParameters assignment in $Path"
    }

    $flat = Get-AstStringTokens -Node $paramsAssign.Right
    $exclTests = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $exclGroups = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    for ($i = 0; $i + 1 -lt $flat.Count; $i++) {
        $flagTok = $flat[$i]
        $valTok = $flat[$i + 1]
        if (-not $flagTok.IsDynamic -and $flagTok.Text -eq '-t') {
            if ($valTok.IsDynamic) {
                throw "Dynamic -t exclusion '$($valTok.Text)' is not supported in $Path"
            }
            [void]$exclTests.Add($valTok.Text)
            $i++
        } elseif (-not $flagTok.IsDynamic -and $flagTok.Text -eq '-g') {
            if ($valTok.IsDynamic) {
                throw "Dynamic -g exclusion '$($valTok.Text)' is not supported in $Path"
            }
            [void]$exclGroups.Add($valTok.Text)
            $i++
        }
    }
    if ($exclTests.Count -eq 0 -or $exclGroups.Count -eq 0) {
        throw "Failed to extract -t/-g exclusions from `$ifstestParameters in $Path"
    }

    $configsAssign = $ast.Find({
        param($n)
        $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $n.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
        $n.Left.VariablePath.UserPath -eq 'Configs'
    }, $true)
    if ($null -eq $configsAssign) {
        throw "Failed to find `$Configs assignment in $Path"
    }

    $nonUncTargets = [System.Collections.Generic.List[string]]::new()
    $htNodes = $configsAssign.Right.FindAll({
        param($n)
        $n -is [System.Management.Automation.Language.HashtableAst]
    }, $true)
    foreach ($ht in $htNodes) {
        $dest = $null
        $target = $null
        foreach ($kv in $ht.KeyValuePairs) {
            if ($kv.Item1 -isnot [System.Management.Automation.Language.StringConstantExpressionAst]) {
                continue
            }
            $k = $kv.Item1.Value
            $vals = Get-AstStringTokens -Node $kv.Item2
            if ($vals.Count -ne 1) {
                continue
            }
            if ($k -eq 'Destination') { $dest = $vals[0].Text }
            elseif ($k -eq 'Target') {
                if ($vals[0].IsDynamic) {
                    throw "Dynamic `$Configs Target '$($vals[0].Text)' is not supported in $Path"
                }
                $target = $vals[0].Text
            }
        }
        if ($null -eq $dest -or $null -eq $target) {
            throw "Malformed `$Configs hashtable entry in $Path"
        }
        if (-not $dest.StartsWith('\\')) {
            $nonUncTargets.Add($target)
        }
    }
    if ($nonUncTargets.Count -eq 0) {
        throw "No non-UNC targets extracted from `$Configs in $Path"
    }

    return @{
        ExcludedTests  = $exclTests
        ExcludedGroups = $exclGroups
        NonUncTargets  = (Sort-IfsTestStringsOrdinal -Values $nonUncTargets.ToArray())
    }
}

$ifsTmpDir = Join-Path -Path ([System.IO.Path]::GetTempPath()) -ChildPath ('dokan_ifstest_unit_' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $ifsTmpDir | Out-Null

Push-Location -LiteralPath $repoRoot
try {
    # 1. Syntax checks across all IFSTest / sample harness PowerShell files
    foreach ($psFile in @(
        'scripts/fstest_common.ps1',
        'scripts/ifstest_baseline.ps1',
        'scripts/run_ifstest.ps1',
        'samples/memfs_test.ps1',
        'samples/mirror_test.ps1'
    )) {
        $parseErrors = $null
        [void][System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $psFile).Path, [ref]$null, [ref]$parseErrors)
        if ($parseErrors.Count -gt 0) {
            throw "Parse error(s) in ${psFile}: $(($parseErrors | ForEach-Object { $_.Message }) -join '; ')"
        }
    }

    # Verify run_ifstest.ps1 has NO param() block so PowerShell never steals ad-hoc
    # positional arguments (/v, M:\) or prefix-collides with ifstest.exe -t/-g.
    $runIfsAst = [System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path 'scripts/run_ifstest.ps1').Path, [ref]$null, [ref]$null)
    if ($null -ne $runIfsAst.ParamBlock) {
        throw 'run_ifstest.ps1 must not declare a param() block (positional binding steals ad-hoc ifstest.exe arguments)'
    }

    . (Resolve-Path 'scripts/ifstest_baseline.ps1').Path
    . (Resolve-Path 'scripts/fstest_common.ps1').Path

    # 2. Split-IfsTestRunnerArgs: ad-hoc, -t/-g, array/hashtable splats, colon syntax, errors
    $invokeNoParam = { Split-IfsTestRunnerArgs -RawArgs $args }
    $adhocSimple = & $invokeNoParam /v 'M:\'
    if ($adhocSimple.UseBaseline -or ($adhocSimple.IfsTestArgs -join '|') -ne '/v|M:\') {
        throw "Ad-hoc '/v M:\' runner-arg parse failed"
    }
    $adhocFlags = & $invokeNoParam -t EndOfFileInformationTest -g ChangeJournal -t A -t B -t C /v 'M:\'
    if ($adhocFlags.UseBaseline -or ($adhocFlags.IfsTestArgs -join '|') -ne '-t|EndOfFileInformationTest|-g|ChangeJournal|-t|A|-t|B|-t|C|/v|M:\') {
        throw "Ad-hoc '-t/-g' runner-arg parse failed"
    }
    $arrSplat = @(
        '-Baseline', 'tests/ifstest/baselines/dokan_memfs.json',
        '-BaselineTarget', 'memfs_drive',
        '-Arch', 'x86',
        '-JsonOut', 'out.json',
        '-XpassPolicy', 'warn',
        '-FailurePolicy', 'warn'
    )
    $exeArgs = @('-t', 'Foo', '/v', 'M:\')
    $parsedArrSplat = & $invokeNoParam @arrSplat -IfsTestArgs $exeArgs
    if (-not $parsedArrSplat.UseBaseline -or $parsedArrSplat.BaselineTarget -ne 'memfs_drive' -or
        $parsedArrSplat.Arch -ne 'x86' -or $parsedArrSplat.JsonOut -ne 'out.json' -or
        $parsedArrSplat.XpassPolicy -ne 'warn' -or $parsedArrSplat.FailurePolicy -ne 'warn' -or
        ($parsedArrSplat.IfsTestArgs -join '|') -ne '-t|Foo|/v|M:\') {
        throw 'Array-splat runner-arg parse failed'
    }
    $htSplat = @{
        Baseline       = 'tests/ifstest/baselines/dokan_memfs.json'
        BaselineTarget = 'memfs_drive'
        IfsTestArgs    = @('-g', 'Quotas', '/v', 'M:\')
    }
    $parsedHtSplat = & $invokeNoParam @htSplat
    if (-not $parsedHtSplat.UseBaseline -or $parsedHtSplat.BaselineTarget -ne 'memfs_drive' -or
        ($parsedHtSplat.IfsTestArgs -join '|') -ne '-g|Quotas|/v|M:\') {
        throw 'Hashtable-splat runner-arg parse failed'
    }
    $htSplatEmpty = @{
        Baseline       = 'tests/ifstest/baselines/dokan_memfs.json'
        BaselineTarget = ''
        IfsTestArgs    = @('/v', 'M:\')
    }
    $parsedHtSplatEmpty = & $invokeNoParam @htSplatEmpty
    if (-not $parsedHtSplatEmpty.UseBaseline -or $parsedHtSplatEmpty.BaselineTarget -ne '' -or
        ($parsedHtSplatEmpty.IfsTestArgs -join '|') -ne '/v|M:\') {
        throw 'Hashtable-splat empty BaselineTarget parse failed'
    }
    $parsedExplicitEmptyColon = & $invokeNoParam -Baseline 'b.json' -BaselineTarget:'' /v 'M:\'
    if (-not $parsedExplicitEmptyColon.UseBaseline -or $parsedExplicitEmptyColon.BaselineTarget -ne '' -or
        ($parsedExplicitEmptyColon.IfsTestArgs -join '|') -ne '/v|M:\') {
        throw 'Explicit empty -BaselineTarget:"" runner-arg parse failed'
    }
    $parsedInlineColon = Split-IfsTestRunnerArgs -RawArgs @('-Baseline:b.json', '-XpassPolicy:warn', '-t', 'Foo', 'M:\')
    if (-not $parsedInlineColon.UseBaseline -or $parsedInlineColon.Baseline -ne 'b.json' -or
        $parsedInlineColon.XpassPolicy -ne 'warn' -or ($parsedInlineColon.IfsTestArgs -join '|') -ne '-t|Foo|M:\') {
        throw 'Inline colon runner-arg parse failed'
    }
    foreach ($badRunnerArgs in @(
        @('-BaselineTarget', 'memfs_drive', '/v', 'M:\'),
        @('-JsonOut', 'out.json', '/v', 'M:\'),
        @('-Baseline'),
        @('-Baseline', 'b.json', '-XpassPolicy', 'bogus'),
        @('-Baseline', 'b.json', '-FailurePolicy', 'bogus')
    )) {
        $threw = $false
        try { [void](Split-IfsTestRunnerArgs -RawArgs $badRunnerArgs) } catch { $threw = $true }
        if (-not $threw) { throw "Split-IfsTestRunnerArgs unexpectedly accepted: $($badRunnerArgs -join ' ')" }
    }

    # 3. Get-IfsTestInvocationMeta & ordinal sorting helpers
    $metaStd = Get-IfsTestInvocationMeta -IfsTestArgs @('-t', 'EndOfFileInformationTest', '-g', 'ChangeJournal', '-g', 'Quotas', '/v', 'M:\')
    if ($metaStd.RootPath -ne 'M:\' -or $metaStd.IsFilteredRun -or
        (@($metaStd.ExcludedTests) -join ',') -ne 'EndOfFileInformationTest' -or
        (@($metaStd.ExcludedGroups) -join ',') -ne 'ChangeJournal,Quotas') {
        throw "Get-IfsTestInvocationMeta standard run failed: root='$($metaStd.RootPath)' filtered=$($metaStd.IsFilteredRun)"
    }
    $metaPlusAfter = Get-IfsTestInvocationMeta -IfsTestArgs @('M:\', '+g', 'FileInformation')
    if ($metaPlusAfter.RootPath -ne 'M:\' -or -not $metaPlusAfter.IsFilteredRun) {
        throw "Get-IfsTestInvocationMeta '+g' after root failed: root='$($metaPlusAfter.RootPath)' filtered=$($metaPlusAfter.IsFilteredRun)"
    }
    $metaPlusTest = Get-IfsTestInvocationMeta -IfsTestArgs @('+t', 'TimeStampTest', '/v', 'C:\DokanMount')
    if ($metaPlusTest.RootPath -ne 'C:\DokanMount' -or -not $metaPlusTest.IsFilteredRun) {
        throw "Get-IfsTestInvocationMeta '+t' run failed: root='$($metaPlusTest.RootPath)' filtered=$($metaPlusTest.IsFilteredRun)"
    }
    $metaSlashTest = Get-IfsTestInvocationMeta -IfsTestArgs @('/t', 'TimeStampTest', '/v', 'M:\')
    $metaSlashGroup = Get-IfsTestInvocationMeta -IfsTestArgs @('/g', 'FileInformation', '/v', 'M:\')
    $metaEmptyElem = Get-IfsTestInvocationMeta -IfsTestArgs @('-t', 'Foo', '', 'M:\')
    if ($metaSlashTest.RootPath -ne 'M:\' -or -not $metaSlashTest.IsFilteredRun -or -not $metaSlashTest.HasTestFilter -or
        $metaSlashGroup.RootPath -ne 'M:\' -or -not $metaSlashGroup.IsFilteredRun -or $metaSlashGroup.HasTestFilter -or
        $metaStd.HasTestFilter -or -not $metaPlusTest.HasTestFilter -or $metaPlusAfter.HasTestFilter -or
        $metaEmptyElem.RootPath -ne 'M:\' -or (@($metaEmptyElem.ExcludedTests) -join ',') -ne 'Foo') {
        throw 'Get-IfsTestInvocationMeta /t, /g, HasTestFilter, or empty-string arg handling failed'
    }

    $s0 = Sort-IfsTestStringsOrdinal -Values @()
    $s1 = Sort-IfsTestStringsOrdinal -Values @('only')
    $sN = Sort-IfsTestStringsOrdinal -Values @('b', 'B', 'a', 'A')
    if ($s0.Count -ne 0 -or $s1.Count -ne 1 -or $s1[0] -ne 'only' -or ($sN -join ',') -ne 'A,B,a,b') {
        throw "Sort-IfsTestStringsOrdinal failed: $($sN -join ',')"
    }
    $rSort0 = Sort-IfsTestRecordsById -Records @()
    $rSort1 = Sort-IfsTestRecordsById -Records @(@{ Id = 'A.One' })
    $rSortN = Sort-IfsTestRecordsById -Records @(@{ Id = 'b.2' }, @{ Id = 'B.1' }, @{ Id = 'a.1' })
    if ($rSort0.Count -ne 0 -or $rSort1.Count -ne 1 -or (($rSortN | ForEach-Object { $_.Id }) -join ',') -ne 'B.1,a.1,b.2') {
        throw 'Sort-IfsTestRecordsById failed'
    }

    # 4. Shared harness helpers in scripts/fstest_common.ps1 (Resolve-DokanIfsTestPaths & Invoke-DokanIfsTest)
    $resolvedDefault = Resolve-DokanIfsTestPaths -RepoRoot $repoRoot -BaselineFileName 'dokan_memfs.json' -XpassPolicy 'warn'
    if ($resolvedDefault.EffectiveXpassPolicy -ne 'warn' -or
        -not (Test-Path -LiteralPath $resolvedDefault.RunIfsTestScript -PathType Leaf) -or
        -not (Test-Path -LiteralPath $resolvedDefault.BaselineFile -PathType Leaf)) {
        throw 'Resolve-DokanIfsTestPaths default resolution failed'
    }
    $resolvedOverride = Resolve-DokanIfsTestPaths -RepoRoot $repoRoot -BaselineFileName 'dokan_mirror.json' -XpassPolicy 'fail' -IfsTestXpassPolicy 'warn'
    if ($resolvedOverride.EffectiveXpassPolicy -ne 'warn') {
        throw 'Resolve-DokanIfsTestPaths -IfsTestXpassPolicy override failed'
    }
    $threw = $false
    try { [void](Resolve-DokanIfsTestPaths -RepoRoot $repoRoot -BaselineFileName 'does_not_exist.json') } catch { $threw = $true }
    if (-not $threw) { throw 'Resolve-DokanIfsTestPaths accepted missing baseline file' }

    $stubRunner = Join-Path -Path $ifsTmpDir -ChildPath 'stub_run_ifstest.ps1'
    $capturePath = Join-Path -Path $ifsTmpDir -ChildPath 'captured_runner_cfg.json'
    $baselineLibPath = (Resolve-Path 'scripts/ifstest_baseline.ps1').Path
    Write-Utf8File -Path $stubRunner -Content @"
Set-StrictMode -Version 2
. '$($baselineLibPath.Replace("'", "''"))'
`$cfg = Split-IfsTestRunnerArgs -RawArgs `$args
[System.IO.File]::WriteAllText('$($capturePath.Replace("'", "''"))', (`$cfg | ConvertTo-Json -Depth 5), [System.Text.UTF8Encoding]::new(`$false))
"@
    $uncOut = Invoke-DokanIfsTest `
        -RunIfsTestScript $stubRunner `
        -BaselineFile $resolvedOverride.BaselineFile `
        -TargetName 'mirror_unc' `
        -ArchTag 'x64' `
        -Destination '\\myfs\dokan' `
        -ConfigName 'netUnc' `
        -SamplePrefix 'mirror' `
        -IfsTestParameters @('-t', 'Foo', '/v')
    if (($uncOut -join ' ') -notmatch 'Skipping IFSTest' -or [System.IO.File]::Exists($capturePath)) {
        throw 'Invoke-DokanIfsTest did not skip UNC destination cleanly'
    }

    $uncResultsDir = Join-Path -Path $ifsTmpDir -ChildPath 'unc_skip_results'
    $uncSkipArgs = @{
        RunIfsTestScript  = $stubRunner
        BaselineFile      = $resolvedOverride.BaselineFile
        TargetName        = 'mirror_unc'
        ArchTag           = 'x64'
        Destination       = '\\myfs\dokan'
        ConfigName        = 'netUnc'
        SamplePrefix      = 'mirror'
        IfsTestParameters = @('-t', 'Foo', '/v')
        ResultsDir        = $uncResultsDir
    }
    [void](Invoke-DokanIfsTest @uncSkipArgs)
    $uncJsonPath = Join-Path -Path $uncResultsDir -ChildPath 'ifstest_mirror_x64_netUnc.json'
    if (-not [System.IO.File]::Exists($uncJsonPath) -or [System.IO.File]::Exists($capturePath)) {
        throw 'Invoke-DokanIfsTest did not emit skipped JSON scorecard for UNC destination'
    }
    $uncCard = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($uncJsonPath))
    if ($uncCard['suite'] -ne 'hlk_ifstest' -or $uncCard['mode'] -ne 'skipped' -or
        $uncCard.Contains('skipped') -or [string]::IsNullOrWhiteSpace($uncCard['skip_reason']) -or
        -not $uncCard.Contains('os') -or $uncCard['target'] -ne 'mirror_unc' -or
        $uncCard['exit_code'] -ne 0 -or $uncCard['summary']['total'] -ne 0) {
        throw 'Invoke-DokanIfsTest skipped UNC JSON scorecard shape mismatch'
    }

    $stubResultsDir = Join-Path -Path $ifsTmpDir -ChildPath 'stub_results'
    $invokeWithResults = @{
        RunIfsTestScript  = $stubRunner
        BaselineFile      = $resolvedDefault.BaselineFile
        TargetName        = 'memfs_drive'
        ArchTag           = 'x86'
        Destination       = 'M:'
        ConfigName        = 'drive'
        SamplePrefix      = 'memfs'
        IfsTestParameters = @('-t', 'Foo', '/v')
        ResultsDir        = $stubResultsDir
        XpassPolicy       = 'warn'
        FailurePolicy     = 'warn'
    }
    [void](Invoke-DokanIfsTest @invokeWithResults)
    $captured = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($capturePath))
    $expectedJsonOut = Join-Path -Path $stubResultsDir -ChildPath 'ifstest_memfs_x86_drive.json'
    if (-not $captured['UseBaseline'] -or $captured['BaselineTarget'] -ne 'memfs_drive' -or
        $captured['Arch'] -ne 'x86' -or $captured['XpassPolicy'] -ne 'warn' -or
        $captured['FailurePolicy'] -ne 'warn' -or $captured['JsonOut'] -ne $expectedJsonOut -or
        (@($captured['IfsTestArgs']) -join '|') -ne '-t|Foo|/v|M:\') {
        throw "Invoke-DokanIfsTest runner-arg wiring mismatch: $($captured | ConvertTo-Json -Compress)"
    }

    Remove-Item -LiteralPath $capturePath -Force
    $invokeNoResults = @{
        RunIfsTestScript  = $stubRunner
        BaselineFile      = $resolvedDefault.BaselineFile
        TargetName        = 'memfs_drive'
        ArchTag           = 'x64'
        Destination       = 'C:\DokanMount'
        ConfigName        = 'dirJunction'
        SamplePrefix      = 'mirror'
        IfsTestParameters = @('/v')
    }
    [void](Invoke-DokanIfsTest @invokeNoResults)
    $capturedNoRes = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($capturePath))
    if (-not [string]::IsNullOrEmpty($capturedNoRes['JsonOut']) -or
        (@($capturedNoRes['IfsTestArgs']) -join '|') -ne '/v|C:\DokanMount\') {
        throw 'Invoke-DokanIfsTest empty ResultsDir / junction path wiring failed'
    }

    # 4b. Local-dev sample harness helpers in scripts/fstest_common.ps1 & parameter contracts
    if ((Resolve-DokanDriveLetter -DriveLetter 'm') -ne 'M' -or
        (Resolve-DokanDriveLetter -DriveLetter ' N: ') -ne 'N') {
        throw 'Resolve-DokanDriveLetter valid normalization failed'
    }
    foreach ($badDrive in @('', '  ', 'MN', '1', 'M:\', ':')) {
        $threw = $false
        try { [void](Resolve-DokanDriveLetter -DriveLetter $badDrive) } catch { $threw = ($_.Exception.Message -match 'Invalid -DriveLetter') }
        if (-not $threw) { throw "Resolve-DokanDriveLetter unexpectedly accepted '$badDrive'" }
    }

    if ((Resolve-DokanNonRootDirectoryPath -Path 'C:\FSTMP\' -ParameterName 'TempRoot') -ne 'C:\FSTMP' -or
        (Resolve-DokanNonRootDirectoryPath -Path 'D:\Dev Tests\Mount\' -ParameterName 'MountJunctionPath') -ne 'D:\Dev Tests\Mount') {
        throw 'Resolve-DokanNonRootDirectoryPath valid normalization failed'
    }
    $emptyThrew = $false
    try { [void](Resolve-DokanNonRootDirectoryPath -Path '' -ParameterName 'TempRoot') } catch { $emptyThrew = ($_.Exception.Message -match '-TempRoot must not be empty') }
    if (-not $emptyThrew) { throw 'Resolve-DokanNonRootDirectoryPath empty string did not emit custom error' }

    $badRootPaths = @(
        '   ', 'C:', 'C:subdir', 'C:\', 'd:/', '\', '/',
        '//server/share', '\\server\share\', '\\?\C:\FSTMP', '\\?\UNC\server\share\',
        '\\.\GLOBALROOT\Device\HarddiskVolume1', '//?/C:/sub', '\??\C:\FSTMP',
        'HKLM:\SOFTWARE\Foo', '\\host\C$\tmp', '\\host\ADMIN$\tmp',
        'C:\FSTMP\..', '/tmp/..', 'C:\Windows', 'C:\Windows\System32',
        'C:\Windows.\', 'C:\Windows .', 'C:\Users', 'C:\Users.\',
        'C:\Program Files', 'C:\ProgramData',
        'C:\bad"path', "C:\bad$([char]0)path"
    )
    foreach ($badPath in $badRootPaths) {
        $threw = $false
        try { [void](Resolve-DokanNonRootDirectoryPath -Path $badPath -ParameterName 'TempRoot') } catch { $threw = $true }
        if (-not $threw) { throw "Resolve-DokanNonRootDirectoryPath unexpectedly accepted '$badPath'" }
    }

    # Pairwise overlap, empty-dir, and scratch-marker guards
    Assert-DokanDistinctDirectoryPaths -Entries @(
        @{ Name = 'TempRoot'; Path = 'C:\FSTMP' },
        @{ Name = 'SecondaryTempRoot'; Path = 'C:\FSTMP2' },
        @{ Name = 'MountJunctionPath'; Path = 'C:\DokanMount' }
    )
    foreach ($overlapPair in @(
        @(@{ Name = 'TempRoot'; Path = 'C:\FSTMP' }, @{ Name = 'SecondaryTempRoot'; Path = 'C:\FSTMP' }),
        @(@{ Name = 'TempRoot'; Path = 'C:\FSTMP' }, @{ Name = 'MountJunctionPath'; Path = 'C:\FSTMP\mount' })
    )) {
        $threw = $false
        try { Assert-DokanDistinctDirectoryPaths -Entries $overlapPair } catch { $threw = ($_.Exception.Message -match 'must not overlap') }
        if (-not $threw) { throw 'Assert-DokanDistinctDirectoryPaths failed to reject overlapping paths' }
    }

    $emptyTestDir = Join-Path -Path $ifsTmpDir -ChildPath 'empty_guard'
    Assert-DokanDirectoryEmptyOrMissing -Path $emptyTestDir -ParameterName 'MountJunctionPath'
    New-Item -ItemType Directory -Force -Path $emptyTestDir | Out-Null
    Assert-DokanDirectoryEmptyOrMissing -Path $emptyTestDir -ParameterName 'MountJunctionPath'
    Write-Utf8File -Path (Join-Path $emptyTestDir 'user_file.txt') -Content 'keep'
    $threw = $false
    try { Assert-DokanDirectoryEmptyOrMissing -Path $emptyTestDir -ParameterName 'MountJunctionPath' } catch { $threw = ($_.Exception.Message -match 'must be an empty directory') }
    if (-not $threw) { throw 'Assert-DokanDirectoryEmptyOrMissing accepted a non-empty directory' }

    $scratchOwnedDir = Join-Path -Path $ifsTmpDir -ChildPath 'scratch_owned'
    Initialize-DokanOwnedScratchDirectory -Path $scratchOwnedDir -ParameterName 'SecondaryTempRoot'
    if (-not (Test-Path -LiteralPath (Join-Path $scratchOwnedDir '.dokan_test_scratch') -PathType Leaf)) {
        throw 'Initialize-DokanOwnedScratchDirectory did not create marker file'
    }
    Write-Utf8File -Path (Join-Path $scratchOwnedDir 'extra.txt') -Content 'scratch'
    Initialize-DokanOwnedScratchDirectory -Path $scratchOwnedDir -ParameterName 'SecondaryTempRoot'
    $threw = $false
    try { Initialize-DokanOwnedScratchDirectory -Path $emptyTestDir -ParameterName 'SecondaryTempRoot' } catch { $threw = ($_.Exception.Message -match 'dokan_test_scratch') }
    if (-not $threw) { throw 'Initialize-DokanOwnedScratchDirectory accepted non-empty directory without marker' }

    # Reset-DokanCleanDirectory --cleanup-dir refusal vs ERROR_ACCESS_DENIED recovery
    $stubCleanupDir = Join-Path -Path $ifsTmpDir -ChildPath 'stub_cleanup_target'
    New-Item -ItemType Directory -Force -Path $stubCleanupDir | Out-Null
    $stubRefuseExe = Join-Path -Path $ifsTmpDir -ChildPath 'stub_fstest_refuse.ps1'
    Write-Utf8File -Path $stubRefuseExe -Content @"
Write-Output 'Error: Refused unsafe --cleanup-dir target "x": Refusing to clean up protected system directory'
`$global:LASTEXITCODE = 2
"@
    $refusedClean = $false
    try { Reset-DokanCleanDirectory -Path $stubCleanupDir -FsTestExe $stubRefuseExe } catch { $refusedClean = ($_.Exception.Message -match 'refused unsafe cleanup target') }
    if (-not $refusedClean) { throw 'Reset-DokanCleanDirectory did not fail fast on unsafe-target refusal' }

    $stubDeniedCountFile = Join-Path -Path $ifsTmpDir -ChildPath 'stub_denied_count.txt'
    $stubDeniedExe = Join-Path -Path $ifsTmpDir -ChildPath 'stub_fstest_denied.ps1'
    Write-Utf8File -Path $stubDeniedExe -Content @"
`$countFile = '$($stubDeniedCountFile.Replace("'", "''"))'
`$n = if ([System.IO.File]::Exists(`$countFile)) { [int]([System.IO.File]::ReadAllText(`$countFile).Trim()) + 1 } else { 1 }
[System.IO.File]::WriteAllText(`$countFile, "`$n", [System.Text.UTF8Encoding]::new(`$false))
if (`$n -eq 1) {
    Write-Output 'Error: Refused unsafe --cleanup-dir target "x": Failed to open cleanup target ''x'': ERROR_ACCESS_DENIED (5 / 0x5): Access is denied.'
    `$global:LASTEXITCODE = 2
} else {
    `$global:LASTEXITCODE = 0
}
"@
    Reset-DokanCleanDirectory -Path $stubCleanupDir -FsTestExe $stubDeniedExe
    if ([int]([System.IO.File]::ReadAllText($stubDeniedCountFile).Trim()) -ne 2) {
        throw 'Reset-DokanCleanDirectory did not recover and retry on ERROR_ACCESS_DENIED open failure'
    }

    # Reset-DokanCleanDirectory safe non-following cleanup & reparse-point refusal
    $cleanRoot = Join-Path -Path $ifsTmpDir -ChildPath 'clean_test'
    $protectedTarget = Join-Path -Path $ifsTmpDir -ChildPath 'link_target'
    $sentinelFile = Join-Path -Path $protectedTarget -ChildPath 'keep.txt'
    New-Item -ItemType Directory -Force -Path $protectedTarget | Out-Null
    Write-Utf8File -Path $sentinelFile -Content 'do-not-delete'
    New-Item -ItemType Directory -Force -Path (Join-Path $cleanRoot 'sub') | Out-Null
    Write-Utf8File -Path (Join-Path $cleanRoot 'sub/drop.txt') -Content 'bye'
    $nestedLink = Join-Path -Path $cleanRoot -ChildPath 'nested_link'
    $topLink = Join-Path -Path $ifsTmpDir -ChildPath 'top_link'
    $createdLinks = $false
    try {
        if ($env:OS -eq 'Windows_NT') {
            New-Item -ItemType Junction -Path $nestedLink -Target $protectedTarget -ErrorAction Stop | Out-Null
            New-Item -ItemType Junction -Path $topLink -Target $protectedTarget -ErrorAction Stop | Out-Null
        } else {
            New-Item -ItemType SymbolicLink -Path $nestedLink -Target $protectedTarget -ErrorAction Stop | Out-Null
            New-Item -ItemType SymbolicLink -Path $topLink -Target $protectedTarget -ErrorAction Stop | Out-Null
        }
        $createdLinks = $true
    } catch {
        Write-Verbose "Skipping symlink/junction creation in non-elevated environment: $($_.Exception.Message)"
    }
    Reset-DokanCleanDirectory -Path $cleanRoot
    if (-not (Test-Path -LiteralPath $cleanRoot -PathType Container) -or
        @(Get-ChildItem -LiteralPath $cleanRoot -Force).Count -ne 0) {
        throw 'Reset-DokanCleanDirectory did not leave an empty directory'
    }
    if ($createdLinks) {
        if (-not [System.IO.File]::Exists($sentinelFile)) {
            throw 'Reset-DokanCleanDirectory followed a nested reparse point and deleted target contents'
        }
        $refusedTopLink = $false
        try { Reset-DokanCleanDirectory -Path $topLink } catch { $refusedTopLink = ($_.Exception.Message -match 'reparse point') }
        if (-not $refusedTopLink -or -not [System.IO.File]::Exists($sentinelFile)) {
            throw 'Reset-DokanCleanDirectory failed to refuse a top-level reparse point'
        }
        [System.IO.Directory]::Delete($topLink, $false)
    }

    $fakeBinDir = Join-Path -Path $ifsTmpDir -ChildPath 'fake_bins'
    New-Item -ItemType Directory -Force -Path $fakeBinDir | Out-Null
    $fakeExe1 = Join-Path -Path $fakeBinDir -ChildPath 'mirror_x64.exe'
    $fakeExeMissing = Join-Path -Path $fakeBinDir -ChildPath 'mirror_x86.exe'
    Write-Utf8File -Path $fakeExe1 -Content 'stub'
    $canonicalExe1 = (Resolve-Path -LiteralPath $fakeExe1).ProviderPath
    $autoDetected = Resolve-DokanTestExecutables `
        -ParameterName 'Mirrors' `
        -ExplicitPaths @() `
        -WasExplicitlyBound $false `
        -DefaultCandidates @($fakeExe1, $fakeExeMissing)
    if ($autoDetected.Count -ne 1 -or $autoDetected[0] -ne $canonicalExe1) {
        throw 'Resolve-DokanTestExecutables unbound auto-detection failed'
    }
    Push-Location -LiteralPath $fakeBinDir
    try {
        $explicitRel = Resolve-DokanTestExecutables `
            -ParameterName 'Mirrors' `
            -ExplicitPaths @('mirror_x64.exe') `
            -WasExplicitlyBound $true `
            -DefaultCandidates @($fakeExeMissing)
        if ($explicitRel.Count -ne 1 -or $explicitRel[0] -ne $canonicalExe1) {
            throw "Resolve-DokanTestExecutables did not return canonical path for relative input: $($explicitRel -join ',')"
        }
    } finally {
        Pop-Location
    }
    foreach ($badExeCase in @(
        @{ Explicit = @(); Bound = $true; Defaults = @($fakeExe1) },
        @{ Explicit = @($fakeExeMissing); Bound = $true; Defaults = @($fakeExe1) },
        @{ Explicit = @(); Bound = $false; Defaults = @($fakeExeMissing) }
    )) {
        $threw = $false
        try {
            [void](Resolve-DokanTestExecutables `
                -ParameterName 'Mirrors' `
                -ExplicitPaths $badExeCase.Explicit `
                -WasExplicitlyBound $badExeCase.Bound `
                -DefaultCandidates $badExeCase.Defaults)
        } catch { $threw = $true }
        if (-not $threw) { throw 'Resolve-DokanTestExecutables unexpectedly accepted missing/empty binaries' }
    }

    $sampleCfgs = @(
        @{ Name = 'drive'; Target = 't1' },
        @{ Name = 'netUnc'; Target = 't2' }
    )
    if ((Select-DokanTestConfigs -Configs $sampleCfgs).Count -ne 2 -or
        (Select-DokanTestConfigs -Configs $sampleCfgs -ConfigNames @('netUnc')).Count -ne 1 -or
        (Select-DokanTestConfigs -Configs $sampleCfgs -ConfigNames @('netUnc'))[0].Name -ne 'netUnc') {
        throw 'Select-DokanTestConfigs valid selection failed'
    }
    $threw = $false
    try { [void](Select-DokanTestConfigs -Configs $sampleCfgs -ConfigNames @('bogus')) } catch { $threw = $true }
    if (-not $threw) { throw 'Select-DokanTestConfigs accepted unknown config name' }

    $fakeRepo = Join-Path -Path $ifsTmpDir -ChildPath 'fake_repo'
    $fakeFsTestBin = [System.IO.Path]::Combine($fakeRepo, 'tests', 'fstest', 'build', 'bin', 'Release', 'dokan_fstest.exe')
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $fakeFsTestBin) | Out-Null
    Write-Utf8File -Path $fakeFsTestBin -Content 'stub'
    if ((Find-DokanFsTestExe -RepoRoot $fakeRepo) -ne $fakeFsTestBin -or
        (Find-DokanFsTestExe -RepoRoot $fakeRepo -FsTestExe $fakeExe1) -ne $fakeExe1 -or
        (Find-DokanFsTestExe -RepoRoot $fakeRepo -FsTestExe $fakeExeMissing) -ne '' -or
        (Find-DokanFsTestExe -RepoRoot $fakeBinDir) -ne '') {
        throw 'Find-DokanFsTestExe lookup behavior failed'
    }

    foreach ($harnessSpec in @(
        @{
            Path           = 'samples/memfs_test.ps1'
            RequiredParams = @('Memfs', 'ConfigNames', 'DriveLetter', 'SecondaryTempRoot', 'IfsTestCredential', 'SkipFsx', 'SkipFsTest', 'SkipIfsTest')
        },
        @{
            Path           = 'samples/mirror_test.ps1'
            RequiredParams = @('Mirrors', 'ConfigNames', 'DriveLetter', 'TempRoot', 'SecondaryTempRoot', 'MountJunctionPath', 'IfsTestCredential', 'SkipFsx', 'SkipFsTest', 'SkipIfsTest')
        }
    )) {
        $hPath = (Resolve-Path $harnessSpec.Path).Path
        $hAst = [System.Management.Automation.Language.Parser]::ParseFile($hPath, [ref]$null, [ref]$null)
        $paramNames = @($hAst.ParamBlock.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath })
        foreach ($reqParam in $harnessSpec.RequiredParams) {
            if ($paramNames -notcontains $reqParam) {
                throw "$($harnessSpec.Path) is missing expected parameter -$reqParam"
            }
        }
        $threw = $false
        try { & $hPath -SkipFsx -SkipFsTest -SkipIfsTest } catch { $threw = ($_.Exception.Message -match 'At least one test suite') }
        if (-not $threw) {
            throw "$($harnessSpec.Path) did not reject combining -SkipFsx, -SkipFsTest, and -SkipIfsTest"
        }
    }

    # 5. Find-IfsTestCreateProcFailure (single-pass scanner wrapper)
    foreach ($emptyInput in @(@(), $null, 'single line')) {
        $r = Find-IfsTestCreateProcFailure -OutputLines $emptyInput
        if ($r.Guarded.Count -ne 0 -or $r.Other.Count -ne 0) { throw 'Empty/null/scalar case failed' }
    }
    $rOther = Find-IfsTestCreateProcFailure -OutputLines @(
        '--------------------------------------------------',
        '1Test         :SetDaclSecurityTest',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        'Test         :SetOwnerSecurityTest',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        'Test         :DirectoryTraverseTest',
        'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)',
        'Test         :LockKeyTest',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)',
        'Description  :IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE repeated'
    )
    if ($rOther.Guarded.Count -ne 0 -or $rOther.Other.Count -ne 1 -or $rOther.Other[0] -notmatch '^LockKeyTest:') {
        throw 'Non-guarded LockKeyTest case failed'
    }
    $rGuarded = Find-IfsTestCreateProcFailure -OutputLines @(
        '1Test         :SetOwnerSecurityTest',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)',
        'Description  :IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE duplicate',
        'Test         :DirectoryTraverseTest',
        'Status       :C0000095 ()'
    )
    if ($rGuarded.Guarded.Count -ne 2 -or $rGuarded.Other.Count -ne 0 -or
        $rGuarded.Guarded[0] -notmatch '^SetOwnerSecurityTest:' -or
        $rGuarded.Guarded[1] -notmatch '^DirectoryTraverseTest:') {
        throw 'Guarded deduplication/ordering case failed'
    }
    $rUnknown = Find-IfsTestCreateProcFailure -OutputLines @(
        'Test         :LockKeyTest',
        '--------------------------------------------------',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)'
    )
    if ($rUnknown.Guarded.Count -ne 1 -or $rUnknown.Guarded[0] -notmatch '^<unknown>:') {
        throw 'Unknown fail-closed case failed'
    }
    $rBlankReset = Find-IfsTestCreateProcFailure -OutputLines @(
        'Test         :LockKeyTest',
        'Group        :FileLocking',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)'
    )
    if ($rBlankReset.Guarded.Count -ne 1 -or $rBlankReset.Other.Count -ne 0 -or $rBlankReset.Guarded[0] -notmatch '^<unknown>:') {
        throw 'Blank-line reset fail-closed case failed'
    }
    $rIndentedDesc = Find-IfsTestCreateProcFailure -OutputLines @(
        'Test         :SetOwnerSecurityTest',
        'Group        :Security',
        'Description  :Details',
        '              Test :LockKeyTest',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)'
    )
    if ($rIndentedDesc.Guarded.Count -ne 1 -or $rIndentedDesc.Other.Count -ne 0 -or $rIndentedDesc.Guarded[0] -notmatch '^SetOwnerSecurityTest:') {
        throw 'Indented Test: inside Description hijacked Find-IfsTestCreateProcFailure'
    }

    # 6. JSON loader checks
    $parsedJson = ConvertFrom-IfsTestJson -Json '{"a": 1, "b": true, "arr": ["x"], "empty": [], "nil": null}'
    if ($parsedJson['a'] -ne 1 -or $parsedJson['b'] -ne $true -or @($parsedJson['arr']).Count -ne 1 -or
        $parsedJson['arr'][0] -ne 'x' -or @($parsedJson['empty']).Count -ne 0 -or $null -ne $parsedJson['nil']) {
        throw 'ConvertFrom-IfsTestJson valid object case failed'
    }
    foreach ($badJson in @('', '   ', '{not valid json', '{} trailing', "$([char]0xFEFF){}")) {
        $threw = $false
        try { [void](ConvertFrom-IfsTestJson -Json $badJson) } catch { $threw = $true }
        if (-not $threw) { throw "ConvertFrom-IfsTestJson unexpectedly accepted: $badJson" }
    }

    # 7. Single-pass IFSTest verbose output parser quirks
    $sampleOutput = @(
        '--------------------------------------------------',
        '+++Microsoft (R) Installable File System Test+++',
        '--------------------------------------------------',
        '',
        '1Test         :SetDaclSecurityTest',
        'Group        :Security',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        'Test         :Security',
        'Group        :Security',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)',
        '',
        'Test         :FileInformation',
        'Group        :FileInformation',
        'Status       :C0000012 (IFSTEST_TEST_SETUP_NTAPI_FAILURE)',
        'Description  :{Msg# FileInfo!util!19} Failure to create file',
        '              \comp.dat required by this test group.',
        '',
        'Test         :TimeStampTest',
        'Group        :TimeGroup',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        'Test         :TimeStampTest',
        'Group        :TimeGroup',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        'Test         :TimeStampTest',
        'Group        :TimeGroup',
        'Status       :C000001C (IFSTEST_TEST_FILE_TIME_ERROR)',
        'TestVariant  :00000002',
        'Description  :{Msg# FileInfo!timestamp!25} ChangeTime mismatch',
        '              TimeStampOperation: SetReparsePoint',
        '              Test :not a new test header',
        '              Caller line number: 741',
        '',
        'Test         :TimeGroup',
        'Group        :TimeGroup',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)',
        '',
        'Test         :DeleteOnLastCloseTest',
        'Group        :CloseCleanupDelete',
        'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)',
        'LastNtStatus     :C0000056 STATUS_DELETE_PENDING',
        'ExpectedNtStatus :00000000 STATUS_SUCCESS',
        'TestVariant  :00000001',
        'Description  :Variant 1 failure',
        '',
        'Test         :DeleteOnLastCloseTest',
        'Group        :CloseCleanupDelete',
        'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)',
        'TestVariant  :00000002',
        'Description  :Variant 2 failure',
        '',
        'Test         :CloseCleanupDelete',
        'Group        :CloseCleanupDelete',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)',
        '',
        'Test         :',
        'Group        :IfsTestRtl',
        'Status       :4000000C (IFSTEST_INFO_PROBLEM_IN_CLEANUP)',
        'LastNtStatus     :C0000056 STATUS_DELETE_PENDING',
        'ExpectedNtStatus :00000000 STATUS_SUCCESS',
        'Description  :Could not delete \delolc1.dat',
        '',
        'Test         :LockOplockBreakTest',
        'Group        :OpLocks',
        'Status       :40000008 (IFSTEST_INFO_EXTRA)',
        'SystemText   :ABC123',
        'Description  :Process D failure',
        '',
        'Test         :',
        'Group        :',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        'Description  :{Msg# oplocks!stinfbrk!18} Acknowledge of break from',
        '              Batch Oplock to Level 2 did not return pending.',
        '',
        'Test         :OpLocks',
        'Group        :OpLocks',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)',
        '',
        'Test         :DataImageCoherencyTest',
        'Group        :SectionsCaching',
        'Status       :C0000010 ()',
        'Description  :Failure while getting statistics.',
        '',
        'Test         :UnknownCodeTest',
        'Group        :SectionsCaching',
        'Status       :80001234 (CUSTOM_UNKNOWN)',
        '',
        'Test         :SectionsCaching',
        'Group        :SectionsCaching',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $parsed = ConvertFrom-IfsTestOutput -OutputLines $sampleOutput
    if ($parsed.Tests.Count -ne 8 -or $parsed.CleanupWarnings.Count -ne 1 -or
        $parsed.IncompleteGroups.Count -ne 0 -or $parsed.MalformedBlocks.Count -ne 0) {
        throw "ConvertFrom-IfsTestOutput counts mismatch: tests=$($parsed.Tests.Count) cleanups=$($parsed.CleanupWarnings.Count) incomplete=$($parsed.IncompleteGroups.Count)"
    }
    if (-not $parsed.TestsById.Contains('OpLocks.OplockSetInfoBreakTest') -or
        $parsed.TestsById['OpLocks.OplockSetInfoBreakTest'].Passed -or
        $parsed.TestsById['OpLocks.OplockSetInfoBreakTest'].FailureStatuses[0] -ne 'E0000018') {
        throw 'OplockSetInfoBreakTest malformed stinfbrk!18 normalization failed'
    }

    # Negative/fail-closed checks for stinfbrk!18 normalization:
    # (a) Different Msg# with blank Test/Group still lands in MalformedBlocks.
    $badMsg = ConvertFrom-IfsTestOutput -OutputLines @(
        'Test         :',
        'Group        :',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        'Description  :{Msg# oplocks!stinfbrk!19} Acknowledge of break from',
        '              Batch Oplock to Level 2 did not return pending.'
    )
    if ($badMsg.MalformedBlocks.Count -ne 1 -or $badMsg.TestsById.Contains('OpLocks.OplockSetInfoBreakTest')) {
        throw 'Non-stinfbrk!18 blank block must remain malformed'
    }
    # (b) Missing Group field (not explicitly blank Group:) still lands in MalformedBlocks.
    $missingGroup = ConvertFrom-IfsTestOutput -OutputLines @(
        'Test         :',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        'Description  :{Msg# oplocks!stinfbrk!18} Acknowledge of break from',
        '              Batch Oplock to Level 2 did not return pending.'
    )
    if ($missingGroup.MalformedBlocks.Count -ne 1 -or $missingGroup.TestsById.Contains('OpLocks.OplockSetInfoBreakTest')) {
        throw 'Missing-Group stinfbrk!18 block must remain malformed'
    }
    # (c) Blank stinfbrk!18 block with CreateProc failure must stay unmaskable (never XFAIL).
    $cpStinf = ConvertFrom-IfsTestOutput -OutputLines @(
        'Test         :',
        'Group        :',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        'SystemText   :IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE',
        'Description  :{Msg# oplocks!stinfbrk!18} Acknowledge of break from',
        '              Batch Oplock to Level 2 did not return pending.',
        'Test         :OpLocks',
        'Group        :OpLocks',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $stinfBaseline = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target 'memfs_drive' -OsBuild 20348 -Arch 'x64'
    $evCpStinf = Invoke-IfsTestEvaluation -ParsedOutput $cpStinf -ResolvedBaseline $stinfBaseline -FailurePolicy 'warn' -IsFilteredRun
    if ($evCpStinf.ExitCode -ne 1 -or -not $evCpStinf.Tests[0].Unmaskable) {
        throw "stinfbrk!18 with CreateProc failure must remain unmaskable exit 1: exit=$($evCpStinf.ExitCode)"
    }
    # (d) Raw (non-synthetic) E0000018 on a named record must be rejected as malformed (exit 2).
    $rawSynth = ConvertFrom-IfsTestOutput -OutputLines @(
        'Test         :OplockSetInfoBreakTest',
        'Group        :OpLocks',
        'Status       :E0000018 (RAW_COLLISION)',
        'Test         :OpLocks',
        'Group        :OpLocks',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evRawSynth = Invoke-IfsTestEvaluation -ParsedOutput $rawSynth -ResolvedBaseline $stinfBaseline -FailurePolicy 'enforce' -IsFilteredRun
    if ($rawSynth.MalformedBlocks.Count -ne 1 -or $evRawSynth.ExitCode -ne 2) {
        throw "Raw E0000018 collision must fail closed as malformed exit 2: mal=$($rawSynth.MalformedBlocks.Count) exit=$($evRawSynth.ExitCode)"
    }
    if (-not $parsed.TestsById.Contains('Security.SetDaclSecurityTest') -or
        -not $parsed.TestsById['Security.SetDaclSecurityTest'].Passed) {
        throw 'Leading-digit 1Test parse failed'
    }
    if (-not $parsed.TestsById.Contains('FileInformation.FileInformation') -or
        $parsed.TestsById['FileInformation.FileInformation'].Passed -or
        $parsed.TestsById['FileInformation.FileInformation'].FailureStatuses[0] -ne 'C0000012') {
        throw 'FileInformation.FileInformation C0000012 group-setup failure parse failed'
    }
    $tsRec = $parsed.TestsById['TimeGroup.TimeStampTest']
    if ($tsRec.BlockCount -ne 3 -or $tsRec.FailedBlockCount -ne 1 -or $tsRec.Passed -or
        $tsRec.Diagnostics[0] -notmatch 'TimeStampOperation: SetReparsePoint') {
        throw 'TimeStampTest multi-block / continuation parse failed'
    }
    $delRec = $parsed.TestsById['CloseCleanupDelete.DeleteOnLastCloseTest']
    if ($delRec.BlockCount -ne 2 -or $delRec.FailedBlockCount -ne 2 -or $delRec.Diagnostics.Count -ne 2) {
        throw 'DeleteOnLastCloseTest multi-variant parse failed'
    }
    if ($parsed.TestsById['OpLocks.LockOplockBreakTest'].Passed -or
        $parsed.TestsById['SectionsCaching.DataImageCoherencyTest'].Passed -or
        $parsed.TestsById['SectionsCaching.UnknownCodeTest'].Passed) {
        throw 'Non-00000000 statuses must fail closed'
    }

    # 8. Committed manifests validation, cross-file inheritance, and AST -t/-g/$Configs cross-check
    $threw = $false
    try { [void](Test-IfsTestBaselineManifest -Path 'tests/ifstest/baselines/dokan_common.json') } catch { $threw = $true }
    if (-not $threw) { throw 'Abstract-only dokan_common.json should fail Test-IfsTestBaselineManifest without -AllowAbstractOnly' }
    $commonVal = Test-IfsTestBaselineManifest -Path 'tests/ifstest/baselines/dokan_common.json' -AllowAbstractOnly
    if ($commonVal.TargetCount -ne 1 -or $commonVal.ConcreteCount -ne 0) {
        throw "Unexpected dokan_common.json counts: targets=$($commonVal.TargetCount) concrete=$($commonVal.ConcreteCount)"
    }
    $memfsVal = Test-IfsTestBaselineManifest -Path 'tests/ifstest/baselines/dokan_memfs.json'
    $mirrorVal = Test-IfsTestBaselineManifest -Path 'tests/ifstest/baselines/dokan_mirror.json'
    if ($memfsVal.ConcreteCount -ne 1 -or $mirrorVal.ConcreteCount -ne 6) {
        throw "Unexpected concrete target counts: memfs=$($memfsVal.ConcreteCount) mirror=$($mirrorVal.ConcreteCount)"
    }

    $memfsAuto = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target '' -OsBuild 20348 -Arch 'x64'
    if ($memfsAuto.Target -ne 'memfs_drive' -or
        @($memfsAuto.ExpectedGroups).Count -ne 14 -or
        @($memfsAuto.ActiveEntries.Keys).Count -ne 30 -or
        -not $memfsAuto.ActiveEntries.Contains('FileInformation.StatInformationTest') -or
        -not $memfsAuto.ActiveEntries.Contains('FileInformation.EndOfFileInformationTest') -or
        -not $memfsAuto.ActiveEntries.Contains('CloseCleanupDelete.UpdateOnCloseTest') -or
        -not $memfsAuto.ActiveEntries.Contains('OpenCreateGeneral.OpenVolumeTest') -or
        -not $memfsAuto.ActiveEntries.Contains('SectionsCaching.MaintainSectionMappingTest')) {
        throw "memfs_drive 20348 resolution mismatch: target=$($memfsAuto.Target) groups=$(@($memfsAuto.ExpectedGroups).Count) entries=$(@($memfsAuto.ActiveEntries.Keys).Count)"
    }
    $memfs2016 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target 'memfs_drive' -OsBuild 14393 -Arch 'x86'
    $memfs2025 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target 'memfs_drive' -OsBuild 26100 -Arch 'x64'
    $memfs26300 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target 'memfs_drive' -OsBuild 26300 -Arch 'x64'
    if ($memfs2016.ActiveEntries.Contains('FileInformation.StatInformationTest') -or
        $memfs2025.ActiveEntries.Contains('FileInformation.StatInformationTest') -or
        $memfs26300.ActiveEntries.Contains('FileInformation.StatInformationTest') -or
        @($memfs2016.ActiveEntries.Keys).Count -ne 29 -or
        @($memfs2025.ActiveEntries.Keys).Count -ne 29) {
        throw 'StatInformationTest os_min_build/os_max_build predicate failed'
    }
    if ($memfs2025.ActiveEntries.Contains('ChangeNotification.NotificationCleanupAttribTest') -or
        $memfs2025.ActiveEntries.Contains('CloseCleanupDelete.UpdateOnCloseDirTest') -or
        -not $memfs26300.ActiveEntries.Contains('ChangeNotification.NotificationCleanupAttribTest') -or
        -not $memfs26300.ActiveEntries.Contains('CloseCleanupDelete.UpdateOnCloseDirTest') -or
        @($memfs26300.ActiveEntries.Keys).Count -ne 31) {
        throw "memfs_drive 26300 os_min_build=26300 predicate failed (count=$(@($memfs26300.ActiveEntries.Keys).Count))"
    }
    $memfsNotif = $memfs26300.ActiveEntries['ChangeNotification.NotificationCleanupAttribTest']
    $memfsDirTime = $memfs26300.ActiveEntries['CloseCleanupDelete.UpdateOnCloseDirTest']
    if (-not $memfsNotif.AllowXpass -or (($memfsNotif.ExpectedStatuses -join ',') -ne 'C0000046') -or
        -not $memfsDirTime.AllowXpass -or (($memfsDirTime.ExpectedStatuses -join ',') -ne 'C000001C') -or
        (($memfsDirTime.ExpectedVariants -join ',') -ne '00000003')) {
        throw 'memfs_drive 26300 LastAccess xfail entry fields mismatch'
    }
    $mirror2019 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_mirror.json' -Target 'mirror_drive' -OsBuild 17763 -Arch 'x64'
    $mirror2022 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_mirror.json' -Target 'mirror_drive' -OsBuild 20348 -Arch 'x64'
    $mirror2025 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_mirror.json' -Target 'mirror_drive' -OsBuild 26100 -Arch 'x64'
    $mirror26300 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_mirror.json' -Target 'mirror_drive' -OsBuild 26300 -Arch 'x64'
    foreach ($mr in @($mirror2019, $mirror2022, $mirror2025, $mirror26300)) {
        if (-not $mr.ActiveEntries.Contains('StreamEnhancements.StreamNotifySizeTest')) {
            throw 'mirror StreamNotifySizeTest should be active across builds (#1555)'
        }
        $sns = $mr.ActiveEntries['StreamEnhancements.StreamNotifySizeTest']
        if (-not $sns.AllowXpass -or (($sns.ExpectedStatuses -join ',') -ne 'C0000046')) {
            throw 'mirror StreamNotifySizeTest must pin C0000046 with allow_xpass=true'
        }
    }
    if ($mirror2025.ActiveEntries.Contains('ChangeNotification.NotificationCleanupAttribTest') -or
        -not $mirror26300.ActiveEntries.Contains('ChangeNotification.NotificationCleanupAttribTest') -or
        $mirror26300.ActiveEntries.Contains('CloseCleanupDelete.UpdateOnCloseDirTest')) {
        throw 'mirror_drive 26300 LastAccess predicate failed'
    }
    # Keep standalone os_max_build (without os_min_build) covered.
    $maxOnlyPath = Join-Path $ifsTmpDir 'os_max_only.json'
    Write-Utf8File -Path $maxOnlyPath -Content '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000046"],"os_max_build":17763}}}}}'
    $maxOnly17763 = Resolve-IfsTestBaselineTarget -Path $maxOnlyPath -Target 't' -OsBuild 17763 -Arch 'x64'
    $maxOnly20348 = Resolve-IfsTestBaselineTarget -Path $maxOnlyPath -Target 't' -OsBuild 20348 -Arch 'x64'
    if (-not $maxOnly17763.ActiveEntries.Contains('A.B') -or $maxOnly20348.ActiveEntries.Contains('A.B')) {
        throw 'Standalone os_max_build=17763 predicate failed'
    }
    $juncRes = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_mirror.json' -Target 'mirror_junction' -OsBuild 20348 -Arch 'x64'
    if (@($juncRes.ExpectedGroups).Count -ne 14 -or
        -not $juncRes.ActiveEntries.Contains('FileInformation.FileInformation') -or
        $juncRes.ActiveEntries.Contains('FileInformation.SimpleRenameInformationTest') -or
        $juncRes.ActiveEntries.Contains('FileInformation.StatInformationTest') -or
        $juncRes.ActiveEntries.Contains('FileInformation.StreamStandardInformationTest') -or
        $juncRes.ActiveEntries.Contains('FileInformation.TimeStampTest') -or
        -not $juncRes.ActiveEntries.Contains('SectionsCaching.MaintainSectionMappingTest')) {
        throw 'mirror_junction inheritance / remove_xfails mismatch'
    }

    foreach ($pair in @(
        @{ Sample = 'samples/memfs_test.ps1'; Manifest = 'tests/ifstest/baselines/dokan_memfs.json' },
        @{ Sample = 'samples/mirror_test.ps1'; Manifest = 'tests/ifstest/baselines/dokan_mirror.json' }
    )) {
        $contract = Get-SampleIfsTestContract -Path $pair.Sample
        $rawManifest = Read-IfsTestBaselineManifest -Path $pair.Manifest
        $concreteTargets = Sort-IfsTestStringsOrdinal -Values @(
            foreach ($tn in @($rawManifest.Targets.Keys)) {
                if (-not $rawManifest.Targets[$tn].IsAbstract) { $tn }
            }
        )
        if (($concreteTargets -join ',') -ne ($contract.NonUncTargets -join ',')) {
            throw "Concrete targets in $($pair.Manifest) ($($concreteTargets -join ',')) != non-UNC targets in $($pair.Sample) ($($contract.NonUncTargets -join ','))"
        }
        foreach ($tn in $concreteTargets) {
            $res = Resolve-IfsTestBaselineTarget -Path $pair.Manifest -Target $tn -OsBuild 20348 -Arch 'x64'
            if (@($res.ExpectedGroups).Count -eq 0) {
                throw "$($pair.Manifest):$tn must define or inherit expected_groups"
            }
            foreach ($eg in @($res.ExpectedGroups)) {
                if ($contract.ExcludedGroups.Contains($eg)) {
                    throw "$($pair.Manifest):$tn lists expected group '$eg' excluded by -g in $($pair.Sample)"
                }
            }
            foreach ($tid in @($res.AllEntries.Keys)) {
                $parts = $tid.Split('.', 2)
                if ($contract.ExcludedGroups.Contains($parts[0])) {
                    throw "$($pair.Manifest):$tn baselines $tid whose group '$($parts[0])' is excluded by -g in $($pair.Sample)"
                }
                if ($contract.ExcludedTests.Contains($parts[1])) {
                    throw "$($pair.Manifest):$tn baselines $tid whose test '$($parts[1])' is excluded by -t in $($pair.Sample)"
                }
                if (-not (Test-IfsTestOrdinalContains -Items @($res.ExpectedGroups) -Value $parts[0])) {
                    throw "$($pair.Manifest):$tn baselines $tid whose group '$($parts[0])' is not listed in expected_groups"
                }
            }
        }
    }

    # 9. Synthetic manifests: extends_file, remove_xfails, expected_groups inheritance/override, cycles, schema rejections
    $baseJsonPath = Join-Path $ifsTmpDir 'base.json'
    $childJsonPath = Join-Path $ifsTmpDir 'child.json'
    $missingGrpJsonPath = Join-Path $ifsTmpDir 'missing_grp.json'
    $unmaskJsonPath = Join-Path $ifsTmpDir 'unmask.json'
    $cycA = Join-Path $ifsTmpDir 'cyc_a.json'
    $cycB = Join-Path $ifsTmpDir 'cyc_b.json'

    Write-Utf8File -Path $baseJsonPath -Content @'
{
  "schema_version": 1,
  "targets": {
    "base_abs": {
      "abstract": true,
      "expected_groups": ["FileInformation", "FileLocking"],
      "xfails": {
        "FileLocking.LockKeyTest": {
          "reason": "Transient C0000095 flake",
          "expected_statuses": ["C0000095"],
          "allow_xpass": true
        },
        "FileInformation.DetFailTest": {
          "reason": "Deterministic failure",
          "expected_statuses": ["C0000014"]
        },
        "FileInformation.RemovedInChildTest": {
          "reason": "Inherited then removed",
          "expected_statuses": ["C000001E"]
        },
        "FileInformation.ArchOnlyTest": {
          "reason": "x86 only",
          "expected_statuses": ["C000001E"],
          "arch": ["x86"]
        }
      }
    }
  }
}
'@
    Write-Utf8File -Path $childJsonPath -Content @'
{
  "schema_version": 1,
  "targets": {
    "child_concrete": {
      "extends_file": "base.json",
      "extends": "base_abs",
      "remove_xfails": ["FileInformation.RemovedInChildTest"],
      "xfails": {
        "FileInformation.DetFailTest": {
          "reason": "Child override reason",
          "expected_statuses": ["C0000014"]
        }
      }
    }
  }
}
'@
    Write-Utf8File -Path $missingGrpJsonPath -Content @'
{
  "schema_version": 1,
  "targets": {
    "child_concrete": {
      "extends_file": "base.json",
      "extends": "base_abs",
      "expected_groups": ["FileInformation", "FileLocking", "Security"],
      "remove_xfails": ["FileInformation.RemovedInChildTest"]
    }
  }
}
'@
    Write-Utf8File -Path $unmaskJsonPath -Content @'
{
  "schema_version": 1,
  "targets": {
    "unmask_concrete": {
      "extends_file": "base.json",
      "extends": "base_abs",
      "xfails": {
        "Security.SetOwnerSecurityTest": {
          "reason": "Testing unmaskable guard",
          "expected_statuses": ["C0000095"]
        }
      }
    }
  }
}
'@

    $childX64 = Resolve-IfsTestBaselineTarget -Path $childJsonPath -Target '' -OsBuild 20348 -Arch 'x64'
    $missingGrpX64 = Resolve-IfsTestBaselineTarget -Path $missingGrpJsonPath -Target '' -OsBuild 20348 -Arch 'x64'
    $unmaskX64 = Resolve-IfsTestBaselineTarget -Path $unmaskJsonPath -Target '' -OsBuild 20348 -Arch 'x64'
    if ($childX64.Target -ne 'child_concrete' -or
        (@($childX64.ExpectedGroups) -join ',') -ne 'FileInformation,FileLocking' -or
        (@($missingGrpX64.ExpectedGroups) -join ',') -ne 'FileInformation,FileLocking,Security' -or
        $childX64.ActiveEntries.Contains('FileInformation.RemovedInChildTest') -or
        $childX64.ActiveEntries.Contains('FileInformation.ArchOnlyTest') -or
        $childX64.ActiveEntries['FileInformation.DetFailTest'].Reason -ne 'Child override reason') {
        throw 'extends_file / expected_groups / remove_xfails / arch resolution failed'
    }
    $childX86 = Resolve-IfsTestBaselineTarget -Path $childJsonPath -Target 'child_concrete' -OsBuild 20348 -Arch 'x86'
    if (-not $childX86.ActiveEntries.Contains('FileInformation.ArchOnlyTest')) {
        throw 'arch predicate matching x86 failed'
    }

    Write-Utf8File -Path $cycA -Content '{"schema_version":1,"targets":{"a":{"extends_file":"cyc_b.json","extends":"b"}}}'
    Write-Utf8File -Path $cycB -Content '{"schema_version":1,"targets":{"b":{"extends_file":"cyc_a.json","extends":"a"}}}'
    $threw = $false
    try { [void](Resolve-IfsTestBaselineTarget -Path $cycA -Target 'a' -OsBuild 20348 -Arch 'x64') } catch { $threw = ($_.Exception.Message -match 'cycle') }
    if (-not $threw) { throw 'Cross-file inheritance cycle was not rejected' }

    $badManifests = @(
        '{"schema_version":2,"targets":{"t":{}}}',
        '{"schema_version":1,"extra":true,"targets":{"t":{}}}',
        '{"schema_version":1,"targets":{"t":{"unknown_field":1}}}',
        '{"schema_version":1,"targets":{"t":{"abstract":true}}}',
        '{"schema_version":1,"targets":{"t":{"extends_file":"base.json"}}}',
        '{"schema_version":1,"targets":{"t":{"remove_xfails":["A.B"]}}}',
        '{"schema_version":1,"targets":{"p":{"abstract":true},"t":{"extends":"p","remove_xfails":["A.B"]}}}',
        '{"schema_version":1,"targets":{"p":{"abstract":true,"xfails":{"A.B":{"reason":"r","expected_statuses":["C000001E"]}}},"t":{"extends":"p","remove_xfails":["A.B"],"xfails":{"A.B":{"reason":"r","expected_statuses":["C000001E"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"expected_groups":[]}}}',
        '{"schema_version":1,"targets":{"t":{"expected_groups":["Security","Security"]}}}',
        '{"schema_version":1,"targets":{"t":{"expected_groups":["IfsTestRtl"]}}}',
        '{"schema_version":1,"targets":{"t":{"expected_groups":["Bad.Group"]}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.*":{"reason":"r","expected_statuses":["C000001E"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"NoDot":{"reason":"r","expected_statuses":["C000001E"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r"}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":[]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["00000000"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["40000006"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["c0000014"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"expected_variants":[]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"expected_variants":["0000000a"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"expected_variants":["00000002","00000002"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"os_min_build":20348,"os_max_build":17763}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"arch":["mips"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"arch":["x64","x64"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014"],"gap":"GAP-01"}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B\n":{"reason":"r","expected_statuses":["C0000014"]}}}}}',
        '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014\n"]}}}}}'
    )
    $idxBad = 0
    foreach ($bm in $badManifests) {
        $idxBad++
        $p = Join-Path $ifsTmpDir "bad_$idxBad.json"
        Write-Utf8File -Path $p -Content $bm
        $threw = $false
        try { [void](Test-IfsTestBaselineManifest -Path $p) } catch { $threw = $true }
        if (-not $threw) { throw "Invalid manifest #$idxBad was unexpectedly accepted: $bm" }
    }

    # 10. Evaluation scenarios: exit codes 0, 1, 2 (zero/truncated/missing_groups/malformed), 3 (XPASS/UNOBSERVED), unmaskable C0000095
    $okLines = @(
        'Test         :PassTest',
        'Group        :FileInformation',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        'Test         :DetFailTest',
        'Group        :FileInformation',
        'Status       :C0000014 (IFSTEST_TEST_ALLOCATION_SIZE_ERROR)',
        '',
        'Test         :FileInformation',
        'Group        :FileInformation',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)',
        '',
        'Test         :LockKeyTest',
        'Group        :FileLocking',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        'Test         :FileLocking',
        'Group        :FileLocking',
        'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $parsedOk = ConvertFrom-IfsTestOutput -OutputLines $okLines
    $evOk = Invoke-IfsTestEvaluation -ParsedOutput $parsedOk -ResolvedBaseline $childX64 -RootPath 'M:\' -OsVersion '10.0.20348' -OsBuild 20348 -Arch 'x64' -DurationMs 1500
    if ($evOk.ExitCode -ne 0 -or $evOk.Summary.pass -ne 1 -or $evOk.Summary.xfail -ne 1 -or
        $evOk.Summary.xpass_allowed -ne 1 -or $evOk.Summary.fail -ne 0 -or
        @($evOk.UnobservedXfails).Count -ne 0 -or @($evOk.MissingGroups).Count -ne 0) {
        throw "Happy-path evaluation failed: exit=$($evOk.ExitCode) summary=$($evOk.Summary | ConvertTo-Json -Compress)"
    }

    # Missing expected group ALWAYS exits 2 on unfiltered runs (even under FailurePolicy=warn),
    # suppressed on -IsFilteredRun or when explicitly excluded via -ExcludedGroups (-g).
    $evMissingGroup = Invoke-IfsTestEvaluation -ParsedOutput $parsedOk -ResolvedBaseline $missingGrpX64 -RootPath 'M:\' -OsVersion '10.0.20348' -OsBuild 20348 -Arch 'x64' -DurationMs 1200
    $evMissingGroupWarn = Invoke-IfsTestEvaluation -ParsedOutput $parsedOk -ResolvedBaseline $missingGrpX64 -FailurePolicy 'warn'
    $evMissingGroupFilt = Invoke-IfsTestEvaluation -ParsedOutput $parsedOk -ResolvedBaseline $missingGrpX64 -IsFilteredRun
    $evMissingGroupExcl = Invoke-IfsTestEvaluation -ParsedOutput $parsedOk -ResolvedBaseline $missingGrpX64 -ExcludedGroups @('Security')
    if ($evMissingGroup.ExitCode -ne 2 -or (@($evMissingGroup.MissingGroups) -join ',') -ne 'Security' -or
        $evMissingGroupWarn.ExitCode -ne 2 -or $evMissingGroupFilt.ExitCode -ne 0 -or @($evMissingGroupFilt.MissingGroups).Count -ne 0 -or
        $evMissingGroupExcl.ExitCode -ne 0 -or @($evMissingGroupExcl.MissingGroups).Count -ne 0) {
        throw "Missing expected_groups gating failed: enforce=$($evMissingGroup.ExitCode) warn=$($evMissingGroupWarn.ExitCode) filt=$($evMissingGroupFilt.ExitCode) excl=$($evMissingGroupExcl.ExitCode)"
    }
    $missingTable = Format-IfsTestScorecardTable -Evaluation $evMissingGroup
    if ($missingTable -notmatch 'MissingGroups: 1' -or $missingTable -notmatch 'Missing Expected Groups \(1\):' -or $missingTable -notmatch '\[MISSING\] Security') {
        throw 'Missing expected groups console scorecard formatting failed'
    }

    # Unobserved active baseline entry fails with exit 3 on unfiltered runs, warns under
    # -XpassPolicy warn / -FailurePolicy warn / -IsFilteredRun, and is skipped when excluded via -t/-g.
    $unobsLines = @(
        'Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :LockKeyTest', 'Group        :FileLocking', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileLocking', 'Group        :FileLocking', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $parsedUnobs = ConvertFrom-IfsTestOutput -OutputLines $unobsLines
    $evUnobsFail = Invoke-IfsTestEvaluation -ParsedOutput $parsedUnobs -ResolvedBaseline $childX64 -XpassPolicy 'fail' -FailurePolicy 'enforce'
    $evUnobsXpW = Invoke-IfsTestEvaluation -ParsedOutput $parsedUnobs -ResolvedBaseline $childX64 -XpassPolicy 'warn' -FailurePolicy 'enforce'
    $evUnobsPolW = Invoke-IfsTestEvaluation -ParsedOutput $parsedUnobs -ResolvedBaseline $childX64 -XpassPolicy 'fail' -FailurePolicy 'warn'
    $evUnobsFilt = Invoke-IfsTestEvaluation -ParsedOutput $parsedUnobs -ResolvedBaseline $childX64 -XpassPolicy 'fail' -FailurePolicy 'enforce' -IsFilteredRun
    $evUnobsExclTest = Invoke-IfsTestEvaluation -ParsedOutput $parsedUnobs -ResolvedBaseline $childX64 -XpassPolicy 'fail' -FailurePolicy 'enforce' -ExcludedTests @('DetFailTest')
    if ($evUnobsFail.ExitCode -ne 3 -or @($evUnobsFail.UnobservedXfails).Count -ne 1 -or
        $evUnobsFail.UnobservedXfails[0] -ne 'FileInformation.DetFailTest' -or
        $evUnobsXpW.ExitCode -ne 0 -or $evUnobsXpW.Warnings.Count -lt 1 -or
        $evUnobsPolW.ExitCode -ne 0 -or $evUnobsPolW.Warnings.Count -lt 1 -or
        $evUnobsFilt.ExitCode -ne 0 -or -not $evUnobsFilt.IsFilteredRun -or
        $evUnobsExclTest.ExitCode -ne 0 -or @($evUnobsExclTest.UnobservedXfails).Count -ne 0) {
        throw "Unobserved entry gating failed: fail=$($evUnobsFail.ExitCode) xpW=$($evUnobsXpW.ExitCode) polW=$($evUnobsPolW.ExitCode) filt=$($evUnobsFilt.ExitCode) excl=$($evUnobsExclTest.ExitCode)"
    }
    $unobsTable = Format-IfsTestScorecardTable -Evaluation $evUnobsFail
    if ($unobsTable -notmatch 'Result: UNOBSERVED \(exit 3\)' -or $unobsTable -notmatch '\[UNOBSERVED\] FileInformation\.DetFailTest') {
        throw 'Unobserved scorecard table formatting failed'
    }

    # LockKeyTest C0000095 -> XFAIL (exit 0 on filtered run); LockKeyTest C000001E -> status mismatch FAIL (exit 1)
    $lk95 = @(
        'Test         :LockKeyTest', 'Group        :FileLocking', 'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)', '',
        'Test         :FileLocking', 'Group        :FileLocking', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evLk95 = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $lk95) -ResolvedBaseline $childX64 -IsFilteredRun
    if ($evLk95.ExitCode -ne 0 -or $evLk95.Summary.xfail -ne 1 -or $evLk95.Summary.fail -ne 0) {
        throw "LockKeyTest C0000095 XFAIL case failed (exit=$($evLk95.ExitCode))"
    }
    $lk1e = @(
        'Test         :LockKeyTest', 'Group        :FileLocking', 'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)', '',
        'Test         :FileLocking', 'Group        :FileLocking', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evLk1e = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $lk1e) -ResolvedBaseline $childX64 -IsFilteredRun
    if ($evLk1e.ExitCode -ne 1 -or $evLk1e.Summary.fail -ne 1 -or -not $evLk1e.Tests[0].StatusMismatch) {
        throw "LockKeyTest status-mismatch FAIL case failed (exit=$($evLk1e.ExitCode))"
    }

    # Disallowed XPASS -> exit 3 under xpass_policy=fail, exit 0 under xpass_policy=warn / FailurePolicy=warn
    $xpLines = @(
        'Test         :DetFailTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evXpFail = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $xpLines) -ResolvedBaseline $childX64 -XpassPolicy 'fail' -FailurePolicy 'enforce' -IsFilteredRun
    $evXpWarn = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $xpLines) -ResolvedBaseline $childX64 -XpassPolicy 'warn' -FailurePolicy 'enforce' -IsFilteredRun
    $evXpPolW = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $xpLines) -ResolvedBaseline $childX64 -XpassPolicy 'fail' -FailurePolicy 'warn' -IsFilteredRun
    if ($evXpFail.ExitCode -ne 3 -or $evXpWarn.ExitCode -ne 0 -or $evXpPolW.ExitCode -ne 0) {
        throw "XPASS policy exits failed: fail=$($evXpFail.ExitCode) warn=$($evXpWarn.ExitCode) polWarn=$($evXpPolW.ExitCode)"
    }

    # FAIL precedes XPASS (exit 1), and FailurePolicy=warn downgrades normal FAIL to 0
    $bothLines = @(
        'Test         :DetFailTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :NewRegressTest', 'Group        :FileInformation', 'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :LockKeyTest', 'Group        :FileLocking', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileLocking', 'Group        :FileLocking', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evBoth = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $bothLines) -ResolvedBaseline $childX64
    $evBothWarn = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $bothLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
    if ($evBoth.ExitCode -ne 1 -or $evBothWarn.ExitCode -ne 0 -or $evBothWarn.Warnings.Count -lt 1) {
        throw "FAIL precedence / FailurePolicy=warn case failed: enforce=$($evBoth.ExitCode) warn=$($evBothWarn.ExitCode)"
    }

    # Zero tests and truncated group ALWAYS exit 2 even under FailurePolicy=warn
    $evZero = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines @()) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
    $truncLines = @('Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)')
    $evTrunc = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $truncLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
    if ($evZero.ExitCode -ne 2 -or $evTrunc.ExitCode -ne 2 -or $evTrunc.IncompleteGroups[0] -ne 'FileInformation') {
        throw "Zero/truncated exit 2 guard failed: zero=$($evZero.ExitCode) trunc=$($evTrunc.ExitCode)"
    }

    # Unmaskable C0000095 on SetOwnerSecurityTest (even if baselined!) & orphaned <unknown> -> ALWAYS exit 1 even under FailurePolicy=warn
    $unmaskLines = @(
        'Test         :SetOwnerSecurityTest', 'Group        :Security', 'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)', '',
        'Test         :Security', 'Group        :Security', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evUnmask = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $unmaskLines) -ResolvedBaseline $unmaskX64 -FailurePolicy 'warn' -IsFilteredRun
    if ($evUnmask.ExitCode -ne 1 -or $evUnmask.Summary.fail -ne 1 -or -not $evUnmask.Tests[0].Unmaskable) {
        throw "Unmaskable SetOwnerSecurityTest C0000095 failed: exit=$($evUnmask.ExitCode)"
    }
    $orphan95 = @(
        'Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        '--------------------------------------------------',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)'
    )
    $evOrphan = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $orphan95) -ResolvedBaseline $unmaskX64 -FailurePolicy 'warn'
    if ($evOrphan.ExitCode -ne 1 -or $evOrphan.UnmaskableFailures.Count -lt 1) {
        throw "Unmaskable orphaned <unknown> C0000095 failed: exit=$($evOrphan.ExitCode)"
    }
    $guardedDescMention = @(
        'Test         :SetOwnerSecurityTest', 'Group        :Security', 'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)',
        'Description  :IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE in child helper', '',
        'Test         :Security', 'Group        :Security', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evGuardedDesc = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $guardedDescMention) -ResolvedBaseline $unmaskX64 -FailurePolicy 'warn'
    if ($evGuardedDesc.ExitCode -ne 1 -or $evGuardedDesc.Summary.total -ne 1 -or $evGuardedDesc.Summary.fail -ne 1 -or -not $evGuardedDesc.Tests[0].Unmaskable) {
        throw "Guarded description reconciliation failed: exit=$($evGuardedDesc.ExitCode) total=$($evGuardedDesc.Summary.total)"
    }
    $guardedSuffix = @(
        'Test         :SetOwnerSecurityTest (variant 1)', 'Group        :Security', 'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)', '',
        'Test         :Security', 'Group        :Security', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evGuardedSuffix = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $guardedSuffix) -ResolvedBaseline $unmaskX64 -FailurePolicy 'warn'
    if ($evGuardedSuffix.ExitCode -ne 1 -or -not $evGuardedSuffix.Tests[0].Unmaskable -or @($evGuardedSuffix.MalformedBlocks).Count -lt 1) {
        throw "Guarded suffixed Test name parity check failed: exit=$($evGuardedSuffix.ExitCode) mal=$(@($evGuardedSuffix.MalformedBlocks).Count)"
    }

    # 11. Scorecard table (<= 80 cols), JSON round-trip, malformed records, relative path resolution
    $tableText = Format-IfsTestScorecardTable -Evaluation $evBoth
    if ($tableText -notmatch 'HLK IFSTest Scorecard' -or $tableText -notmatch 'TOTAL' -or
        $tableText -notmatch 'Unexpected FAILURES' -or $tableText -notmatch 'Unexpected PASSES / XPASS') {
        throw 'Format-IfsTestScorecardTable missing expected sections'
    }
    foreach ($tLine in ($tableText -split "`n")) {
        if ($tLine -match '^(===|---|Group|TOTAL|FileInformation)' -and $tLine.Length -gt 80) {
            throw "Scorecard table line exceeded 80 columns ($($tLine.Length)): $tLine"
        }
    }

    $jsonOutPath = Join-Path $ifsTmpDir 'scorecard.json'
    Write-IfsTestScorecardJson -Path $jsonOutPath -Evaluation $evOk
    $rawJsonBytes = [System.IO.File]::ReadAllBytes($jsonOutPath)
    if ($rawJsonBytes.Length -ge 3 -and $rawJsonBytes[0] -eq 0xEF -and $rawJsonBytes[1] -eq 0xBB -and $rawJsonBytes[2] -eq 0xBF) {
        throw 'Write-IfsTestScorecardJson wrote a UTF-8 BOM'
    }
    $rawJsonText = [System.Text.UTF8Encoding]::new($false, $true).GetString($rawJsonBytes)
    if ($rawJsonText.IndexOf("`r") -ge 0 -or -not $rawJsonText.EndsWith("`n")) {
        throw 'Write-IfsTestScorecardJson did not use LF endings with trailing newline'
    }
    $roundTrip = ConvertFrom-IfsTestJson -Json $rawJsonText
    if ($roundTrip['schema_version'] -ne 1 -or $roundTrip['suite'] -ne 'hlk_ifstest' -or
        $roundTrip['filtered_run'] -ne $false -or
        $roundTrip['summary']['total'] -ne 3 -or $roundTrip['summary']['xpass_allowed'] -ne 1 -or
        $roundTrip['summary']['missing_groups'] -ne 0 -or @($roundTrip['missing_groups']).Count -ne 0 -or
        $roundTrip['summary']['malformed_blocks'] -ne 0 -or @($roundTrip['malformed_blocks']).Count -ne 0 -or
        @($roundTrip['tests']).Count -ne 3) {
        throw 'Write-IfsTestScorecardJson round-trip mismatch'
    }

    $malformedLines = @(
        'Test         :BrokenStatusTest', 'Group        :FileInformation', 'Status       :NOTHEX', '',
        'Test         :MissingStatusTest', 'Group        :FileInformation', '',
        'Test         :MissingGroupTest', 'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evMal = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $malformedLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn' -IsFilteredRun
    $malJsonPath = Join-Path $ifsTmpDir 'malformed.json'
    Write-IfsTestScorecardJson -Path $malJsonPath -Evaluation $evMal
    $malParsed = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($malJsonPath))
    if ($evMal.ExitCode -ne 2 -or @($evMal.IncompleteGroups).Count -ne 0 -or
        $malParsed['summary']['malformed_blocks'] -ne 3 -or @($malParsed['malformed_blocks']).Count -ne 3) {
        throw "Malformed block exit 2 / IncompleteGroups isolation failed: exit=$($evMal.ExitCode) incomp=$(@($evMal.IncompleteGroups).Count) mal=$($malParsed['summary']['malformed_blocks'])"
    }

    # Duplicate Status field cannot mask an earlier failure and fails closed (exit 2);
    # an empty 40000006 trailer (e.g. FileSystemControlVolume when all of its tests
    # are excluded via -t) is not malformed, but does not satisfy expected_groups;
    # null field collections do not dereference or inject bogus entries.
    $nullFields = ConvertFrom-IfsTestBlockFields -Fields $null
    if ($nullFields.FieldMap.Count -ne 0 -or @($nullFields.DuplicateErrors).Count -ne 0) {
        throw 'ConvertFrom-IfsTestBlockFields -Fields $null did not return empty results'
    }
    $dupStatusLines = @(
        'Test         :DupStatusTest', 'Group        :FileInformation',
        'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)',
        'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :FileSystemControlVolume', 'Group        :FileSystemControlVolume', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $parsedDup = ConvertFrom-IfsTestOutput -OutputLines $dupStatusLines
    $evDup = Invoke-IfsTestEvaluation -ParsedOutput $parsedDup -ResolvedBaseline $childX64 -FailurePolicy 'warn' -IsFilteredRun
    if ($parsedDup.TestsById['FileInformation.DupStatusTest'].Passed -or
        $evDup.ExitCode -ne 2 -or @($evDup.MalformedBlocks).Count -ne 1) {
        throw "Duplicate Status guard failed: passed=$($parsedDup.TestsById['FileInformation.DupStatusTest'].Passed) exit=$($evDup.ExitCode) mal=$(@($evDup.MalformedBlocks).Count)"
    }
    $emptyExpectedLines = @(
        'Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :DetFailTest', 'Group        :FileInformation', 'Status       :C0000014 (IFSTEST_TEST_ALLOCATION_SIZE_ERROR)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :FileLocking', 'Group        :FileLocking', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :FileSystemControlVolume', 'Group        :FileSystemControlVolume', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evEmptyExpected = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $emptyExpectedLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
    if ($evEmptyExpected.ExitCode -ne 2 -or (@($evEmptyExpected.MissingGroups) -join ',') -ne 'FileLocking' -or @($evEmptyExpected.MalformedBlocks).Count -ne 0) {
        throw "Empty expected_group 40000006 guard failed: exit=$($evEmptyExpected.ExitCode) missing=$(@($evEmptyExpected.MissingGroups) -join ',') mal=$(@($evEmptyExpected.MalformedBlocks).Count)"
    }
    $emptyNonExpectedLines = @(
        'Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :DetFailTest', 'Group        :FileInformation', 'Status       :C0000014 (IFSTEST_TEST_ALLOCATION_SIZE_ERROR)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :LockKeyTest', 'Group        :FileLocking', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileLocking', 'Group        :FileLocking', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)', '',
        'Test         :FileSystemControlVolume', 'Group        :FileSystemControlVolume', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evEmptyNonExpected = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $emptyNonExpectedLines) -ResolvedBaseline $childX64
    if ($evEmptyNonExpected.ExitCode -ne 0 -or @($evEmptyNonExpected.MalformedBlocks).Count -ne 0 -or @($evEmptyNonExpected.MissingGroups).Count -ne 0) {
        throw "Empty non-expected 40000006 trailer failed: exit=$($evEmptyNonExpected.ExitCode) mal=$(@($evEmptyNonExpected.MalformedBlocks).Count)"
    }

    # Variant pinning (expected_variants): matching variant -> XFAIL, wrong or missing variant -> FAIL.
    $varManifest = Join-Path $ifsTmpDir 'variant.json'
    Write-Utf8File -Path $varManifest -Content @'
{
  "schema_version": 1,
  "targets": {
    "var_target": {
      "expected_groups": ["FileInformation"],
      "xfails": {
        "FileInformation.TimeStampTest": {
          "reason": "Variant 00000002 only",
          "expected_statuses": ["C000001C"],
          "expected_variants": ["00000002"]
        },
        "FileInformation.FileInformation": {
          "reason": "Group setup failure",
          "expected_statuses": ["C0000012"]
        }
      }
    }
  }
}
'@
    $varBase = Resolve-IfsTestBaselineTarget -Path $varManifest -Target 'var_target' -OsBuild 20348 -Arch 'x64'
    $varOkLines = @(
        'Test         :TimeStampTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :TimeStampTest', 'Group        :FileInformation', 'Status       :C000001C (IFSTEST_TEST_FILE_TIME_ERROR)', 'TestVariant  :00000002 ', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evVarOk = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $varOkLines) -ResolvedBaseline $varBase -IsFilteredRun
    if ($evVarOk.ExitCode -ne 0 -or $evVarOk.Summary.xfail -ne 1 -or $evVarOk.Tests[0].VariantMismatch) {
        throw "expected_variants matching case failed: exit=$($evVarOk.ExitCode) xfail=$($evVarOk.Summary.xfail)"
    }
    $varBadLines = @(
        'Test         :TimeStampTest', 'Group        :FileInformation', 'Status       :C000001C (IFSTEST_TEST_FILE_TIME_ERROR)', 'TestVariant  :00000003 TEST_VARIANT_OTHER', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evVarBad = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $varBadLines) -ResolvedBaseline $varBase -IsFilteredRun
    if ($evVarBad.ExitCode -ne 1 -or $evVarBad.Summary.fail -ne 1 -or -not $evVarBad.Tests[0].VariantMismatch) {
        throw "expected_variants mismatch case failed: exit=$($evVarBad.ExitCode) fail=$($evVarBad.Summary.fail)"
    }
    $varMissingLines = @(
        'Test         :TimeStampTest', 'Group        :FileInformation', 'Status       :C000001C (IFSTEST_TEST_FILE_TIME_ERROR)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $evVarMissing = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $varMissingLines) -ResolvedBaseline $varBase -IsFilteredRun
    if ($evVarMissing.ExitCode -ne 1 -or -not $evVarMissing.Tests[0].VariantMismatch) {
        throw 'expected_variants missing-TestVariant case failed'
    }
    $varBadTable = Format-IfsTestScorecardTable -Evaluation $evVarBad
    if ($varBadTable -notmatch 'variant mismatch; expected: 00000002') {
        throw 'variant mismatch console scorecard tag missing'
    }

    # GroupLevelFailedGroups warning emission (e.g. mirror_junction FileInformation.FileInformation C0000012).
    $grpFailLines = @(
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :C0000012 (IFSTEST_TEST_SETUP_NTAPI_FAILURE)'
    )
    $evGrpFail = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $grpFailLines) -ResolvedBaseline $varBase -IsFilteredRun
    if ($evGrpFail.ExitCode -ne 0 -or (@($evGrpFail.GroupLevelFailedGroups) -join ',') -ne 'FileInformation' -or
        ($evGrpFail.Warnings -join ' ') -notmatch 'group setup failed.*FileInformation') {
        throw 'GroupLevelFailedGroups warning emission failed'
    }

    # Ad-hoc (non-baseline) evaluation fails closed on test failures unless FailurePolicy=warn.
    $adhocPassLines = @(
        'Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
        'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
    )
    $adPass = Invoke-IfsTestAdHocEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $adhocPassLines)
    $adFail = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsedOk -FailurePolicy 'enforce'
    $adWarn = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsedOk -FailurePolicy 'warn'
    $adUnmask = Invoke-IfsTestAdHocEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $unmaskLines) -FailurePolicy 'warn'
    $adZero = Invoke-IfsTestAdHocEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines @()) -FailurePolicy 'warn'
    # Single-test /t runs omit 40000006 end-of-group trailers; -AllowMissingGroupEnd
    # prevents a false exit 2 while preserving exit 2 for full/group runs.
    $singleTestFailLines = @(
        'Test         :OpenVolumeTest', 'Group        :OpenCreateGeneral', 'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)'
    )
    $parsedSingle = ConvertFrom-IfsTestOutput -OutputLines $singleTestFailLines
    $adSingleNoAllow = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsedSingle -FailurePolicy 'enforce'
    $adSingleEnforce = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsedSingle -FailurePolicy 'enforce' -AllowMissingGroupEnd
    $adSingleWarn = Invoke-IfsTestAdHocEvaluation -ParsedOutput $parsedSingle -FailurePolicy 'warn' -AllowMissingGroupEnd
    $evSingleAllow = Invoke-IfsTestEvaluation -ParsedOutput $parsedSingle -ResolvedBaseline $childX64 -IsFilteredRun -AllowMissingGroupEnd
    if ($adPass.ExitCode -ne 0 -or $adFail.ExitCode -ne 1 -or $adFail.FailedCount -ne 1 -or
        $adWarn.ExitCode -ne 0 -or $adWarn.Warnings.Count -lt 1 -or
        $adUnmask.ExitCode -ne 1 -or $adZero.ExitCode -ne 2 -or
        $adSingleNoAllow.ExitCode -ne 2 -or $adSingleEnforce.ExitCode -ne 1 -or
        $adSingleWarn.ExitCode -ne 0 -or $evSingleAllow.ExitCode -ne 1 -or
        @($evSingleAllow.IncompleteGroups).Count -ne 0) {
        throw "Invoke-IfsTestAdHocEvaluation failed: pass=$($adPass.ExitCode) fail=$($adFail.ExitCode) warn=$($adWarn.ExitCode) unmask=$($adUnmask.ExitCode) zero=$($adZero.ExitCode) singleNoAllow=$($adSingleNoAllow.ExitCode) singleEnf=$($adSingleEnforce.ExitCode) singleWarn=$($adSingleWarn.ExitCode) evSingle=$($evSingleAllow.ExitCode)"
    }

    Push-Location -LiteralPath $ifsTmpDir
    try {
        $relVal = Test-IfsTestBaselineManifest -Path 'child.json'
        if ($relVal.ConcreteCount -ne 1) { throw 'Relative Test-IfsTestBaselineManifest after Push-Location failed' }
        Write-IfsTestScorecardJson -Path 'rel_sub/score.json' -Evaluation $evOk
        if (-not [System.IO.File]::Exists((Join-Path $ifsTmpDir 'rel_sub/score.json'))) {
            throw 'Relative Write-IfsTestScorecardJson wrote outside Push-Location $PWD'
        }
    } finally {
        Pop-Location
    }

    # Optional cross-language contract output for scripts/ci/test_summarize_vm_results.py
    if (-not [string]::IsNullOrWhiteSpace($emitDirFull)) {
        New-Item -ItemType Directory -Force -Path $emitDirFull | Out-Null
        Write-IfsTestScorecardJson -Path (Join-Path $emitDirFull 'ps_01_happy.json') -Evaluation $evOk
        Write-IfsTestScorecardJson -Path (Join-Path $emitDirFull 'ps_02_unobserved.json') -Evaluation $evUnobsFail
        Write-IfsTestScorecardJson -Path (Join-Path $emitDirFull 'ps_03_missing_group.json') -Evaluation $evMissingGroup
        Write-IfsTestScorecardJson -Path (Join-Path $emitDirFull 'ps_04_unmaskable.json') -Evaluation $evUnmask
        Write-IfsTestScorecardJson -Path (Join-Path $emitDirFull 'ps_05_zero.json') -Evaluation $evZero
        Write-IfsTestScorecardJson -Path (Join-Path $emitDirFull 'ps_06_variant_mismatch.json') -Evaluation $evVarBad
        Copy-Item -LiteralPath $uncJsonPath -Destination (Join-Path $emitDirFull 'ps_07_unc_skipped.json') -Force
    }

    # Stop-DokanMountProcess fails closed on pre-exited non-zero processes unless -SuppressFailure is passed.
    $shellExe = if ($env:OS -eq 'Windows_NT') { 'powershell.exe' } else { 'pwsh' }
    $badProc = Start-Process -FilePath $shellExe -ArgumentList @('-NoProfile', '-Command', 'exit 7') -PassThru
    $null = $badProc.Handle
    $badProc.WaitForExit()
    $stopThrew = $false
    try {
        Stop-DokanMountProcess -Process $badProc -Destination 'M:' -DokanDriveLetter 'M' -RepoRoot $ifsTmpDir
    } catch {
        if ($_.Exception.Message -match 'non-zero exit code 7') {
            $stopThrew = $true
        }
    }
    if (-not $stopThrew) {
        throw 'Stop-DokanMountProcess did not fail on pre-exited non-zero mount process'
    }
    Stop-DokanMountProcess -Process $badProc -Destination 'M:' -DokanDriveLetter 'M' -RepoRoot $ifsTmpDir -SuppressFailure -WarningAction SilentlyContinue
    $badProc.Dispose()

    $okProc = Start-Process -FilePath $shellExe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -PassThru
    $null = $okProc.Handle
    $okProc.WaitForExit()
    Stop-DokanMountProcess -Process $okProc -Destination 'M:' -DokanDriveLetter 'M' -RepoRoot $ifsTmpDir
    $okProc.Dispose()

    # run_ifstest.ps1 stderr prefix, stdout filtering, and scorecard-before-exit contract.
    $runIfsText = [System.IO.File]::ReadAllText((Resolve-Path 'scripts/run_ifstest.ps1').Path)
    if (-not $runIfsText.Contains('Write-Host "[stderr] $($_.Exception.Message)"')) {
        throw 'run_ifstest.ps1 must prefix streamed stderr lines with [stderr] '
    }
    if (-not $runIfsText.Contains('Complete-IfsTestRun @completeArgs')) {
        throw 'run_ifstest.ps1 must delegate evaluation and scorecard emission to Complete-IfsTestRun'
    }
    $mkErr = {
        param([string]$Msg)
        New-Object System.Management.Automation.ErrorRecord (
            (New-Object System.Exception $Msg),
            'NativeCommandError',
            [System.Management.Automation.ErrorCategory]::NotSpecified,
            $null
        )
    }
    $c95WithStderr = @(
        'Test         :LockRangeTest',
        'Group        :FileLocking',
        'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)',
        'SystemText   :process did not respond.',
        'Description  :{Msg# filelock!lockrnge!13} There was a failure in process B.',
        '',
        (& $mkErr '   '),
        (& $mkErr 'Usage: ifstest.exe [options]'),
        (& $mkErr '  /x internal worker')
    )
    $stderrJson = Join-Path -Path $ifsTmpDir -ChildPath 'stderr_c95.json'
    $c95Args = @{
        AllOutput            = $c95WithStderr
        NativeExitCode       = 0
        UseBaseline          = $true
        ResolvedBaseline     = $childX64
        RootPath             = 'M:\'
        OsVersion            = '10.0.20348'
        OsBuild              = [uint32]20348
        Arch                 = 'x64'
        DurationMs           = 1234
        IsFilteredRun        = $true
        AllowMissingGroupEnd = $true
        JsonOut              = $stderrJson
    }
    $c95Res = Complete-IfsTestRun @c95Args
    if ($c95Res.ExitCode -ne 1 -or
        -not [System.IO.File]::Exists($stderrJson) -or
        ($c95Res.Table -join "`n") -notmatch 'FileLocking\.LockRangeTest' -or
        ($c95Res.Errors -join ' || ') -notmatch 'IFSTest printed error \(3 stderr line\(s\)\): Usage: ifstest\.exe \[options\] \| /x internal worker') {
        throw "Complete-IfsTestRun C0000095+stderr mismatch: exit=$($c95Res.ExitCode) errs=$($c95Res.Errors -join ' || ')"
    }
    $c95Card = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($stderrJson))
    if ($c95Card['exit_code'] -ne 1 -or $c95Card['summary']['fail'] -ne 1) {
        throw "Complete-IfsTestRun C0000095+stderr JSON mismatch: exit=$($c95Card['exit_code']) fail=$($c95Card['summary']['fail'])"
    }

    # Passing stdout + stderr must still record exit_code=1 (never PASS) in scorecard and JSON.
    $passWithStderr = @(
        'Test         :LockFailImmediateTest',
        'Group        :FileLocking',
        'Status       :00000000 (IFSTEST_SUCCESS)',
        '',
        (& $mkErr 'unexpected stderr line')
    )
    $passErrJson = Join-Path -Path $ifsTmpDir -ChildPath 'pass_stderr.json'
    $passErrArgs = @{
        AllOutput            = $passWithStderr
        NativeExitCode       = 0
        UseBaseline          = $true
        ResolvedBaseline     = $childX64
        RootPath             = 'M:\'
        OsVersion            = '10.0.20348'
        OsBuild              = [uint32]20348
        Arch                 = 'x64'
        IsFilteredRun        = $true
        AllowMissingGroupEnd = $true
        JsonOut              = $passErrJson
    }
    $passErrRes = Complete-IfsTestRun @passErrArgs
    $passErrCard = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($passErrJson))
    if ($passErrRes.ExitCode -ne 1 -or $passErrCard['exit_code'] -ne 1 -or
        $passErrCard.Contains('native_exit_code') -or
        $passErrCard['summary']['pass'] -ne 1 -or $passErrCard['summary']['xpass'] -ne 0 -or
        $passErrCard['summary']['fail'] -ne 0 -or
        ($passErrRes.Table -join "`n") -notmatch 'Result: FAIL \(exit 1\)') {
        throw "Complete-IfsTestRun pass+stderr must report FAIL (exit 1): exit=$($passErrRes.ExitCode) json=$($passErrCard['exit_code'])"
    }

    # -FailurePolicy warn must not downgrade stderr, and stderr takes precedence over native exit code.
    $warnErrArgs = $passErrArgs.Clone()
    $warnErrArgs['FailurePolicy'] = 'warn'
    $warnErrArgs['NativeExitCode'] = 7
    $warnErrArgs['JsonOut'] = ''
    $warnErrRes = Complete-IfsTestRun @warnErrArgs
    if ($warnErrRes.ExitCode -ne 1 -or $warnErrRes.Evaluation.NativeExitCode -ne 7 -or
        ($warnErrRes.Errors -join ' || ') -notmatch 'Non-zero exit-code: 7') {
        throw "Complete-IfsTestRun warn+stderr+native mismatch: exit=$($warnErrRes.ExitCode) errs=$($warnErrRes.Errors -join ' || ')"
    }

    # Format-IfsTestStderrSummary: all-whitespace stderr and line/char truncation.
    $blankSummary = Format-IfsTestStderrSummary -StderrRecords @((& $mkErr '  '), (& $mkErr "`t"))
    if ($blankSummary -ne 'IFSTest printed error (2 stderr line(s))') {
        throw "Format-IfsTestStderrSummary blank mismatch: $blankSummary"
    }
    $longLine = 'x' * 220
    $manyErrs = @((& $mkErr $longLine), (& $mkErr 'l2'), (& $mkErr 'l3'), (& $mkErr 'l4'), (& $mkErr 'l5'), (& $mkErr 'l6-dropped'))
    $truncSummary = Format-IfsTestStderrSummary -StderrRecords $manyErrs
    if ($truncSummary -notmatch '^IFSTest printed error \(6 stderr line\(s\)\): x{200}\.\.\. \| l2 \| l3 \| l4 \| l5$') {
        throw "Format-IfsTestStderrSummary truncation mismatch: $truncSummary"
    }

    # Non-zero native exit codes (including 3, which collides with XPASS/UNOBSERVED)
    # propagate into exit code and JSON and render as FAIL.
    $nzJson = Join-Path -Path $ifsTmpDir -ChildPath 'nonzero_exit.json'
    $nzArgs = @{
        AllOutput            = @($passWithStderr[0..3])
        NativeExitCode       = 5
        UseBaseline          = $true
        ResolvedBaseline     = $childX64
        RootPath             = 'M:\'
        OsVersion            = '10.0.20348'
        OsBuild              = [uint32]20348
        Arch                 = 'x64'
        IsFilteredRun        = $true
        AllowMissingGroupEnd = $true
        JsonOut              = $nzJson
    }
    $nzRes = Complete-IfsTestRun @nzArgs
    $nzCard = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($nzJson))
    if ($nzRes.ExitCode -ne 5 -or $nzCard['exit_code'] -ne 5 -or $nzCard['native_exit_code'] -ne 5 -or
        ($nzRes.Table -join "`n") -notmatch 'Result: FAIL \(exit 5\)' -or
        ($nzRes.Errors -join ' ') -notmatch 'Non-zero exit-code: 5') {
        throw "Complete-IfsTestRun non-zero native exit mismatch: exit=$($nzRes.ExitCode) json=$($nzCard['exit_code'])"
    }
    $nz3Json = Join-Path -Path $ifsTmpDir -ChildPath 'nonzero_exit_3.json'
    $nz3Args = @{
        AllOutput        = $okLines
        NativeExitCode   = 3
        UseBaseline      = $true
        ResolvedBaseline = $childX64
        RootPath         = 'M:\'
        OsVersion        = '10.0.20348'
        OsBuild          = [uint32]20348
        Arch             = 'x64'
        JsonOut          = $nz3Json
    }
    $nz3Res = Complete-IfsTestRun @nz3Args
    $nz3Card = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($nz3Json))
    if ($nz3Res.ExitCode -ne 3 -or $nz3Card['exit_code'] -ne 3 -or $nz3Card['native_exit_code'] -ne 3 -or
        ($nz3Res.Table -join "`n") -notmatch 'Result: FAIL \(exit 3\)') {
        throw "Complete-IfsTestRun native exit 3 must render as FAIL (exit 3): exit=$($nz3Res.ExitCode)"
    }

    # Ad-hoc run with empty stdout + stderr exits 1 (preserving bad-arg contract) and reports both errors.
    $adHocErr = Complete-IfsTestRun -AllOutput @((& $mkErr 'bad option /z')) -NativeExitCode 0 -UseBaseline $false
    if ($adHocErr.ExitCode -ne 1 -or $adHocErr.Evaluation.ExitCode -ne 1 -or $null -ne $adHocErr.Table -or
        ($adHocErr.Errors -join ' || ') -notmatch 'zero parsed test results' -or
        ($adHocErr.Errors -join ' || ') -notmatch 'IFSTest printed error \(1 stderr line\(s\)\): bad option /z') {
        throw "Complete-IfsTestRun ad-hoc stderr mismatch: exit=$($adHocErr.ExitCode) errs=$($adHocErr.Errors -join ' || ')"
    }

    Write-Output 'scripts/ci/test_ifstest_baseline.ps1 unit & AST contract tests passed.'
} finally {
    Pop-Location
    Remove-Item -LiteralPath $ifsTmpDir -Recurse -Force -ErrorAction SilentlyContinue
}
