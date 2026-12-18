#!/usr/bin/env bash
# Behavioral unit tests for CI failure/post-merge paths that green CI runs never
# exercise directly:
#   1. cleanup-pr-caches.yml jq run-matcher, cleanup PR-state guard, & master cache pruning filter
#   2. scripts/ci/test_ifstest_baseline.ps1 (HLK IFSTest parser, baseline
#      resolver, evaluator, expected_groups, fstest_common.ps1 helpers, AST
#      -t/-g/$Configs cross-check, & live scorecard emission; StrictMode v2)
#   3. scripts/ci/install_cygwin.ps1 Assert-CygwinGpgVerification (GOODSIG/EXPKEYSIG/REVKEYSIG)
#   4. scripts/ci/vm/provisioning/verifier_helpers.ps1 Driver Verifier guards
#   5. scripts/ci/vm/run_guest_tests.ps1 Session-0 trampoline & .ps1 syntax checks
#   6. scripts/ci/vm/run_vm_tests.sh staging, boot retries, idle watchdog, installer shard (fresh overlays, reboot, staging failure), & stall diagnostics
#   7. scripts/ci/vm/image_cache_key.sh determinism & independence from runtime-only common.sh
#   8. scripts/ci/classify_changes.py path modes (code/sonar/driver/fstest/fstest-build/codeql-*) & git-diff collection
#   9. codeql-driver.yml SARIF %SRCROOT% path normalizer & scripts/ci/filter_codeql_sarif.py
#  10. scripts/ci/lint_ifstest_baselines.py strict RFC 8259 formatting lints
#  11. scripts/ci/test_summarize_vm_results.py Markdown summary & PS/C++ contract tests
#  12. sys/tools/ci_hygiene_check.py Layer 1 & manifest hygiene self-tests
#  13. tests/bench/scripts/test_compare_bench.py, v2_baseline.json schema, run_bench.ps1 helpers, & run_vm_bench.sh tests
#  14. Local-release contract: CI-env AST guard, build_helper.ps1 helpers, dokan.ddf/WiX parity, & sign.ps1 mock-signtool
# Uses only tools preinstalled on ubuntu-latest (jq, pwsh, python3 stdlib).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "=== 1. cleanup-pr-caches.yml jq filters & cleanup PR-state guard ==="
python3 - << 'EOF'
import json
import os
import re
import stat
import subprocess
import tempfile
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
        {'id': 40, 'ref': 'refs/heads/master', 'key': 'fstest-tools-bin-aaa',
         'created_at': '2026-11-29T15:00:00Z', 'last_accessed_at': '2026-11-29T15:00:00Z', 'size_in_bytes': 50},
        {'id': 41, 'ref': 'refs/heads/master', 'key': 'fstest-tools-bin-bbb',
         'created_at': '2026-11-28T15:00:00Z', 'last_accessed_at': '2026-11-28T15:00:00Z', 'size_in_bytes': 50},
        {'id': 42, 'ref': 'refs/heads/master', 'key': 'fstest-tools-bin-ccc',
         'created_at': '2026-11-27T15:00:00Z', 'last_accessed_at': '2026-11-27T15:00:00Z', 'size_in_bytes': 50},
        # driver-test-bin keeps newest 2 (48, 49) and prunes stale 3rd (490)
        {'id': 48, 'ref': 'refs/heads/master', 'key': 'driver-test-bin-aaa',
         'created_at': '2026-11-29T15:00:00Z', 'last_accessed_at': '2026-11-29T15:00:00Z', 'size_in_bytes': 40},
        {'id': 49, 'ref': 'refs/heads/master', 'key': 'driver-test-bin-bbb',
         'created_at': '2026-11-28T15:00:00Z', 'last_accessed_at': '2026-11-28T15:00:00Z', 'size_in_bytes': 40},
        {'id': 490, 'ref': 'refs/heads/master', 'key': 'driver-test-bin-ccc',
         'created_at': '2026-11-27T15:00:00Z', 'last_accessed_at': '2026-11-27T15:00:00Z', 'size_in_bytes': 40},
        # msys2 keeps newest 2 (43, 44) across concurrent runner image versions and prunes stale 3rd (47)
        {'id': 43, 'ref': 'refs/heads/master', 'key': 'msys2-toolchains-2026-w48-20261129.326.1',
         'created_at': '2026-11-29T15:30:00Z', 'last_accessed_at': '2026-11-29T15:30:00Z', 'size_in_bytes': 215},
        {'id': 44, 'ref': 'refs/heads/master', 'key': 'msys2-toolchains-2026-w48-20261123.321.1',
         'created_at': '2026-11-28T15:30:00Z', 'last_accessed_at': '2026-11-28T15:30:00Z', 'size_in_bytes': 215},
        {'id': 47, 'ref': 'refs/heads/master', 'key': 'msys2-toolchains-2026-w47-20261116.310.1',
         'created_at': '2026-11-22T15:30:00Z', 'last_accessed_at': '2026-11-22T15:30:00Z', 'size_in_bytes': 215},
        # sonar-cache keeps newest (45) and prunes stale older entry (46)
        {'id': 45, 'ref': 'refs/heads/master', 'key': 'sonar-cache-Windows-new',
         'created_at': '2026-11-29T16:00:00Z', 'last_accessed_at': '2026-11-29T16:00:00Z', 'size_in_bytes': 120},
        {'id': 46, 'ref': 'refs/heads/master', 'key': 'sonar-cache-Windows-old',
         'created_at': '2026-11-27T16:00:00Z', 'last_accessed_at': '2026-11-27T16:00:00Z', 'size_in_bytes': 120},
        # wixca-nuget and dokan2-installer each keep newest and prune stale older entry
        {'id': 461, 'ref': 'refs/heads/master', 'key': 'wixca-nuget-new',
         'created_at': '2026-11-29T16:00:00Z', 'last_accessed_at': '2026-11-29T16:00:00Z', 'size_in_bytes': 5},
        {'id': 462, 'ref': 'refs/heads/master', 'key': 'wixca-nuget-old',
         'created_at': '2026-11-27T16:00:00Z', 'last_accessed_at': '2026-11-27T16:00:00Z', 'size_in_bytes': 5},
        {'id': 463, 'ref': 'refs/heads/master', 'key': 'dokan2-installer-2.3.1.1000-new',
         'created_at': '2026-11-29T16:00:00Z', 'last_accessed_at': '2026-11-29T16:00:00Z', 'size_in_bytes': 20},
        {'id': 464, 'ref': 'refs/heads/master', 'key': 'dokan2-installer-2.3.0.1000-old',
         'created_at': '2026-11-27T16:00:00Z', 'last_accessed_at': '2026-11-27T16:00:00Z', 'size_in_bytes': 20},
        # Non-master ref and unrecognized key must NEVER be pruned
        {'id': 50, 'ref': 'refs/pull/42/merge', 'key': f'vm-image-server2022-{h1}',
         'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 3000},
        {'id': 51, 'ref': 'refs/pull/42/merge', 'key': f'vm-image-server2025-{h1}',
         'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 3500},
        {'id': 52, 'ref': 'refs/pull/105/merge', 'key': f'vm-image-server2019-{h1}',
         'created_at': '2026-11-21T00:00:00Z', 'last_accessed_at': '2026-11-21T00:00:00Z', 'size_in_bytes': 3000},
        {'id': 53, 'ref': 'refs/pull/notanumber/merge', 'key': 'bad-ref-cache',
         'created_at': '2026-11-21T00:00:00Z', 'last_accessed_at': '2026-11-21T00:00:00Z', 'size_in_bytes': 10},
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
assert pruned_ids == ['11', '31', '42', '46', '462', '464', '47', '490'], f'Unexpected pruned cache IDs: {pruned_ids}'

m_pr_refs = re.search(
    r"read -r -d '' pr_cache_refs_jq_filter <<'PR_CACHE_JQ' \|\| true\n(.*?)\n[ \t]*PR_CACHE_JQ(?:\r?\n|\Z)",
    workflow,
    re.S,
)
assert m_pr_refs, 'Failed to extract pr_cache_refs_jq_filter heredoc from cleanup-pr-caches.yml'
pr_cache_refs_jq_filter = textwrap.dedent(m_pr_refs.group(1))
pr_refs_out = subprocess.check_output(
    ['jq', '-s', '-r', pr_cache_refs_jq_filter],
    input=cache_pages.encode('utf-8'),
).decode('utf-8').splitlines()
assert pr_refs_out == ['105', '42'], f'Unexpected PR cache refs: {pr_refs_out}'

print('cleanup-pr-caches.yml jq unit tests passed.')

# Verify cleanup job still enforces pull_request: [closed], same-repo guard,
# and pull-requests: read alongside actions: write.
assert re.search(
    r'^  pull_request:\r?\n    types: \[closed\]\r?$',
    workflow,
    re.M,
), 'cleanup-pr-caches.yml must keep pull_request trigger scoped to [closed]'
m_cleanup_job = re.search(
    r'^  cleanup:\r?\n(.*?)(?=^  \S|\Z)',
    workflow,
    re.M | re.S,
)
assert m_cleanup_job, 'Failed to locate cleanup job in cleanup-pr-caches.yml'
cleanup_job = m_cleanup_job.group(1)
assert re.search(
    r"^    if: github\.event_name == 'pull_request' "
    r"&& github\.event\.pull_request\.head\.repo\.full_name == github\.repository\r?$",
    cleanup_job,
    re.M,
), 'cleanup job must remain restricted to same-repo pull_request events'
m_perms = re.search(
    r'^    permissions:\r?\n((?:      [^\r\n]+\r?\n)+)',
    cleanup_job,
    re.M,
)
assert m_perms, 'Failed to locate cleanup.permissions in cleanup-pr-caches.yml'
perm_lines = sorted(line.strip() for line in m_perms.group(1).splitlines() if line.strip())
assert perm_lines == ['actions: write', 'pull-requests: read'], (
    f'Unexpected cleanup.permissions: {perm_lines}'
)

# Extract the inline `run: |` block for the cleanup step using stdlib only.

lines = workflow.splitlines()
step_idx = next(
    (
        i for i, line in enumerate(lines)
        if line.strip() == '- name: Cancel in-flight PR runs and delete PR caches'
    ),
    None,
)
assert step_idx is not None, 'Failed to locate cleanup step in cleanup-pr-caches.yml'
run_idx = None
for i in range(step_idx + 1, len(lines)):
    stripped = lines[i].lstrip(' ')
    indent = len(lines[i]) - len(stripped)
    if stripped and indent <= 6:
        break
    if stripped == 'run: |':
        run_idx = i
        break
assert run_idx is not None, 'Failed to locate cleanup step run: | block'
run_indent = len(lines[run_idx]) - len(lines[run_idx].lstrip(' '))
body_lines = []
for line in lines[run_idx + 1:]:
    if line.strip() and (len(line) - len(line.lstrip(' '))) <= run_indent:
        break
    body_lines.append(line)
cleanup_script = textwrap.dedent('\n'.join(body_lines)) + '\n'
assert 'ensure_pr_still_closed' in cleanup_script

GH_STUB = """#!/usr/bin/env python3
import json
import os
import sys

args = sys.argv[1:]
state_dir = os.environ['MOCK_GH_DIR']
with open(os.path.join(state_dir, 'calls.jsonl'), 'a', encoding='utf-8') as f:
    f.write(json.dumps(args) + '\\n')

with open(os.path.join(state_dir, 'config.json'), encoding='utf-8') as f:
    cfg = json.load(f)

if args[:1] == ['api'] and len(args) >= 2 and args[1] == 'repos/dokan-dev/dokany/pulls/1561':
    assert args[2:] == ['--jq', '.state'], f'Unexpected pull args: {args}'
    idx_path = os.path.join(state_dir, 'pull_idx')
    idx = 0
    if os.path.exists(idx_path):
        with open(idx_path, encoding='utf-8') as f:
            idx = int(f.read().strip() or '0')
    with open(idx_path, 'w', encoding='utf-8') as f:
        f.write(str(idx + 1))
    responses = cfg['pull_responses']
    assert idx < len(responses), f'Unexpected extra pull query #{idx}: {args}'
    resp = responses[idx]
    if resp.get('stdout'):
        sys.stdout.write(resp['stdout'])
    if resp.get('stderr'):
        sys.stderr.write(resp['stderr'])
    sys.exit(resp.get('rc', 0))

if args[:4] == ['api', '--paginate', '-X', 'GET'] and args[4:5] == ['repos/dokan-dev/dokany/actions/runs']:
    print(json.dumps({'workflow_runs': cfg.get('runs', [])}))
    sys.exit(0)

if args[:3] == ['api', '-X', 'POST'] and len(args) == 4 and args[3].startswith('repos/dokan-dev/dokany/actions/runs/') and args[3].endswith('/cancel'):
    print('{}')
    sys.exit(0)

if args[:1] == ['api'] and len(args) == 4 and args[1].startswith('repos/dokan-dev/dokany/actions/runs/') and args[2:] == ['--jq', '.status']:
    print('completed')
    sys.exit(0)

if args[:2] == ['cache', 'delete']:
    sys.exit(0)

sys.stderr.write(f'Unexpected gh invocation: {args}\\n')
sys.exit(99)
"""

def run_cleanup_case(name, pull_responses, runs=None):
    with tempfile.TemporaryDirectory() as tmp:
        mock_bin = os.path.join(tmp, 'bin')
        os.makedirs(mock_bin)
        gh_path = os.path.join(mock_bin, 'gh')
        with open(gh_path, 'w', encoding='utf-8') as f:
            f.write(GH_STUB)
        os.chmod(gh_path, os.stat(gh_path).st_mode | stat.S_IXUSR)
        with open(os.path.join(tmp, 'config.json'), 'w', encoding='utf-8') as f:
            json.dump({
                'pull_responses': pull_responses,
                'runs': runs or [],
            }, f)
        env = os.environ.copy()
        env.update({
            'PATH': mock_bin + os.pathsep + env['PATH'],
            'MOCK_GH_DIR': tmp,
            'GH_TOKEN': 'dummy-token',
            'GH_REPO': 'dokan-dev/dokany',
            'SELF_RUN_ID': '999',
            'PR_NUMBER': '1561',
            'PR_HEAD_SHA': 'a' * 40,
            'PR_HEAD_REPO': 'dokan-dev/dokany',
            'PR_HEAD_REF': 'feat-race',
        })
        proc = subprocess.run(
            ['bash', '-e', '-u', '-o', 'pipefail', '-c', cleanup_script],
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        assert proc.returncode == 0, (
            f'Case {name!r} failed (rc={proc.returncode}):\n'
            f'stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}'
        )
        calls_path = os.path.join(tmp, 'calls.jsonl')
        calls = []
        if os.path.exists(calls_path):
            with open(calls_path, encoding='utf-8') as f:
                calls = [json.loads(line) for line in f if line.strip()]
        idx_path = os.path.join(tmp, 'pull_idx')
        used_pulls = 0
        if os.path.exists(idx_path):
            with open(idx_path, encoding='utf-8') as f:
                used_pulls = int(f.read().strip() or '0')
        assert used_pulls == len(pull_responses), (
            f'Case {name!r}: expected {len(pull_responses)} pull checks, got {used_pulls}'
        )
        return proc.stdout, calls

def summarize_calls(calls):
    run_queries = [c for c in calls if 'repos/dokan-dev/dokany/actions/runs' in c]
    cancels = [c[3] for c in calls if len(c) == 4 and c[3].endswith('/cancel')]
    cache_deletes = [c for c in calls if c[:2] == ['cache', 'delete']]
    return run_queries, cancels, cache_deletes

sample_runs = [
    {'id': 501, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat-race',
     'head_repository': {'full_name': 'dokan-dev/dokany'}, 'pull_requests': [{'number': 1561}]},
    {'id': 502, 'status': 'queued', 'head_sha': 'a' * 40, 'head_branch': 'feat-race',
     'head_repository': {'full_name': 'dokan-dev/dokany'}, 'pull_requests': [{'number': 1561}]},
    {'id': 999, 'status': 'in_progress', 'head_sha': 'a' * 40, 'head_branch': 'feat-race',
     'head_repository': {'full_name': 'dokan-dev/dokany'}, 'pull_requests': [{'number': 1561}]},
]
ok_closed = {'stdout': 'closed\n', 'rc': 0}
ok_open = {'stdout': 'open\n', 'rc': 0}
api_err = {'stderr': 'gh: HTTP 500 Internal Server Error\n', 'rc': 1}
status_poll_501 = ['api', 'repos/dokan-dev/dokany/actions/runs/501', '--jq', '.status']

# Validate bash syntax of extracted cleanup script explicitly.
subprocess.run(['bash', '-n'], input=cleanup_script, text=True, check=True)

# (a) Reopened before query/cancel -> exits 0, zero queries/cancels/cache deletes.
out, calls = run_cleanup_case('open-before-query', [ok_open], sample_runs)
rq, cancels, cdel = summarize_calls(calls)
assert not rq and not cancels and not cdel, f'open-before-query: {calls}'
assert '::warning::' not in out and 'is open' in out

# (b1) Closed before query, reopened before first cancel -> zero cancels/deletes.
out, calls = run_cleanup_case('open-before-first-cancel', [ok_closed, ok_open], sample_runs)
rq, cancels, cdel = summarize_calls(calls)
assert len(rq) == 2 and not cancels and not cdel, f'open-before-first-cancel: {calls}'
assert '::warning::' not in out

# (b2) Closed for first cancel, reopened before second cancel -> skips 502 and cache delete.
out, calls = run_cleanup_case('open-between-cancels', [ok_closed, ok_closed, ok_open], sample_runs)
rq, cancels, cdel = summarize_calls(calls)
assert len(rq) == 2 and cancels == ['repos/dokan-dev/dokany/actions/runs/501/cancel'] and not cdel, (
    f'open-between-cancels: {calls}'
)
assert status_poll_501 not in calls, f'open-between-cancels unexpectedly polled status: {calls}'
assert '::warning::' not in out

# (c) Closed during cancel, reopened before cache delete -> waits for 501, skips gh cache delete.
out, calls = run_cleanup_case('open-before-cache-delete', [ok_closed, ok_closed, ok_open], sample_runs[:1])
rq, cancels, cdel = summarize_calls(calls)
assert len(rq) == 2 and cancels == ['repos/dokan-dev/dokany/actions/runs/501/cancel'] and not cdel, (
    f'open-before-cache-delete: {calls}'
)
assert status_poll_501 in calls, f'open-before-cache-delete did not poll status before guard: {calls}'
assert '::warning::' not in out

# (d) Remains closed -> cancels matching runs (excluding self 999) and deletes caches.
out, calls = run_cleanup_case('stays-closed', [ok_closed, ok_closed, ok_closed, ok_closed], sample_runs)
rq, cancels, cdel = summarize_calls(calls)
assert len(rq) == 2 and cancels == [
    'repos/dokan-dev/dokany/actions/runs/501/cancel',
    'repos/dokan-dev/dokany/actions/runs/502/cancel',
], f'stays-closed cancels: {cancels}'
assert cdel == [['cache', 'delete', '--all', '--ref', 'refs/pull/1561/merge', '--succeed-on-no-caches']], (
    f'stays-closed cache delete: {cdel}'
)
assert '::warning::' not in out

# (e1) API error before query -> warns and skips cancel/delete.
out, calls = run_cleanup_case('api-error-before-query', [api_err], sample_runs)
rq, cancels, cdel = summarize_calls(calls)
assert not rq and not cancels and not cdel, f'api-error-before-query: {calls}'
assert '::warning::Failed to query state of PR #1561' in out

# (e2) API error before cache delete -> warns and skips cache delete after waiting for 501.
out, calls = run_cleanup_case('api-error-before-delete', [ok_closed, ok_closed, api_err], sample_runs[:1])
rq, cancels, cdel = summarize_calls(calls)
assert cancels == ['repos/dokan-dev/dokany/actions/runs/501/cancel'] and not cdel, (
    f'api-error-before-delete: {calls}'
)
assert status_poll_501 in calls, f'api-error-before-delete did not poll status before guard: {calls}'
assert '::warning::Failed to query state of PR #1561' in out

# (e3) Unexpected non-closed state (e.g. null) -> warns and skips cancel/delete.
out, calls = run_cleanup_case('unexpected-state', [{'stdout': 'null\n', 'rc': 0}], sample_runs)
rq, cancels, cdel = summarize_calls(calls)
assert not rq and not cancels and not cdel, f'unexpected-state: {calls}'
assert '::warning::Unexpected state' in out

print('cleanup-pr-caches.yml behavioral PR-state guard tests passed.')
EOF

echo "=== 2a. HLK IFSTest baseline module, harness helpers & AST contract tests ==="
pwsh -NoProfile -File scripts/ci/test_ifstest_baseline.ps1 -EmitScorecardDir "$WORK_DIR/ps_scorecards"

echo "=== 2b. PowerShell unit tests (install_cygwin, Verifier, release/build_helper, sign.ps1, dokan.ddf, shards, version stamper, trampoline) ==="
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
try { [void](Import-DriverVerifierConfig -Path (Join-Path $PSScriptRoot 'does_not_exist.env')) } catch { $missingErr = $_.Exception.Message }
if ($null -eq $missingErr -or $missingErr -notmatch 'Required Driver Verifier config not found') {
    throw "Import-DriverVerifierConfig missing-file error mismatch: '$missingErr'"
}

# Parse every checked-in per-OS env file dynamically so new OS files cannot skip validation.
$expectedOsCfgs = @{
    server2016 = @{ Mode = 'standard_plus_flags'; Mask = [uint32]0x02024bbb; Extra = [uint32]0x02004200; RuleClasses = @(); Rcs = @() }
    server2019 = @{ Mode = 'ruleclasses'; Mask = [uint32]0x02124bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 26, 34); Rcs = @(10, 15, 26) }
    server2022 = @{ Mode = 'ruleclasses'; Mask = [uint32]0x021a4bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 20, 26, 34); Rcs = @(10, 15, 20, 26) }
    server2025 = @{ Mode = 'ruleclasses'; Mask = [uint32]0x021a4bbb; RuleClasses = @(1, 2, 4, 5, 6, 8, 9, 10, 12, 15, 18, 20, 26, 34, 37); Rcs = @(10, 15, 20, 26, 34, 37) }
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
    $badPath = Join-Path $PSScriptRoot "bad_verifier_$($badEnv.Name).env"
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

$badCiFixture = Join-Path -Path $PSScriptRoot -ChildPath 'bad_ci_env_fixture.ps1'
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
$nugetTestDir = Join-Path -Path $PSScriptRoot -ChildPath 'nuget_pkg_check'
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
    $fakeTools = Join-Path -Path $PSScriptRoot -ChildPath 'fake_tools'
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
$signTestDir = Join-Path -Path $PSScriptRoot -ChildPath 'sign_ps1_test'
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

# Shard partition invariant: shard1 U shard2 == all with zero duplicates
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
Write-Output 'run_guest_tests.ps1 shard partition contract tests passed.'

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
$savFixture = Join-Path -Path $PSScriptRoot -ChildPath 'set_assembly_version_fixture'
foreach ($sub in @('dokan', 'dokan_fuse/src', 'dokan_np', 'sys', 'dokan_wix', 'packages/fake')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $savFixture $sub) | Out-Null
}
foreach ($rel in @('CHANGELOG.md', 'Dokan.props', 'dokan/dokan.h', 'sys/public.h', 'dokan/dokan.rc', 'dokan_fuse/src/dokanfuse.rc', 'dokan_np/dokan_np.rc', 'sys/dokan.rc', 'dokan_wix/version.xml')) {
    Copy-Item -LiteralPath (Resolve-Path $rel).Path -Destination (Join-Path $savFixture $rel)
}
$ignoredRc = Join-Path $savFixture 'packages/fake/ignored.rc'
[System.IO.File]::WriteAllText($ignoredRc, "FILEVERSION 9,9,9,9999`r`n`"FileVersion`", `"9.9.9.9999`"`r`n", $utf8NoBom)
$fixtureChangelog = Join-Path $savFixture 'CHANGELOG.md'
$clText = [System.IO.File]::ReadAllText($fixtureChangelog, $utf8NoBom)
$clText = ([regex]'\b[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,5}\.[0-9]{1,5}\b').Replace($clText, '3.1.2.0042', 1)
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
if (-not $dokanHText.Contains('#define DOKAN_VERSION 312') -or -not $dokanHText.Contains('#define DOKAN_MAJOR_API_VERSION L"3"') -or $dokanHText.Contains("`r`n")) {
    throw 'dokan/dokan.h not updated as expected or line endings changed'
}
$publicHText = [System.IO.File]::ReadAllText((Join-Path $savFixture 'sys/public.h'), $utf8NoBom)
if (-not $publicHText.Contains('#define DOKAN_MAJOR_API_VERSION L"3"') -or $publicHText.Contains("`r`n")) {
    throw 'sys/public.h not updated as expected or line endings changed'
}

# Negative cases: missing version, out-of-range component, missing version.xml anchor
$badChangelog = Join-Path $savFixture 'BAD_CHANGELOG.md'
[System.IO.File]::WriteAllText($badChangelog, "# Change Log`nNo version here`n", $utf8NoBom)
foreach ($neg in @(
    @{ Name = 'missing-version'; Cl = $badChangelog; Xml = (Join-Path $savFixture 'dokan_wix/version.xml') },
    @{ Name = 'out-of-range'; Cl = (Join-Path $savFixture 'OOR_CHANGELOG.md'); Xml = (Join-Path $savFixture 'dokan_wix/version.xml') },
    @{ Name = 'missing-xml-anchor'; Cl = $fixtureChangelog; Xml = (Join-Path $savFixture 'dokan_wix/bad_version.xml') }
)) {
    if ($neg.Name -eq 'out-of-range') {
        [System.IO.File]::WriteAllText($neg.Cl, "## [Unreleased] - 3.10.0.1000`n", $utf8NoBom)
    } elseif ($neg.Name -eq 'missing-xml-anchor') {
        [System.IO.File]::WriteAllText($neg.Xml, "<Include>`n<?define MajorVersion=`"3`" ?>`n</Include>`n", $utf8NoBom)
    }
    $threw = $false
    try {
        & (Resolve-Path 'scripts/set_assembly_version.ps1').Path `
            -ChangelogPath $neg.Cl -VersionXmlPath $neg.Xml -RepoRoot $savFixture | Out-Null
    } catch {
        $threw = $true
    }
    if (-not $threw) { throw "set_assembly_version.ps1 unexpectedly accepted $($neg.Name)" }
}
Write-Output 'scripts/set_assembly_version.ps1 unit tests passed.'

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
Invoke-DokanDriverUnload -DokanCtlPath 'dokanctl.exe' -TimeoutSeconds 5 -PollIntervalMs 15 `
    -RunUnload {
        param([string]$Exe)
        $script:unloadAttempts++
        if ($script:unloadAttempts -lt 3) {
            return @{ ExitCode = 1; Output = 'Driver unload failed (error = 170)' }
        }
        return @{ ExitCode = 0; Output = 'Driver unloaded successfully.' }
    } `
    -SleepMs { param([int]$Ms) $script:unloadSlept += $Ms }
if ($script:unloadAttempts -ne 3 -or $script:unloadSlept -ne 30) {
    throw "Invoke-DokanDriverUnload retry failed: attempts=$($script:unloadAttempts) slept=$($script:unloadSlept)"
}

$script:unloadFailAttempts = 0
$threw = $false
try {
    Invoke-DokanDriverUnload -DokanCtlPath 'dokanctl.exe' -TimeoutSeconds 5 -PollIntervalMs 15 `
        -RunUnload {
            param([string]$Exe)
            $script:unloadFailAttempts++
            return @{ ExitCode = 1; Output = 'Driver unload failed (error = 5)' }
        } `
        -SleepMs { param([int]$Ms) throw 'Must not sleep on non-busy failure' }
} catch {
    $threw = $true
}
if (-not $threw -or $script:unloadFailAttempts -ne 1) {
    throw "Invoke-DokanDriverUnload should fail fast on error = 5: threw=$threw attempts=$($script:unloadFailAttempts)"
}

$threw = $false
try {
    Invoke-DokanDriverUnload -DokanCtlPath 'dokanctl.exe' -TimeoutSeconds 0 -PollIntervalMs 0 `
        -RunUnload { param([string]$Exe) return @{ ExitCode = 1; Output = 'Driver unload failed (error = 170)' } } `
        -SleepMs { param([int]$Ms) }
} catch {
    $threw = $true
}
if (-not $threw) {
    throw 'Invoke-DokanDriverUnload should throw when ERROR_BUSY persists past timeout'
}

$script:dvPollCount = 0
$script:dvSlept = 0
$waited = Wait-DriverVerifierUnloaded -TimeoutSeconds 5 -PollIntervalMs 10 `
    -QueryVerifier {
        $script:dvPollCount++
        if ($script:dvPollCount -lt 3) {
            return "  Pool Allocations Failed: 0`n  MODULE: dokan3.sys (load: 2 / unload: 1)`n"
        }
        return $goodUnloadOmitted
    } `
    -SleepMs { param([int]$Ms) $script:dvSlept += $Ms }
if ($script:dvPollCount -ne 3 -or $script:dvSlept -ne 20 -or $waited -notmatch 'load: 3 / unload: 3') {
    throw "Wait-DriverVerifierUnloaded retry failed: polls=$($script:dvPollCount) slept=$($script:dvSlept)"
}

$threw = $false
$errMsg = ''
try {
    [void](Wait-DriverVerifierUnloaded -TimeoutSeconds 0 -PollIntervalMs 0 `
        -QueryVerifier { return "  MODULE: dokan3.sys (load: 1 / unload: 0)`n" } `
        -SleepMs { param([int]$Ms) })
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
    Get-NtDirectoryEntries -DirectoryPath '\Device' -DriverTestExe (Join-Path ([System.IO.Path]::GetTempPath()) 'nonexistent_dokan_driver_test.exe') | Out-Null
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

Write-Output 'run_guest_tests.ps1 trampoline, Driver Verifier unload gate & collect_guest_diagnostics.ps1 unit tests passed.'
PWSH
pwsh -NoProfile -File "$WORK_DIR/test_ps.ps1"

echo "=== 3. run_vm_tests.sh boot retries & QEMU monitor stall diagnostics ==="
VM_TEST_DIR="$WORK_DIR/vm-boot-test"
MOCK_BIN="$VM_TEST_DIR/bin"
MOCK_IMG="$VM_TEST_DIR/image"
MOCK_PAY="$VM_TEST_DIR/payload"
mkdir -p "$MOCK_BIN" "$MOCK_IMG" "$MOCK_PAY/fstest" "$MOCK_PAY/driver_test"
: > "$MOCK_IMG/base.qcow2"
: > "$MOCK_IMG/id_ed25519"
: > "$MOCK_PAY/DokanSetup.exe"
: > "$MOCK_PAY/fsx.exe"
: > "$MOCK_PAY/fstest/dokan_fstest.exe"
: > "$MOCK_PAY/driver_test/dokan_driver_test.exe"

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
prev_arg=""
for arg in "$@"; do
  if [[ "$prev_arg" == "-D" && -n "${MOCK_HV_CRASH_LINE:-}" ]]; then
    printf '%s\n' "$MOCK_HV_CRASH_LINE" > "$arg"
  fi
  prev_arg="$arg"
done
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
  if [[ -n "$line" && -n "${MOCK_STATE:-}" ]]; then
    printf '%s\n' "$line" >> "$MOCK_STATE/monitor_cmds"
  fi
  if [[ "$line" == screendump\ * ]]; then
    out_path="${line#screendump }"
    seq_num=0
    if [[ -n "${MOCK_STATE:-}" && -f "$MOCK_STATE/screen_seq" ]]; then
      seq_num="$(cat "$MOCK_STATE/screen_seq")"
    fi
    seq_num=$((seq_num + 1))
    if [[ -n "${MOCK_STATE:-}" ]]; then
      echo "$seq_num" > "$MOCK_STATE/screen_seq"
    fi
    printf 'P6\n# seq=%d\n1 1\n255\n000' "$seq_num" > "$out_path"
  elif [[ "$line" == "nmi" ]]; then
    if [[ -n "${MOCK_STATE:-}" ]]; then
      : > "$MOCK_STATE/nmi_sent"
    fi
    printf '\x1b[K(qemu) nmi\r\n'
  elif [[ "$line" == "system_reset" ]]; then
    rcount=0
    if [[ -n "${MOCK_STATE:-}" && -f "$MOCK_STATE/reset_count" ]]; then
      rcount="$(cat "$MOCK_STATE/reset_count")"
    fi
    if [[ -n "${MOCK_STATE:-}" ]]; then
      echo $((rcount + 1)) > "$MOCK_STATE/reset_count"
    fi
    printf '\x1b[K(qemu) system_reset\r\n'
  elif [[ "$line" == "info blockstats" ]]; then
    bidx=0
    if [[ -n "${MOCK_STATE:-}" && -f "$MOCK_STATE/blockstats_seq" ]]; then
      bidx="$(cat "$MOCK_STATE/blockstats_seq")"
    fi
    if [[ -n "${MOCK_STATE:-}" ]]; then
      echo $((bidx + 1)) > "$MOCK_STATE/blockstats_seq"
    fi
    wr_bytes=0
    wr_ops=0
    if [[ "${MOCK_BLOCKSTATS_INC:-0}" == "1" ]]; then
      wr_bytes=$(( (bidx + 1) * 512 ))
      wr_ops=$((bidx + 1))
    elif [[ -n "${MOCK_BLOCKSTATS_SEQ:-}" ]]; then
      IFS=',' read -r -a bseq <<< "$MOCK_BLOCKSTATS_SEQ"
      if (( bidx >= ${#bseq[@]} )); then
        entry="${bseq[$((${#bseq[@]} - 1))]}"
      else
        entry="${bseq[$bidx]}"
      fi
      wr_bytes="${entry%%:*}"
      wr_ops="${entry#*:}"
    fi
    printf '\x1b[K(qemu) info blockstats\r\nhd0: rd_bytes=1024 wr_bytes=%s rd_operations=4 wr_operations=%s flush_operations=0\r\n' "$wr_bytes" "$wr_ops"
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
if [[ -n "${MOCK_SSH_FAIL_UNTIL_RESET:-}" && -f "$MOCK_STATE/test_started" ]]; then
  rcount=0
  if [[ -f "$MOCK_STATE/reset_count" ]]; then
    rcount="$(cat "$MOCK_STATE/reset_count")"
  fi
  if (( rcount < MOCK_SSH_FAIL_UNTIL_RESET )); then
    echo "ssh: connect to host 127.0.0.1 port 2222: Connection timed out" >&2
    exit 255
  fi
fi
case "$cmd" in
  *"Write-Output ready"*)
    echo "ready"
    ;;
  *"LastBootUpTime"*)
    if [[ -f "$MOCK_STATE/reset_count" ]]; then
      echo "2026-11-27T19:1$(cat "$MOCK_STATE/reset_count"):00.0000000Z"
    elif [[ -f "$MOCK_STATE/nmi_sent" ]]; then
      echo "2026-11-27T19:05:00.0000000Z"
    elif [[ -f "$MOCK_STATE/reboot_count" ]]; then
      echo "2026-11-27T19:0$(cat "$MOCK_STATE/reboot_count"):00.0000000Z"
    else
      echo "2026-11-27T19:00:00.0000000Z"
    fi
    ;;
  *"ClearPageFileAtShutdown"*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/clear_pagefile_cmds"
    ;;
  *"verify_installer_coexistence.ps1"*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/installer_cmds"
    if [[ "${MOCK_UNEXPECTED_REBOOT:-0}" == "1" && "$cmd" == *"-Phase PreReboot"* ]]; then
      echo "9" > "$MOCK_STATE/reboot_count"
    fi
    ;;
  *"shutdown.exe /r"*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/installer_cmds"
    rcount=0
    if [[ -f "$MOCK_STATE/reboot_count" ]]; then
      rcount="$(cat "$MOCK_STATE/reboot_count")"
    fi
    echo $((rcount + 1)) > "$MOCK_STATE/reboot_count"
    ;;
  *"run_guest_tests.ps1"*)
    if [[ -n "${MOCK_STATE:-}" ]]; then
      : > "$MOCK_STATE/test_started"
    fi
    if [[ "${MOCK_HANG_GUEST:-0}" == "1" ]]; then
      echo "starting guest tests..."
      sleep 30
    fi
    exit "${MOCK_GUEST_EXIT_CODE:-0}"
    ;;
  *'C:\Windows\MEMORY.DMP'*)
    if [[ "${MOCK_HAS_DUMP:-0}" == "1" ]]; then
      exit 42
    elif [[ -n "${MOCK_MINIDUMP_NAME:-}" ]]; then
      exit 43
    fi
    ;;
  *'C:\Windows\Minidump'*)
    if [[ -n "${MOCK_MINIDUMP_NAME:-}" ]]; then
      printf '%s\n' "$MOCK_MINIDUMP_NAME"
    fi
    ;;
  *"Crash-dump System events"*)
    : > "$MOCK_STATE/missing_dump_diag_ran"
    printf 'C: FreeBytes=10000000000 UsedBytes=10000000000\n'
    printf '[2026-12-13T00:00:00Z] Id=162 Level=Information Provider=volmgr :: stub\n'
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
  last_arg="${@: -1}"
  for arg in "$@"; do
    if [[ -d "$arg" && "${arg##*/}" == "repo" ]]; then
      (cd "$arg" && find . -type f | sort) > "$MOCK_STATE/staged_repo_files"
    elif [[ -d "$arg" && "${arg##*/}" == "driver_test" ]]; then
      (cd "$arg" && find . -type f | sort) > "$MOCK_STATE/staged_driver_test_files"
    elif [[ "$arg" == *":C:/ci/"* && "${MOCK_FAIL_SCP:-0}" == "1" ]]; then
      echo "scp: simulated failure" >&2
      exit 1
    elif [[ "$arg" == *":C:/Windows/MEMORY.DMP" && "${MOCK_HAS_DUMP:-0}" == "1" ]]; then
      if [[ "${MOCK_FAIL_DUMP_SCP:-0}" == "1" ]]; then
        echo "scp: simulated MEMORY.DMP copy failure" >&2
        exit 1
      fi
      printf 'PAGEDU64-stub-dump\n' > "$last_arg"
    elif [[ "$arg" == *":C:/Windows/Minidump/"* ]]; then
      printf '%s\n' "$arg" >> "$MOCK_STATE/scp_minidump_srcs"
      printf 'MDMP-stub-minidump\n' > "$last_arg"
    elif [[ "$arg" == *":C:/ci/guest_tests.log" && "${MOCK_WRITE_GUEST_LOG:-0}" == "1" ]]; then
      printf 'stub guest log\n' > "${last_arg%/}/guest_tests.log"
    elif [[ -f "$arg" ]]; then
      printf '%s\n' "${arg##*/}" >> "$MOCK_STATE/staged_top_files"
      if [[ "${arg##*/}" == "verifier_config.env" ]]; then
        cp "$arg" "$MOCK_STATE/staged_verifier_config.env"
      fi
    fi
  done
fi
exit 0
STUB

cat <<'STUB' > "$MOCK_BIN/lsmod"
#!/usr/bin/env bash
printf 'Module                  Size  Used by\nkvm_amd               204800  0\nkvm                  1413120  1 kvm_amd\n'
STUB

cat <<'STUB' > "$MOCK_BIN/7z"
#!/usr/bin/env bash
if [[ "${1:-}" != "a" ]]; then
  echo "7z stub: unsupported command '${1:-}'" >&2
  exit 1
fi
shift
args=()
for arg in "$@"; do
  case "$arg" in
    -*) ;;
    *) args+=("$arg") ;;
  esac
