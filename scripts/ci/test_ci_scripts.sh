#!/usr/bin/env bash
# Behavioral unit tests for CI failure/post-merge paths that green CI runs never
# exercise directly:
#   1. cleanup-pr-caches.yml jq run-matcher & master cache pruning filter
#   2. scripts/ifstest_baseline.ps1 & scripts/run_ifstest.ps1 (parser, baseline
#      resolver, evaluator, scorecard, Find-IfsTestCreateProcFailure; StrictMode v2)
#   3. scripts/ci/install_cygwin.ps1 Assert-CygwinGpgVerification (GOODSIG/EXPKEYSIG/REVKEYSIG)
#   4. scripts/ci/vm/provisioning/verifier_helpers.ps1 Driver Verifier guards
#   5. scripts/ci/vm/run_guest_tests.ps1 Session-0 trampoline & .ps1 syntax checks
#   6. scripts/ci/vm/run_vm_tests.sh staging, boot retries, idle watchdog, & stall diagnostics
#   7. scripts/ci/vm/image_cache_key.sh determinism & independence from runtime-only common.sh
#   8. scripts/ci/classify_changes.py path modes (code/sonar/driver) & git-diff collection
#   9. codeql-driver.yml SARIF %SRCROOT% path normalizer
#  10. tests/ifstest/baselines/dokan_*.json strict JSON/schema/inheritance & -t/-g cross-check
#  11. scripts/ci/summarize_vm_results.py Markdown summary & diagnostics formatting
# Uses only tools preinstalled on ubuntu-latest (jq, pwsh, python3 stdlib).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "=== 1. cleanup-pr-caches.yml jq run matcher ==="
python3 - << 'EOF'
import json
import re
import subprocess
import textwrap

with open('.github/workflows/cleanup-pr-caches.yml', encoding='utf-8') as f:
    workflow = f.read()

m = re.search(r"read -r -d '' jq_filter <<'JQ' \|\| true\n(.*?)\n[ \t]*JQ(?:\r?\n|\Z)", workflow, re.S)
assert m, 'Failed to extract jq_filter heredoc from cleanup-pr-caches.yml'
jq_filter = textwrap.dedent(m.group(1))

# Simulate two concatenated pages from gh api --paginate.
pages = json.dumps({
    'workflow_runs': [
        # Active fork PR run at current HEAD SHA
        {'id': 101, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat',
         'head_repository': {'full_name': 'Liryna/dokany'}, 'pull_requests': []},
        # Active fork PR run at superseded older SHA on same branch
        {'id': 102, 'status': 'queued', 'head_sha': 'b' * 40, 'head_branch': 'feat',
         'head_repository': {'full_name': 'Liryna/dokany'}, 'pull_requests': []},
        # Active fork PR run on a different branch of the same fork
        {'id': 103, 'status': 'in_progress', 'head_sha': 'c' * 40, 'head_branch': 'other',
         'head_repository': {'full_name': 'Liryna/dokany'}, 'pull_requests': []},
        # Active run on an unrelated live fork with identical SHA and branch
        {'id': 104, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat',
         'head_repository': {'full_name': 'victim/dokany'}, 'pull_requests': []},
        # Active run whose fork was deleted (head_repository null) at matching SHA
        {'id': 105, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat',
         'head_repository': None, 'pull_requests': []},
        # Completed run at matching SHA (must be ignored)
        {'id': 106, 'status': 'completed', 'head_sha': 'a' * 40, 'head_branch': 'feat',
         'head_repository': {'full_name': 'Liryna/dokany'}, 'pull_requests': []},
        # Self run ID guard (must be ignored)
        {'id': 999, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat',
         'head_repository': {'full_name': 'Liryna/dokany'}, 'pull_requests': [{'number': 1368}]},
    ]
}) + '\n' + json.dumps({
    'workflow_runs': [
        # Active same-repo PR run with pull_requests populated (older SHA)
        {'id': 201, 'status': 'waiting', 'head_sha': 'd' * 40, 'head_branch': 'same-repo',
         'head_repository': {'full_name': 'dokan-dev/dokany'}, 'pull_requests': [{'number': 1368}]},
        # Active same-repo PR run belonging to a different PR at same SHA
        {'id': 202, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat',
         'head_repository': {'full_name': 'dokan-dev/dokany'}, 'pull_requests': [{'number': 9999}]},
        # Active same-repo PR run whose .pull_requests was cleared after close
        {'id': 203, 'status': 'in_progress', 'head_sha': 'e' * 40, 'head_branch': 'same-repo',
         'head_repository': {'full_name': 'dokan-dev/dokany'}, 'pull_requests': []},
    ]
})

def run_filter(pr, sha, head_repo, head_ref, self_id=999):
    out = subprocess.check_output(
        [
            'jq', '-r',
            '--argjson', 'self_id', str(self_id),
            '--argjson', 'pr', str(pr),
            '--arg', 'sha', sha,
            '--arg', 'head_repo', head_repo,
            '--arg', 'head_ref', head_ref,
            jq_filter,
        ],
        input=pages.encode('utf-8'),
    ).decode('utf-8')
    return out.split()

# Intact fork PR: matches 101 (HEAD SHA), 102 (superseded SHA on same fork+branch),
# and 201 (same PR number). Excludes 103, 104 (victim fork), 105 (deleted), 106, 999, 202.
assert run_filter(1368, 'A' * 40, 'liryna/dokany', 'feat') == ['101', '102', '201']

# Deleted fork PR (head_repo=''): matches deleted-fork run 105 + PR number 201 only;
# NEVER matches live forks 101/102/104 even with identical SHA and branch.
assert run_filter(1368, 'a' * 40, '', 'feat') == ['105', '201']

# Deleted fork PR with a DIFFERENT SHA but same branch must NOT match deleted-fork run 105.
assert run_filter(1368, 'b' * 40, '', 'feat') == ['201']

# Closed same-repo PR whose .pull_requests was cleared: matches 201 (pr) and 203 (branch).
assert run_filter(1368, 'f' * 40, 'dokan-dev/dokany', 'same-repo') == ['201', '203']

m_prune = re.search(
    r"read -r -d '' prune_jq_filter <<'PRUNE_JQ' \|\| true\n(.*?)\n[ \t]*PRUNE_JQ(?:\r?\n|\Z)",
    workflow,
    re.S,
)
assert m_prune, 'Failed to extract prune_jq_filter heredoc from cleanup-pr-caches.yml'
prune_jq_filter = textwrap.dedent(m_prune.group(1))

