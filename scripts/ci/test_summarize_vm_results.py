#!/usr/bin/env python3
"""Unit and contract tests for scripts/ci/summarize_vm_results.py.

Verifies:
1. Missing and empty results directories render cleanly.
2. Mixed dokan_fstest + HLK IFSTest scorecards (PASS, PASS (warn), FAIL,
   XPASS, UNOBSERVED, ERROR/zero-parsed with unobserved_xfails, missing_groups,
   incomplete_groups, malformed_blocks, corrupt/non-UTF-8 JSON, Markdown escaping).
3. Static C++ contract check: every dokan_fstest JSON key read by
   summarize_vm_results.py is emitted by tests/fstest/cli/src/scorecard.cpp.
4. Live PS -> Python contract check (when --ps-scorecard-dir is provided):
   real scorecards written by Write-IfsTestScorecardJson in PowerShell render
   with zero parse errors and matching table/diagnostic lines.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[2]
SUMMARIZER = REPO_ROOT / 'scripts' / 'ci' / 'summarize_vm_results.py'
FSTEST_SCORECARD_CPP = REPO_ROOT / 'tests' / 'fstest' / 'cli' / 'src' / 'scorecard.cpp'
DRIVER_RUNNER_CPP = REPO_ROOT / 'tests' / 'driver_test' / 'src' / 'harness' / 'baseline_runner.cpp'
INSTALLER_HARNESS_PS1 = REPO_ROOT / 'tests' / 'installer' / 'verify_installer_coexistence.ps1'


def verify_fstest_cpp_contract() -> None:
  """Verifies every dokan_fstest JSON field read by summarizer exists in C++."""
  cpp_text = FSTEST_SCORECARD_CPP.read_text(encoding='utf-8')
  expected_keys = (
      'schema_version',
      'mode',
      'target',
      'target_arch',
      'xpass_policy',
      'exit_code',
      'os',
      'process_arch',
      'summary',
      'total',
      'pass',
      'xfail',
      'crash_skipped',
      'xpass',
      'xpass_allowed',
      'fail',
      'skip',
      'score_pct',
      'tests',
      'id',
      'outcome',
      'fatal_setup',
      'fatal_teardown',
      'exception',
      'xfail_reason',
      'failure_messages',
  )
  for key in expected_keys:
    token = f'["{key}"] ='
    assert token in cpp_text, (
        f'dokan_fstest contract drift: key {key!r} ({token}) missing from {FSTEST_SCORECARD_CPP}'
    )
  driver_text = DRIVER_RUNNER_CPP.read_text(encoding='utf-8')
  assert 'report["suite"] = "dokan_driver_test";' in driver_text, (
      f'dokan_driver_test suite marker missing from {DRIVER_RUNNER_CPP}'
  )
  installer_text = INSTALLER_HARNESS_PS1.read_text(encoding='utf-8')
  for token in (
      "suite     = 'installer_coexistence'",
      'scenario  = $RunScenario',
      'phase     = $RunPhase',
      'arch      = [string]$env:PROCESSOR_ARCHITECTURE',
      'exit_code = $ExitCode',
      'total   = $checkArray.Count',
      'pass    = $passCount',
      'fail    = $failCount',
      'skipped = $skipCount',
      'checks    = $checkArray',
      'name        = $Name',
      'status      = $Status',
      'detail      = $Detail',
  ):
    assert token in installer_text, (
        f'installer_coexistence contract drift: {token!r} missing from {INSTALLER_HARNESS_PS1}'
    )


def verify_ps_emitted_scorecards(ps_dir: Path) -> None:
  """Verifies real JSON scorecards emitted by Write-IfsTestScorecardJson."""
  assert ps_dir.is_dir(), f'Missing --ps-scorecard-dir: {ps_dir}'
  json_files = sorted(ps_dir.glob('*.json'))
  assert len(json_files) >= 5, f'Expected >=5 PS-emitted scorecards in {ps_dir}, found {len(json_files)}'

  md = subprocess.check_output(
      [sys.executable, str(SUMMARIZER), '--results-dir', str(ps_dir), '--title', 'Live PS Contract'],
      text=True,
  )
  assert '#### Unreadable Scorecards' not in md, f'PS scorecard failed to parse in summarizer:\n{md}'
  assert '### HLK IFSTest' in md
  assert '| `child_concrete` | x64 | enforce/fail | 3 | 2 | 1 | 0 | 0 | 66.7% | PASS |' in md
  assert '| `child_concrete` | x64 | enforce/fail | 2 | 2 | 0 | 0 | 0 | 100.0% | UNOBSERVED (exit 3) |' in md
  assert '| `child_concrete` | x64 | enforce/fail | 3 | 2 | 1 | 0 | 0 | 66.7% | ERROR (exit 2) |' in md
  assert '| `child_concrete` | x64 | warn/fail | 0 | 0 | 0 | 0 | 0 | N/A | ERROR (exit 2) |' in md
  assert '**Missing expected groups**: `Security`' in md
  assert '**FAIL** `Security.SetOwnerSecurityTest` [`C0000095`] (unmaskable)' in md
  assert '**FAIL** `FileInformation.TimeStampTest` [`C000001C`] (variant mismatch; expected 00000002)' in md
  assert '| `mirror_unc` | x64 | enforce/fail | 0 | 0 | 0 | 0 | 0 | N/A | SKIPPED |' in md
  assert 'Exited with code `2` (zero parsed test results).' in md


def run_synthetic_tests() -> None:
  with tempfile.TemporaryDirectory() as tmp:
    # 1. Missing directory and empty directory succeed gracefully
    missing_out = subprocess.check_output(
        [sys.executable, str(SUMMARIZER), '--results-dir', os.path.join(tmp, 'does-not-exist'), '--title', 'Missing Dir'],
        text=True,
    )
    assert '## Missing Dir' in missing_out and 'No test scorecard JSON files' in missing_out

    empty_dir = os.path.join(tmp, 'empty')
    os.makedirs(empty_dir)
    empty_out = subprocess.check_output(
        [sys.executable, str(SUMMARIZER), '--results-dir', empty_dir, '--title', 'Empty Dir'],
        text=True,
    )
    assert 'No test scorecard JSON files' in empty_out

    # 2. Mixed dokan_fstest + HLK IFSTest scorecards + corrupt JSON + Markdown escaping
    res_dir = os.path.join(tmp, 'results')
    os.makedirs(res_dir)
    with open(os.path.join(res_dir, 'ntfs_strict.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'mode': 'strict', 'target': '', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'exit_code': 0,
          'summary': {'total': 200, 'pass': 195, 'xfail': 0, 'crash_skipped': 0, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'skip': 5, 'score_pct': 100.0},
          'tests': [],
      }, f)
    with open(os.path.join(res_dir, 'memfs_x64_drive.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'mode': 'baseline', 'target': 'memfs_drive', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'exit_code': 3,
          'summary': {'total': 200, 'pass': 140, 'xfail': 58, 'crash_skipped': 1, 'xpass': 1, 'xpass_allowed': 1, 'fail': 0, 'skip': 0, 'score_pct': 71.0},
          'tests': [
              {'id': 'CreateOpenTest.FixedOne', 'outcome': 'XPASS', 'xfail_reason': 'Fixed bug <tag> | `code`'},
          ],
      }, f)
    with open(os.path.join(res_dir, 'driver_test.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'suite': 'dokan_driver_test', 'mode': 'baseline',
          'target': 'dokan_driver', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'exit_code': 0,
          'summary': {'total': 10, 'pass': 8, 'xfail': 2, 'crash_skipped': 1, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'skip': 0, 'score_pct': 80.0},
          'tests': [],
      }, f)
    with open(os.path.join(res_dir, 'ifstest_memfs_x64_drive.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
          'target': 'memfs_drive', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'failure_policy': 'enforce', 'exit_code': 1,
          'summary': {'total': 113, 'pass': 85, 'xfail': 19, 'xpass': 0, 'xpass_allowed': 7, 'fail': 2, 'score_pct': 81.42},
          'incomplete_groups': ['OpLocks'],
          'missing_groups': ['Security'],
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
      f.write(
          '{"schema_version":1,"suite":"hlk_ifstest","target":"zero_target","target_arch":"x64",'
          '"xpass_policy":"fail","failure_policy":"enforce","exit_code":2,'
          '"summary":{"total":0,"pass":0,"xfail":0,"xpass":0,"xpass_allowed":0,"fail":0,'
          '"unobserved_xfails":1,"missing_groups":1,"score_pct":NaN},'
          '"missing_groups":["FileInformation"],"unobserved_xfails":["FileInformation.TimeStampTest"],"tests":[]}'
      )
    with open(os.path.join(res_dir, 'ifstest_mirror_x64_netUnc.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'skipped',
          'skip_reason': 'HLK IFSTest does not support UNC paths',
          'target': 'mirror_unc', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'failure_policy': 'enforce', 'exit_code': 0,
          'summary': {'total': 0, 'pass': 0, 'xfail': 0, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'score_pct': None},
          'tests': [],
      }, f)
    with open(os.path.join(res_dir, 'zz_corrupt.json'), 'w', encoding='utf-8') as f:
      f.write('{not valid json')
    with open(os.path.join(res_dir, 'zz_bad_utf8.json'), 'wb') as f:
      f.write(b'\xff\xfeinvalid')

    summary_file = os.path.join(tmp, 'step_summary.md')
    with open(summary_file, 'w', encoding='utf-8') as f:
      f.write('existing line\n')

    subprocess.run(
        [
            sys.executable,
            str(SUMMARIZER),
            '--results-dir', res_dir,
            '--title', 'VM Test Scorecards (server2022, shard1)',
            '--summary-file', summary_file,
        ],
        check=True,
    )
    md = Path(summary_file).read_text(encoding='utf-8')

    assert md.startswith('existing line\n## VM Test Scorecards (server2022, shard1)\n')
    assert '### dokan_fstest' in md
    assert '### dokan_driver_test' in md
    assert '### HLK IFSTest' in md
    assert '| `dokan_driver` | x64 | baseline | 10 | 8 | 2 | 0 | 0 | 0 | 80.0% | PASS |' in md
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
    assert '**Missing expected groups**: `Security`' in md
    assert '**Malformed record**: FileInformation.BadTest: malformed Status' in md
    assert '**Unobserved active baseline entries**: `FileInformation.StaleTest`' in md
    assert '**Unobserved active baseline entries**: `FileInformation.FileInformation`' in md
    assert '| `zero_target` | x64 | enforce/fail | 0 | 0 | 0 | 0 | 0 | N/A | ERROR (exit 2) |' in md
    assert '| `mirror_unc` | x64 | enforce/fail | 0 | 0 | 0 | 0 | 0 | N/A | SKIPPED |' in md
    assert 'Exited with code `2` (zero parsed test results).' in md
    assert '#### Unreadable Scorecards' in md and 'zz_corrupt.json' in md and 'zz_bad_utf8.json' in md

    # 2b. Native non-zero ifstest.exe exit code 3 must render as FAIL (exit 3), not XPASS or UNOBSERVED.
    native_dir = os.path.join(tmp, 'native-exit-results')
    os.makedirs(native_dir)
    with open(os.path.join(native_dir, 'ifstest_native3_clean.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
          'target': 'native3_clean', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'failure_policy': 'enforce', 'filtered_run': False,
          'exit_code': 3, 'native_exit_code': 3,
          'summary': {'total': 5, 'pass': 5, 'xfail': 0, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'unobserved_xfails': 0, 'score_pct': 100.0},
          'tests': [],
      }, f)
    with open(os.path.join(native_dir, 'ifstest_native3_filtered.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'schema_version': 1, 'suite': 'hlk_ifstest', 'mode': 'baseline',
          'target': 'native3_filtered', 'target_arch': 'x64',
          'xpass_policy': 'fail', 'failure_policy': 'enforce', 'filtered_run': True,
          'exit_code': 3, 'native_exit_code': 3,
          'summary': {'total': 1, 'pass': 1, 'xfail': 0, 'xpass': 0, 'xpass_allowed': 0, 'fail': 0, 'unobserved_xfails': 1, 'score_pct': 100.0},
          'unobserved_xfails': ['FileInformation.FileInformation'],
          'tests': [],
      }, f)
    native_md = subprocess.check_output(
        [sys.executable, str(SUMMARIZER), '--results-dir', native_dir, '--title', 'Native Exit'],
        text=True,
    )
    assert '| `native3_clean` | x64 | enforce/fail | 5 | 5 | 0 | 0 | 0 | 100.0% | FAIL (exit 3) |' in native_md, native_md
    assert '| `native3_filtered` | x64 | enforce/fail | 1 | 1 | 0 | 0 | 0 | 100.0% | FAIL (exit 3) |' in native_md, native_md
    assert native_md.count('- Native process exited with code `3`.') == 2, native_md
    assert 'XPASS (exit 3)' not in native_md and 'UNOBSERVED (exit 3)' not in native_md, native_md

    # 3. Installer & coexistence scorecards (PASS, FAIL with check detail + escaping, non-zero exit without FAIL check)
    inst_dir = os.path.join(tmp, 'installer-results')
    os.makedirs(inst_dir)
    with open(os.path.join(inst_dir, 'All_pre.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'suite': 'installer_coexistence', 'scenario': 'All', 'phase': 'PreReboot',
          'arch': 'AMD64', 'os_build': 20348, 'exit_code': 0,
          'summary': {'total': 4, 'pass': 4, 'fail': 0, 'skipped': 0},
          'checks': [{'name': 'All.InstallAndVerifyDokan3', 'status': 'PASS', 'detail': 'ok', 'duration_ms': 100}],
      }, f)
    with open(os.path.join(inst_dir, 'All_post.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'suite': 'installer_coexistence', 'scenario': 'All', 'phase': 'PostReboot',
          'arch': 'AMD64', 'os_build': 20348, 'exit_code': 1,
          'summary': {'total': 2, 'pass': 1, 'fail': 1, 'skipped': 0},
          'checks': [
              {'name': 'All.PostReboot.Dokan3ZeroLeaks', 'status': 'FAIL', 'detail': 'leftover <key> | `Dokan3`', 'duration_ms': 50},
          ],
      }, f)
    with open(os.path.join(inst_dir, 'Coex_post.json'), 'w', encoding='utf-8') as f:
      json.dump({
          'suite': 'installer_coexistence', 'scenario': 'CoexistenceUninstall2First', 'phase': 'PostReboot',
          'arch': 'AMD64', 'os_build': 20348, 'exit_code': 1,
          'summary': {'total': 0, 'pass': 0, 'fail': 0, 'skipped': 0},
          'checks': [],
      }, f)
    inst_md = subprocess.check_output(
        [sys.executable, str(SUMMARIZER), '--results-dir', inst_dir, '--title', 'Installer & Coexistence Scorecards (server2022)'],
        text=True,
    )
    assert '### Installer & Coexistence' in inst_md
    assert '| `All` | PreReboot | AMD64 | 4 | 4 | 0 | 0 | PASS |' in inst_md
    assert '| `All` | PostReboot | AMD64 | 2 | 1 | 1 | 0 | FAIL (exit 1) |' in inst_md
    assert inst_md.index('| `All` | PreReboot |') < inst_md.index('| `All` | PostReboot |')
    assert '| `CoexistenceUninstall2First` | PostReboot | AMD64 | 0 | 0 | 0 | 0 | FAIL (exit 1) |' in inst_md
    assert '**FAIL** `All.PostReboot.Dokan3ZeroLeaks` — leftover &lt;key&gt; | \'Dokan3\'' in inst_md
    assert '#### Installer & Coexistence: `CoexistenceUninstall2First` (PostReboot, AMD64)' in inst_md
    assert '- Exited with code `1`.' in inst_md


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument(
      '--ps-scorecard-dir',
      default='',
      help='Optional directory of real scorecards emitted by test_ifstest_baseline.ps1.',
  )
  args = parser.parse_args(argv)

  verify_fstest_cpp_contract()
  run_synthetic_tests()
  if args.ps_scorecard_dir:
    verify_ps_emitted_scorecards(Path(args.ps_scorecard_dir))

  print('scripts/ci/summarize_vm_results.py unit & contract tests passed.')
  return 0


if __name__ == '__main__':
  raise SystemExit(main())