done
if [[ ${#args[@]} -ne 2 || ! -f "${args[1]}" ]]; then
  echo "7z stub: expected <archive> <existing-file>, got ${args[*]}" >&2
  exit 1
fi
cp "${args[1]}" "${args[0]}"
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
  OS_ID="server2022" \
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
    "./scripts/fstest_common.ps1" \
    "./scripts/ifstest_baseline.ps1" \
    "./tests/ifstest/baselines/dokan_common.json" \
    "./tests/ifstest/baselines/dokan_memfs.json" \
    "./tests/ifstest/baselines/dokan_mirror.json"; do
  grep -Fxq "$staged" "$STATE_3A/staged_repo_files" || {
    echo "FAIL (3a): stage_guest_files did not stage '$staged'" >&2
    cat "$STATE_3A/staged_repo_files" >&2
    exit 1
  }
done
grep -Fxq './dokan_driver_test.exe' "$STATE_3A/staged_driver_test_files" || {
  echo "FAIL (3a): stage_guest_files did not stage driver_test/dokan_driver_test.exe" >&2
  exit 1
}
if ! grep -Fxq 'verifier_config.env' "$STATE_3A/staged_top_files" || \
   ! grep -Fxq 'VERIFIER_REQUIRED_MASK="0x021a4bbb"' "$STATE_3A/staged_verifier_config.env"; then
  echo "FAIL (3a): stage_guest_files did not stage server2022 verifier_config.env" >&2
  exit 1
fi
bad_os_out="$STATE_3A/bad_os_id.out"
bad_os_rc=0
OS_ID="nonexistent_os" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3A" shard1 >"$bad_os_out" 2>&1 || bad_os_rc=$?
if [[ $bad_os_rc -ne 2 ]] || ! grep -Fq "unsupported OS_ID 'nonexistent_os'" "$bad_os_out"; then
  echo "FAIL (3a): run_vm_tests.sh invalid OS_ID expected rc=2 and error message (got rc=$bad_os_rc)" >&2
  cat "$bad_os_out" >&2
  exit 1
fi
grep -Fxq 'host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_vpindex,hv_tlbflush,hv_crash' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected non-AMD default QEMU_CPU with scoped hv_crash (without hv_time) in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
for qarg in "-action" "panic=none" "-d" "guest_errors" "-D" "$RES_3A/qemu-guest-errors.log"; do
  grep -Fxq -- "$qarg" "$STATE_3A/qemu_args" || {
    echo "FAIL (3a): expected '$qarg' in qemu args" >&2
    cat "$STATE_3A/qemu_args" >&2
    exit 1
  }
done
if grep -Fq 'hv_time' "$STATE_3A/qemu_args"; then
  echo "FAIL (3a): default QEMU_CPU unexpectedly included hv_time" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
fi
# Ensure common.sh itself stays free of hv_crash so bake_image.sh and run_vm_bench.sh cannot hit panic=shutdown.
if grep -Fq 'hv_crash' scripts/ci/vm/common.sh; then
  echo "FAIL (3a): common.sh must not enable hv_crash globally" >&2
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
grep -Fxq 'Broadwell-noTSX,vendor=GenuineIntel,-vmx,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_vpindex,hv_tlbflush,hv_crash' "$STATE_3A_AMD/qemu_args" || {
  echo "FAIL (3a-amd): expected AMD kvm_amd default QEMU_CPU with scoped hv_crash in qemu args" >&2
  cat "$STATE_3A_AMD/qemu_args" >&2
  exit 1
}
if grep -Fq 'hv_time' "$STATE_3A_AMD/qemu_args"; then
  echo "FAIL (3a-amd): AMD default QEMU_CPU unexpectedly included hv_time" >&2
  cat "$STATE_3A_AMD/qemu_args" >&2
  exit 1
fi
grep -Fq 'cache=unsafe,discard=unmap' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected cache=unsafe,discard=unmap on throw-away overlay in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
grep -Fq 'ide-hd,drive=hd0,bus=ahci.0,rotation_rate=1' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected rotation_rate=1 on AHCI ide-hd for guest TRIM in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
grep -q 'Boot to SSH:.*(retries: 1)' "$OUT_3A" || { echo "FAIL (3a): missing retries: 1 in summary" >&2; cat "$OUT_3A" >&2; exit 1; }
[[ -s "$RES_3A/no-ssh-boot-attempt-1.ppm" ]] || { echo "FAIL (3a): no-ssh-boot-attempt-1.ppm was not retained on retry recovery" >&2; exit 1; }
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
    "stub-out: info pic" \
    "hd0: rd_bytes=1024 wr_bytes=0"; do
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
grep -Fxq 'host,hv_relaxed,hv_crash' "$STATE_3B/qemu_args" || {
  echo "FAIL (3b): explicit QEMU_CPU override with scoped hv_crash was not passed to QEMU" >&2
  cat "$STATE_3B/qemu_args" >&2
  exit 1
}
grep -Fq 'QEMU CPU: host,hv_relaxed,hv_crash' "$RES_3B/boot-stall-diag.txt" || {
  echo "FAIL (3b): boot-stall-diag.txt did not record overridden QEMU_CPU" >&2
  cat "$RES_3B/boot-stall-diag.txt" >&2
  exit 1
}
for n in 1 2 3 4; do
  [[ -s "$RES_3B/no-ssh-boot-attempt-${n}.ppm" ]] || {
    echo "FAIL (3b): no-ssh-boot-attempt-${n}.ppm missing" >&2
    exit 1
  }
done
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
for bad_vm_env in \
    "BOOT_MAX_ATTEMPTS=0" \
    "GUEST_IDLE_TIMEOUT=-1" \
    "POST_CRASH_SSH_TIMEOUT=0" \
    "POST_NMI_SSH_TIMEOUT=0" \
    "DISK_QUIESCE_TIMEOUT=-1" \
    "DISK_QUIESCE_INTERVAL=0" \
    "CRASH_RESET_ATTEMPTS=0" \
    "CRASH_RESET_TIMEOUT=0"; do
  rc_3c=0
  env "$bad_vm_env" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3B" shard1 >/dev/null 2>&1 || rc_3c=$?
  if [[ $rc_3c -ne 2 ]]; then
    echo "FAIL (3c): expected exit code 2 for ${bad_vm_env}, got $rc_3c" >&2
    exit 1
  fi
done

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
  POST_NMI_SSH_TIMEOUT=1 \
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
# 3e. Installer shard runs All and CoexistenceUninstall2First on separate fresh overlays
# with a guest reboot between PreReboot and PostReboot, without requiring fstest/fsx binaries.
MOCK_INST_PAY="$VM_TEST_DIR/installer-payload"
mkdir -p "$MOCK_INST_PAY"
: > "$MOCK_INST_PAY/DokanSetup.exe"
rc_3e_missing=0
./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$VM_TEST_DIR/results-3e-miss" installer >/dev/null 2>&1 || rc_3e_missing=$?
if [[ $rc_3e_missing -ne 1 ]]; then
  echo "FAIL (3e): expected exit code 1 when DokanSetup_v2.exe is missing, got $rc_3e_missing" >&2
  exit 1
fi
: > "$MOCK_INST_PAY/DokanSetup_v2.exe"
rc_3e_sim=0
./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$VM_TEST_DIR/results-3e-sim" installer bugcheck >/dev/null 2>&1 || rc_3e_sim=$?
if [[ $rc_3e_sim -ne 2 ]]; then
  echo "FAIL (3e): expected exit code 2 for installer + bugcheck, got $rc_3e_sim" >&2
  exit 1
fi
rc_3e_rbt=0
INSTALLER_REBOOT_TIMEOUT=0 ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$VM_TEST_DIR/results-3e-rbt" installer >/dev/null 2>&1 || rc_3e_rbt=$?
if [[ $rc_3e_rbt -ne 2 ]]; then
  echo "FAIL (3e): expected exit code 2 for INSTALLER_REBOOT_TIMEOUT=0, got $rc_3e_rbt" >&2
  exit 1
fi

STATE_3E="$VM_TEST_DIR/state-3e"
RES_3E="$VM_TEST_DIR/results-3e"
mkdir -p "$STATE_3E" "$RES_3E"
OUT_3E="$VM_TEST_DIR/out-3e.log"
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3E" \
  MOCK_SUCCEED_ON_BOOT=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  INSTALLER_REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$RES_3E" installer > "$OUT_3E" 2>&1
if [[ "$(cat "$STATE_3E/qemu_starts")" != "2" ]]; then
  echo "FAIL (3e): expected 2 fresh-overlay QEMU starts for installer shard, got $(cat "$STATE_3E/qemu_starts")" >&2
  cat "$OUT_3E" >&2
  exit 1
fi
for staged in DokanSetup.exe DokanSetup_v2.exe verify_installer_coexistence.ps1 collect_guest_diagnostics.ps1; do
  grep -Fxq "$staged" "$STATE_3E/staged_top_files" || {
    echo "FAIL (3e): installer shard did not stage '$staged'" >&2
    exit 1
  }
done
python3 - "$STATE_3E/installer_cmds" <<'PY'
import sys
with open(sys.argv[1], encoding='utf-8') as f:
    lines = [line.strip() for line in f if line.strip()]
assert len(lines) == 6, f'Expected 6 guest commands (Pre/reboot/Post x2), got {len(lines)}: {lines}'
assert '-Scenario All ' in lines[0] and '-Phase PreReboot' in lines[0], lines[0]
assert 'shutdown.exe /r /t 2 /f' in lines[1], lines[1]
assert '-Scenario All ' in lines[2] and '-Phase PostReboot' in lines[2], lines[2]
assert '-Scenario CoexistenceUninstall2First ' in lines[3] and '-Phase PreReboot' in lines[3], lines[3]
assert 'shutdown.exe /r /t 2 /f' in lines[4], lines[4]
assert '-Scenario CoexistenceUninstall2First ' in lines[5] and '-Phase PostReboot' in lines[5], lines[5]
PY
[[ -f "$RES_3E/serial-All.log" && -f "$RES_3E/serial-CoexistenceUninstall2First.log" ]] || {
  echo "FAIL (3e): expected per-scenario serial logs in $RES_3E" >&2
  exit 1
}
clear_pf_count="$(wc -l < "$STATE_3E/clear_pagefile_cmds" 2>/dev/null || echo 0)"
if [[ "$clear_pf_count" != "2" ]]; then
  echo "FAIL (3e): expected ClearPageFileAtShutdown reset once per scenario (2), got $clear_pf_count" >&2
  exit 1
fi
always_keep_count="$(grep -Fc 'AlwaysKeepMemoryDump' "$STATE_3E/clear_pagefile_cmds" 2>/dev/null || true)"
if [[ "${always_keep_count:-0}" != "2" ]]; then
  echo "FAIL (3e): expected AlwaysKeepMemoryDump set once per scenario (2), got ${always_keep_count:-0}" >&2
  exit 1
fi

# 3f. Unexpected reboot during PreReboot fails the installer shard before PostReboot.
STATE_3F="$VM_TEST_DIR/state-3f"
RES_3F="$VM_TEST_DIR/results-3f"
mkdir -p "$STATE_3F" "$RES_3F"
OUT_3F="$VM_TEST_DIR/out-3f.log"
rc_3f=0
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3F" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_UNEXPECTED_REBOOT=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  INSTALLER_REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$RES_3F" installer > "$OUT_3F" 2>&1 || rc_3f=$?
if [[ $rc_3f -eq 0 ]]; then
  echo "FAIL (3f): expected non-zero exit when guest unexpectedly reboots during PreReboot" >&2
  exit 1
fi
grep -Fq 'unexpectedly rebooted during All PreReboot' "$OUT_3F" || {
  echo "FAIL (3f): missing unexpected reboot diagnostic" >&2
  cat "$OUT_3F" >&2
  exit 1
}

# 3g. Staging (scp) failure inside installer shard fails fast without running PreReboot.
STATE_3G="$VM_TEST_DIR/state-3g"
RES_3G="$VM_TEST_DIR/results-3g"
mkdir -p "$STATE_3G" "$RES_3G"
OUT_3G="$VM_TEST_DIR/out-3g.log"
rc_3g=0
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3G" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_FAIL_SCP=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$RES_3G" installer > "$OUT_3G" 2>&1 || rc_3g=$?
if [[ $rc_3g -eq 0 ]]; then
  echo "FAIL (3g): expected non-zero exit when installer file staging fails" >&2
  exit 1
fi
if [[ -f "$STATE_3G/installer_cmds" ]]; then
  echo "FAIL (3g): installer commands ran despite staging failure" >&2
  cat "$STATE_3G/installer_cmds" >&2
  exit 1
fi
# 3h. Wedged post-crash guest without HV crash MSR entry: preserves distinct pre-NMI, hang, post-NMI,
# and reset-attempt screenshots, waits for hd0 info blockstats writes to quiesce before each system_reset,
# retries system_reset on the same persisted overlay (without restarting QEMU), and recovers MEMORY.DMP.7z
# and guest_tests.log.
# Launch 3h-3n concurrently (disjoint state/results dirs and SSH ports) to keep suite latency low.
STATE_3H="$VM_TEST_DIR/state-3h"
RES_3H="$VM_TEST_DIR/results-3h"
mkdir -p "$STATE_3H" "$RES_3H"
OUT_3H="$VM_TEST_DIR/out-3h.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2231 \
  MOCK_STATE="$STATE_3H" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=2 \
  MOCK_HAS_DUMP=1 \
  MOCK_WRITE_GUEST_LOG=1 \
  MOCK_BLOCKSTATS_SEQ="0:0,0:0,0:0,0:0,0:0,0:0,100:1,200:2,200:2,200:2" \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=15 \
  DISK_QUIESCE_INTERVAL=1 \
  CRASH_RESET_ATTEMPTS=3 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3H" shard2 > "$OUT_3H" 2>&1 &
pid_3h=$!

STATE_3I="$VM_TEST_DIR/state-3i"
RES_3I="$VM_TEST_DIR/results-3i"
mkdir -p "$STATE_3I" "$RES_3I"
OUT_3I="$VM_TEST_DIR/out-3i.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2232 \
  MOCK_STATE="$STATE_3I" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=99 \
  MOCK_BLOCKSTATS_INC=1 \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=2 \
  DISK_QUIESCE_INTERVAL=1 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3I" shard1 > "$OUT_3I" 2>&1 &
pid_3i=$!

STATE_3J="$VM_TEST_DIR/state-3j"
RES_3J="$VM_TEST_DIR/results-3j"
mkdir -p "$STATE_3J" "$RES_3J"
OUT_3J="$VM_TEST_DIR/out-3j.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2233 \
  QEMU_CPU="host,-hv_crash" \
  MOCK_STATE="$STATE_3J" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=1 \
  MOCK_HAS_DUMP=1 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=0 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3J" shard1 bugcheck > "$OUT_3J" 2>&1 &
pid_3j=$!

STATE_3K="$VM_TEST_DIR/state-3k"
RES_3K="$VM_TEST_DIR/results-3k"
mkdir -p "$STATE_3K" "$RES_3K"
OUT_3K="$VM_TEST_DIR/out-3k.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2234 \
  MOCK_STATE="$STATE_3K" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=1 \
  MOCK_MINIDUMP_NAME="121326-5703-01.dmp" \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=0 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3K" shard2 > "$OUT_3K" 2>&1 &
pid_3k=$!

STATE_3L="$VM_TEST_DIR/state-3l"
RES_3L="$VM_TEST_DIR/results-3l"
mkdir -p "$STATE_3L" "$RES_3L"
OUT_3L="$VM_TEST_DIR/out-3l.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2235 \
  MOCK_STATE="$STATE_3L" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_MINIDUMP_NAME="121326-9999-01.DMP" \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3L" shard1 bugcheck > "$OUT_3L" 2>&1 &
pid_3l=$!

STATE_3M="$VM_TEST_DIR/state-3m"
RES_3M="$VM_TEST_DIR/results-3m"
mkdir -p "$STATE_3M" "$RES_3M"
OUT_3M="$VM_TEST_DIR/out-3m.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2236 \
  MOCK_STATE="$STATE_3M" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_MINIDUMP_NAME="../evil.dmp" \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3M" shard1 > "$OUT_3M" 2>&1 &
pid_3m=$!

STATE_3N="$VM_TEST_DIR/state-3n"
RES_3N="$VM_TEST_DIR/results-3n"
mkdir -p "$STATE_3N" "$RES_3N"
OUT_3N="$VM_TEST_DIR/out-3n.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2237 \
  MOCK_STATE="$STATE_3N" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=1 \
  MOCK_HAS_DUMP=1 \
  MOCK_FAIL_DUMP_SCP=1 \
  MOCK_MINIDUMP_NAME="121326-7777-01.dmp" \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=0 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3N" shard1 > "$OUT_3N" 2>&1 &
pid_3n=$!

rc_3h=0
wait "$pid_3h" || rc_3h=$?
rc_3i=0
wait "$pid_3i" || rc_3i=$?
rc_3j=0
wait "$pid_3j" || rc_3j=$?
rc_3k=0
wait "$pid_3k" || rc_3k=$?
rc_3l=0
wait "$pid_3l" || rc_3l=$?
rc_3m=0
wait "$pid_3m" || rc_3m=$?
rc_3n=0
wait "$pid_3n" || rc_3n=$?
if [[ $rc_3h -eq 0 ]]; then
  echo "FAIL (3h): expected non-zero exit for shard2 after crash recovery" >&2
  cat "$OUT_3H" >&2
  exit 1
fi
if [[ "$(cat "$STATE_3H/qemu_starts")" != "1" ]]; then
  echo "FAIL (3h): expected persisted overlay (1 QEMU start), got $(cat "$STATE_3H/qemu_starts")" >&2
  exit 1
fi
if [[ "$(cat "$STATE_3H/reset_count")" != "2" ]]; then
  echo "FAIL (3h): expected 2 system_reset attempts, got $(cat "$STATE_3H/reset_count" 2>/dev/null || echo 0)" >&2
  cat "$OUT_3H" >&2
  exit 1
fi
for expected in \
    "hd0 still writing (wr_bytes:wr_operations 100:1 -> 200:2)" \
    "hd0 writes quiesced at wr_bytes:wr_operations=200:2" \
    "NMI injected:          true" \
    "System reset used:     true" \
    "Crash dump collected:  true"; do
  grep -Fq "$expected" "$OUT_3H" || {
    echo "FAIL (3h): output missing '$expected'" >&2
    cat "$OUT_3H" >&2
    exit 1
  }
done
[[ -s "$RES_3H/MEMORY.DMP.7z" ]] || { echo "FAIL (3h): MEMORY.DMP.7z was not recovered" >&2; exit 1; }
[[ ! -e "$RES_3H/MINIDUMP.DMP.7z" && ! -e "$STATE_3H/missing_dump_diag_ran" ]] || { echo "FAIL (3h): unexpected minidump fallback or missing-dump diagnostics when MEMORY.DMP succeeded" >&2; exit 1; }
[[ -s "$RES_3H/guest_tests.log" ]] || { echo "FAIL (3h): guest_tests.log was not recovered" >&2; exit 1; }
[[ ! -e "$RES_3H/no-ssh-reset-attempt-2.ppm" ]] || { echo "FAIL (3h): unexpected screenshot for successful reset attempt 2" >&2; exit 1; }
python3 -B - "$RES_3H" "$STATE_3H/monitor_cmds" <<'PY'
import os, sys
res_dir, mon_log = sys.argv[1], sys.argv[2]
screens = [
    'no-ssh-pre-nmi.ppm',
    'hang-screen.ppm',
    'no-ssh-post-nmi.ppm',
    'no-ssh-reset-attempt-1.ppm',
]
contents = {}
for name in screens:
    path = os.path.join(res_dir, name)
    assert os.path.isfile(path) and os.path.getsize(path) > 0, f'missing {name}'
    with open(path, 'rb') as f:
        contents[name] = f.read()
assert len(set(contents.values())) == len(screens), f'screenshots overwrote each other: {contents}'
with open(mon_log, encoding='utf-8') as f:
    cmds = [line.strip() for line in f if line.strip()]
nmi_idx = cmds.index('nmi')
reset_indices = [i for i, c in enumerate(cmds) if c == 'system_reset']
assert len(reset_indices) == 2, f'expected 2 system_reset cmds, got {reset_indices}'
between = [c for c in cmds[nmi_idx + 1:reset_indices[0]] if c == 'info blockstats']
# 2 snapshots from post-NMI wait_for_ssh diagnostics + 4 quiesce polls (100, 200, 200, 200).
assert len(between) == 6, f'expected 6 info blockstats calls between nmi and system_reset, got {len(between)}'
between_resets = [c for c in cmds[reset_indices[0] + 1:reset_indices[1]] if c == 'info blockstats']
# 2 snapshots from reset-attempt-1 wait_for_ssh diagnostics + 3 quiesce polls (200, 200, 200).
assert len(between_resets) == 5, f'expected 5 info blockstats calls between reset 1 and reset 2, got {len(between_resets)}'
PY

# 3i. When HV crash MSR parameters are already logged after a non-zero exit, skips the redundant NMI
# and post-NMI wait, still proceeds past quiesce timeouts across all CRASH_RESET_ATTEMPTS, and echoes
# HV crash MSR parameters.
if [[ $rc_3i -eq 0 ]]; then
  echo "FAIL (3i): expected non-zero exit when all system_reset attempts fail" >&2
  exit 1
fi
if [[ -f "$STATE_3I/nmi_sent" ]] || grep -Fxq 'nmi' "$STATE_3I/monitor_cmds"; then
  echo "FAIL (3i): expected NMI to be skipped when HV crash parameters are already logged" >&2
  cat "$OUT_3I" >&2
  exit 1
fi
grep -Fq 'NMI injected:          false' "$OUT_3I" || {
  echo "FAIL (3i): expected NMI injected: false when HV crash MSR entry skipped NMI" >&2
  cat "$OUT_3I" >&2
  exit 1
}
if [[ "$(cat "$STATE_3I/reset_count")" != "2" ]]; then
  echo "FAIL (3i): expected 2 system_reset attempts, got $(cat "$STATE_3I/reset_count" 2>/dev/null || echo 0)" >&2
  exit 1
fi
[[ -s "$RES_3I/no-ssh-pre-nmi.ppm" && ! -e "$RES_3I/no-ssh-post-nmi.ppm" ]] || {
  echo "FAIL (3i): expected no-ssh-pre-nmi.ppm without no-ssh-post-nmi.ppm when NMI is skipped" >&2
  exit 1
}
[[ -s "$RES_3I/no-ssh-reset-attempt-1.ppm" && -s "$RES_3I/no-ssh-reset-attempt-2.ppm" ]] || {
  echo "FAIL (3i): missing per-attempt reset screenshots" >&2
  exit 1
}
quiesce_warns="$(grep -Fc 'hd0 writes did not quiesce within 2s' "$OUT_3I" || true)"
if [[ "$quiesce_warns" != "2" ]]; then
  echo "FAIL (3i): expected 2 quiesce timeout warnings (one per reset attempt), got $quiesce_warns" >&2
  cat "$OUT_3I" >&2
  exit 1
fi
grep -Fq 'HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)' "$OUT_3I" || {
  echo "FAIL (3i): missing HV crash parameters output on unrecovered guest" >&2
  cat "$OUT_3I" >&2
  exit 1
}

# 3i-off. Explicit hv_crash=off override is preserved without appending a duplicate flag.
STATE_3I_OFF="$VM_TEST_DIR/state-3i-off"
RES_3I_OFF="$VM_TEST_DIR/results-3i-off"
mkdir -p "$STATE_3I_OFF" "$RES_3I_OFF"
PATH="$MOCK_BIN:$PATH" \
  QEMU_CPU="host,hv_crash=off" \
  MOCK_STATE="$STATE_3I_OFF" \
  MOCK_SUCCEED_ON_BOOT=1 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3I_OFF" shard1 >/dev/null 2>&1
grep -Fxq 'host,hv_crash=off' "$STATE_3I_OFF/qemu_args" || {
  echo "FAIL (3i-off): explicit hv_crash=off override was altered" >&2
  cat "$STATE_3I_OFF/qemu_args" >&2
  exit 1
}

# 3j. simulate=bugcheck exits 0 when MEMORY.DMP.7z is recovered via system_reset, and
# build-and-test.yml parameterizes both vm-image and crash-selftest on inputs.os (defaulting to server2022).
if [[ $rc_3j -ne 0 ]]; then
  echo "FAIL (3j): expected exit code 0 for simulate=bugcheck after dump recovery, got $rc_3j" >&2
  cat "$OUT_3J" >&2
  exit 1
fi
[[ -s "$RES_3J/MEMORY.DMP.7z" ]] || { echo "FAIL (3j): simulate=bugcheck did not collect MEMORY.DMP.7z" >&2; exit 1; }
grep -Fxq 'host,-hv_crash' "$STATE_3J/qemu_args" || {
  echo "FAIL (3j): explicit -hv_crash override was altered" >&2
  cat "$STATE_3J/qemu_args" >&2
  exit 1
}
python3 -B - <<'PY'
with open('.github/workflows/build-and-test.yml', encoding='utf-8') as f:
    wf = f.read()
vm_img_expr = (
    "os: ${{ fromJSON((inputs.os != '' && inputs.os != 'all') && format('[{0}]', toJSON(inputs.os)) "
    "|| (inputs.crash_selftest == 'bugcheck' || inputs.crash_selftest == 'hang') && '[\"server2022\"]' "
    "|| '[\"server2016\",\"server2019\",\"server2022\",\"server2025\"]') }}"
)
assert vm_img_expr in wf, 'vm-image matrix must prioritize explicit inputs.os ahead of crash_selftest default'
assert "SELFTEST_OS: ${{ (inputs.os != '' && inputs.os != 'all') && inputs.os || 'server2022' }}" in wf
assert 'image_cache_key.sh "$SELFTEST_OS"' in wf
assert 'image_cache_key.sh server2022' in wf  # vm-installer-test only
assert wf.count('image_cache_key.sh server2022') == 1, 'crash-selftest must not hardcode server2022'
assert wf.count('!${{ runner.temp }}/vm-results/MINIDUMP.DMP.7z') == 3, 'vm-logs uploads must exclude MINIDUMP.DMP.7z'
assert wf.count('for dump_archive in MEMORY.DMP.7z MINIDUMP.DMP.7z; do') == 3, 'all 3 VM jobs must stage MINIDUMP.DMP.7z'
with open('scripts/ci/vm/run_guest_tests.ps1', encoding='utf-8') as f:
    guest_ps = f.read()
assert "'AlwaysKeepMemoryDump' -Type DWord -Value 1" in guest_ps, 'run_guest_tests.ps1 must set AlwaysKeepMemoryDump=1'
PY

# 3k. Missing MEMORY.DMP with a fallback minidump after system_reset collects MINIDUMP.DMP.7z,
# logs missing-dump diagnostics, preserves the missing-MEMORY.DMP error, and fails the shard.
if [[ $rc_3k -eq 0 ]]; then
  echo "FAIL (3k): expected non-zero exit when only a fallback minidump is collected" >&2
  cat "$OUT_3K" >&2
  exit 1
fi
[[ ! -e "$RES_3K/MEMORY.DMP.7z" && -s "$RES_3K/MINIDUMP.DMP.7z" ]] || {
  echo "FAIL (3k): expected MINIDUMP.DMP.7z without MEMORY.DMP.7z" >&2
  cat "$OUT_3K" >&2
  exit 1
}
[[ -f "$STATE_3K/missing_dump_diag_ran" ]] || {
  echo "FAIL (3k): expected missing-dump diagnostics when MEMORY.DMP is absent" >&2
  cat "$OUT_3K" >&2
  exit 1
}
for expected in \
    "MINIDUMP.DMP.7z:" \
    "121326-5703-01.dmp" \
    "guest required system_reset recovery but Windows wrote no MEMORY.DMP." \
    "Provider=volmgr :: stub" \
    "Crash dump collected:  false" \
    "Minidump collected:    true"; do
  grep -Fq "$expected" "$OUT_3K" || {
    echo "FAIL (3k): output missing '$expected'" >&2
    cat "$OUT_3K" >&2
    exit 1
  }
done

# 3l. simulate=bugcheck still fails when only a fallback minidump is present (never masks missing
# MEMORY.DMP), while still collecting MINIDUMP.DMP.7z and logging missing-dump diagnostics.
if [[ $rc_3l -eq 0 ]]; then
  echo "FAIL (3l): expected simulate=bugcheck to fail when only a minidump was collected" >&2
  cat "$OUT_3L" >&2
  exit 1
fi
[[ ! -e "$RES_3L/MEMORY.DMP.7z" && -s "$RES_3L/MINIDUMP.DMP.7z" && -f "$STATE_3L/missing_dump_diag_ran" ]] || {
  echo "FAIL (3l): expected MINIDUMP.DMP.7z and missing-dump diagnostics on self-test" >&2
  cat "$OUT_3L" >&2
  exit 1
}
grep -Fq 'Minidump collected:    true' "$OUT_3L" || {
  echo "FAIL (3l): output missing Minidump collected: true" >&2
  cat "$OUT_3L" >&2
  exit 1
}

# 3m. Unsafe minidump filename from the guest is rejected before calling scp.
if [[ $rc_3m -eq 0 ]]; then
  echo "FAIL (3m): expected non-zero exit when minidump filename is rejected" >&2
  exit 1
fi
[[ ! -e "$RES_3M/MINIDUMP.DMP.7z" && ! -e "$STATE_3M/scp_minidump_srcs" && -f "$STATE_3M/missing_dump_diag_ran" ]] || {
  echo "FAIL (3m): expected unsafe minidump name to be skipped without invoking scp" >&2
  cat "$OUT_3M" >&2
  exit 1
}

# 3n. When MEMORY.DMP exists (dump_rc=42) but scp fails, falls back to MINIDUMP.DMP.7z and logs
# missing-dump diagnostics without falsely claiming Windows wrote no MEMORY.DMP.
if [[ $rc_3n -eq 0 ]]; then
  echo "FAIL (3n): expected non-zero exit when MEMORY.DMP scp fails" >&2
  cat "$OUT_3N" >&2
  exit 1
fi
[[ ! -e "$RES_3N/MEMORY.DMP.7z" && -s "$RES_3N/MINIDUMP.DMP.7z" && -f "$STATE_3N/missing_dump_diag_ran" ]] || {
  echo "FAIL (3n): expected fallback MINIDUMP.DMP.7z and diagnostics after MEMORY.DMP scp failure" >&2
  cat "$OUT_3N" >&2
  exit 1
}
if grep -Fq 'Windows wrote no MEMORY.DMP.' "$OUT_3N"; then
  echo "FAIL (3n): must not claim Windows wrote no MEMORY.DMP when dump_rc=42" >&2
  cat "$OUT_3N" >&2
  exit 1
fi

echo "run_vm_tests.sh boot retry, idle watchdog, crash reset recovery, installer shard, & monitor stall diagnostics unit tests passed."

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
key_2016_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2016)"
key_2019_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2019)"
key_2022_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
key_2025_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2025)"
echo "# per-OS verifier tweak" >> "$KEY_COPY/scripts/ci/vm/os/server2022.env"
key_2016_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2016)"
key_2019_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2019)"
key_2022_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
key_2025_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2025)"
if [[ "$key_2022_before" == "$key_2022_after" ]]; then
  echo "FAIL (4): image_cache_key.sh did not change for server2022 when os/server2022.env changed" >&2
  exit 1
