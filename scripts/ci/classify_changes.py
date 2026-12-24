#!/usr/bin/env python3
"""Shared CI changed-path classifier for GitHub Actions workflows.

Centralizes path filtering across build-and-test.yml (--mode code),
codeql-driver.yml (--mode driver), codeql.yml (--mode codeql-*),
sonarcloud.yml (--mode sonar), and fstest-ntfs.yml (--mode fstest /
fstest-build) so documentation, test-tool, and workflow lists stay in sync in
one place.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
import os
import re
import subprocess
import sys

# Shared non-code files that never affect Windows builds, VM tests, or
# SonarCloud analysis.
# Note: CHANGELOG.md is NOT listed here because scripts/set_assembly_version.ps1
# parses it during build-and-test.yml (SonarCloud ignores it separately below).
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
    '.github/workflows/fstest-ntfs.yml',
    '.github/workflows/codeql.yml',
    '.github/workflows/codeql-driver.yml',
    '.github/workflows/benchmark.yml',
})

# Additional exact paths ignored only by build-and-test.yml (--mode code).
CODE_EXTRA_IGNORED: frozenset[str] = frozenset({
    '.github/workflows/sonarcloud.yml',
})

# Additional exact paths ignored only by sonarcloud.yml (--mode sonar).
SONAR_EXTRA_IGNORED: frozenset[str] = frozenset({
    'CHANGELOG.md',
    '.github/workflows/build-and-test.yml',
    '.github/workflows/cleanup-pr-caches.yml',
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


def _is_code_ignored(path: str) -> bool:
  p = _normalize(path)
  # tests/driver_test/KNOWN_ISSUES.md is validated in validate-ci by
  # tests/driver_test/scripts/check_known_issues.py (SonarCloud ignores it).
  if p == 'tests/driver_test/KNOWN_ISSUES.md':
    return False
  return _is_shared_non_code(p) or p in CODE_EXTRA_IGNORED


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
    'code': lambda p: not _is_code_ignored(p),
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
    out = subprocess.check_output(
        ['git', '-c', 'core.quotePath=false', 'diff', '--name-only', base_ref, 'HEAD'],
        text=True,
        stderr=subprocess.DEVNULL,
    )
  except (subprocess.CalledProcessError, OSError):
    return []
  return [line.strip() for line in out.splitlines() if line.strip()]


def collect_changed_files(event_name: str, before_sha: str) -> list[str]:
  """Collects changed paths from git for pull_request or push events."""
  if event_name == 'pull_request':
    if not _git_succeeds(['rev-parse', '--verify', 'HEAD^1']):
      return []
    return _git_diff_names('HEAD^1')

  if event_name == 'push':
    sha = before_sha.strip()
    if (
        not sha
        or _ZERO_SHA_RE.match(sha)
        or not _git_succeeds(['cat-file', '-e', f'{sha}^{{commit}}'])
    ):
      return []
    return _git_diff_names(sha)

  return []


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument(
      '--mode',
      required=True,
      choices=tuple(_MODE_PREDICATES),
      help='Workflow classification mode.',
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