h1, h2, h3 = '1' * 64, '2' * 64, '3' * 64
cache_pages = json.dumps({
    'actions_caches': [
        # server2022: newest (10) kept; older & stale (11) pruned; older & recently accessed (12) kept
        {'id': 10, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h3}',
         'created_at': '2026-11-29T18:00:00.000000000Z', 'last_accessed_at': '2026-11-29T18:30:00.000000000Z', 'size_in_bytes': 3000},
        {'id': 11, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h1}',
         'created_at': '2026-11-28T10:00:00.000000000Z', 'last_accessed_at': '2026-11-29T10:00:00.000000000Z', 'size_in_bytes': 3100},
        {'id': 12, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h2}',
         'created_at': '2026-11-28T12:00:00.000000000Z', 'last_accessed_at': '2026-11-29T19:30:00.000000000Z', 'size_in_bytes': 3200},
        # server2025: single entry must never be pruned
        {'id': 20, 'ref': 'refs/heads/master', 'key': f'vm-image-server2025-{h1}',
         'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 4000},
        # legacy cygwin-packages superseded by cygwin-installed -> pruned
        {'id': 30, 'ref': 'refs/heads/master', 'key': 'cygwin-installed-2026-w48',
         'created_at': '2026-11-29T12:00:00Z', 'last_accessed_at': '2026-11-29T12:00:00Z', 'size_in_bytes': 200},
        {'id': 31, 'ref': 'refs/heads/master', 'key': 'cygwin-packages-2026-w48',
         'created_at': '2026-11-28T12:00:00Z', 'last_accessed_at': '2026-11-29T11:00:00Z', 'size_in_bytes': 150},
    ]
}) + '\n' + json.dumps({
    'actions_caches': [
        # fstest-tools-bin keeps newest 2 (40, 41) and prunes stale 3rd (42)
        {'id': 40, 'ref': 'refs/heads/master', 'key': 'fstest-tools-bin-20261129-aaa',
         'created_at': '2026-11-29T15:00:00Z', 'last_accessed_at': '2026-11-29T15:00:00Z', 'size_in_bytes': 50},
        {'id': 41, 'ref': 'refs/heads/master', 'key': 'fstest-tools-bin-20261122-bbb',
         'created_at': '2026-11-28T15:00:00Z', 'last_accessed_at': '2026-11-28T15:00:00Z', 'size_in_bytes': 50},
        {'id': 42, 'ref': 'refs/heads/master', 'key': 'fstest-tools-bin-20261115-ccc',
         'created_at': '2026-11-27T15:00:00Z', 'last_accessed_at': '2026-11-27T15:00:00Z', 'size_in_bytes': 50},
        # sonar-cache keeps newest (45) and prunes stale older entry (46)
        {'id': 45, 'ref': 'refs/heads/master', 'key': 'sonar-cache-Windows-new',
         'created_at': '2026-11-29T16:00:00Z', 'last_accessed_at': '2026-11-29T16:00:00Z', 'size_in_bytes': 120},
        {'id': 46, 'ref': 'refs/heads/master', 'key': 'sonar-cache-Windows-old',
         'created_at': '2026-11-27T16:00:00Z', 'last_accessed_at': '2026-11-27T16:00:00Z', 'size_in_bytes': 120},
        # Non-master ref and unrecognized key must NEVER be pruned
        {'id': 50, 'ref': 'refs/pull/42/merge', 'key': f'vm-image-server2022-{h1}',
         'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 3000},
        {'id': 60, 'ref': 'refs/heads/master', 'key': 'unknown-custom-cache-1',
         'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 10},
        {'id': 61, 'ref': 'refs/heads/master', 'key': 'unknown-custom-cache-2',
         'created_at': '2026-11-21T00:00:00Z', 'last_accessed_at': '2026-11-21T00:00:00Z', 'size_in_bytes': 10},
    ]
})

prune_out = subprocess.check_output(
    ['jq', '-s', '-r', '--arg', 'cutoff', '2026-11-29T18:00:00Z', prune_jq_filter],
    input=cache_pages.encode('utf-8'),
).decode('utf-8').splitlines()
pruned_ids = sorted(line.split('\t')[0] for line in prune_out if line)
assert pruned_ids == ['11', '31', '42', '46'], f'Unexpected pruned cache IDs: {pruned_ids}'

print('cleanup-pr-caches.yml jq unit tests passed.')
EOF

echo "=== 2. PowerShell behavioral unit tests (run_ifstest, install_cygwin, Verifier guards) ==="
cat <<'PWSH' > "$WORK_DIR/test_ps.ps1"
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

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

# 2a. HLK IFSTest baseline module (scripts/ifstest_baseline.ps1) & run_ifstest.ps1
foreach ($psFile in @(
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

# Split-IfsTestRunnerArgs: test direct invocation via a no-param scriptblock
# covering ad-hoc runs, -t/-g flags, array/hashtable splats, colon syntax, and errors.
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

# Get-IfsTestInvocationMeta: root path scan skips -, /, and + switches and flags +t/+g runs
$metaStd = Get-IfsTestInvocationMeta -IfsTestArgs @('-t', 'EndOfFileInformationTest', '-g', 'ChangeJournal', '/v', 'M:\')
if ($metaStd.RootPath -ne 'M:\' -or $metaStd.IsFilteredRun) {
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

# Ordinal sorting helpers with 0, 1, and mixed-case N elements under StrictMode v2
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

# Blank line must reset currentTest so orphaned C0000095 after LockKeyTest is guarded (<unknown>),
# and an indented 'Test :LockKeyTest' inside Description must NOT hijack SetOwnerSecurityTest.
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

# JSON loader checks (PS 5.1 / PS 7 runtime checks; strict RFC 8259 lints run in Section 7)
$parsedJson = ConvertFrom-IfsTestJson -Json '{"a": 1, "b": true, "arr": ["x"], "empty": [], "nil": null}'
if ($parsedJson['a'] -ne 1 -or $parsedJson['b'] -ne $true -or @($parsedJson['arr']).Count -ne 1 -or
    $parsedJson['arr'][0] -ne 'x' -or @($parsedJson['empty']).Count -ne 0 -or $null -ne $parsedJson['nil']) {
    throw 'ConvertFrom-IfsTestJson valid object case failed'
}
foreach ($badJson in @(
    '',
    '   ',
    '{not valid json',
    '{} trailing',
    "$([char]0xFEFF){}"
)) {
    $threw = $false
    try { [void](ConvertFrom-IfsTestJson -Json $badJson) } catch { $threw = $true }
    if (-not $threw) { throw "ConvertFrom-IfsTestJson unexpectedly accepted: $badJson" }
}

# Parser quirks: leading digit, 40000006 trailer vs FileInformation.FileInformation C0000012,
# IfsTestRtl 4000000C cleanup warning, 40000008, empty symbol C0000010 (), unknown code,
# multi-block aggregation (TimeStampTest, DeleteOnLastCloseTest), continuation lines.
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
if ($parsed.Tests.Count -ne 7 -or $parsed.CleanupWarnings.Count -ne 1 -or
    $parsed.IncompleteGroups.Count -ne 0 -or $parsed.MalformedBlocks.Count -ne 0) {
    throw "ConvertFrom-IfsTestOutput counts mismatch: tests=$($parsed.Tests.Count) cleanups=$($parsed.CleanupWarnings.Count) incomplete=$($parsed.IncompleteGroups.Count)"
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

# Committed manifests resolve cleanly across Windows Server 2016/2019/2022/2025
$memfsVal = Test-IfsTestBaselineManifest -Path 'tests/ifstest/baselines/dokan_memfs.json'
$mirrorVal = Test-IfsTestBaselineManifest -Path 'tests/ifstest/baselines/dokan_mirror.json'
if ($memfsVal.ConcreteCount -ne 1 -or $mirrorVal.ConcreteCount -ne 5) {
    throw "Unexpected concrete target counts: memfs=$($memfsVal.ConcreteCount) mirror=$($mirrorVal.ConcreteCount)"
}
$memfsAuto = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target '' -OsBuild 20348 -Arch 'x64'
if ($memfsAuto.Target -ne 'memfs_drive' -or -not $memfsAuto.ActiveEntries.Contains('FileInformation.StatInformationTest')) {
    throw 'memfs auto-target or StatInformationTest 20348 resolution failed'
}
$memfs2016 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target 'memfs_drive' -OsBuild 14393 -Arch 'x86'
$memfs2025 = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_memfs.json' -Target 'memfs_drive' -OsBuild 26100 -Arch 'x64'
if ($memfs2016.ActiveEntries.Contains('FileInformation.StatInformationTest') -or
    $memfs2025.ActiveEntries.Contains('FileInformation.StatInformationTest')) {
    throw 'StatInformationTest os_min_build/os_max_build predicate failed'
}
$juncRes = Resolve-IfsTestBaselineTarget -Path 'tests/ifstest/baselines/dokan_mirror.json' -Target 'mirror_junction' -OsBuild 20348 -Arch 'x64'
if (-not $juncRes.ActiveEntries.Contains('FileInformation.FileInformation') -or
    $juncRes.ActiveEntries.Contains('FileInformation.StatInformationTest')) {
    throw 'mirror_junction inheritance mismatch'
}

# Temp manifests for extends_file, remove_xfails, cycles, and schema rejections
$ifsTmpDir = Join-Path -Path $PSScriptRoot -ChildPath 'ifstest_baseline_tests'
New-Item -ItemType Directory -Force -Path $ifsTmpDir | Out-Null
$baseJsonPath = Join-Path $ifsTmpDir 'base.json'
$childJsonPath = Join-Path $ifsTmpDir 'child.json'
$cycA = Join-Path $ifsTmpDir 'cyc_a.json'
$cycB = Join-Path $ifsTmpDir 'cyc_b.json'

[System.IO.File]::WriteAllText($baseJsonPath, @'
{
  "schema_version": 1,
  "targets": {
    "base_abs": {
      "abstract": true,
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
          "reason": "Inherited then removed"
        },
        "FileInformation.ArchOnlyTest": {
          "reason": "x86 only",
          "arch": ["x86"]
        }
      }
    }
  }
}
'@, [System.Text.UTF8Encoding]::new($false))

[System.IO.File]::WriteAllText($childJsonPath, @'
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
'@, [System.Text.UTF8Encoding]::new($false))

$unmaskJsonPath = Join-Path $ifsTmpDir 'unmask.json'
[System.IO.File]::WriteAllText($unmaskJsonPath, @'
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
'@, [System.Text.UTF8Encoding]::new($false))
$unmaskX64 = Resolve-IfsTestBaselineTarget -Path $unmaskJsonPath -Target '' -OsBuild 20348 -Arch 'x64'

$childX64 = Resolve-IfsTestBaselineTarget -Path $childJsonPath -Target '' -OsBuild 20348 -Arch 'x64'
if ($childX64.Target -ne 'child_concrete' -or
    $childX64.ActiveEntries.Contains('FileInformation.RemovedInChildTest') -or
    $childX64.ActiveEntries.Contains('FileInformation.ArchOnlyTest') -or
    $childX64.ActiveEntries['FileInformation.DetFailTest'].Reason -ne 'Child override reason') {
    throw 'extends_file / remove_xfails / arch resolution failed'
}
$childX86 = Resolve-IfsTestBaselineTarget -Path $childJsonPath -Target 'child_concrete' -OsBuild 20348 -Arch 'x86'
if (-not $childX86.ActiveEntries.Contains('FileInformation.ArchOnlyTest')) {
    throw 'arch predicate matching x86 failed'
}

# Cross-file cycle detection
[System.IO.File]::WriteAllText($cycA, '{"schema_version":1,"targets":{"a":{"extends_file":"cyc_b.json","extends":"b"}}}', [System.Text.UTF8Encoding]::new($false))
[System.IO.File]::WriteAllText($cycB, '{"schema_version":1,"targets":{"b":{"extends_file":"cyc_a.json","extends":"a"}}}', [System.Text.UTF8Encoding]::new($false))
$threw = $false
try { [void](Resolve-IfsTestBaselineTarget -Path $cycA -Target 'a' -OsBuild 20348 -Arch 'x64') } catch { $threw = ($_.Exception.Message -match 'cycle') }
if (-not $threw) { throw 'Cross-file inheritance cycle was not rejected' }

# Schema validation rejections
$badManifests = @(
    '{"schema_version":2,"targets":{"t":{}}}',
    '{"schema_version":1,"extra":true,"targets":{"t":{}}}',
    '{"schema_version":1,"targets":{"t":{"unknown_field":1}}}',
    '{"schema_version":1,"targets":{"t":{"abstract":true}}}',
    '{"schema_version":1,"targets":{"t":{"extends_file":"base.json"}}}',
    '{"schema_version":1,"targets":{"t":{"remove_xfails":["A.B"]}}}',
    '{"schema_version":1,"targets":{"p":{"abstract":true},"t":{"extends":"p","remove_xfails":["A.B"]}}}',
    '{"schema_version":1,"targets":{"p":{"abstract":true,"xfails":{"A.B":{"reason":"r"}}},"t":{"extends":"p","remove_xfails":["A.B"],"xfails":{"A.B":{"reason":"r"}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.*":{"reason":"r"}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"NoDot":{"reason":"r"}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":[]}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["00000000"]}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["40000006"]}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["c0000014"]}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","os_min_build":20348,"os_max_build":17763}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","arch":["mips"]}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","arch":["x64","x64"]}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","gap":"GAP-01"}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B\n":{"reason":"r"}}}}}',
    '{"schema_version":1,"targets":{"t":{"xfails":{"A.B":{"reason":"r","expected_statuses":["C0000014\n"]}}}}}'
)
$idxBad = 0
foreach ($bm in $badManifests) {
    $idxBad++
    $p = Join-Path $ifsTmpDir "bad_$idxBad.json"
    [System.IO.File]::WriteAllText($p, $bm, [System.Text.UTF8Encoding]::new($false))
    $threw = $false
    try { [void](Test-IfsTestBaselineManifest -Path $p) } catch { $threw = $true }
    if (-not $threw) { throw "Invalid manifest #$idxBad was unexpectedly accepted: $bm" }
}

# Evaluation scenarios (exit codes 0, 1, 2, 3, status mismatch, unobserved, unmaskable C0000095, warn vs enforce)
# (1) Happy path: PASS + XFAIL (DetFailTest C0000014) + XPASS_ALLOWED (LockKeyTest 00000000), 0 unobserved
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
$evOk = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $okLines) -ResolvedBaseline $childX64 -RootPath 'M:\' -OsVersion '10.0.20348' -OsBuild 20348 -Arch 'x64' -DurationMs 1500
if ($evOk.ExitCode -ne 0 -or $evOk.Summary.pass -ne 1 -or $evOk.Summary.xfail -ne 1 -or
    $evOk.Summary.xpass_allowed -ne 1 -or $evOk.Summary.fail -ne 0 -or @($evOk.UnobservedXfails).Count -ne 0) {
    throw "Happy-path evaluation failed: exit=$($evOk.ExitCode) summary=$($evOk.Summary | ConvertTo-Json -Compress)"
}

# (1b) Unobserved active baseline entry fails with exit 3 on unfiltered runs, warns under -XpassPolicy warn / -FailurePolicy warn / -IsFilteredRun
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
if ($evUnobsFail.ExitCode -ne 3 -or @($evUnobsFail.UnobservedXfails).Count -ne 1 -or
    $evUnobsFail.UnobservedXfails[0] -ne 'FileInformation.DetFailTest' -or
    $evUnobsXpW.ExitCode -ne 0 -or $evUnobsXpW.Warnings.Count -lt 1 -or
    $evUnobsPolW.ExitCode -ne 0 -or $evUnobsPolW.Warnings.Count -lt 1 -or
    $evUnobsFilt.ExitCode -ne 0 -or -not $evUnobsFilt.IsFilteredRun) {
    throw "Unobserved entry gating failed: fail=$($evUnobsFail.ExitCode) xpW=$($evUnobsXpW.ExitCode) polW=$($evUnobsPolW.ExitCode) filt=$($evUnobsFilt.ExitCode)"
}
$unobsTable = Format-IfsTestScorecardTable -Evaluation $evUnobsFail
if ($unobsTable -notmatch 'Result: UNOBSERVED \(exit 3\)' -or $unobsTable -notmatch '\[UNOBSERVED\] FileInformation\.DetFailTest') {
    throw 'Unobserved scorecard table formatting failed'
}

# (2) LockKeyTest C0000095 -> XFAIL (exit 0 on filtered run); LockKeyTest C000001E -> status mismatch FAIL (exit 1)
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
$evLk1e = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $lk1e) -ResolvedBaseline $childX64
if ($evLk1e.ExitCode -ne 1 -or $evLk1e.Summary.fail -ne 1 -or -not $evLk1e.Tests[0].StatusMismatch) {
    throw "LockKeyTest status-mismatch FAIL case failed (exit=$($evLk1e.ExitCode))"
}

# (3) Disallowed XPASS -> exit 3 under xpass_policy=fail, exit 0 under xpass_policy=warn, exit 0 under FailurePolicy=warn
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

# (4) FAIL precedes XPASS (exit 1), and FailurePolicy=warn downgrades normal FAIL to 0
$bothLines = @(
    'Test         :DetFailTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)', '',
    'Test         :NewRegressTest', 'Group        :FileInformation', 'Status       :C000001E (IFSTEST_TEST_NTAPI_FAILURE_CODE)', '',
    'Test         :FileInformation', 'Group        :FileInformation', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
)
$evBoth = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $bothLines) -ResolvedBaseline $childX64
$evBothWarn = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $bothLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
if ($evBoth.ExitCode -ne 1 -or $evBothWarn.ExitCode -ne 0 -or $evBothWarn.Warnings.Count -lt 1) {
    throw "FAIL precedence / FailurePolicy=warn case failed: enforce=$($evBoth.ExitCode) warn=$($evBothWarn.ExitCode)"
}

# (5) Zero tests and truncated group ALWAYS exit 2 even under FailurePolicy=warn
$evZero = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines @()) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
$truncLines = @('Test         :PassTest', 'Group        :FileInformation', 'Status       :00000000 (IFSTEST_SUCCESS)')
$evTrunc = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $truncLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
if ($evZero.ExitCode -ne 2 -or $evTrunc.ExitCode -ne 2 -or $evTrunc.IncompleteGroups[0] -ne 'FileInformation') {
    throw "Zero/truncated exit 2 guard failed: zero=$($evZero.ExitCode) trunc=$($evTrunc.ExitCode)"
}

# (6) Unmaskable C0000095 on SetOwnerSecurityTest (even though baselined in unmask.json!) & orphaned <unknown> -> ALWAYS exit 1 even under FailurePolicy=warn
$unmaskLines = @(
    'Test         :SetOwnerSecurityTest', 'Group        :Security', 'Status       :C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)', '',
    'Test         :Security', 'Group        :Security', 'Status       :40000006 (IFSTEST_INFO_END_OF_GROUP)'
)
$evUnmask = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $unmaskLines) -ResolvedBaseline $unmaskX64 -FailurePolicy 'warn'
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

# (7) Scorecard table (<= 80 chars for table lines), JSON round-trip, malformed records
# (including missing Group without polluting IncompleteGroups), and relative paths vs $PWD.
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
$evMal = Invoke-IfsTestEvaluation -ParsedOutput (ConvertFrom-IfsTestOutput -OutputLines $malformedLines) -ResolvedBaseline $childX64 -FailurePolicy 'warn'
$malJsonPath = Join-Path $ifsTmpDir 'malformed.json'
Write-IfsTestScorecardJson -Path $malJsonPath -Evaluation $evMal
$malParsed = ConvertFrom-IfsTestJson -Json ([System.IO.File]::ReadAllText($malJsonPath))
if ($evMal.ExitCode -ne 2 -or @($evMal.IncompleteGroups).Count -ne 0 -or
    $malParsed['summary']['malformed_blocks'] -ne 3 -or @($malParsed['malformed_blocks']).Count -ne 3) {
    throw "Malformed block exit 2 / IncompleteGroups isolation failed: exit=$($evMal.ExitCode) incomp=$(@($evMal.IncompleteGroups).Count) mal=$($malParsed['summary']['malformed_blocks'])"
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

Write-Output 'ifstest_baseline.ps1 & run_ifstest.ps1 unit tests passed.'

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

# 2c. Assert-DriverVerifierSettings / Assert-DriverVerifierActive (scripts/ci/vm/provisioning/verifier_helpers.ps1)
. (Resolve-Path 'scripts/ci/vm/provisioning/verifier_helpers.ps1').Path

$goodSettings2016 = "Verifier Flags: 0x020209bb`r`n    [X] 0x00000001 Special pool.`r`n    [X] 0x02000000 Code integrity checks.`r`n  Verified Drivers:`r`n    dokan3.sys`r`n"
$goodSettings2025 = "Verifier Flags: 0x021209bb`n    [X] 0x00000001 Special pool.`n    [X] 0x02000000 Code integrity checks.`n    [X] 0x00100000 Extended Verifier flags (internal).`n  Active Rule Classes:`n    26 - Code integrity checks.`n  Verified Drivers:`n    dokan3.sys`n"
Assert-DriverVerifierSettings -QuerySettingsOutput $goodSettings2016
Assert-DriverVerifierSettings -QuerySettingsOutput $goodSettings2025

foreach ($badCase in @(
    @{ Name = 'empty'; Out = '' },
    @{ Name = 'missing-ci-bit'; Out = "Verifier Flags: 0x001209bb`n    [ ] 0x02000000 Code integrity checks.`n    dokan3.sys`n" },
    @{ Name = 'missing-rc26'; Out = "Verifier Flags: 0x021209bb`n    [X] 0x02000000 Code integrity checks.`n  Active Rule Classes:`n    21 - Extended Verifier flags (internal).`n    dokan3.sys`n" },
    @{ Name = 'dropped-standard'; Out = "Verifier Flags: 0x02000000`n    [X] 0x02000000 Code integrity checks.`n    dokan3.sys`n" },
    @{ Name = 'missing-driver'; Out = "Verifier Flags: 0x021209bb`n    [X] 0x02000000 Code integrity checks.`n    other.sys`n" }
)) {
    $threw = $false
    try { Assert-DriverVerifierSettings -QuerySettingsOutput $badCase.Out } catch { $threw = $true }
    if (-not $threw) { throw "Assert-DriverVerifierSettings unexpectedly accepted $($badCase.Name)" }
}
Write-Output 'verifier_helpers.ps1 Assert-DriverVerifierSettings unit tests passed.'

$goodQuery2016 = "Verifier Flags: 0x020209bb`r`n    [X] 0x02000000 Code integrity checks.`r`n    MODULE: dokan3.sys (load: 1 / unload: 0)`r`n"
$goodQuery2025 = "Verifier Flags: 0x021209bb`n    [X] 0x02000000 Code integrity checks.`n    [X] 0x00100000 Extended Verifier flags (internal).`n    MODULE: dokan3.sys (load: 1 / unload: 0)`n"
Assert-DriverVerifierActive -QueryOutput $goodQuery2016
Assert-DriverVerifierActive -QueryOutput $goodQuery2025

foreach ($badCase in @(
    @{ Name = 'empty'; Out = '' },
    @{ Name = 'missing-ci-bit'; Out = "Verifier Flags: 0x001209bb`n    [ ] 0x02000000 Code integrity checks.`n    MODULE: dokan3.sys (load: 1 / unload: 0)`n" },
    @{ Name = 'dropped-standard'; Out = "Verifier Flags: 0x02000000`n    [X] 0x02000000 Code integrity checks.`n    MODULE: dokan3.sys (load: 1 / unload: 0)`n" },
    @{ Name = 'missing-module'; Out = "Verifier Flags: 0x021209bb`n    [X] 0x02000000 Code integrity checks.`n    MODULE: other.sys (load: 1 / unload: 0)`n" }
)) {
    $threw = $false
    try { Assert-DriverVerifierActive -QueryOutput $badCase.Out } catch { $threw = $true }
    if (-not $threw) { throw "Assert-DriverVerifierActive unexpectedly accepted $($badCase.Name)" }
}
Write-Output 'verifier_helpers.ps1 Assert-DriverVerifierActive unit tests passed.'

# 2d. Session-0 -> Session-1 trampoline (scripts/ci/vm/run_guest_tests.ps1) & collect_guest_diagnostics.ps1 syntax
foreach ($psFile in @('scripts/ci/vm/run_guest_tests.ps1', 'scripts/ci/vm/collect_guest_diagnostics.ps1')) {
    $parseErrors = $null
    [void][System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path $psFile).Path, [ref]$null, [ref]$parseErrors)
    if ($parseErrors.Count -gt 0) {
        throw "Parse error(s) in ${psFile}: $(($parseErrors | ForEach-Object { $_.Message }) -join '; ')"
    }
}

foreach ($fn in @('Read-GuestLogChunk', 'Open-GuestSession1Process', 'Wait-GuestSession1Task')) {
    Invoke-Expression (Import-AstFunction -FilePath 'scripts/ci/vm/run_guest_tests.ps1' -FunctionName $fn)
}

$trampDir = Join-Path -Path $PSScriptRoot -ChildPath 'trampoline_tests'
function New-TrampolineCase {
    param([string]$Name)
    $dir = Join-Path -Path $trampDir -ChildPath $Name
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    return @{
        Log  = Join-Path $dir 'guest.log'
        Pid  = Join-Path $dir 'guest.pid'
        Exit = Join-Path $dir 'guest.exit'
    }
}

function New-MockProcess {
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
$c = New-TrampolineCase 'chunks'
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
$c = New-TrampolineCase 'happy'
$out = New-Object System.Text.StringBuilder
$polls = 0
$pidReady = $false
$proc = New-MockProcess -ExitAfterMs 50 -ExitCode 0 -OnExit {
    [System.IO.File]::AppendAllText($c.Log, "tail`n", [System.Text.Encoding]::ASCII)
    [System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
}
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 3 -ExitGraceSeconds 2 -PollIntervalMs 10 -TaskPollIntervalMs 10 -FinalDrainMs 10 `
    -WarningVariable warns -WarningAction SilentlyContinue `
    -GetTaskState {
        param($Name)
        if ($pidReady) { throw 'Get-ScheduledTask must not be called after PID attach!' }
        $script:polls++
        [System.IO.File]::WriteAllText($c.Log, "start`n", [System.Text.Encoding]::ASCII)
        [System.IO.File]::WriteAllText($c.Pid, '4242', [System.Text.Encoding]::ASCII)
        $script:pidReady = $true
        return 'Queued'
    } `
    -GetProcessById { param($Id) if ($Id -ne 4242) { throw "Unexpected PID $Id" }; return $proc } `
    -LogWriter { param([string]$t) [void]$out.Append($t) }
if ($r.ExitCode -ne 0 -or -not $r.ChildExited -or $r.ExitReason -ne 'ExitFile' -or
    $polls -ne 1 -or -not $proc._State.Disposed -or $out.ToString() -ne "start`ntail`n" -or $warns.Count -ne 0) {
    throw "Happy path failed: $($r | ConvertTo-Json -Compress) polls=$polls out='$($out.ToString())'"
}

# Transient Get-ScheduledTask 0x80070002 during startup recovers once PID file appears
$c = New-TrampolineCase 'transient_cim'
$cimCalls = 0
$proc = New-MockProcess -ExitAfterMs 40 -ExitCode 0 -OnExit {
    [System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
}
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 3 -ExitGraceSeconds 2 -PollIntervalMs 10 -TaskPollIntervalMs 10 -FinalDrainMs 10 `
    -WarningVariable warns -WarningAction SilentlyContinue `
    -GetTaskState {
        param($Name)
        $script:cimCalls++
        if ($script:cimCalls -ge 2) { [System.IO.File]::WriteAllText($c.Pid, '5150', [System.Text.Encoding]::ASCII) }
        throw 'The system cannot find the file specified. (HRESULT 0x80070002)'
    } `
    -GetProcessById { param($Id) return $proc } `
    -LogWriter { param([string]$t) }
if ($r.ExitCode -ne 0 -or -not $r.ChildExited -or $r.TaskPollErrors -lt 2 -or $warns.Count -lt 1 -or -not $proc._State.Disposed) {
    throw "Transient CIM recovery case failed: $($r | ConvertTo-Json -Compress)"
}

# Fast exit race: exercises real default Process.GetProcessById on a non-existent PID
$c = New-TrampolineCase 'fast_exit'
$out = New-Object System.Text.StringBuilder
[System.IO.File]::WriteAllText($c.Log, "fast-done`n", [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($c.Pid, '2147483647', [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($c.Exit, '42', [System.Text.Encoding]::ASCII)
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 3 -PollIntervalMs 10 -TaskPollIntervalMs 10 -FinalDrainMs 10 `
    -GetTaskState { param($Name) throw 'Should not query task when PID file already exists' } `
    -LogWriter { param([string]$t) [void]$out.Append($t) }
if ($r.ExitCode -ne 42 -or -not $r.ChildExited -or $r.ExitReason -ne 'ExitFile' -or $out.ToString() -ne "fast-done`n") {
    throw "Fast exit race case failed: $($r | ConvertTo-Json -Compress)"
}

# Abnormal child crash without ExitFile (0xC0000005) exits 1 and warns with hex exit code
$c = New-TrampolineCase 'crash_no_exitfile'
$out = New-Object System.Text.StringBuilder
[System.IO.File]::WriteAllText($c.Pid, '7001', [System.Text.Encoding]::ASCII)
$proc = New-MockProcess -ExitAfterMs 30 -ExitCode ([int]-1073741819) -OnExit {
    [System.IO.File]::WriteAllText($c.Log, "before-crash`n", [System.Text.Encoding]::ASCII)
}
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 3 -PollIntervalMs 10 -TaskPollIntervalMs 10 -FinalDrainMs 10 `
    -WarningVariable warns -WarningAction SilentlyContinue `
    -GetTaskState { param($Name) throw 'Should not query task after PID attach' } `
    -GetProcessById { param($Id) return $proc } `
    -LogWriter { param([string]$t) [void]$out.Append($t) }
if ($r.ExitCode -ne 1 -or -not $r.ChildExited -or $r.SawExitFile -or $r.ExitReason -ne 'ProcessExitedWithoutExitFile' -or
    -not $proc._State.Disposed -or $out.ToString() -ne "before-crash`n" -or ($warns -join '; ') -notmatch '0xC0000005') {
    throw "Abnormal child crash case failed: $($r | ConvertTo-Json -Compress) warns=$($warns -join '; ')"
}

# Recycled PID mismatch before attach returns promptly without hanging
$c = New-TrampolineCase 'pid_reused'
[System.IO.File]::WriteAllText($c.Pid, '8001', [System.Text.Encoding]::ASCII)
$proc = New-MockProcess -ProcessName 'svchost' -ExitAfterMs -1
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 3 -PollIntervalMs 10 -TaskPollIntervalMs 10 -FinalDrainMs 10 `
    -WarningVariable warns -WarningAction SilentlyContinue `
    -GetTaskState { param($Name) throw 'Should not query task when PID file already exists' } `
    -GetProcessById { param($Id) return $proc } `
    -LogWriter { param([string]$t) }
if ($r.ExitCode -ne 1 -or -not $r.ChildExited -or $r.ExitReason -ne 'PidReused' -or
    -not $proc._State.Disposed -or ($warns -join '; ') -notmatch 'svchost') {
    throw "PID reuse guard case failed: $($r | ConvertTo-Json -Compress)"
}

# Task exits during startup before writing PID file -> fails fast and drains error output
$c = New-TrampolineCase 'task_exit_before_pid'
$out = New-Object System.Text.StringBuilder
$states = @('Running', 'Ready')
$idx = 0
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 10 -PollIntervalMs 10 -TaskPollIntervalMs 10 -FinalDrainMs 10 `
    -GetTaskState {
        param($Name)
        $s = $states[[math]::Min($script:idx, $states.Count - 1)]
        if ($script:idx -eq 1) { [System.IO.File]::WriteAllText($c.Log, "parse error`n", [System.Text.Encoding]::ASCII) }
        $script:idx++
        return $s
    } `
    -LogWriter { param([string]$t) [void]$out.Append($t) }
if ($r.ExitCode -ne 1 -or -not $r.ChildExited -or $r.ExitReason -ne 'TaskExitedBeforePid' -or $out.ToString() -ne "parse error`n") {
    throw "TaskExitedBeforePid case failed: $($r | ConvertTo-Json -Compress) out='$($out.ToString())'"
}

# Startup timeout MUST fire even after seeing Running once if PID never arrives and CIM errors begin
$c = New-TrampolineCase 'start_timeout_after_running'
$threw = $false
$errMsg = ''
$pollIdx = 0
try {
    [void](Wait-GuestSession1Task `
        -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
        -StartTimeoutSeconds 1 -PollIntervalMs 20 -TaskPollIntervalMs 40 -FinalDrainMs 0 `
        -WarningAction SilentlyContinue `
        -GetTaskState {
            param($Name)
            $script:pollIdx++
            if ($script:pollIdx -eq 1) { return 'Running' }
            throw 'CIM boom 0x80070002'
        } `
        -GetTaskInfo { param($Name) return $null } `
        -LogWriter { param([string]$t) })
} catch {
    $threw = $true
    $errMsg = $_.Exception.Message
}
if (-not $threw -or $errMsg -notmatch 'never started Session 1' -or
    $errMsg -notmatch 'LastTaskResult=<unavailable>' -or $errMsg -notmatch 'CIM boom 0x80070002') {
    throw "Startup timeout case failed: threw=$threw msg='$errMsg'"
}

# ExitFile written while child hangs on teardown -> grace timeout leaves ChildExited=$false so caller stops task
$c = New-TrampolineCase 'exit_grace_timeout'
[System.IO.File]::WriteAllText($c.Pid, '9001', [System.Text.Encoding]::ASCII)
[System.IO.File]::WriteAllText($c.Exit, '0', [System.Text.Encoding]::ASCII)
$proc = New-MockProcess -ExitAfterMs -1
$r = Wait-GuestSession1Task `
    -TaskName 'DokanCITests' -LogPath $c.Log -PidPath $c.Pid -ExitPath $c.Exit `
    -StartTimeoutSeconds 3 -ExitGraceSeconds 1 -PollIntervalMs 20 -TaskPollIntervalMs 20 -FinalDrainMs 0 `
    -WarningVariable warns -WarningAction SilentlyContinue `
    -GetTaskState { param($Name) throw 'Should not query task after PID attach' } `
    -GetProcessById { param($Id) return $proc } `
    -LogWriter { param([string]$t) }
if ($r.ExitCode -ne 0 -or $r.ChildExited -or -not $r.SawExitFile -or $r.ExitReason -ne 'ExitFileGraceTimeout' -or
    -not $proc._State.Disposed -or $warns.Count -lt 1) {
    throw "ExitFileGraceTimeout case failed: $($r | ConvertTo-Json -Compress)"
}

Write-Output 'run_guest_tests.ps1 trampoline & collect_guest_diagnostics.ps1 unit tests passed.'
PWSH
pwsh -NoProfile -File "$WORK_DIR/test_ps.ps1"

echo "=== 3. run_vm_tests.sh boot retries & QEMU monitor stall diagnostics ==="
VM_TEST_DIR="$WORK_DIR/vm-boot-test"
MOCK_BIN="$VM_TEST_DIR/bin"
MOCK_IMG="$VM_TEST_DIR/image"
MOCK_PAY="$VM_TEST_DIR/payload"
mkdir -p "$MOCK_BIN" "$MOCK_IMG" "$MOCK_PAY/fstest"
: > "$MOCK_IMG/base.qcow2"
: > "$MOCK_IMG/id_ed25519"
: > "$MOCK_PAY/DokanSetup.exe"
: > "$MOCK_PAY/fsx.exe"
: > "$MOCK_PAY/fstest/dokan_fstest.exe"

cat <<'STUB' > "$MOCK_BIN/lscpu"
#!/usr/bin/env bash
echo "Model name:             AMD EPYC 7763 64-Core Processor"
STUB

cat <<'STUB' > "$MOCK_BIN/qemu-img"
#!/usr/bin/env bash
: > "${@: -1}"
STUB

cat <<'STUB' > "$MOCK_BIN/qemu-system-x86_64"
#!/usr/bin/env bash
if [[ "${1:-}" == "--version" ]]; then
  echo "QEMU emulator version 10.2.1 (stub)"
  exit 0
fi
printf '%s\n' "$@" > "$MOCK_STATE/qemu_args"
count=0
if [[ -f "$MOCK_STATE/qemu_starts" ]]; then
  count="$(cat "$MOCK_STATE/qemu_starts")"
fi
echo $((count + 1)) > "$MOCK_STATE/qemu_starts"
echo "$$" > "$MOCK_STATE/qemu.pid"
exec sleep 60
STUB

cat <<'STUB' > "$MOCK_BIN/socat"
#!/usr/bin/env bash
printf 'QEMU 10.2.1 monitor - type '\''help'\'' for more information\r\n'
while IFS= read -r line; do
  if [[ "$line" == screendump\ * ]]; then
    out_path="${line#screendump }"
    printf 'P6\n1 1\n255\n000' > "$out_path"
  elif [[ "$line" == "nmi" ]]; then
    if [[ -n "${MOCK_STATE:-}" ]]; then
      : > "$MOCK_STATE/nmi_sent"
    fi
    printf '\x1b[K(qemu) nmi\r\n'
  else
    printf '\x1b[K(qemu) %s\r\nstub-out: %s\r\n' "$line" "$line"
  fi
done
STUB

cat <<'STUB' > "$MOCK_BIN/ssh"
#!/usr/bin/env bash
boot_num=0
if [[ -f "$MOCK_STATE/qemu_starts" ]]; then
  boot_num="$(cat "$MOCK_STATE/qemu_starts")"
fi
cmd="${@: -1}"
if (( boot_num < MOCK_SUCCEED_ON_BOOT )); then
  echo "ssh: connect to host 127.0.0.1 port 2222: Connection refused" >&2
  exit 255
fi
case "$cmd" in
  *"Write-Output ready"*)
    echo "ready"
    ;;
  *"LastBootUpTime"*)
    if [[ -f "$MOCK_STATE/nmi_sent" ]]; then
      echo "2026-11-27T19:05:00.0000000Z"
    else
      echo "2026-11-27T19:00:00.0000000Z"
    fi
    ;;
  *"run_guest_tests.ps1"*)
    if [[ "${MOCK_HANG_GUEST:-0}" == "1" ]]; then
      echo "starting guest tests..."
      sleep 30
    fi
    ;;
  *"Stop-Computer"*)
    if [[ -f "$MOCK_STATE/qemu.pid" ]]; then
      kill "$(cat "$MOCK_STATE/qemu.pid")" 2>/dev/null || true
    fi
    ;;
  *)
    ;;
esac
exit 0
STUB

cat <<'STUB' > "$MOCK_BIN/scp"
#!/usr/bin/env bash
if [[ -n "${MOCK_STATE:-}" ]]; then
  for arg in "$@"; do
    if [[ -d "$arg" && "${arg##*/}" == "repo" ]]; then
      (cd "$arg" && find . -type f | sort) > "$MOCK_STATE/staged_repo_files"
    fi
  done
fi
exit 0
STUB

cat <<'STUB' > "$MOCK_BIN/lsmod"
#!/usr/bin/env bash
printf 'Module                  Size  Used by\nkvm_amd               204800  0\nkvm                  1413120  1 kvm_amd\n'
STUB

chmod +x "$MOCK_BIN"/*

# 3a. Transient boot stall on attempt 1, recovery on attempt 2: preserves boot-stall-diag.txt & screenshot,
# and verifies the default QEMU_CPU from common.sh omits hv_time (non-AMD host uses host pass-through;
# AMD kvm_amd host selects Broadwell-noTSX,vendor=GenuineIntel,-vmx to prevent PatchGuard 0x109/0x115).
STATE_3A="$VM_TEST_DIR/state-3a"
RES_3A="$VM_TEST_DIR/results-3a"
MOCK_KVM_AMD="$VM_TEST_DIR/mock-kvm-amd"
mkdir -p "$STATE_3A" "$RES_3A" "$MOCK_KVM_AMD"
OUT_3A="$VM_TEST_DIR/out-3a.log"
PATH="$MOCK_BIN:$PATH" \
  KVM_AMD_SYSFS="$VM_TEST_DIR/no-kvm-amd" \
  QEMU_CPU="" \
  MOCK_STATE="$STATE_3A" \
  MOCK_SUCCEED_ON_BOOT=2 \
  BOOT_MAX_ATTEMPTS=4 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3A" shard1 > "$OUT_3A" 2>&1

if [[ "$(cat "$STATE_3A/qemu_starts")" != "2" ]]; then
  echo "FAIL (3a): expected 2 QEMU starts, got $(cat "$STATE_3A/qemu_starts")" >&2
  cat "$OUT_3A" >&2
  exit 1
fi
for staged in \
    "./scripts/ifstest_baseline.ps1" \
    "./tests/ifstest/baselines/dokan_memfs.json" \
    "./tests/ifstest/baselines/dokan_mirror.json"; do
  grep -Fxq "$staged" "$STATE_3A/staged_repo_files" || {
    echo "FAIL (3a): stage_guest_files did not stage '$staged'" >&2
    cat "$STATE_3A/staged_repo_files" >&2
    exit 1
  }
done
grep -Fxq 'host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected non-AMD default QEMU_CPU without hv_time in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
if grep -Fq 'hv_time' "$STATE_3A/qemu_args"; then
  echo "FAIL (3a): default QEMU_CPU unexpectedly included hv_time" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
fi

# 3a-amd. On AMD kvm_amd hosts, default QEMU_CPU selects Broadwell-noTSX with vendor=GenuineIntel and -vmx
# (without hv_time) so Windows clears PF_VIRT_FIRMWARE_ENABLED and never arms the broken int1 check.
STATE_3A_AMD="$VM_TEST_DIR/state-3a-amd"
RES_3A_AMD="$VM_TEST_DIR/results-3a-amd"
mkdir -p "$STATE_3A_AMD" "$RES_3A_AMD"
OUT_3A_AMD="$VM_TEST_DIR/out-3a-amd.log"
PATH="$MOCK_BIN:$PATH" \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  QEMU_CPU="" \
  MOCK_STATE="$STATE_3A_AMD" \
  MOCK_SUCCEED_ON_BOOT=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3A_AMD" shard1 > "$OUT_3A_AMD" 2>&1
grep -Fxq 'Broadwell-noTSX,vendor=GenuineIntel,-vmx,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic' "$STATE_3A_AMD/qemu_args" || {
  echo "FAIL (3a-amd): expected AMD kvm_amd default QEMU_CPU (Broadwell-noTSX,vendor=GenuineIntel,-vmx) in qemu args" >&2
  cat "$STATE_3A_AMD/qemu_args" >&2
  exit 1
}
if grep -Fq 'hv_time' "$STATE_3A_AMD/qemu_args"; then
  echo "FAIL (3a-amd): AMD default QEMU_CPU unexpectedly included hv_time" >&2
  cat "$STATE_3A_AMD/qemu_args" >&2
  exit 1
fi
grep -Fq 'cache=unsafe' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected cache=unsafe on throw-away overlay in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
grep -q 'Boot to SSH:.*(retries: 1)' "$OUT_3A" || { echo "FAIL (3a): missing retries: 1 in summary" >&2; cat "$OUT_3A" >&2; exit 1; }
[[ -s "$RES_3A/no-ssh-screen.ppm" ]] || { echo "FAIL (3a): no-ssh-screen.ppm was not retained on retry recovery" >&2; exit 1; }
[[ -s "$RES_3A/boot-stall-diag.txt" ]] || { echo "FAIL (3a): boot-stall-diag.txt missing after transient stall" >&2; exit 1; }
for expected in \
    "boot attempt 1/4" \
    "QEMU emulator version 10.2.1 (stub)" \
    "kvm_amd" \
    "QEMU Monitor Snapshot 1" \
    "QEMU Monitor Snapshot 2" \
    "stub-out: info status" \
    "stub-out: info cpus" \
    "stub-out: info registers -a" \
    "stub-out: info lapic 0" \
    "stub-out: info lapic 3" \
    "stub-out: info irq" \
    "stub-out: info pic"; do
  grep -Fq "$expected" "$RES_3A/boot-stall-diag.txt" || {
    echo "FAIL (3a): boot-stall-diag.txt missing '$expected'" >&2
    cat "$RES_3A/boot-stall-diag.txt" >&2
    exit 1
  }
done
python3 - "$RES_3A/boot-stall-diag.txt" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    raw = f.read()
assert b'\r' not in raw, 'CR bytes were not stripped from boot-stall-diag.txt'
assert b'\x1b[' not in raw, 'ANSI CSI escapes were not stripped from boot-stall-diag.txt'
PY

# 3b. Exhausting all 4 boot attempts fails cleanly, records 4 stalls (8 monitor snapshots),
# and honors an explicit QEMU_CPU override.
STATE_3B="$VM_TEST_DIR/state-3b"
RES_3B="$VM_TEST_DIR/results-3b"
mkdir -p "$STATE_3B" "$RES_3B"
OUT_3B="$VM_TEST_DIR/out-3b.log"
rc_3b=0
PATH="$MOCK_BIN:$PATH" \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  QEMU_CPU="host,hv_relaxed" \
  MOCK_STATE="$STATE_3B" \
  MOCK_SUCCEED_ON_BOOT=99 \
  BOOT_MAX_ATTEMPTS=4 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3B" shard2 > "$OUT_3B" 2>&1 || rc_3b=$?

if [[ $rc_3b -eq 0 ]]; then
  echo "FAIL (3b): expected non-zero exit when all 4 boot attempts stall" >&2
  exit 1
fi
if [[ "$(cat "$STATE_3B/qemu_starts")" != "4" ]]; then
  echo "FAIL (3b): expected 4 QEMU starts, got $(cat "$STATE_3B/qemu_starts")" >&2
  exit 1
fi
grep -Fxq 'host,hv_relaxed' "$STATE_3B/qemu_args" || {
  echo "FAIL (3b): explicit QEMU_CPU override was not passed to QEMU" >&2
  cat "$STATE_3B/qemu_args" >&2
  exit 1
}
grep -Fq 'QEMU CPU: host,hv_relaxed' "$RES_3B/boot-stall-diag.txt" || {
  echo "FAIL (3b): boot-stall-diag.txt did not record overridden QEMU_CPU" >&2
  cat "$RES_3B/boot-stall-diag.txt" >&2
  exit 1
}
[[ -s "$RES_3B/no-ssh-screen.ppm" ]] || { echo "FAIL (3b): no-ssh-screen.ppm missing" >&2; exit 1; }
snap_count="$(grep -c -- '--- QEMU Monitor Snapshot ' "$RES_3B/boot-stall-diag.txt")"
if [[ "$snap_count" != "8" ]]; then
  echo "FAIL (3b): expected 8 monitor snapshots across 4 failed boots, got $snap_count" >&2
  exit 1
fi
for n in 1 2 3 4; do
  grep -Fq "boot attempt ${n}/4" "$RES_3B/boot-stall-diag.txt" || {
    echo "FAIL (3b): missing boot attempt ${n}/4 in boot-stall-diag.txt" >&2
    exit 1
  }
done

# 3c. Invalid retry/timeout env vars are rejected immediately with exit code 2.
rc_3c=0
BOOT_MAX_ATTEMPTS=0 ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3B" shard1 >/dev/null 2>&1 || rc_3c=$?
if [[ $rc_3c -ne 2 ]]; then
  echo "FAIL (3c): expected exit code 2 for BOOT_MAX_ATTEMPTS=0, got $rc_3c" >&2
  exit 1
fi
rc_3c_idle=0
GUEST_IDLE_TIMEOUT=-1 ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3B" shard1 >/dev/null 2>&1 || rc_3c_idle=$?
if [[ $rc_3c_idle -ne 2 ]]; then
  echo "FAIL (3c): expected exit code 2 for GUEST_IDLE_TIMEOUT=-1, got $rc_3c_idle" >&2
  exit 1
fi

# 3d. Idle SSH watchdog fires before GUEST_TEST_TIMEOUT, captures pre-NMI QEMU monitor diagnostics,
# saves hang-screen.ppm, and injects NMI.
STATE_3D="$VM_TEST_DIR/state-3d"
RES_3D="$VM_TEST_DIR/results-3d"
mkdir -p "$STATE_3D" "$RES_3D"
OUT_3D="$VM_TEST_DIR/out-3d.log"
rc_3d=0
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3D" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_HANG_GUEST=1 \
  GUEST_TEST_TIMEOUT=60 \
  GUEST_IDLE_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3D" shard1 > "$OUT_3D" 2>&1 || rc_3d=$?
if [[ $rc_3d -eq 0 ]]; then
  echo "FAIL (3d): expected non-zero exit when guest hits idle watchdog" >&2
  cat "$OUT_3D" >&2
  exit 1
fi
grep -Fq 'idle timeout (1s without guest output)' "$OUT_3D" || {
  echo "FAIL (3d): expected idle timeout reason in output" >&2
  cat "$OUT_3D" >&2
  exit 1
}
[[ -f "$STATE_3D/nmi_sent" ]] || { echo "FAIL (3d): NMI was not injected on idle timeout" >&2; exit 1; }
[[ -s "$RES_3D/hang-screen.ppm" ]] || { echo "FAIL (3d): hang-screen.ppm missing on idle timeout" >&2; exit 1; }
[[ -s "$RES_3D/boot-stall-diag.txt" ]] || { echo "FAIL (3d): pre-NMI boot-stall-diag.txt missing" >&2; exit 1; }
grep -Fq 'pre-NMI (idle timeout (1s without guest output))' "$RES_3D/boot-stall-diag.txt" || {
  echo "FAIL (3d): boot-stall-diag.txt missing pre-NMI context" >&2
  cat "$RES_3D/boot-stall-diag.txt" >&2
  exit 1
}
echo "run_vm_tests.sh boot retry, idle watchdog, & monitor stall diagnostics unit tests passed."

echo "=== 4. image_cache_key.sh determinism & independence from common.sh ==="
KEY_COPY="$WORK_DIR/repo-copy"
mkdir -p "$KEY_COPY/scripts/ci/vm" "$KEY_COPY/scripts" "$KEY_COPY/cert"
cp -r scripts/ci/vm/os scripts/ci/vm/provisioning "$KEY_COPY/scripts/ci/vm/"
cp scripts/ci/vm/image_cache_key.sh scripts/ci/vm/bake_image.sh scripts/ci/vm/common.sh "$KEY_COPY/scripts/ci/vm/"
cp scripts/install_wlk_ifstest.ps1 "$KEY_COPY/scripts/"
cp cert/DokanCA.cer "$KEY_COPY/cert/"
key_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
echo "# runtime-only comment" >> "$KEY_COPY/scripts/ci/vm/common.sh"
key_after_common="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_before" != "$key_after_common" ]]; then
  echo "FAIL (4): image_cache_key.sh changed when runtime-only common.sh changed ($key_before vs $key_after_common)" >&2
  exit 1
fi
echo "# provisioning change" >> "$KEY_COPY/scripts/ci/vm/provisioning/provision_guest.ps1"
key_after_prov="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_before" == "$key_after_prov" ]]; then
  echo "FAIL (4): image_cache_key.sh did not change when provisioning/provision_guest.ps1 changed" >&2
  exit 1
fi
echo "image_cache_key.sh unit tests passed."

echo "=== 5. Shared scripts/ci/classify_changes.py path classifier ==="
python3 - << 'EOF'
import os
import subprocess
import tempfile

def classify(mode, paths):
    out = subprocess.check_output(
        ['python3', 'scripts/ci/classify_changes.py', '--mode', mode, '--from-stdin'],
        input=('\n'.join(paths) + ('\n' if paths else '')).encode('utf-8'),
    ).decode('utf-8').strip()
    return out

# --mode code (build-and-test.yml)
assert classify('code', ['README.md', 'documentations/mainpage.md', 'tests/fstest/CONFORMANCE_GAPS.md', 'tests/ifstest/baselines/schema.md']) == 'false'
assert classify('code', ['samples/dokan_memfs/README.md', 'scripts/ci/README.md', '.clang-format', 'license.mit.txt']) == 'false'
assert classify('code', ['.github/workflows/codeql-driver.yml', '.github/workflows/docs.yml', '.github/workflows/sonarcloud.yml', '.github/dependabot.yml']) == 'false'
assert classify('code', ['CHANGELOG.md']) == 'true'
assert classify('code', ['tests/fstest/LICENSE']) == 'true'
assert classify('code', ['tests/fstest/baselines/dokan_memfs.json']) == 'true'
assert classify('code', ['tests/ifstest/baselines/dokan_memfs.json']) == 'true'
assert classify('code', ['scripts/ci/summarize_vm_results.py']) == 'true'
assert classify('code', ['README.md', 'sys/create.c']) == 'true'
assert classify('code', ['.github/workflows/build-and-test.yml']) == 'true'
assert classify('code', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
assert classify('code', ['scripts/ci/classify_changes.py']) == 'true'
assert classify('code', []) == 'true'  # fail-open on empty diff

# --mode sonar (sonarcloud.yml)
assert classify('sonar', ['README.md', 'CHANGELOG.md', 'documentations/mainpage.md']) == 'false'
assert classify('sonar', ['tests/fstest/core/foo.cpp', 'tests/ifstest/baselines/dokan_memfs.json', 'tests/ifstest/baselines/schema.md', 'scripts/ci/classify_changes.py', 'scripts/ci/summarize_vm_results.py', '.github/actions/setup-qemu-kvm/action.yml']) == 'false'
assert classify('sonar', ['.github/workflows/build-and-test.yml', '.github/workflows/cleanup-pr-caches.yml', '.github/workflows/codeql-driver.yml']) == 'false'
assert classify('sonar', ['.github/workflows/sonarcloud.yml']) == 'true'
assert classify('sonar', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
assert classify('sonar', ['scripts/sonar-build.ps1']) == 'true'
assert classify('sonar', ['dokan/create.c']) == 'true'
assert classify('sonar', []) == 'true'  # fail-open on empty diff

# --mode driver (codeql-driver.yml)
assert classify('driver', ['README.md', 'dokan/create.c', 'samples/mirror/mirror.c', 'scripts/ci/classify_changes.py']) == 'false'
assert classify('driver', ['sys/dokan.h']) == 'true'
assert classify('driver', ['sys/util/fcb.c']) == 'true'
assert classify('driver', ['Dokan.props']) == 'true'
assert classify('driver', ['dokan.sln']) == 'true'
assert classify('driver', ['scripts/build_helper.ps1']) == 'true'
assert classify('driver', ['.github/workflows/codeql-driver.yml']) == 'true'
assert classify('driver', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
assert classify('driver', []) == 'true'  # fail-open on empty diff

# --github-output contract (writes <key>=true|false)
with tempfile.TemporaryDirectory() as tmp:
    gh_out = os.path.join(tmp, 'github_output.txt')
    env = dict(os.environ, GITHUB_OUTPUT=gh_out)
    subprocess.run(
        ['python3', 'scripts/ci/classify_changes.py', '--mode', 'driver', '--from-stdin', '--github-output', 'driver'],
        input=b'sys/create.c\n',
        env=env,
        check=True,
        stdout=subprocess.DEVNULL,
    )
    with open(gh_out, encoding='utf-8') as f:
        assert f.read().strip() == 'driver=true'

# Real git-diff collection (--event push / pull_request, core.quotePath=false, fail-open)
classifier_abs = os.path.abspath('scripts/ci/classify_changes.py')
with tempfile.TemporaryDirectory() as tmp:
    def git_run(*args):
        return subprocess.check_output(['git', *args], cwd=tmp, text=True).strip()

    # Non-git directory fails open
    non_git_out = subprocess.check_output(
        ['python3', classifier_abs, '--mode', 'code', '--event', 'pull_request'],
        cwd=tmp,
        text=True,
    ).strip()
    assert non_git_out == 'true'

    git_run('init', '-b', 'master')
    git_run('config', 'user.email', 'ci-test@example.com')
    git_run('config', 'user.name', 'CI Test')
    os.makedirs(os.path.join(tmp, 'documentations'), exist_ok=True)
    with open(os.path.join(tmp, 'README.md'), 'w', encoding='utf-8') as f:
        f.write('v1\n')
    git_run('add', 'README.md')
    git_run('commit', '-m', 'init')
    base_sha = git_run('rev-parse', 'HEAD')

    # Non-ASCII doc path must not be octal-quoted into a false positive
    non_ascii_doc = os.path.join(tmp, 'documentations', 'caf\u00e9.md')
    with open(non_ascii_doc, 'w', encoding='utf-8') as f:
        f.write('doc\n')
    git_run('add', 'documentations')
    git_run('commit', '-m', 'non-ascii doc')

    for mode in ('code', 'driver', 'sonar'):
        assert subprocess.check_output(
            ['python3', classifier_abs, '--mode', mode, '--event', 'push', '--before-sha', base_sha],
            cwd=tmp, text=True,
        ).strip() == 'false'
        assert subprocess.check_output(
            ['python3', classifier_abs, '--mode', mode, '--event', 'pull_request'],
            cwd=tmp, text=True,
        ).strip() == 'false'

    # Zero SHA and unknown SHA fail open on push
    for bad_sha in ('0' * 40, 'f' * 40):
        assert subprocess.check_output(
            ['python3', classifier_abs, '--mode', 'code', '--event', 'push', '--before-sha', bad_sha],
            cwd=tmp, text=True,
        ).strip() == 'true'

    # Driver source file triggers all three modes
    os.makedirs(os.path.join(tmp, 'sys'), exist_ok=True)
    with open(os.path.join(tmp, 'sys', 'create.c'), 'w', encoding='utf-8') as f:
        f.write('/* stub */\n')
    git_run('add', 'sys/create.c')
    git_run('commit', '-m', 'driver change')
    for mode in ('code', 'driver', 'sonar'):
        assert subprocess.check_output(
            ['python3', classifier_abs, '--mode', mode, '--event', 'pull_request'],
            cwd=tmp, text=True,
        ).strip() == 'true'

print('scripts/ci/classify_changes.py unit tests passed.')
EOF

echo "=== 6. codeql-driver.yml SARIF %SRCROOT% path normalizer ==="
python3 - << 'EOF'
import json
import os
import re
import subprocess
import tempfile
import textwrap

with open('.github/workflows/codeql-driver.yml', encoding='utf-8') as f:
    workflow = f.read()

m = re.search(
    r"\$py = @'\n(.*?)\n[ \t]*'@(?:\r?\n|\Z)",
    workflow,
    re.S,
)
assert m, 'Failed to extract SARIF normalizer heredoc from codeql-driver.yml'
normalizer = textwrap.dedent(m.group(1))

sample = {
    'version': '2.1.0',
    'runs': [{
        'tool': {
            'extensions': [{
                'locations': [{'uri': 'file:///C:/Users/runneradmin/.codeql/packages/qlpack.yml'}],
            }],
        },
        'artifacts': [
            {'location': {'uri': 'dokan.h', 'uriBaseId': '%SRCROOT%', 'index': 0}},
            {'location': {'uri': 'util/log.c', 'uriBaseId': '%SRCROOT%', 'index': 1}},
            {'location': {'uri': 'sys/already.c', 'uriBaseId': '%SRCROOT%', 'index': 2}},
            {'location': {'uri': '../dokan/public.h', 'uriBaseId': '%SRCROOT%', 'index': 3}},
        ],
        'results': [{
            'ruleId': 'cpp/drivers/wdk-deprecated-api',
            'locations': [{
                'physicalLocation': {
                    'artifactLocation': {'uri': 'dokan.h', 'uriBaseId': '%SRCROOT%', 'index': 0},
                },
            }],
            'relatedLocations': [{
                'physicalLocation': {
                    'artifactLocation': {'uri': 'util/log.c', 'uriBaseId': '%SRCROOT%', 'index': 1},
                },
            }],
        }],
    }],
}

with tempfile.TemporaryDirectory() as tmp:
    src = os.path.join(tmp, 'in.sarif')
    dst = os.path.join(tmp, 'out.sarif')
    with open(src, 'w', encoding='utf-8') as f:
        json.dump(sample, f)
    subprocess.run(['python3', '-', src, dst], input=normalizer.encode('utf-8'), check=True)
    with open(dst, encoding='utf-8') as f:
        out = json.load(f)

run = out['runs'][0]
assert run['tool']['extensions'][0]['locations'][0]['uri'].startswith('file:///')
assert [a['location']['uri'] for a in run['artifacts']] == [
    'sys/dokan.h', 'sys/util/log.c', 'sys/already.c', '../dokan/public.h',
]
assert run['results'][0]['locations'][0]['physicalLocation']['artifactLocation']['uri'] == 'sys/dokan.h'
assert run['results'][0]['relatedLocations'][0]['physicalLocation']['artifactLocation']['uri'] == 'sys/util/log.c'
print('codeql-driver.yml SARIF path normalizer unit tests passed.')
EOF

echo "=== 7. tests/ifstest/baselines strict RFC 8259 formatting lints & -t/-g cross-check ==="
python3 - << 'EOF'
import glob
import json
import os
import re

# Semantic schema & inheritance validation lives once in scripts/ifstest_baseline.ps1
# (exercised in Section 2). Section 7 owns strict RFC 8259 syntax/formatting lints
# (no BOM, LF, trailing newline, no duplicate keys, canonical key ordering, sorted
# xfails, committed allow_xpass status pinning) and the -t/-g / $Configs cross-check.
ENTRY_KEY_ORDER = ('reason', 'expected_statuses', 'os_min_build', 'os_max_build', 'arch', 'allow_xpass')

def parse_strict_json_bytes(raw, label):
    assert not raw.startswith(b'\xef\xbb\xbf'), f'UTF-8 BOM not allowed in {label}'
    assert b'\r' not in raw, f'CRLF line endings not allowed in {label}'
    assert raw.endswith(b'\n'), f'Missing trailing newline in {label}'
    def reject_dups(pairs):
        d = {}
        for k, v in pairs:
            assert k not in d, f'Duplicate JSON key {k!r} in {label}'
            d[k] = v
        return d
    return json.loads(raw.decode('utf-8'), object_pairs_hook=reject_dups)

def load_strict_json(path):
    with open(path, 'rb') as f:
        return parse_strict_json_bytes(f.read(), path)

# Verify strict RFC 8259 linter rejects BOM, CRLF, duplicate keys, comments, trailing commas, leading zeros.
for bad_raw in (
    b'\xef\xbb\xbf{}\n',
    b'{}\r\n',
    b'{}',
    b'{"a": 1, "a": 2}\n',
    b'{"nested": {"k": 1, "k": 2}}\n',
    b'{"a": 1,}\n',
    b'[1,]\n',
    b'{"a": 01}\n',
    b'// comment\n{}\n',
):
    rejected = False
    try:
        parse_strict_json_bytes(bad_raw, '<negative-test>')
    except (AssertionError, json.JSONDecodeError, UnicodeDecodeError):
        rejected = True
    assert rejected, f'parse_strict_json_bytes unexpectedly accepted {bad_raw!r}'

docs = {}
def load_manifest(path):
    abs_p = os.path.abspath(path)
    if abs_p not in docs:
        doc = load_strict_json(abs_p)
        for tname, tdef in doc['targets'].items():
            xfails = tdef.get('xfails', {})
            xkeys = list(xfails.keys())
            assert xkeys == sorted(xkeys), f'xfails keys not sorted lexicographically in {path}:{tname}'
            for tid, entry in xfails.items():
                expected_order = [k for k in ENTRY_KEY_ORDER if k in entry]
                assert list(entry.keys()) == expected_order, (
                    f'Entry key order mismatch in {path}:{tname}:{tid}: {list(entry.keys())} != {expected_order}'
                )
                if entry.get('allow_xpass'):
                    assert 'expected_statuses' in entry, (
                        f'Committed allow_xpass entry must pin expected_statuses: {path}:{tname}:{tid}'
                    )
        docs[abs_p] = doc
    return docs[abs_p]

def resolve_target(path, tname):
    abs_p = os.path.abspath(path)
    tdef = load_manifest(abs_p)['targets'][tname]
    resolved = {}
    if 'extends' in tdef:
        pfile = os.path.join(os.path.dirname(abs_p), tdef['extends_file']) if 'extends_file' in tdef else abs_p
        resolved = resolve_target(pfile, tdef['extends'])
        for rid in tdef.get('remove_xfails', []):
            del resolved[rid]
    resolved.update(tdef.get('xfails', {}))
    return resolved

manifests = sorted(glob.glob('tests/ifstest/baselines/dokan_*.json'))
assert manifests == [
    'tests/ifstest/baselines/dokan_memfs.json',
    'tests/ifstest/baselines/dokan_mirror.json',
], f'Unexpected baseline manifests: {manifests}'

resolved_by_manifest = {}
for mpath in manifests:
    doc = load_manifest(mpath)
    concrete = {
        tname: resolve_target(mpath, tname)
        for tname, tdef in doc['targets'].items()
        if not tdef.get('abstract', False)
    }
    assert len(concrete) > 0, f'No concrete targets in {mpath}'
    resolved_by_manifest[mpath] = concrete

def extract_ifstest_exclusions_and_targets(ps1_path):
    with open(ps1_path, encoding='utf-8') as f:
        text = f.read()
    m = re.search(r'\$ifstestParameters\s*=\s*@\((.*?)\n\)', text, re.S)
    assert m, f'Failed to extract $ifstestParameters from {ps1_path}'
    block = m.group(1)
    # Extract quoted tokens while skipping PowerShell comments outside quotes.
    flat = []
    for raw_line in block.splitlines():
        for m_tok in re.finditer(r'#[^\n]*|"([^"]*)"|\'([^\']*)\'', raw_line):
            if m_tok.group(1) is not None:
                flat.append(m_tok.group(1))
            elif m_tok.group(2) is not None:
                flat.append(m_tok.group(2))
    excl_tests, excl_groups = set(), set()
    i = 0
    while i + 1 < len(flat):
        if flat[i] == '-t':
            excl_tests.add(flat[i + 1])
            i += 2
        elif flat[i] == '-g':
            excl_groups.add(flat[i + 1])
            i += 2
        else:
            i += 1
    assert excl_tests and excl_groups, f'Failed to parse -t/-g exclusions in {ps1_path}'

    cfg_m = re.search(r'\$Configs\s*=\s*@\((.*?)\n\)', text, re.S)
    assert cfg_m, f'Failed to extract $Configs from {ps1_path}'
    non_unc_targets = set()
    for entry in re.findall(r'@\{(.*?)\}', cfg_m.group(1), re.S):
        dest_m = re.search(r'"Destination"\s*=\s*"([^"]+)"', entry)
        tgt_m = re.search(r'"Target"\s*=\s*"([^"]+)"', entry)
        assert dest_m and tgt_m, f'Malformed $Configs block in {ps1_path}'
        if not dest_m.group(1).startswith('\\\\'):
            non_unc_targets.add(tgt_m.group(1))
    return excl_tests, excl_groups, non_unc_targets

for ps1_path, mpath in (
    ('samples/memfs_test.ps1', 'tests/ifstest/baselines/dokan_memfs.json'),
    ('samples/mirror_test.ps1', 'tests/ifstest/baselines/dokan_mirror.json'),
):
    excl_tests, excl_groups, expected_targets = extract_ifstest_exclusions_and_targets(ps1_path)
    concrete = resolved_by_manifest[mpath]
    assert set(concrete.keys()) == expected_targets, (
        f'Concrete targets in {mpath} ({sorted(concrete.keys())}) != non-UNC targets in {ps1_path} ({sorted(expected_targets)})'
    )
    for tname, entries in concrete.items():
        for tid in entries:
            grp, tst = tid.split('.', 1)
            assert grp not in excl_groups, f'{mpath}:{tname} baselines {tid} whose group {grp!r} is excluded by -g in {ps1_path}'
            assert tst not in excl_tests, f'{mpath}:{tname} baselines {tid} whose test {tst!r} is excluded by -t in {ps1_path}'

print('tests/ifstest/baselines validation and -t/-g cross-check passed.')
EOF

echo "=== 8. scripts/ci/summarize_vm_results.py unit tests ==="
python3 - << 'EOF'
import json
import os
import subprocess
import tempfile

script = os.path.abspath('scripts/ci/summarize_vm_results.py')

with tempfile.TemporaryDirectory() as tmp:
    # 8a. Missing directory and empty directory succeed gracefully
    missing_out = subprocess.check_output(
        ['python3', script, '--results-dir', os.path.join(tmp, 'does-not-exist'), '--title', 'Missing Dir'],
        text=True,
    )
    assert '## Missing Dir' in missing_out and 'No test scorecard JSON files' in missing_out

    empty_dir = os.path.join(tmp, 'empty')
    os.makedirs(empty_dir)
    empty_out = subprocess.check_output(
        ['python3', script, '--results-dir', empty_dir, '--title', 'Empty Dir'],
        text=True,
    )
    assert 'No test scorecard JSON files' in empty_out

    # 8b. Mixed dokan_fstest + HLK IFSTest scorecards + corrupt JSON + Markdown escaping
    res_dir = os.path.join(tmp, 'results')
    os.makedirs(res_dir)
    with open(os.path.join(res_dir, 'ntfs_strict.json'), 'w', encoding='utf-8') as f:
        json.dump({
            'schema_version': 1, 'mode': 'strict', 'target': '', 'target_arch': 'x64',
            'exit_code': 0,
            'summary': {'total': 200, 'pass': 195, 'xfail': 0, 'crash_skipped': 0, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'skip': 5, 'score_pct': 100.0},
            'tests': [],
        }, f)
    with open(os.path.join(res_dir, 'memfs_x64_drive.json'), 'w', encoding='utf-8') as f:
        json.dump({
            'schema_version': 1, 'mode': 'baseline', 'target': 'memfs_drive', 'target_arch': 'x64',
            'exit_code': 3,
            'summary': {'total': 200, 'pass': 140, 'xfail': 58, 'crash_skipped': 1, 'xpass': 1, 'xpass_allowed': 1, 'fail': 0, 'skip': 0, 'score_pct': 71.0},
            'tests': [
                {'id': 'CreateOpenTest.FixedOne', 'outcome': 'XPASS', 'xfail_reason': 'Fixed bug <tag> | `code`'},
            ],
        }, f)
    with open(os.path.join(res_dir, 'ifstest_memfs_x64_drive.json'), 'w', encoding='utf-8') as f:
        json.dump({
            'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
            'target': 'memfs_drive', 'target_arch': 'x64',
            'xpass_policy': 'fail', 'failure_policy': 'enforce', 'exit_code': 1,
            'summary': {'total': 113, 'pass': 85, 'xfail': 19, 'xpass': 0, 'xpass_allowed': 7, 'fail': 2, 'score_pct': 81.42},
            'incomplete_groups': ['OpLocks'],
            'malformed_blocks': ['FileInformation.BadTest: malformed Status'],
            'unobserved_xfails': ['FileInformation.StaleTest'],
            'tests': [
                {
                    'id': 'Security.SetOwnerSecurityTest', 'outcome': 'FAIL',
                    'statuses': ['C0000095'], 'unmaskable': True, 'status_mismatch': False,
                    'diagnostics': ['Status=C0000095 (IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE)\nline2'],
                },
                {
                    'id': 'FileLocking.LockKeyTest', 'outcome': 'FAIL',
                    'statuses': ['C000001E'], 'unmaskable': False, 'status_mismatch': True,
                    'expected_statuses': ['C0000095'],
                    'diagnostics': ['Status=C000001E | <bad>'],
                },
            ],
        }, f)
    with open(os.path.join(res_dir, 'ifstest_mirror_x64_drive.json'), 'w', encoding='utf-8') as f:
        json.dump({
            'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
            'target': 'mirror_drive', 'target_arch': 'x64',
            'xpass_policy': 'fail', 'failure_policy': 'warn', 'exit_code': 0,
            'summary': {'total': 112, 'pass': 80, 'xfail': 24, 'xpass': 0, 'xpass_allowed': 7, 'fail': 1, 'score_pct': 77.68},
            'tests': [
                {'id': 'ReadWrite.WarnFailTest', 'outcome': 'FAIL', 'statuses': ['C0000024'], 'diagnostics': ['Mismatch']},
            ],
        }, f)
    with open(os.path.join(res_dir, 'ifstest_xpass_warn.json'), 'w', encoding='utf-8') as f:
        json.dump({
            'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
            'target': 'xpass_warn_target', 'target_arch': 'x64',
            'xpass_policy': 'warn', 'failure_policy': 'enforce', 'exit_code': 0,
            'summary': {'total': 10, 'pass': 9, 'xfail': 0, 'xpass': 1, 'xpass_allowed': 0, 'fail': 0, 'unobserved_xfails': 0, 'score_pct': 100.0},
            'tests': [
                {'id': 'FileInformation.NowPassingTest', 'outcome': 'XPASS', 'xfail_reason': 'Fixed'},
            ],
        }, f)
    with open(os.path.join(res_dir, 'ifstest_unobserved.json'), 'w', encoding='utf-8') as f:
        json.dump({
            'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
            'target': 'unobserved_target', 'target_arch': 'x64',
            'xpass_policy': 'fail', 'failure_policy': 'enforce', 'filtered_run': False, 'exit_code': 3,
            'summary': {'total': 10, 'pass': 10, 'xfail': 0, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'unobserved_xfails': 1, 'score_pct': 100.0},
            'unobserved_xfails': ['FileInformation.FileInformation'],
            'tests': [],
        }, f)
    with open(os.path.join(res_dir, 'ifstest_zero.json'), 'w', encoding='utf-8') as f:
        f.write('{"schema_version":1,"suite":"hlk_ifstest","target":"zero_target","target_arch":"x64","xpass_policy":"fail","failure_policy":"enforce","exit_code":2,"summary":{"total":0,"pass":0,"xfail":0,"xpass":0,"xpass_allowed":0,"fail":0,"unobserved_xfails":1,"score_pct":NaN},"unobserved_xfails":["FileInformation.TimeStampTest"],"tests":[]}')
    with open(os.path.join(res_dir, 'zz_corrupt.json'), 'w', encoding='utf-8') as f:
        f.write('{not valid json')
    with open(os.path.join(res_dir, 'zz_bad_utf8.json'), 'wb') as f:
        f.write(b'\xff\xfeinvalid')

    summary_file = os.path.join(tmp, 'step_summary.md')
    with open(summary_file, 'w', encoding='utf-8') as f:
        f.write('existing line\n')

    subprocess.run(
        ['python3', script, '--results-dir', res_dir, '--title', 'VM Test Scorecards (server2022, shard1)', '--summary-file', summary_file],
        check=True,
    )
    with open(summary_file, encoding='utf-8') as f:
        md = f.read()

    assert md.startswith('existing line\n## VM Test Scorecards (server2022, shard1)\n')
    assert '### dokan_fstest' in md
    assert '### HLK IFSTest' in md
    assert '| `ntfs_strict` | x64 | strict | 200 | 195 | 0 | 0 | 0 | 5 | 100.0% | PASS |' in md
    assert '| `memfs_drive` | x64 | baseline | 200 | 141 | 58 | 1 | 0 | 0 | 71.0% | XPASS (exit 3) |' in md
    assert '| `memfs_drive` | x64 | enforce/fail | 113 | 92 | 19 | 0 | 2 | 81.4% | FAIL (exit 1) |' in md
    assert '| `mirror_drive` | x64 | warn/fail | 112 | 87 | 24 | 0 | 1 | 77.7% | PASS (warn) |' in md
    assert '| `xpass_warn_target` | x64 | enforce/warn | 10 | 9 | 0 | 1 | 0 | 100.0% | PASS (warn) |' in md
    assert '| `unobserved_target` | x64 | enforce/fail | 10 | 10 | 0 | 0 | 0 | 100.0% | UNOBSERVED (exit 3) |' in md
    assert 'Exited with code `3`.' not in md
    assert '**FAIL** `Security.SetOwnerSecurityTest` [`C0000095`] (unmaskable)' in md
    assert '**FAIL** `FileLocking.LockKeyTest` [`C000001E`] (status mismatch; expected C0000095) — Status=C000001E | &lt;bad&gt;' in md
    assert '**XPASS** `CreateOpenTest.FixedOne` — Fixed bug &lt;tag&gt; | \'code\'' in md
    assert '**Incomplete groups** (missing `40000006` trailer): `OpLocks`' in md
    assert '**Malformed record**: FileInformation.BadTest: malformed Status' in md
    assert '**Unobserved active baseline entries**: `FileInformation.StaleTest`' in md
    assert '**Unobserved active baseline entries**: `FileInformation.FileInformation`' in md
    assert '| `zero_target` | x64 | enforce/fail | 0 | 0 | 0 | 0 | 0 | N/A | ERROR (exit 2) |' in md
    assert 'Exited with code `2` (zero parsed test results).' in md
    assert '#### Unreadable Scorecards' in md and 'zz_corrupt.json' in md and 'zz_bad_utf8.json' in md

print('scripts/ci/summarize_vm_results.py unit tests passed.')
EOF

echo "=== All CI script unit tests passed ==="