fi
if [[ "$key_2016_before" != "$key_2016_after" || "$key_2019_before" != "$key_2019_after" || "$key_2025_before" != "$key_2025_after" ]]; then
  echo "FAIL (4): editing os/server2022.env unexpectedly invalidated another OS cache key" >&2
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
assert classify('code', ['README.md', 'AGENTS.md', 'RELEASING.md', 'CONTRIBUTING.md', 'documentations/mainpage.md', 'tests/fstest/CONFORMANCE_GAPS.md', 'tests/ifstest/baselines/schema.md', 'tests/driver_test/README.md']) == 'false'
assert classify('code', ['scripts/build_and_release.ps1']) == 'true'
assert classify('code', ['scripts/sign.ps1']) == 'true'
assert classify('code', ['chocolatey/package.ps1']) == 'true'
assert classify('code', ['dokan_wix/dokan.ddf']) == 'true'
assert classify('code', ['tests/driver_test/KNOWN_ISSUES.md']) == 'true'
assert classify('code', ['samples/dokan_memfs/README.md', 'scripts/ci/README.md', '.clang-format', 'license.mit.txt']) == 'false'
assert classify('code', ['.github/workflows/codeql.yml', '.github/workflows/codeql-driver.yml', '.github/workflows/docs.yml', '.github/workflows/sonarcloud.yml', '.github/workflows/benchmark.yml', '.github/dependabot.yml']) == 'false'
assert classify('code', ['tests/bench/README.md', 'tests/bench/schema.md']) == 'false'
assert classify('code', ['tests/bench/src/main.cpp']) == 'true'
assert classify('code', ['tests/bench/scripts/compare_bench.py']) == 'true'
assert classify('code', ['tests/bench/v2_baseline.json']) == 'true'
assert classify('code', ['scripts/run_bench.ps1']) == 'true'
assert classify('code', ['CHANGELOG.md']) == 'true'
assert classify('code', ['tests/fstest/LICENSE']) == 'true'
assert classify('code', ['tests/fstest/baselines/dokan_memfs.json']) == 'true'
assert classify('code', ['tests/ifstest/baselines/dokan_memfs.json']) == 'true'
assert classify('code', ['scripts/ci/summarize_vm_results.py']) == 'true'
assert classify('code', ['README.md', 'sys/create.c']) == 'true'
assert classify('code', ['.github/workflows/build-and-test.yml']) == 'true'
assert classify('code', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
assert classify('code', ['scripts/ci/classify_changes.py']) == 'true'
assert classify('code', ['tests/driver_test/src/main.cpp']) == 'true'
assert classify('code', ['tests/driver_test/baselines/dokan_driver.json']) == 'true'
assert classify('code', ['tests/sys_core/CMakeLists.txt']) == 'true'
assert classify('code', ['tests/sys_core/irp_math_test.cpp']) == 'true'
assert classify('code', ['tests/sys_core/README.md']) == 'false'
assert classify('code', ['sys/tools/ci_hygiene_check.py']) == 'true'
assert classify('code', ['scripts/cmake_test_helper.ps1']) == 'true'
assert classify('code', []) == 'true'  # fail-open on empty diff

# --mode sonar (sonarcloud.yml)
assert classify('sonar', ['README.md', 'AGENTS.md', 'RELEASING.md', 'CHANGELOG.md', 'documentations/mainpage.md']) == 'false'
assert classify('sonar', ['tests/fstest/core/foo.cpp', 'tests/driver_test/src/main.cpp', 'tests/sys_core/irp_math_test.cpp', 'tests/bench/src/main.cpp', 'tests/bench/README.md', 'tests/bench/schema.md', 'sys/tools/ci_hygiene_check.py', 'tests/ifstest/baselines/dokan_memfs.json', 'tests/ifstest/baselines/schema.md', 'scripts/ci/classify_changes.py', 'scripts/ci/summarize_vm_results.py', '.github/actions/setup-qemu-kvm/action.yml']) == 'false'
assert classify('sonar', ['.github/workflows/build-and-test.yml', '.github/workflows/cleanup-pr-caches.yml', '.github/workflows/codeql.yml', '.github/workflows/codeql-driver.yml', '.github/workflows/benchmark.yml']) == 'false'
assert classify('sonar', ['scripts/run_bench.ps1']) == 'true'
assert classify('sonar', ['.github/workflows/sonarcloud.yml']) == 'true'
assert classify('sonar', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
assert classify('sonar', ['scripts/sonar-build.ps1']) == 'true'
assert classify('sonar', ['dokan/create.c']) == 'true'
assert classify('sonar', []) == 'true'  # fail-open on empty diff

# --mode driver (codeql-driver.yml)
assert classify('driver', ['README.md', 'sys/core/README.md', 'sys/tools/ci_hygiene_check.py', 'dokan/create.c', 'samples/mirror/mirror.c', 'scripts/ci/classify_changes.py']) == 'false'
assert classify('driver', ['sys/dokan.h']) == 'true'
assert classify('driver', ['sys/util/fcb.c']) == 'true'
assert classify('driver', ['Dokan.props']) == 'true'
assert classify('driver', ['dokan.sln']) == 'true'
assert classify('driver', ['scripts/build_helper.ps1']) == 'true'
assert classify('driver', ['.github/workflows/codeql-driver.yml']) == 'true'
assert classify('driver', ['.github/actions/restore-wdk-nuget/action.yml']) == 'true'
assert classify('driver', []) == 'true'  # fail-open on empty diff

# --mode fstest / fstest-build (fstest-ntfs.yml)
assert classify('fstest', ['README.md', 'sys/create.c', 'dokan/create.c', 'tests/ifstest/baselines/dokan_memfs.json']) == 'false'
assert classify('fstest-build', ['README.md', 'sys/create.c', 'dokan/create.c', 'tests/ifstest/baselines/dokan_memfs.json']) == 'false'
assert classify('fstest', ['tests/fstest/CONFORMANCE_GAPS.md']) == 'true'
assert classify('fstest-build', ['tests/fstest/CONFORMANCE_GAPS.md']) == 'false'
assert classify('fstest', ['tests/fstest/baselines/dokan_mirror.json']) == 'true'
assert classify('fstest-build', ['tests/fstest/baselines/dokan_mirror.json', 'tests/fstest/README.md']) == 'false'
assert classify('fstest', ['tests/fstest/scripts/check_conformance_docs.py']) == 'true'
assert classify('fstest-build', ['tests/fstest/scripts/check_conformance_docs.py']) == 'false'
for build_path in (
    'tests/fstest/suite/src/domains/delete_test.cpp',
    'tests/fstest/CMakeLists.txt',
    'tests/fstest/deps.json',
    'scripts/build_fstest.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/fstest_common.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/fstest-ntfs.yml',
):
    assert classify('fstest', [build_path]) == 'true', build_path
    assert classify('fstest-build', [build_path]) == 'true', build_path
assert classify('fstest-build', ['tests/fstest/CONFORMANCE_GAPS.md', 'tests/fstest/core/src/temp_dir.cpp']) == 'true'
assert classify('fstest', []) == 'true'  # fail-open on empty diff
assert classify('fstest-build', []) == 'true'  # fail-open on empty diff

# --mode codeql-* (codeql.yml)
assert classify('codeql-cpp', ['README.md', 'sys/core/README.md', 'sys/tools/ci_hygiene_check.py', 'samples/dokan_memfs/README.md', 'tests/fstest/core/foo.cpp', 'tests/driver_test/src/main.cpp', '.github/workflows/docs.yml']) == 'false'
for cpp_path in (
    'sys/create.c',
    'dokan/dokan.c',
    'dokan_control/dokanctl.c',
    'dokan_np/dokannp.c',
    'dokan_fuse/src/dokanfuse.cpp',
    'samples/dokan_mirror/mirror.c',
    'samples/dokan_memfs/memfs.cpp',
    'Dokan.props',
    'dokan.sln',
    'scripts/build_helper.ps1',
    'scripts/ci/classify_changes.py',
    'scripts/ci/filter_codeql_sarif.py',
    '.github/actions/restore-wdk-nuget/action.yml',
    '.github/workflows/codeql.yml',
):
    assert classify('codeql-cpp', [cpp_path]) == 'true', cpp_path
assert classify('codeql-cpp', []) == 'true'

assert classify('codeql-wixca', ['README.md', 'dokan/dokan.c', 'dokan_wix/Dokan_x64.wxs', 'dokan_wix/WiXCA/README.md', '.github/workflows/docs.yml']) == 'false'
for wixca_path in (
    'dokan_wix/WiXCA/CustomAction.cpp',
    'dokan_wix/WiXCA/WiXCA.vcxproj',
    'dokan_wix/WiXCA/packages.config',
    'scripts/build_helper.ps1',
    'scripts/ci/classify_changes.py',
    'scripts/ci/filter_codeql_sarif.py',
    '.github/actions/restore-wixca-nuget/action.yml',
    '.github/workflows/codeql.yml',
):
    assert classify('codeql-wixca', [wixca_path]) == 'true', wixca_path
assert classify('codeql-wixca', []) == 'true'

assert classify('codeql-fstest', ['README.md', 'dokan/dokan.c', 'tests/fstest/CONFORMANCE_GAPS.md', 'tests/fstest/baselines/dokan_mirror.json', 'tests/fstest/scripts/check_conformance_docs.py', 'tests/driver_test/src/main.cpp', '.github/workflows/fstest-ntfs.yml']) == 'false'
for fstest_path in (
    'tests/fstest/suite/src/domains/delete_test.cpp',
    'tests/fstest/CMakeLists.txt',
    'tests/fstest/deps.json',
    'scripts/build_fstest.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/codeql.yml',
):
    assert classify('codeql-fstest', [fstest_path]) == 'true', fstest_path
assert classify('codeql-fstest', []) == 'true'

assert classify('codeql-driver-test', [
    'README.md',
    'dokan/dokan.c',
    'sys/create.c',
    'tests/driver_test/README.md',
    'tests/driver_test/KNOWN_ISSUES.md',
    'tests/driver_test/baselines/dokan_driver.json',
    'tests/driver_test/scripts/check_known_issues.py',
    'tests/fstest/core/README.md',
    'tests/fstest/suite/src/domains/delete_test.cpp',
    'tests/fstest/unit_tests/path_test.cpp',
    'scripts/build_fstest.ps1',
    '.github/workflows/fstest-ntfs.yml',
]) == 'false'
for driver_test_path in (
    'tests/driver_test/src/main.cpp',
    'tests/driver_test/src/harness/async_io.cpp',
    'tests/driver_test/CMakeLists.txt',
    'tests/fstest/CMakeLists.txt',
    'tests/fstest/deps.json',
    'tests/fstest/core/src/path.cpp',
    'tests/fstest/cli/src/baseline.cpp',
    'tests/fstest/suite/include/fstest/suite/test_config.h',
    'tests/fstest/suite/src/test_config.cpp',
    'tests/fstest/suite/src/test_fixture.cpp',
    'tests/fstest/suite/src/test_metadata.cpp',
    'dokan/dokan.h',
    'dokan/dokanc.h',
    'dokan/dokani.h',
    'dokan/dokan_dir_list.h',
    'dokan/dokan_event_result.c',
    'dokan/dokan_filename.h',
    'dokan/dokan_filename.c',
    'dokan/dokan_pool.h',
    'dokan/dokan_vector.h',
    'dokan/fileinfo.h',
    'dokan/list.h',
    'dokan/security.c',
    'sys/public.h',
    'sys/core/core_types.h',
    'sys/core/wire_validate.h',
    'sys/core/wire_validate.c',
    'scripts/build_driver_test.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/codeql.yml',
):
    assert classify('codeql-driver-test', [driver_test_path]) == 'true', driver_test_path
assert classify('codeql-driver-test', []) == 'true'

assert classify('codeql-python', ['README.md', 'dokan/dokan.c', '.github/workflows/docs.yml']) == 'false'
for py_path in (
    'scripts/ci/classify_changes.py',
    'scripts/ci/summarize_vm_results.py',
    'sys/tools/ci_hygiene_check.py',
    'tests/fstest/scripts/check_conformance_docs.py',
    'tests/driver_test/scripts/check_known_issues.py',
    'tests/bench/scripts/compare_bench.py',
    '.github/workflows/codeql.yml',
):
    assert classify('codeql-python', [py_path]) == 'true', py_path
assert classify('codeql-python', []) == 'true'

assert classify('codeql-actions', ['README.md', 'dokan/dokan.c', 'scripts/ci/summarize_vm_results.py']) == 'false'
for act_path in (
    '.github/workflows/codeql.yml',
    '.github/workflows/build-and-test.yml',
    '.github/workflows/benchmark.yml',
    '.github/actions/restore-wdk-nuget/action.yml',
    'scripts/ci/classify_changes.py',
):
    assert classify('codeql-actions', [act_path]) == 'true', act_path
assert classify('codeql-actions', []) == 'true'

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

    for mode in ('code', 'driver', 'sonar', 'fstest', 'fstest-build', 'codeql-cpp', 'codeql-wixca', 'codeql-fstest', 'codeql-driver-test', 'codeql-python', 'codeql-actions'):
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

with open('.github/workflows/codeql.yml', encoding='utf-8') as f:
    codeql_wf = f.read()

assert (
    r'& python .\scripts\ci\filter_codeql_sarif.py --src-dir $srcDir --dst-dir $dstDir '
    '--ignore-prefix packages/ --ignore-prefix samples/dokan_memfs/spdlog/'
) in codeql_wf, 'analyze-cpp is missing expected filter_codeql_sarif.py invocation'
assert (
    r'& python .\scripts\ci\filter_codeql_sarif.py --src-dir $srcDir --dst-dir $dstDir '
    '--ignore-prefix dokan_wix/packages/'
) in codeql_wf, 'analyze-wixca is missing expected filter_codeql_sarif.py invocation'

codeql_sample = {
    'version': '2.1.0',
    'runs': [{
        'results': [
            {
                'ruleId': 'cpp/keep-dokan',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'dokan/create.c'}}}],
            },
            {
                'ruleId': 'cpp/keep-memfs',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'samples/dokan_memfs/memfs.cpp'}}}],
            },
            {
                'ruleId': 'cpp/keep-no-loc',
                'locations': [],
            },
            {
                'ruleId': 'cpp/drop-spdlog',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'samples/dokan_memfs/spdlog/include/spdlog/fmt/bundled/core.h'}}}],
            },
            {
                'ruleId': 'cpp/drop-spdlog-backslash',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': '.\\Samples\\dokan_memfs\\spdlog\\include\\spdlog\\spdlog.h'}}}],
            },
            {
                'ruleId': 'cpp/drop-wdk-packages',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'packages/Microsoft.Windows.WDK.x64/c/Include/km/wdm.h'}}}],
            },
        ],
    }],
}

