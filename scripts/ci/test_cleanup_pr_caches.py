#!/usr/bin/env python3
"""Unit tests for .github/workflows/cleanup-pr-caches.yml jq filters and PR-state guards."""

from __future__ import annotations


import datetime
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

    h1, h2, h3, h4, h5 = '1' * 64, '2' * 64, '3' * 64, '4' * 64, '5' * 64
    s1, s2, s3, s4 = 'a' * 40, 'b' * 40, 'c' * 40, 'd' * 40
    cache_pages = json.dumps({
        'actions_caches': [
            # server2022 (48h vm-image cutoff 2026-11-27T20:00:00Z): newest (10) kept;
            # older entries within 48h (11, 12) and at the exact boundary (14) kept;
            # older entry strictly before 48h (13) pruned.
            {'id': 10, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h3}',
             'created_at': '2026-11-29T18:00:00.000000000Z', 'last_accessed_at': '2026-11-29T18:30:00.000000000Z', 'size_in_bytes': 3000},
            {'id': 11, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h1}',
             'created_at': '2026-11-28T10:00:00.000000000Z', 'last_accessed_at': '2026-11-29T10:00:00.000000000Z', 'size_in_bytes': 3100},
            {'id': 12, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h2}',
             'created_at': '2026-11-28T12:00:00.000000000Z', 'last_accessed_at': '2026-11-29T19:30:00.000000000Z', 'size_in_bytes': 3200},
            {'id': 13, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h4}',
             'created_at': '2026-11-25T10:00:00.000000000Z', 'last_accessed_at': '2026-11-27T19:59:59.999999Z', 'size_in_bytes': 3300},
            {'id': 14, 'ref': 'refs/heads/master', 'key': f'vm-image-server2022-{h5}',
             'created_at': '2026-11-26T10:00:00.000000000Z', 'last_accessed_at': '2026-11-27T20:00:00.000000Z', 'size_in_bytes': 3400},
            # server2025: single entry must never be pruned
            {'id': 20, 'ref': 'refs/heads/master', 'key': f'vm-image-server2025-{h1}',
             'created_at': '2026-11-20T00:00:00Z', 'last_accessed_at': '2026-11-20T00:00:00Z', 'size_in_bytes': 4000},
            # win11-26h2 is its own family: newest (21) and within-48h (22) kept;
            # older than 48h (23) pruned.
            {'id': 21, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h2}',
             'created_at': '2026-11-29T10:00:00Z', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
            {'id': 22, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '2026-11-28T10:00:00Z', 'last_accessed_at': '2026-11-28T10:00:00Z', 'size_in_bytes': 8100},
            {'id': 23, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h3}',
             'created_at': '2026-11-25T10:00:00Z', 'last_accessed_at': '2026-11-26T10:00:00Z', 'size_in_bytes': 8200},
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
        [
            'jq', '-s', '-r',
            '--arg', 'cutoff', '2026-11-29T18:00:00Z',
            '--arg', 'vm_image_cutoff', '2026-11-27T20:00:00Z',
            prune_jq_filter,
        ],
        input=cache_pages.encode('utf-8'),
    ).decode('utf-8').splitlines()
    pruned_ids = sorted(line.split('\t')[0] for line in prune_out if line)
    expected_pruned = [
        '13', '23', '31', '42', '46', '462', '464', '47', '472', '475', '476', '482', '490',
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

    m_eval = re.search(
        r"read -r -d '' eval_expire_jq_filter <<'EVAL_EXPIRE_JQ' \|\| true\n(.*?)\n[ \t]*EVAL_EXPIRE_JQ(?:\r?\n|\Z)",
        workflow,
        re.S,
    )
    assert m_eval, 'Failed to extract eval_expire_jq_filter heredoc from cleanup-pr-caches.yml'
    eval_expire_jq_filter = textwrap.dedent(m_eval.group(1))
    eval_pages = json.dumps({
        'actions_caches': [
            # Eligible: created strictly before 75d cutoff, accessed strictly before 2h cutoff
            {'id': 701, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '2026-09-15T19:59:59.999999Z', 'last_accessed_at': '2026-11-29T17:59:59.999999Z', 'size_in_bytes': 8000},
            # Eligible: null last_accessed_at falls back to created_at
            {'id': 702, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h2}',
             'created_at': '2026-09-01T00:00:00Z', 'last_accessed_at': None, 'size_in_bytes': 8100},
            # Kept: created_at equal to or newer than 75d cutoff
            {'id': 703, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h3}',
             'created_at': '2026-09-15T20:00:00.000000Z', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
            {'id': 704, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h3}',
             'created_at': '2026-11-01T00:00:00Z', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
            # Kept: old enough, but accessed at or after 2h cutoff
            {'id': 705, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '2026-09-01T00:00:00Z', 'last_accessed_at': '2026-11-29T18:00:00.000000Z', 'size_in_bytes': 8000},
            {'id': 706, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '2026-09-01T00:00:00Z', 'last_accessed_at': '2026-11-29T19:30:00Z', 'size_in_bytes': 8000},
            # Kept: missing/malformed timestamps
            {'id': 707, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': None, 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
            {'id': 708, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
            {'id': 709, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '2026-09-01T00:00:00Z', 'last_accessed_at': '', 'size_in_bytes': 8000},
            # Kept: Server image, PR-scoped ref, and malformed key
            {'id': 710, 'ref': 'refs/heads/master', 'key': f'vm-image-server2025-{h1}',
             'created_at': '2026-08-01T00:00:00Z', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 3500},
            {'id': 711, 'ref': 'refs/pull/42/merge', 'key': f'vm-image-win11-26h2-{h1}',
             'created_at': '2026-08-01T00:00:00Z', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
            {'id': 712, 'ref': 'refs/heads/master', 'key': 'vm-image-win11-26h2-deadbeef',
             'created_at': '2026-08-01T00:00:00Z', 'last_accessed_at': '2026-11-29T10:00:00Z', 'size_in_bytes': 8000},
        ]
    })
    eval_out = subprocess.check_output(
        [
            'jq', '-s', '-r',
            '--arg', 'eval_cutoff', '2026-09-15T20:00:00Z',
            '--arg', 'access_cutoff', '2026-11-29T18:00:00Z',
            eval_expire_jq_filter,
        ],
        input=eval_pages.encode('utf-8'),
    ).decode('utf-8').splitlines()
    eval_ids = sorted(line.split('\t')[0] for line in eval_out if line)
    assert eval_ids == ['701', '702'], f'Unexpected eval-expired cache IDs: {eval_ids}'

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

    # Extract inline `run: |` blocks for workflow steps using stdlib only.
    lines = workflow.splitlines()

    def extract_step_script(step_name: str) -> str:
        step_idx = next(
            (i for i, line in enumerate(lines) if line.strip() == f'- name: {step_name}'),
            None,
        )
        assert step_idx is not None, f'Failed to locate step {step_name!r} in cleanup-pr-caches.yml'
        run_idx = None
        for i in range(step_idx + 1, len(lines)):
            stripped = lines[i].lstrip(' ')
            indent = len(lines[i]) - len(stripped)
            if stripped and indent <= 6:
                break
            if stripped == 'run: |':
                run_idx = i
                break
        assert run_idx is not None, f'Failed to locate run: | block for step {step_name!r}'
        run_indent = len(lines[run_idx]) - len(lines[run_idx].lstrip(' '))
        body_lines = []
        for line in lines[run_idx + 1:]:
            if line.strip() and (len(line) - len(line.lstrip(' '))) <= run_indent:
                break
            body_lines.append(line)
        return textwrap.dedent('\n'.join(body_lines)) + '\n'

    cleanup_script = extract_step_script('Cancel in-flight PR runs and delete PR caches')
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

    # Behavioral tests for the 75-day Windows 11 evaluation VM image eviction step.
    eval_script = extract_step_script('Evict expiring Windows 11 evaluation VM image caches')
    subprocess.run(['bash', '-n'], input=eval_script, text=True, check=True)

    EVAL_GH_STUB = textwrap.dedent("""\
    #!/usr/bin/env bash
    set -euo pipefail
    printf '%s\\n' "$*" >> "$MOCK_EVAL_DIR/calls.log"
    if [[ "$*" == "api --paginate repos/dokan-dev/dokany/actions/caches?ref=refs/heads/master&per_page=100" ]]; then
      cat "$MOCK_EVAL_DIR/caches.json"
      exit 0
    fi
    if [[ "${1:-}" == "api" && "${2:-}" =~ ^repos/dokan-dev/dokany/actions/workflows/(build-and-test|benchmark)\\.yml/runs\\?status= ]]; then
      wf="${BASH_REMATCH[1]}.yml"
      st="${2#*status=}"
      st="${st%%&*}"
      if [[ "${MOCK_FAIL_STATUS:-}" == "$st" && ( -z "${MOCK_FAIL_WF:-}" || "${MOCK_FAIL_WF}" == "$wf" ) ]]; then
        echo "gh: HTTP 500 Internal Server Error" >&2
        exit 1
      fi
      if [[ "${MOCK_NULL_STATUS:-}" == "$st" && ( -z "${MOCK_NULL_WF:-}" || "${MOCK_NULL_WF}" == "$wf" ) ]]; then
        echo "null"
        exit 0
      fi
      if [[ "${MOCK_ACTIVE_STATUS:-}" == "$st" && ( -z "${MOCK_ACTIVE_WF:-}" || "${MOCK_ACTIVE_WF}" == "$wf" ) ]]; then
        echo "1"
        exit 0
      fi
      if [[ "${MOCK_ACTIVE_AFTER_DELETE:-0}" == "1" && "$st" == "in_progress" && -f "$MOCK_EVAL_DIR/deleted_one" ]]; then
        echo "2"
        exit 0
      fi
      if [[ -n "${MOCK_ACTIVE_AFTER_DELETE_ID:-}" && "$st" == "in_progress" && -f "$MOCK_EVAL_DIR/deleted_${MOCK_ACTIVE_AFTER_DELETE_ID}" ]]; then
        echo "2"
        exit 0
      fi
      echo "0"
      exit 0
    fi
    if [[ "${1:-}" == "api" && "${2:-}" == "-X" && "${3:-}" == "DELETE" && "${4:-}" == repos/dokan-dev/dokany/actions/caches/* ]]; then
      : > "$MOCK_EVAL_DIR/deleted_one"
      : > "$MOCK_EVAL_DIR/deleted_${4##*/}"
      if [[ "${MOCK_DELETE_404:-0}" == "1" ]]; then
        echo "gh: HTTP 404 Not Found" >&2
        exit 1
      fi
      exit 0
    fi
    echo "Unexpected gh invocation: $*" >&2
    exit 99
    """)

    def run_eval_case(name, caches, extra_env=None, script=eval_script):
        with tempfile.TemporaryDirectory() as tmp:
            mock_bin = os.path.join(tmp, 'bin')
            os.makedirs(mock_bin)
            gh_path = os.path.join(mock_bin, 'gh')
            with open(gh_path, 'w', encoding='utf-8') as f:
                f.write(EVAL_GH_STUB)
            os.chmod(gh_path, os.stat(gh_path).st_mode | stat.S_IXUSR)
            with open(os.path.join(tmp, 'caches.json'), 'w', encoding='utf-8') as f:
                json.dump({'actions_caches': caches}, f)
            env = os.environ.copy()
            env.update({
                'PATH': mock_bin + os.pathsep + env['PATH'],
                'MOCK_EVAL_DIR': tmp,
                'GH_TOKEN': 'dummy-token',
                'GH_REPO': 'dokan-dev/dokany',
            })
            if extra_env:
                env.update(extra_env)
            proc = subprocess.run(
                ['bash', '-e', '-u', '-o', 'pipefail', '-c', script],
                env=env,
                capture_output=True,
                text=True,
                timeout=15,
                check=False,
            )
            assert proc.returncode == 0, (
                f'Eval case {name!r} failed (rc={proc.returncode}):\n'
                f'stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}'
            )
            calls_path = os.path.join(tmp, 'calls.log')
            calls = []
            if os.path.exists(calls_path):
                with open(calls_path, encoding='utf-8') as f:
                    calls = [line.strip() for line in f if line.strip()]
            return proc.stdout, calls

    old_win11_a = {
        'id': 801, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h1}',
        'created_at': '2020-01-01T00:00:00Z', 'last_accessed_at': '2020-01-02T00:00:00Z',
        'size_in_bytes': 1048576,
    }
    old_win11_b = {
        'id': 802, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h2}',
        'created_at': '2020-01-03T00:00:00Z', 'last_accessed_at': '2020-01-04T00:00:00Z',
        'size_in_bytes': 2097152,
    }
    fresh_win11 = {
        'id': 803, 'ref': 'refs/heads/master', 'key': f'vm-image-win11-26h2-{h3}',
        'created_at': '2099-01-01T00:00:00Z', 'last_accessed_at': '2099-01-01T00:00:00Z',
        'size_in_bytes': 1048576,
    }

    # No eligible cache -> skips workflow-run queries and deletes.
    out, calls = run_eval_case('none-eligible', [fresh_win11])
    assert len(calls) == 1 and 'No Windows 11 evaluation VM image caches eligible' in out, (out, calls)

    # Idle repo -> checks all 5 active statuses and deletes the expiring cache.
    out, calls = run_eval_case('idle-evicts', [old_win11_a])
    run_checks = [c for c in calls if 'build-and-test.yml/runs?status=' in c]
    deletes = [c for c in calls if ' -X DELETE ' in c]
    assert len(run_checks) == 5, f'Expected 5 status checks, got {run_checks}'
    assert deletes == ['api -X DELETE repos/dokan-dev/dokany/actions/caches/801'], deletes
    assert 'Evicted 1 expiring Windows 11 VM image cache(s), freeing ~1 MiB.' in out and '::warning::' not in out

    # Active run (in_progress or pending) -> defers without deleting or warning.
    for active_st in ('in_progress', 'pending'):
        out, calls = run_eval_case(f'active-{active_st}', [old_win11_a], {'MOCK_ACTIVE_STATUS': active_st})
        assert not [c for c in calls if ' -X DELETE ' in c], calls
        assert f'1 {active_st} run(s); deferring' in out and '::warning::' not in out

    # API error or unexpected null count -> fails closed with warning and zero deletes.
    out, calls = run_eval_case('api-error', [old_win11_a], {'MOCK_FAIL_STATUS': 'queued'})
    assert not [c for c in calls if ' -X DELETE ' in c], calls
    assert '::warning::Failed to query Build and Test runs (status=queued)' in out

    out, calls = run_eval_case('null-count', [old_win11_a], {'MOCK_NULL_STATUS': 'waiting'})
    assert not [c for c in calls if ' -X DELETE ' in c], calls
    assert "::warning::Unexpected Build and Test run count 'null' (status=waiting)" in out

    # 404 on delete -> treated as already deleted without warning.
    out, calls = run_eval_case('delete-404', [old_win11_a], {'MOCK_DELETE_404': '1'})
    assert 'Cache 801 was already deleted.' in out and '::warning::' not in out

    # Re-checks before each candidate -> stops before second delete if a run starts.
    out, calls = run_eval_case('race-before-second', [old_win11_a, old_win11_b], {'MOCK_ACTIVE_AFTER_DELETE': '1'})
    deletes = [c for c in calls if ' -X DELETE ' in c]
    assert deletes == ['api -X DELETE repos/dokan-dev/dokany/actions/caches/801'], deletes
    assert '2 in_progress run(s); deferring' in out
    assert 'Evicted 1 expiring Windows 11 VM image cache(s), freeing ~1 MiB.' in out

    print('cleanup-pr-caches.yml behavioral Win11 eval-eviction tests passed.')

    # Behavioral tests for superseded master cache pruning (active VM workflow guard).
    prune_script = extract_step_script('Delete superseded caches on refs/heads/master')
    subprocess.run(['bash', '-n'], input=prune_script, text=True, check=True)

    def run_prune_case(name, caches, extra_env=None):
        return run_eval_case(f'prune-{name}', caches, extra_env=extra_env, script=prune_script)

    def master_cache(cid, key, ts, size=1048576):
        return {
            'id': cid, 'ref': 'refs/heads/master', 'key': key,
            'created_at': ts, 'last_accessed_at': ts, 'size_in_bytes': size,
        }

    # Use now - 24h to verify the extracted bash step wires the 2h non-VM and
    # 48h vm-image-* cutoffs without swapping them.
    ts_24h_ago = (
        datetime.datetime.now(datetime.timezone.utc) - datetime.timedelta(hours=24)
    ).strftime('%Y-%m-%dT%H:%M:%SZ')

    # Family sort order: cygwin < vm-image-server2022 < vm-image-win11-26h2 < wix-nuget.
    non_vm_caches = [
        master_cache(900, 'cygwin-installed-new', '2099-01-01T00:00:00Z'),
        master_cache(901, 'cygwin-installed-old', ts_24h_ago),
        master_cache(910, 'wix-nuget-new', '2099-01-01T00:00:00Z'),
        master_cache(904, 'wix-nuget-old', '2020-01-01T00:00:00Z'),
    ]
    vm_2022_caches = [
        master_cache(920, f'vm-image-server2022-{h2}', '2099-01-01T00:00:00Z'),
        master_cache(921, f'vm-image-server2022-{h3}', ts_24h_ago, size=2097152),
        master_cache(902, f'vm-image-server2022-{h1}', '2020-01-01T00:00:00Z', size=2097152),
    ]
    vm_win11_caches = [
        master_cache(930, f'vm-image-win11-26h2-{h2}', '2099-01-01T00:00:00Z'),
        master_cache(903, f'vm-image-win11-26h2-{h1}', '2020-01-01T00:00:00Z', size=4194304),
    ]
    del_prefix = 'api -X DELETE repos/dokan-dev/dokany/actions/caches/'

    # Non-VM-only candidates skip workflow-run queries completely.
    out, calls = run_prune_case('non-vm-only', non_vm_caches)
    assert not [c for c in calls if '/runs?status=' in c], calls
    assert [c for c in calls if ' -X DELETE ' in c] == [f'{del_prefix}901', f'{del_prefix}904'], calls
    assert 'Pruned 2 superseded master cache(s), freeing ~2 MiB.' in out and '::warning::' not in out

    # Idle repo checks both workflows (5 statuses each = 10 checks) and deletes VM + non-VM.
    out, calls = run_prune_case('idle-single-vm', non_vm_caches + vm_2022_caches)
    bt_checks = [c for c in calls if 'build-and-test.yml/runs?status=' in c]
    bench_checks = [c for c in calls if 'benchmark.yml/runs?status=' in c]
    assert len(bt_checks) == 5 and len(bench_checks) == 5, (bt_checks, bench_checks)
    assert [c for c in calls if ' -X DELETE ' in c] == [
        f'{del_prefix}901', f'{del_prefix}902', f'{del_prefix}904',
    ], calls
    assert '921' not in out, f'24h-old superseded vm-image 921 must be kept: {out}'
    assert 'Pruned 3 superseded master cache(s), freeing ~4 MiB.' in out and '::warning::' not in out

    # Active build-and-test.yml or benchmark.yml defers all vm-image-* without
    # re-polling for the second VM image, while still deleting non-VM caches before and after.
    all_prune_caches = non_vm_caches + vm_2022_caches + vm_win11_caches
    for wf, st, expected_checks in (
        ('build-and-test.yml', 'requested', 1),
        ('benchmark.yml', 'queued', 9),
    ):
        out, calls = run_prune_case(
            f'active-{wf}',
            all_prune_caches,
            {'MOCK_ACTIVE_WF': wf, 'MOCK_ACTIVE_STATUS': st},
        )
        run_checks = [c for c in calls if '/runs?status=' in c]
        assert len(run_checks) == expected_checks, (wf, run_checks)
        assert [c for c in calls if ' -X DELETE ' in c] == [
            f'{del_prefix}901', f'{del_prefix}904',
        ], calls
        assert f'{wf} has 1 {st} run(s); deferring superseded VM image pruning.' in out
        assert 'Deferring superseded VM image cache 902:' in out
        assert 'Deferring superseded VM image cache 903:' in out
        assert '::warning::' not in out

    # API error or null count on either workflow fails closed with ::warning::
    # for vm-image-* while still pruning non-VM caches.
    out, calls = run_prune_case(
        'api-error-benchmark',
        all_prune_caches,
        {'MOCK_FAIL_WF': 'benchmark.yml', 'MOCK_FAIL_STATUS': 'pending'},
    )
    assert [c for c in calls if ' -X DELETE ' in c] == [f'{del_prefix}901', f'{del_prefix}904'], calls
    assert '::warning::Failed to query benchmark.yml runs (status=pending)' in out
    assert len([c for c in calls if '/runs?status=' in c]) == 7, calls

    out, calls = run_prune_case(
        'null-count-bt',
        all_prune_caches,
        {'MOCK_NULL_WF': 'build-and-test.yml', 'MOCK_NULL_STATUS': 'waiting'},
    )
    assert [c for c in calls if ' -X DELETE ' in c] == [f'{del_prefix}901', f'{del_prefix}904'], calls
    assert "::warning::Unexpected build-and-test.yml run count 'null' (status=waiting)" in out
    assert len([c for c in calls if '/runs?status=' in c]) == 3, calls

    # A run starting after the first vm-image-* delete stops the second VM delete
    # without skipping a trailing non-VM cache.
    out, calls = run_prune_case(
        'race-before-second-vm',
        all_prune_caches,
        {'MOCK_ACTIVE_AFTER_DELETE_ID': '902'},
    )
    assert [c for c in calls if ' -X DELETE ' in c] == [
        f'{del_prefix}901', f'{del_prefix}902', f'{del_prefix}904',
    ], calls
    assert '921' not in out, f'24h-old superseded vm-image 921 must be kept: {out}'
    assert 'build-and-test.yml has 2 in_progress run(s); deferring' in out
    assert 'Deferring superseded VM image cache 903:' in out
    assert 'Pruned 3 superseded master cache(s), freeing ~4 MiB.' in out

    print('cleanup-pr-caches.yml behavioral master-prune guard tests passed.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
