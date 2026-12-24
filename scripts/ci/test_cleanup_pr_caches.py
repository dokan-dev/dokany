#!/usr/bin/env python3
"""Unit tests for .github/workflows/cleanup-pr-caches.yml jq filters and PR-state guards."""

from __future__ import annotations


import json
import os
import re
import stat
import subprocess
import tempfile
import textwrap
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    os.chdir(REPO_ROOT)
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
    s1, s2, s3, s4 = 'a' * 40, 'b' * 40, 'c' * 40, 'd' * 40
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
            # codeql-trap-cpp groups across schema and CLI versions with keep_count=1:
            # newest (471) kept despite being older than cutoff; stale older versions
            # (472, 475 prerelease+unknown, 476 sha256+null last_accessed_at) pruned;
            # entries at (473) or after (474) the 2-hour cutoff kept.
            {'id': 471, 'ref': 'refs/heads/master', 'key': f'codeql-trap-2-2.28.0-cpp-{s4}',
             'created_at': '2026-11-29T15:00:00.077076Z', 'last_accessed_at': '2026-11-29T15:00:00.077076Z', 'size_in_bytes': 370},
            {'id': 472, 'ref': 'refs/heads/master', 'key': f'codeql-trap-1-2.27.7-cpp-{s3}',
             'created_at': '2026-11-29T14:00:00.123456Z', 'last_accessed_at': '2026-11-29T17:59:59.999999Z', 'size_in_bytes': 350},
            {'id': 473, 'ref': 'refs/heads/master', 'key': f'codeql-trap-1-2.27.7-cpp-{s2}',
             'created_at': '2026-11-29T13:00:00Z', 'last_accessed_at': '2026-11-29T18:00:00.000000Z', 'size_in_bytes': 350},
            {'id': 474, 'ref': 'refs/heads/master', 'key': f'codeql-trap-1-2.27.6-cpp-{s1}',
             'created_at': '2026-11-28T13:00:00Z', 'last_accessed_at': '2026-11-29T19:00:00.464Z', 'size_in_bytes': 340},
            {'id': 475, 'ref': 'refs/heads/master', 'key': 'codeql-trap-1-2.27.0-rc.1-cpp-unknown',
             'created_at': '2026-11-27T13:00:00Z', 'last_accessed_at': '2026-11-27T13:00:00Z', 'size_in_bytes': 330},
            {'id': 476, 'ref': 'refs/heads/master', 'key': f'codeql-trap-1-2.26.0-cpp-{h1}',
             'created_at': '2026-11-26T13:00:00Z', 'last_accessed_at': None, 'size_in_bytes': 320},
            # codeql-trap-actions is isolated from cpp: newest (481) kept even though
            # older than 471, stale older CLI entry (482) pruned.
            {'id': 481, 'ref': 'refs/heads/master', 'key': f'codeql-trap-1-2.27.7-actions-{s2}',
             'created_at': '2026-11-28T10:00:00Z', 'last_accessed_at': '2026-11-28T10:00:00Z', 'size_in_bytes': 12},
            {'id': 482, 'ref': 'refs/heads/master', 'key': f'codeql-trap-1-2.27.6-actions-{s1}',
             'created_at': '2026-11-27T10:00:00Z', 'last_accessed_at': '2026-11-27T10:00:00Z', 'size_in_bytes': 11},
            # Malformed codeql-trap keys and PR-scoped TRAP caches must never be pruned here.
            {'id': 483, 'ref': 'refs/heads/master', 'key': 'codeql-trap-1-2.27.7-cpp-deadbeef',
             'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 10},
            {'id': 484, 'ref': 'refs/heads/master', 'key': 'codeql-trap-custom-1',
             'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 10},
            {'id': 485, 'ref': 'refs/heads/master', 'key': 'codeql-trap-custom-2',
             'created_at': '2026-11-21T00:00:00Z', 'last_accessed_at': '2026-11-21T00:00:00Z', 'size_in_bytes': 10},
            {'id': 486, 'ref': 'refs/pull/42/merge', 'key': f'codeql-trap-1-2.27.7-cpp-{s1}',
             'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 300},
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
    expected_pruned = [
        '11', '31', '42', '46', '462', '464', '47', '472', '475', '476', '482', '490',
    ]
    assert pruned_ids == expected_pruned, f'Unexpected pruned cache IDs: {pruned_ids}'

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

    GH_STUB = textwrap.dedent("""\
    #!/usr/bin/env python3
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
    """)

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
    return 0


if __name__ == '__main__':
    sys.exit(main())