with tempfile.TemporaryDirectory() as tmp:
    src_dir = os.path.join(tmp, 'in')
    dst_dir = os.path.join(tmp, 'out')
    os.makedirs(src_dir)
    with open(os.path.join(src_dir, 'cpp.sarif'), 'w', encoding='utf-8') as f:
        json.dump(codeql_sample, f)
    subprocess.run(
        [
            'python3', '-B', 'scripts/ci/filter_codeql_sarif.py',
            '--src-dir', src_dir,
            '--dst-dir', dst_dir,
            '--ignore-prefix', 'packages/',
            '--ignore-prefix', 'samples/dokan_memfs/spdlog/',
        ],
        check=True,
    )
    with open(os.path.join(dst_dir, 'cpp.sarif'), encoding='utf-8') as f:
        filtered = json.load(f)

kept_rules = [r['ruleId'] for r in filtered['runs'][0]['results']]
assert kept_rules == ['cpp/keep-dokan', 'cpp/keep-memfs', 'cpp/keep-no-loc'], f'Unexpected kept rules: {kept_rules}'

wixca_sample = {
    'version': '2.1.0',
    'runs': [{
        'results': [
            {
                'ruleId': 'cpp/keep-wixca',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': 'dokan_wix/WiXCA/CustomAction.cpp'}}}],
            },
            {
                'ruleId': 'cpp/drop-wix-pkg',
                'locations': [{'physicalLocation': {'artifactLocation': {'uri': '.\\dokan_wix\\packages\\WixToolset.WcaUtil.5.0.1\\build\\native\\include\\wcautil.h'}}}],
            },
        ],
    }],
}
with tempfile.TemporaryDirectory() as tmp:
    src_dir = os.path.join(tmp, 'in')
    dst_dir = os.path.join(tmp, 'out')
    os.makedirs(src_dir)
    with open(os.path.join(src_dir, 'wixca.sarif'), 'w', encoding='utf-8') as f:
        json.dump(wixca_sample, f)
    subprocess.run(
        [
            'python3', '-B', 'scripts/ci/filter_codeql_sarif.py',
            '--src-dir', src_dir,
            '--dst-dir', dst_dir,
            '--ignore-prefix', 'dokan_wix/packages/',
        ],
        check=True,
    )
    with open(os.path.join(dst_dir, 'wixca.sarif'), encoding='utf-8') as f:
        wixca_filtered = json.load(f)
