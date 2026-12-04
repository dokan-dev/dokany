#!/usr/bin/env python3
"""Shared CI changed-path classifier for GitHub Actions workflows.

Centralizes path filtering across build-and-test.yml (--mode code),
codeql-driver.yml (--mode driver), sonarcloud.yml (--mode sonar), and
fstest-ntfs.yml (--mode fstest / fstest-build) so documentation, test-tool,
and workflow lists stay in sync in one place.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys

# Shared non-code files that never affect Windows builds, VM tests, or
# SonarCloud analysis.
# Note: CHANGELOG.md is NOT listed here because scripts/set_assembly_version.ps1
# parses it during build-and-test.yml (SonarCloud ignores it separately below).
SHARED_NON_CODE_FILES: frozenset[str] = frozenset({
    'CONTRIBUTING.md',
    'SECURITY.md',
    '.clang-format',
    '.clang-tidy',
    '.github/PULL_REQUEST_TEMPLATE.md',
    '.github/dependabot.yml',
    '.github/workflows/docs.yml',
    '.github/workflows/clang-format.yml',
    '.github/workflows/fstest-ntfs.yml',
    '.github/workflows/codeql-driver.yml',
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
    'scripts/fstest_common.ps1',
    'scripts/ci/classify_changes.py',
    '.github/workflows/fstest-ntfs.yml',
})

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
      p.startswith('tests/fstest/') or p.startswith('tests/ifstest/')
  ) and lower.endswith('.md'):
    return True
  return p in SHARED_NON_CODE_FILES


def _is_code_ignored(path: str) -> bool:
  p = _normalize(path)
  return _is_shared_non_code(p) or p in CODE_EXTRA_IGNORED


def _is_sonar_ignored(path: str) -> bool:
  p = _normalize(path)
  if _is_shared_non_code(p):
    return True
  if (
      p.startswith('tests/fstest/')
      or p.startswith('tests/ifstest/')
      or p.startswith('scripts/ci/')
      or p.startswith('.github/actions/setup-qemu-kvm/')
  ):
    return True
  return p in SONAR_EXTRA_IGNORED


def _is_driver_input(path: str) -> bool:
  p = _normalize(path)
  return p.startswith('sys/') or p in DRIVER_EXACT_INPUTS


def _is_fstest_input(path: str) -> bool:
  """Any change validated by fstest-ntfs.yml (docs, baselines, or build)."""
  p = _normalize(path)
  return p.startswith('tests/fstest/') or p in FSTEST_EXACT_INPUTS


def _is_fstest_build_input(path: str) -> bool:
  """Changes that require rebuilding dokan_fstest on Windows.

  Markdown docs, baseline manifests, and the Linux-only documentation checker
  (tests/fstest/scripts/) only need the Linux documentation check (baselines
  are also validated against the compiled suite in build-and-test.yml).
  """
  p = _normalize(path)
  if not _is_fstest_input(p):
    return False
  if p.startswith('tests/fstest/'):
    if (
        p.lower().endswith('.md')
        or p.startswith('tests/fstest/baselines/')
        or p.startswith('tests/fstest/scripts/')
    ):
      return False
  return True


def classify_paths(mode: str, paths: list[str]) -> bool:
  """Returns True when the workflow for `mode` should run for `paths`.

  Fails open (returns True) when `paths` is empty so unavailable git diffs
  never silently skip required builds or scans.
  """
  cleaned = [_normalize(p) for p in paths if _normalize(p)]
  if not cleaned:
    return True
  if mode == 'code':
    return any(not _is_code_ignored(p) for p in cleaned)
  if mode == 'sonar':
    return any(not _is_sonar_ignored(p) for p in cleaned)
  if mode == 'driver':
    return any(_is_driver_input(p) for p in cleaned)
  if mode == 'fstest':
    return any(_is_fstest_input(p) for p in cleaned)
  if mode == 'fstest-build':
    return any(_is_fstest_build_input(p) for p in cleaned)
  raise ValueError(f'Unknown classification mode: {mode!r}')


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
      choices=('code', 'driver', 'sonar', 'fstest', 'fstest-build'),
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
