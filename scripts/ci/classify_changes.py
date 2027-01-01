#!/usr/bin/env python3
"""Shared CI changed-path classifier for GitHub Actions workflows.

Centralizes path filtering across build-and-test.yml (--mode validate / code /
bench), codeql-driver.yml (--mode driver), codeql.yml (--mode codeql-*),
sonarcloud.yml (--mode sonar), and fstest-ntfs.yml (--mode fstest /
fstest-build) so documentation, test-tool, and workflow lists stay in sync in
one place. Also resolves the push diff base (--resolve-push-base, which needs
gh and a GH_TOKEN with actions: read) and unions per-commit first-parent
touched paths on push events so dropped or failed runs cannot skip a change.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
import json
import os
import re
import subprocess
import sys
import urllib.parse

# Shared non-code files that never affect validate-ci, Windows builds, VM
# tests, or SonarCloud analysis.
# Note: CHANGELOG.md is in VALIDATE_ONLY_FILES (not here) because validate-ci
# checks scripts/set_assembly_version.ps1 against the unmodified file, while
# build_and_package.ps1 stamps the CI version from dokan_wix/version.xml and
# does not package CHANGELOG.md (SonarCloud ignores it separately below).
SHARED_NON_CODE_FILES: frozenset[str] = frozenset({
    'AGENTS.md',
    'CONTRIBUTING.md',
    'RELEASING.md',
    'SECURITY.md',
    '.clang-format',
    '.clang-tidy',
    '.github/PULL_REQUEST_TEMPLATE.md',
    '.github/dependabot.yml',
    '.github/workflows/docs.yml',
    '.github/workflows/clang-format.yml',
})

# Exact paths validated by validate-ci (Linux) in build-and-test.yml that do
# not affect Windows Dokan builds or VM tests (--mode code returns false).
VALIDATE_ONLY_FILES: frozenset[str] = frozenset({
    'CHANGELOG.md',
    '.github/workflows/benchmark.yml',
    '.github/workflows/cleanup-pr-caches.yml',
    '.github/workflows/codeql.yml',
    '.github/workflows/codeql-driver.yml',
    '.github/workflows/fstest-ntfs.yml',
    '.github/workflows/sonarcloud.yml',
    'scripts/build_bench.ps1',
    'scripts/run_bench.ps1',
    'scripts/sonar-build.ps1',
    'scripts/ci/build_bench_payload.ps1',
    'scripts/ci/filter_codeql_sarif.py',
    'scripts/ci/lint_ifstest_baselines.py',
    'scripts/ci/vm/run_guest_bench.ps1',
    'scripts/ci/vm/run_vm_bench.sh',
    'scripts/ci/vm/write_bench_config.py',
    'tests/driver_test/KNOWN_ISSUES.md',
})

# Path prefixes that do not affect Windows Dokan builds or VM tests; checked by
# validate-ci, build-bench (tests/bench/ build sources), or fstest-ntfs.yml
# (tests/fstest/scripts/). Shared non-code Markdown files under these prefixes
# remain ignored by --mode validate as well.
VALIDATE_ONLY_PREFIXES: tuple[str, ...] = (
    'scripts/ci/test_',
    'sys/tools/',
    'tests/bench/',
    'tests/driver_test/scripts/',
    'tests/fstest/scripts/',
)

# Exact non-tests/bench/ files whose changes affect compiling dokan_bench.exe
# and running bench_self_test.exe (--mode bench).
BENCH_EXACT_INPUTS: frozenset[str] = frozenset({
    'scripts/build_bench.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/ci/classify_changes.py',
    'tests/fstest/CMakeLists.txt',
    'tests/fstest/deps.json',
    '.github/workflows/build-and-test.yml',
})

# Additional exact paths ignored by sonarcloud.yml (--mode sonar) that still
# run validate-ci or build-and-test.yml (kept disjoint from
# SHARED_NON_CODE_FILES).
SONAR_EXTRA_IGNORED: frozenset[str] = frozenset({
    'CHANGELOG.md',
    '.github/workflows/benchmark.yml',
    '.github/workflows/build-and-test.yml',
    '.github/workflows/cleanup-pr-caches.yml',
    '.github/workflows/codeql.yml',
    '.github/workflows/codeql-driver.yml',
    '.github/workflows/fstest-ntfs.yml',
})

# Exact non-sys/ files whose changes affect the dokan3.sys WHCP CodeQL build.
DRIVER_EXACT_INPUTS: frozenset[str] = frozenset({
    'Dokan.props',
    'dokan.sln',
    'scripts/build_helper.ps1',
    '.github/workflows/codeql-driver.yml',
    '.github/actions/restore-wdk-nuget/action.yml',
})

# Exact non-tests/fstest/ files whose changes affect the fstest-ntfs.yml
# Windows builds (--mode fstest-build) and documentation check (--mode fstest).
FSTEST_EXACT_INPUTS: frozenset[str] = frozenset({
    'scripts/build_fstest.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/fstest_common.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/fstest-ntfs.yml',
})

# Source directories built by dokan.sln for CodeQL C/C++ analysis.
CODEQL_CPP_PREFIXES: tuple[str, ...] = (
    'sys/',
    'dokan/',
    'dokan_control/',
    'dokan_np/',
    'dokan_fuse/',
    'samples/dokan_mirror/',
    'samples/dokan_memfs/',
)

# Exact files outside CODEQL_CPP_PREFIXES that affect the dokan.sln CodeQL run.
CODEQL_CPP_EXACT_INPUTS: frozenset[str] = frozenset({
    'Dokan.props',
    'dokan.sln',
    'scripts/build_helper.ps1',
    'scripts/ci/classify_changes.py',
    'scripts/ci/filter_codeql_sarif.py',
    '.github/actions/restore-wdk-nuget/action.yml',
    '.github/workflows/codeql.yml',
})

# Exact non-dokan_wix/WiXCA/ files that affect the WiXCA CodeQL run.
CODEQL_WIXCA_EXACT_INPUTS: frozenset[str] = frozenset({
    'scripts/build_helper.ps1',
    'scripts/ci/classify_changes.py',
    'scripts/ci/filter_codeql_sarif.py',
    '.github/actions/restore-wixca-nuget/action.yml',
    '.github/workflows/codeql.yml',
})

# Exact non-tests/fstest/ files that affect the tests/fstest CodeQL run.
CODEQL_FSTEST_EXACT_INPUTS: frozenset[str] = frozenset({
    'scripts/build_fstest.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/codeql.yml',
})

# Exact files outside tests/driver_test/ that affect the tests/driver_test
# CodeQL run (public headers, shared dokan/fstest sources, build scripts).
CODEQL_DRIVER_TEST_EXACT_INPUTS: frozenset[str] = frozenset({
    'dokan/cleanup.c',
    'dokan/create.c',
    'dokan/dokan.h',
    'dokan/dokanc.h',
    'dokan/dokani.h',
    'dokan/dokan_dir_list.h',
    'dokan/dokan_event_result.c',
    'dokan/dokan_filename.h',
    'dokan/dokan_filename.c',
    'dokan/dokan_open_table.h',
    'dokan/dokan_open_table.c',
    'dokan/dokan_pool.h',
    'dokan/dokan_vector.h',
    'dokan/fileinfo.h',
    'dokan/list.h',
    'dokan/lock.c',
    'dokan/security.c',
    'dokan/setfile.c',
    'dokan/volume.c',
    'dokan/write.c',
    'samples/dokan_memfs/filenode.cpp',
    'samples/dokan_memfs/filenode.h',
    'samples/dokan_memfs/filenodes.cpp',
    'samples/dokan_memfs/filenodes.h',
    'samples/dokan_memfs/filenodes_create.cpp',
    'samples/dokan_memfs/filenodes_move.cpp',
    'samples/dokan_memfs/memfs.cpp',
    'samples/dokan_memfs/memfs.h',
    'samples/dokan_memfs/memfs_helper.cpp',
    'samples/dokan_memfs/memfs_helper.h',
    'samples/dokan_memfs/memfs_operations.cpp',
    'samples/dokan_memfs/memfs_operations.h',
    'samples/dokan_memfs/memfs_security.cpp',
    'samples/dokan_memfs/memfs_security.h',
    'samples/dokan_mirror/mirror.h',
    'samples/dokan_mirror/mirror_io.c',
    'samples/dokan_mirror/mirror_io.h',
    'samples/dokan_mirror/mirror_nt.h',
    'samples/dokan_mirror/mirror_operations.c',
    'samples/dokan_mirror/mirror_operations.h',
    'samples/dokan_mirror/mirror_path.c',
    'samples/dokan_mirror/mirror_path.h',
    'samples/dokan_mirror/mirror_security.c',
    'samples/dokan_mirror/mirror_security.h',
    'sys/public.h',
    'sys/core/core_types.h',
    'sys/core/create_rules.h',
    'sys/core/create_rules.c',
    'sys/core/irp_math.h',
    'sys/core/irp_math.c',
    'sys/core/path_rules.h',
    'sys/core/path_rules.c',
    'sys/core/wire_validate.h',
    'sys/core/wire_validate.c',
    'tests/fstest/CMakeLists.txt',
    'tests/fstest/deps.json',
    'tests/fstest/suite/src/test_config.cpp',
    'tests/fstest/suite/src/test_fixture.cpp',
    'tests/fstest/suite/src/test_metadata.cpp',
    'scripts/build_driver_test.ps1',
    'scripts/build_helper.ps1',
    'scripts/cmake_test_helper.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/codeql.yml',
})

# Shared tests/fstest/ subtrees compiled into dokan_driver_test via
# add_subdirectory(... EXCLUDE_FROM_ALL).
CODEQL_DRIVER_TEST_SHARED_PREFIXES: tuple[str, ...] = (
    'tests/fstest/core/',
    'tests/fstest/cli/',
    'tests/fstest/suite/include/',
)

_ZERO_SHA_RE = re.compile(r'^0+$')
_FULL_SHA_RE = re.compile(r'^[0-9a-fA-F]{40}(?:[0-9a-fA-F]{24})?$')
_WORKFLOW_FILE_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._-]*\.ya?ml$')
_REPO_RE = re.compile(r'^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$')


def _normalize(path: str) -> str:
  return path.strip().replace('\\', '/')


def _is_shared_non_code(path: str) -> bool:
  p = _normalize(path)
  if not p:
    return True
  lower = p.lower()
  if lower.startswith('license') and lower.endswith('.txt') and '/' not in lower:
    return True
  if p == 'README.md' or p.endswith('/README.md'):
    return True
  if p.startswith('documentations/') or p.startswith('.github/ISSUE_TEMPLATE/'):
    return True
  if (
      p.startswith('tests/fstest/')
      or p.startswith('tests/ifstest/')
      or p.startswith('tests/driver_test/')
      or p.startswith('tests/sys_core/')
      or p.startswith('tests/bench/')
  ) and lower.endswith('.md'):
    return True
  return p in SHARED_NON_CODE_FILES


def _is_validate_ignored(path: str) -> bool:
  """Returns True when `path` does not need build-and-test.yml validate-ci."""
  p = _normalize(path)
  # Check VALIDATE_ONLY_FILES first so tests/driver_test/KNOWN_ISSUES.md is
  # still validated despite the tests/driver_test/*.md rule in
  # _is_shared_non_code.
  if p in VALIDATE_ONLY_FILES:
    return False
  return _is_shared_non_code(p)


def _is_code_ignored(path: str) -> bool:
  """Returns True when `path` does not need Windows Dokan builds or VM tests."""
  p = _normalize(path)
  return (
      _is_shared_non_code(p)
      or p in VALIDATE_ONLY_FILES
      or p.startswith(VALIDATE_ONLY_PREFIXES)
  )


def _is_bench_input(path: str) -> bool:
  """Changes that require building dokan_bench.exe and running bench_self_test."""
  p = _normalize(path)
  if p in BENCH_EXACT_INPUTS:
    return True
  if p == 'tests/bench/v2_baseline.json':
    return False
  if _is_suite_build_source(p, 'tests/bench/'):
    return True
  return p.startswith('tests/fstest/core/') and not p.lower().endswith('.md')


def _is_sonar_ignored(path: str) -> bool:
  p = _normalize(path)
  if _is_shared_non_code(p):
    return True
  if (
      p.startswith('tests/fstest/')
      or p.startswith('tests/ifstest/')
      or p.startswith('tests/driver_test/')
      or p.startswith('tests/sys_core/')
      or p.startswith('tests/bench/')
      or p.startswith('sys/tools/')
      or p.startswith('scripts/ci/')
      or p.startswith('.github/actions/setup-qemu-kvm/')
      or p.startswith('.github/actions/prepare-vm-image/')
      or p.startswith('.github/actions/run-vm-test/')
  ):
    return True
  return p in SONAR_EXTRA_IGNORED


def _is_driver_input(path: str) -> bool:
  p = _normalize(path)
  if p in DRIVER_EXACT_INPUTS:
    return True
  if _is_shared_non_code(p) or p.startswith('sys/tools/'):
    return False
  return p.startswith('sys/')


def _is_fstest_input(path: str) -> bool:
  """Any change validated by fstest-ntfs.yml (docs, baselines, or build)."""
  p = _normalize(path)
  return p.startswith('tests/fstest/') or p in FSTEST_EXACT_INPUTS


def _is_suite_build_source(path: str, suite_prefix: str) -> bool:
  """Returns True when a normalized path under `suite_prefix` affects compiling.

  Markdown docs, baseline manifests, and Linux-only suite scripts under
  `<suite_prefix>scripts/` do not require rebuilding Windows C++ binaries.
  """
  return path.startswith(suite_prefix) and not (
      path.lower().endswith('.md')
      or path.startswith(f'{suite_prefix}baselines/')
      or path.startswith(f'{suite_prefix}scripts/')
  )


def _is_fstest_build_input(path: str) -> bool:
  """Changes that require rebuilding dokan_fstest on Windows.

  Markdown docs, baseline manifests, and the Linux-only documentation checker
  (tests/fstest/scripts/) only need the Linux documentation check (baselines
  are also validated against the compiled suite in build-and-test.yml).
  """
  p = _normalize(path)
  return p in FSTEST_EXACT_INPUTS or _is_suite_build_source(p, 'tests/fstest/')


def _is_codeql_cpp_input(path: str) -> bool:
  """Changes that affect the dokan.sln C/C++ CodeQL scan."""
  p = _normalize(path)
  if p in CODEQL_CPP_EXACT_INPUTS:
    return True
  if _is_shared_non_code(p) or p.startswith('sys/tools/'):
    return False
  return p.startswith(CODEQL_CPP_PREFIXES)


def _is_codeql_wixca_input(path: str) -> bool:
  """Changes that affect the dokan_wix/WiXCA C/C++ CodeQL scan."""
  p = _normalize(path)
  if p in CODEQL_WIXCA_EXACT_INPUTS:
    return True
  return p.startswith('dokan_wix/WiXCA/') and not p.lower().endswith('.md')


def _is_codeql_fstest_input(path: str) -> bool:
  """Changes that affect the tests/fstest C/C++ CodeQL scan."""
  p = _normalize(path)
  return p in CODEQL_FSTEST_EXACT_INPUTS or _is_suite_build_source(
      p, 'tests/fstest/'
  )


def _is_codeql_driver_test_input(path: str) -> bool:
  """Changes that affect the tests/driver_test C/C++ CodeQL scan."""
  p = _normalize(path)
  if p in CODEQL_DRIVER_TEST_EXACT_INPUTS:
    return True
  if _is_suite_build_source(p, 'tests/driver_test/'):
    return True
  return (
      p.startswith(CODEQL_DRIVER_TEST_SHARED_PREFIXES)
      and not p.lower().endswith('.md')
  )


def _is_codeql_python_input(path: str) -> bool:
  """Changes that affect the Python CodeQL scan."""
  p = _normalize(path)
  return p.lower().endswith('.py') or p == '.github/workflows/codeql.yml'


def _is_codeql_actions_input(path: str) -> bool:
  """Changes that affect the GitHub Actions CodeQL scan."""
  p = _normalize(path)
  lower = p.lower()
  if p.startswith('.github/workflows/') and (
      lower.endswith('.yml') or lower.endswith('.yaml')
  ):
    return True
  return p.startswith('.github/actions/') or p == 'scripts/ci/classify_changes.py'


_MODE_PREDICATES: dict[str, Callable[[str], bool]] = {
    'validate': lambda p: not _is_validate_ignored(p),
    'code': lambda p: not _is_code_ignored(p),
    'bench': _is_bench_input,
    'driver': _is_driver_input,
    'sonar': lambda p: not _is_sonar_ignored(p),
    'fstest': _is_fstest_input,
    'fstest-build': _is_fstest_build_input,
    'codeql-cpp': _is_codeql_cpp_input,
    'codeql-wixca': _is_codeql_wixca_input,
    'codeql-fstest': _is_codeql_fstest_input,
    'codeql-driver-test': _is_codeql_driver_test_input,
    'codeql-python': _is_codeql_python_input,
    'codeql-actions': _is_codeql_actions_input,
}


def classify_paths(mode: str, paths: list[str]) -> bool:
  """Returns True when the workflow for `mode` should run for `paths`.

  Fails open (returns True) when `paths` is empty so unavailable git diffs
  never silently skip required builds or scans.
  """
  predicate = _MODE_PREDICATES.get(mode)
  if predicate is None:
    raise ValueError(f'Unknown classification mode: {mode!r}')
  cleaned = [_normalize(p) for p in paths if _normalize(p)]
  if not cleaned:
    return True
  return any(predicate(p) for p in cleaned)


def _git_succeeds(args: list[str]) -> bool:
  try:
    res = subprocess.run(
        ['git', *args],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return res.returncode == 0
  except OSError:
    return False


def _git_diff_names(base_ref: str) -> list[str]:
  try:
    raw = subprocess.check_output(
        [
            'git', '-c', 'core.quotePath=false', 'diff',
            '--no-renames', '--name-only', base_ref, 'HEAD',
        ],
        stderr=subprocess.DEVNULL,
    )
    out = raw.decode('utf-8')
  except (subprocess.CalledProcessError, OSError, UnicodeDecodeError):
    return []
  return [line.strip() for line in out.splitlines() if line.strip()]


def _git_rev_parse_commit(ref: str) -> str:
  try:
    raw = subprocess.check_output(
        ['git', 'rev-parse', '--verify', '--quiet', f'{ref}^{{commit}}'],
        stderr=subprocess.DEVNULL,
    )
    return raw.decode('utf-8').strip().lower()
  except (subprocess.CalledProcessError, OSError, UnicodeDecodeError):
    return ''


def _git_first_parent_ancestors(ref: str) -> list[str]:
  try:
    raw = subprocess.check_output(
        ['git', 'rev-list', '--first-parent', ref],
        stderr=subprocess.DEVNULL,
    )
    out = raw.decode('utf-8')
  except (subprocess.CalledProcessError, OSError, UnicodeDecodeError):
    return []
  return [line.strip().lower() for line in out.splitlines() if line.strip()]


def _git_push_changed_names(base_sha: str) -> list[str]:
  """Returns the union of paths touched across first-parent base_sha..HEAD.

  Combines the endpoint diff with per-commit first-parent diffs (including
  merges against their first parent, with rename detection disabled) so a
  failed or cancelled push followed by a partial revert cannot cancel out a
  watched path and leave stale SARIF alerts or build artifacts on the branch.
  Returns [] to fail open when base_sha is not on HEAD's fetched first-parent
  history or any git command fails.
  """
  resolved = _git_rev_parse_commit(base_sha)
  if not resolved or resolved not in _git_first_parent_ancestors('HEAD'):
    return []
  try:
    endpoint_raw = subprocess.check_output(
        [
            'git', '-c', 'core.quotePath=false', 'diff',
            '--no-renames', '--name-only', resolved, 'HEAD',
        ],
        stderr=subprocess.DEVNULL,
    )
    history_raw = subprocess.check_output(
        [
            'git', '-c', 'core.quotePath=false', 'log',
            '--first-parent', '--diff-merges=first-parent',
            '--no-renames', '--name-only', '--format=',
            f'{resolved}..HEAD',
        ],
        stderr=subprocess.DEVNULL,
    )
    endpoint_out = endpoint_raw.decode('utf-8')
    history_out = history_raw.decode('utf-8')
  except (subprocess.CalledProcessError, OSError, UnicodeDecodeError):
    return []
  seen: dict[str, None] = {}
  for line in (*endpoint_out.splitlines(), *history_out.splitlines()):
    item = line.strip()
    if item:
      seen[item] = None
  return list(seen)


def resolve_push_base(
    workflow_file: str,
    before_sha: str,
    repo: str,
    branch: str,
    self_run_id: str = '',
) -> str:
  """Returns the closest successful push-run SHA at or before `before_sha`.

  GitHub Actions keeps only one running and one pending run per concurrency
  group, so rapid pushes can drop an intermediate run. Diffing from the last
  successful push run on the branch's first-parent history covers every commit
  since that run. Returns '' to fail open when no valid ancestor can be
  verified.
  """
  wf = workflow_file.strip()
  if not _WORKFLOW_FILE_RE.match(wf):
    raise ValueError(f'Invalid workflow filename: {workflow_file!r}')

  sha = before_sha.strip().lower()
  if (
      not sha
      or _ZERO_SHA_RE.match(sha)
      or not _FULL_SHA_RE.match(sha)
      or not _git_succeeds(['cat-file', '-e', f'{sha}^{{commit}}'])
      or not _git_succeeds(['merge-base', '--is-ancestor', sha, 'HEAD'])
  ):
    print(
        f'WARNING: before_sha {before_sha!r} is missing or not an ancestor of '
        'HEAD; failing open.',
        file=sys.stderr,
    )
    return ''

  repo_clean = repo.strip()
  branch_clean = branch.strip()
  if (
      not _REPO_RE.match(repo_clean)
      or any(part in ('.', '..') for part in repo_clean.split('/'))
      or not branch_clean
  ):
    print(
        f'WARNING: invalid repo {repo!r} or branch {branch!r}; failing open.',
        file=sys.stderr,
    )
    return ''

  head_ancestors = _git_first_parent_ancestors('HEAD')
  if sha not in head_ancestors:
    print(
        f'WARNING: before_sha {before_sha!r} is not on HEAD first-parent '
        'history; failing open.',
        file=sys.stderr,
    )
    return ''
  ancestors = head_ancestors[head_ancestors.index(sha):]
  rank = {commit: idx for idx, commit in enumerate(ancestors)}

  query = urllib.parse.urlencode({
      'branch': branch_clean,
      'event': 'push',
      'status': 'success',
      'per_page': '50',
  })
  endpoint = f'repos/{repo_clean}/actions/workflows/{wf}/runs?{query}'
  try:
    res = subprocess.run(
        ['gh', 'api', endpoint],
        capture_output=True,
        timeout=30,
        check=False,
    )
  except (subprocess.SubprocessError, OSError) as exc:
    print(
        f'WARNING: failed to query {wf} push runs ({exc}); failing open.',
        file=sys.stderr,
    )
    return ''
  if res.returncode != 0:
    err_text = (res.stderr or res.stdout).decode('utf-8', errors='replace')
    detail = err_text.strip().splitlines()
    summary = detail[0] if detail else f'exit {res.returncode}'
    print(
        f'WARNING: gh api failed for {wf} ({summary}); failing open.',
        file=sys.stderr,
    )
    return ''

  try:
    payload = json.loads(res.stdout.decode('utf-8'))
  except (UnicodeDecodeError, json.JSONDecodeError) as exc:
    print(
        f'WARNING: invalid UTF-8/JSON from gh api for {wf} ({exc}); '
        'failing open.',
        file=sys.stderr,
    )
    return ''
  runs = payload.get('workflow_runs') if isinstance(payload, dict) else None
  if not isinstance(runs, list):
    print(
        f'WARNING: missing workflow_runs list for {wf}; failing open.',
        file=sys.stderr,
    )
    return ''

  self_id = self_run_id.strip()
  repo_lower = repo_clean.lower()
  best_rank: int | None = None
  best_sha = ''
  for run in runs:
    if not isinstance(run, dict):
      continue
    if self_id and str(run.get('id', '')) == self_id:
      continue
    if (
        run.get('event') != 'push'
        or run.get('status') != 'completed'
        or run.get('conclusion') != 'success'
        or run.get('head_branch') != branch_clean
    ):
      continue
    head_repo = run.get('head_repository')
    if isinstance(head_repo, dict):
      full_name = head_repo.get('full_name')
      if isinstance(full_name, str) and full_name and (
          full_name.lower() != repo_lower
      ):
        continue
    cand = run.get('head_sha')
    if not isinstance(cand, str) or not _FULL_SHA_RE.match(cand):
      continue
    cand_lower = cand.lower()
    cand_rank = rank.get(cand_lower)
    if cand_rank is not None and (best_rank is None or cand_rank < best_rank):
      best_rank = cand_rank
      best_sha = cand_lower
      if best_rank == 0:
        break

  if not best_sha:
    print(
        f'WARNING: no prior successful {wf} push run found among '
        f'{len(ancestors)} fetched first-parent ancestor(s) of {sha}; '
        'failing open.',
        file=sys.stderr,
    )
    return ''

  if best_sha == sha:
    print(f'Push diff base for {wf}: {best_sha} (matches event.before).',
          file=sys.stderr)
  else:
    print(
        f'Push diff base for {wf}: {best_sha} '
        f'({best_rank} commit(s) before event.before {sha}).',
        file=sys.stderr,
    )
  return best_sha


def collect_changed_files(event_name: str, before_sha: str) -> list[str]:
  """Collects changed paths from git for pull_request or push events."""
  if event_name == 'pull_request':
    if not _git_succeeds(['rev-parse', '--verify', 'HEAD^1']):
      return []
    return _git_diff_names('HEAD^1')

  if event_name == 'push':
    sha = before_sha.strip()
    if not sha or _ZERO_SHA_RE.match(sha):
      return []
    return _git_push_changed_names(sha)

  return []


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  action = parser.add_mutually_exclusive_group(required=True)
  action.add_argument(
      '--mode',
      choices=tuple(_MODE_PREDICATES),
      help='Workflow classification mode.',
  )
  action.add_argument(
      '--resolve-push-base',
      metavar='WORKFLOW_FILE',
      help=(
          'Print the closest successful push-run SHA at or before '
          '--before-sha for WORKFLOW_FILE (empty line to fail open).'
      ),
  )
  parser.add_argument(
      '--event',
      default=os.environ.get('GITHUB_EVENT_NAME', ''),
      help='GitHub Actions event name (e.g. pull_request, push).',
  )
  parser.add_argument(
      '--before-sha',
      default=os.environ.get('BEFORE_SHA', ''),
      help='Base commit SHA for push events (github.event.before).',
  )
  parser.add_argument(
      '--repo',
      default=os.environ.get('GITHUB_REPOSITORY', ''),
      help='Repository owner/name for --resolve-push-base.',
  )
  parser.add_argument(
      '--branch',
      default=os.environ.get('GITHUB_REF_NAME', ''),
      help='Branch name for --resolve-push-base.',
  )
  parser.add_argument(
      '--self-run-id',
      default=os.environ.get('GITHUB_RUN_ID', ''),
      help='Current workflow run ID to exclude in --resolve-push-base.',
  )
  parser.add_argument(
      '--from-stdin',
      action='store_true',
      help='Read newline-separated changed paths from stdin instead of git.',
  )
  parser.add_argument(
      '--github-output',
      default='',
      help='If set, append <KEY>=true|false to $GITHUB_OUTPUT.',
  )
  args = parser.parse_args(argv)

  if args.resolve_push_base is not None:
    try:
      base = resolve_push_base(
          workflow_file=args.resolve_push_base,
          before_sha=args.before_sha,
          repo=args.repo,
          branch=args.branch,
          self_run_id=args.self_run_id,
      )
    except ValueError as exc:
      parser.error(str(exc))
    print(base)
    return 0

  if args.from_stdin:
    files = [line.strip() for line in sys.stdin.read().splitlines() if line.strip()]
    should_run = classify_paths(args.mode, files)
  elif args.event not in ('pull_request', 'push'):
    files = []
    should_run = True
  else:
    files = collect_changed_files(args.event, args.before_sha)
    should_run = classify_paths(args.mode, files)

  result_str = 'true' if should_run else 'false'
  if args.github_output:
    gh_out = os.environ.get('GITHUB_OUTPUT', '')
    if not gh_out:
      raise RuntimeError('GITHUB_OUTPUT environment variable is not set')
    with open(gh_out, 'a', encoding='utf-8') as f:
      f.write(f'{args.github_output}={result_str}\n')
    print(f'Detected {args.mode} changes: {result_str}')
    if files:
      print('Changed files:')
      for path in files:
        print(path)
  else:
    print(result_str)
  return 0


if __name__ == '__main__':
  raise SystemExit(main())