wixca_kept = [r['ruleId'] for r in wixca_filtered['runs'][0]['results']]
assert wixca_kept == ['cpp/keep-wixca'], f'Unexpected WiXCA kept rules: {wixca_kept}'

# Empty input directory and empty normalized prefix fail cleanly.
with tempfile.TemporaryDirectory() as tmp:
    empty_in = os.path.join(tmp, 'empty')
    os.makedirs(empty_in)
    res_empty = subprocess.run(
        ['python3', '-B', 'scripts/ci/filter_codeql_sarif.py', '--src-dir', empty_in, '--dst-dir', os.path.join(tmp, 'out'), '--ignore-prefix', 'packages/'],
        capture_output=True, text=True, check=False,
    )
    assert res_empty.returncode != 0
    with open(os.path.join(empty_in, 'a.sarif'), 'w', encoding='utf-8') as f:
        json.dump(wixca_sample, f)
    res_blank = subprocess.run(
        ['python3', '-B', 'scripts/ci/filter_codeql_sarif.py', '--src-dir', empty_in, '--dst-dir', os.path.join(tmp, 'out2'), '--ignore-prefix', './'],
        capture_output=True, text=True, check=False,
    )
    assert res_blank.returncode != 0
print('scripts/ci/filter_codeql_sarif.py unit tests passed.')
EOF

echo "=== 7. tests/ifstest/baselines strict RFC 8259 lints ==="
python3 -B scripts/ci/lint_ifstest_baselines.py --check --self-test

echo "=== 8. scripts/ci/summarize_vm_results.py unit & PS/C++ contract tests ==="
python3 -B scripts/ci/test_summarize_vm_results.py --ps-scorecard-dir "$WORK_DIR/ps_scorecards"

echo "=== 9. tests/driver_test baseline and KNOWN_ISSUES.md validation ==="
python3 -B tests/driver_test/scripts/check_known_issues.py --self-test

echo "=== 10. sys/tools/ci_hygiene_check.py Layer 1 & manifest hygiene ==="
python3 -B sys/tools/ci_hygiene_check.py --self-test

echo "=== 11. tests/bench comparator unit tests, v2_baseline.json schema & run_vm_bench.sh ==="
python3 -B -m unittest discover -s tests/bench/scripts -v
python3 -B - <<'EOF'
import json
import re

with open('tests/bench/v2_baseline.json', encoding='utf-8') as f:
    data = json.load(f)
pin = data['dokan2_x64_msi']
assert pin['url'].startswith('https://'), f"Non-HTTPS URL: {pin['url']}"
assert re.match(r'^[0-9a-f]{64}$', pin['sha256'].lower()), f"Invalid sha256: {pin['sha256']}"
assert re.match(r'^[A-Za-z0-9][A-Za-z0-9._-]*$', pin['filename']), f"Unsafe filename: {pin['filename']}"
assert pin['version'] and pin['default_install_dir'], 'Missing version or default_install_dir'
print('tests/bench/v2_baseline.json schema check passed.')

# Validate benchmark.yml inline has_pair helper against single, pair, and corrupt JSON dirs.
import os
import subprocess
import tempfile
import textwrap

with open('.github/workflows/benchmark.yml', encoding='utf-8') as f:
    bench_wf = f.read()
m_hp = re.search(
    r"python3 -B - \"\$json_dir\" <<'BENCH_HAS_PAIR_PY'\n(.*?)\n[ \t]*BENCH_HAS_PAIR_PY",
    bench_wf,
    re.S,
)
assert m_hp, 'Failed to extract BENCH_HAS_PAIR_PY heredoc from benchmark.yml'
hp_code = textwrap.dedent(m_hp.group(1))

def make_min_report(label):
    return {
        'schema_version': 1,
        'target': {'label': label},
        'environment': {},
        'config': {'profile': 'quick', 'seed': '0x1', 'measured_reps': 5},
        'benchmarks': [],
    }

with tempfile.TemporaryDirectory() as tmp:
    d_single = os.path.join(tmp, 'single')
    os.makedirs(d_single)
    with open(os.path.join(d_single, 'ntfs.json'), 'w', encoding='utf-8') as f:
        json.dump(make_min_report('ntfs'), f)
    out_single = subprocess.check_output(['python3', '-B', '-', d_single], input=hp_code.encode('utf-8')).decode('utf-8').strip()
    assert out_single == 'false', f'Expected false for single target, got {out_single!r}'

    d_pair = os.path.join(tmp, 'pair')
    os.makedirs(d_pair)
    for stem in ('dokan2_memfs', 'dokan3_memfs'):
        with open(os.path.join(d_pair, f'{stem}.json'), 'w', encoding='utf-8') as f:
            json.dump(make_min_report(stem), f)
    out_pair = subprocess.check_output(['python3', '-B', '-', d_pair], input=hp_code.encode('utf-8')).decode('utf-8').strip()
    assert out_pair == 'true', f'Expected true for comparable pair, got {out_pair!r}'

    d_bad = os.path.join(tmp, 'corrupt')
    os.makedirs(d_bad)
    with open(os.path.join(d_bad, 'ntfs.json'), 'w', encoding='utf-8') as f:
        f.write('{corrupt')
    out_bad = subprocess.check_output(['python3', '-B', '-', d_bad], input=hp_code.encode('utf-8')).decode('utf-8').strip()
    assert out_bad == 'true', f'Expected true on corrupt JSON so compare_bench.py fails closed, got {out_bad!r}'
print('benchmark.yml has_pair helper unit tests passed.')
EOF

BENCH_VM_DIR="$WORK_DIR/bench-vm-test"
BENCH_BIN="$BENCH_VM_DIR/bin"
BENCH_IMG="$BENCH_VM_DIR/img"
BENCH_PAY="$BENCH_VM_DIR/pay"
BENCH_STATE="$BENCH_VM_DIR/state"
BENCH_RES="$BENCH_VM_DIR/res"
mkdir -p "$BENCH_BIN" "$BENCH_IMG" "$BENCH_PAY/dokan3" "$BENCH_PAY/bench-cache" "$BENCH_STATE" "$BENCH_RES"
: > "$BENCH_IMG/base.qcow2"
: > "$BENCH_IMG/id_ed25519"
: > "$BENCH_PAY/dokan_bench.exe"
for f in dokan3.sys dokan3.dll dokannp3.dll dokanctl.exe memfs.exe mirror.exe; do
  : > "$BENCH_PAY/dokan3/$f"
done
v2_msi_name="$(python3 -B -c "import json; print(json.load(open('tests/bench/v2_baseline.json'))['dokan2_x64_msi']['filename'])")"
: > "$BENCH_PAY/bench-cache/$v2_msi_name"

cat <<'STUB' > "$BENCH_BIN/qemu-img"
#!/usr/bin/env bash
: > "${@: -1}"
STUB
cat <<'STUB' > "$BENCH_BIN/qemu-system-x86_64"
#!/usr/bin/env bash
printf '%s\n' "$@" > "$BENCH_MOCK_STATE/qemu_args"
echo "$$" > "$BENCH_MOCK_STATE/qemu.pid"
exec sleep 60
STUB
cat <<'STUB' > "$BENCH_BIN/socat"
#!/usr/bin/env bash
while IFS= read -r line; do
  if [[ "$line" == "system_reset" && -n "${BENCH_MOCK_STATE:-}" ]]; then
    : > "$BENCH_MOCK_STATE/system_reset_sent"
  fi
done
exit 0
STUB
cat <<'STUB' > "$BENCH_BIN/ssh"
#!/usr/bin/env bash
cmd="${@: -1}"
printf '%s\n' "$cmd" >> "$BENCH_MOCK_STATE/ssh_cmds"
case "$cmd" in
  *"Write-Output ready"*) echo "ready" ;;
  *"LastBootUpTime"*)
    if [[ -f "$BENCH_MOCK_STATE/rebooted" ]]; then
      if [[ "${BENCH_STALL_FIRST_REBOOT:-0}" == "1" && ! -f "$BENCH_MOCK_STATE/system_reset_sent" ]]; then
        echo "2026-12-12T00:00:00.0000000Z"
      else
        echo "2026-12-12T00:05:00.0000000Z"
      fi
    else
      echo "2026-12-12T00:00:00.0000000Z"
    fi
    ;;
  *"Restart-Computer"*)
    : > "$BENCH_MOCK_STATE/rebooted"
    ;;
  *"bench-results\\rounds"*)
    if [[ "${BENCH_USE_ROUNDS:-0}" == "1" ]]; then
      echo "yes"
    fi
    ;;
  *"Stop-Computer"*)
    if [[ -f "$BENCH_MOCK_STATE/qemu.pid" ]]; then
      kill "$(cat "$BENCH_MOCK_STATE/qemu.pid")" 2>/dev/null || true
    fi
    ;;
esac
exit 0
STUB
cat <<'STUB' > "$BENCH_BIN/scp"
#!/usr/bin/env bash
last_arg="${@: -1}"
for arg in "$@"; do
  if [[ -f "$arg" && "${arg##*/}" == "bench_config.json" ]]; then
    cp "$arg" "$BENCH_MOCK_STATE/staged_bench_config.json"
  elif [[ "$arg" == *"bench-results/rounds" && "${BENCH_EMPTY_SCP:-0}" != "1" ]]; then
    mkdir -p "$last_arg/rounds/round_01"
    printf '{"schema_version":1}\n' > "$last_arg/rounds/round_01/ntfs.json"
  elif [[ "$arg" == *"bench-results/*.json" && "${BENCH_EMPTY_SCP:-0}" != "1" ]]; then
    mkdir -p "$last_arg"
    printf '{"schema_version":1}\n' > "$last_arg/ntfs.json"
  fi
done
exit 0
STUB
chmod +x "$BENCH_BIN"/*

# 11a. Validation rejects invalid inputs with exit 2.
for bad_env in \
    "BENCH_PROFILE=bogus" \
    "BENCH_TARGETS=ntfs,unknown" \
    "BENCH_FILTER=meta;rm" \
    "BENCH_REPS=0" \
    "BENCH_EXTRA_LABEL=bad/label" \
    "BENCH_DOKAN3_MEMFS_EXTRA_ARGS=/b;whoami"; do
  rc_bad=0
  env "$bad_env" ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES" >/dev/null 2>&1 || rc_bad=$?
  if [[ $rc_bad -ne 2 ]]; then
    echo "FAIL (11a): expected exit 2 for $bad_env, got $rc_bad" >&2
    exit 1
  fi
done

# 11b. Mock happy path with transient reboot stall: verifies offline restrict=on QEMU launch,
# ResetVerifier + system_reset reboot recovery, staged bench_config.json, RunBenchmarks, and JSON collection.
BENCH_OUT="$BENCH_VM_DIR/out.log"
PATH="$BENCH_BIN:$PATH" \
  BENCH_MOCK_STATE="$BENCH_STATE" \
  BENCH_STALL_FIRST_REBOOT=1 \
  BENCH_PROFILE=quick \
  BENCH_TARGETS='ntfs,dokan2_memfs,dokan3_memfs' \
  BENCH_DOKAN3_MEMFS_EXTRA_ARGS='/i 10000' \
  BENCH_EXTRA_LABEL='ab_test' \
  BOOT_ATTEMPT_TIMEOUT=2 \
  REBOOT_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES" > "$BENCH_OUT" 2>&1
grep -Fq 'restrict=on' "$BENCH_STATE/qemu_args" || { echo "FAIL (11b): QEMU missing restrict=on" >&2; exit 1; }
grep -Fq 'run_guest_bench.ps1 -Phase ResetVerifier' "$BENCH_STATE/ssh_cmds" || { echo "FAIL (11b): missing ResetVerifier phase" >&2; exit 1; }
grep -Fq 'Restart-Computer -Force' "$BENCH_STATE/ssh_cmds" || { echo "FAIL (11b): missing verifier-reset reboot" >&2; exit 1; }
[[ -f "$BENCH_STATE/system_reset_sent" ]] || { echo "FAIL (11b): missing system_reset recovery on reboot stall" >&2; exit 1; }
grep -Fq 'run_guest_bench.ps1 -Phase RunBenchmarks -ConfigPath C:\ci\bench_config.json' "$BENCH_STATE/ssh_cmds" || { echo "FAIL (11b): missing RunBenchmarks phase" >&2; exit 1; }
[[ -s "$BENCH_RES/json/ntfs.json" ]] || { echo "FAIL (11b): expected collected ntfs.json" >&2; exit 1; }
python3 -B - "$BENCH_STATE/staged_bench_config.json" <<'EOF'
import json, sys
with open(sys.argv[1], encoding='utf-8') as f:
    cfg = json.load(f)
assert cfg['profile'] == 'quick'
assert cfg['targets'] == ['ntfs', 'dokan2_memfs', 'dokan3_memfs']
assert cfg['dokan3_memfs_extra_args'] == ['/i', '10000']
assert cfg['extra_target_label'] == 'ab_test'
EOF

# 11c. Fail closed when guest exits 0 but zero JSON files are collected by scp.
BENCH_STATE_EMPTY="$BENCH_VM_DIR/state-empty"
BENCH_RES_EMPTY="$BENCH_VM_DIR/res-empty"
mkdir -p "$BENCH_STATE_EMPTY" "$BENCH_RES_EMPTY"
rc_empty=0
PATH="$BENCH_BIN:$PATH" \
  BENCH_MOCK_STATE="$BENCH_STATE_EMPTY" \
  BENCH_EMPTY_SCP=1 \
  BENCH_PROFILE=quick \
  BENCH_TARGETS='ntfs' \
  BOOT_ATTEMPT_TIMEOUT=2 \
  REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES_EMPTY" >/dev/null 2>&1 || rc_empty=$?
if [[ $rc_empty -eq 0 ]]; then
  echo "FAIL (11c): expected non-zero exit when zero benchmark JSON files are collected" >&2
  exit 1
fi
# 11d. Interleaved rounds/ directory collection path.
BENCH_STATE_RNDS="$BENCH_VM_DIR/state-rounds"
BENCH_RES_RNDS="$BENCH_VM_DIR/res-rounds"
mkdir -p "$BENCH_STATE_RNDS" "$BENCH_RES_RNDS"
PATH="$BENCH_BIN:$PATH" \
  BENCH_MOCK_STATE="$BENCH_STATE_RNDS" \
  BENCH_USE_ROUNDS=1 \
  BENCH_PROFILE=quick \
  BENCH_TARGETS='ntfs,dokan3_memfs' \
  BOOT_ATTEMPT_TIMEOUT=2 \
  REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES_RNDS" >/dev/null 2>&1
[[ -s "$BENCH_RES_RNDS/json/rounds/round_01/ntfs.json" ]] || { echo "FAIL (11d): expected collected rounds/round_01/ntfs.json" >&2; exit 1; }
echo "run_vm_bench.sh unit tests passed."

echo "=== All CI script unit tests passed ==="
