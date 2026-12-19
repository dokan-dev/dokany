#!/usr/bin/env python3
"""Unit tests for scripts/ci/vm/run_with_watchdog.py and write_bench_config.py."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[2]
WATCHDOG_SCRIPT = REPO_ROOT / 'scripts' / 'ci' / 'vm' / 'run_with_watchdog.py'
BENCH_CFG_SCRIPT = REPO_ROOT / 'scripts' / 'ci' / 'vm' / 'write_bench_config.py'


def test_run_with_watchdog() -> None:
  """Verifies exit mirroring, overall timeout, idle timeout, and metadata flags."""
  # 1. Normal exit mirrors stdout and exit code 0.
  res = subprocess.run(
      [
          sys.executable,
          '-B',
          str(WATCHDOG_SCRIPT),
          '--overall-timeout',
          '10',
          '--idle-timeout',
          '5',
          '--',
          sys.executable,
          '-c',
          'print("hello-watchdog")',
      ],
      capture_output=True,
      text=True,
      check=False,
  )
  assert res.returncode == 0, f'Expected rc=0, got {res.returncode}: {res.stderr}'
  assert 'hello-watchdog' in res.stdout, f'Missing stdout: {res.stdout!r}'

  # 2. Non-zero child exit code is preserved.
  res_err = subprocess.run(
      [
          sys.executable,
          '-B',
          str(WATCHDOG_SCRIPT),
          '--overall-timeout',
          '10',
          '--',
          sys.executable,
          '-c',
          'import sys; sys.exit(7)',
      ],
      capture_output=True,
      text=True,
      check=False,
  )
  assert res_err.returncode == 7, f'Expected rc=7, got {res_err.returncode}'

  # 3. Idle timeout exits 124, writes --reason-file, and emits --timeout-prefix.
  with tempfile.TemporaryDirectory() as tmp:
    reason_path = Path(tmp) / 'reason.txt'
    res_idle = subprocess.run(
        [
            sys.executable,
            '-B',
            str(WATCHDOG_SCRIPT),
            '--overall-timeout',
            '10',
            '--idle-timeout',
            '1',
            '--reason-file',
            str(reason_path),
            '--timeout-prefix',
            'ERROR: test idle',
            '--',
            sys.executable,
            '-c',
            'import time; time.sleep(10)',
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res_idle.returncode == 124, f'Expected 124, got {res_idle.returncode}'
    reason = reason_path.read_text(encoding='utf-8').strip()
    assert 'idle timeout (1s' in reason, f'Unexpected idle reason: {reason!r}'
    assert 'ERROR: test idle: idle timeout (1s' in res_idle.stderr, res_idle.stderr

    # 4. Overall timeout exits 124 even when child keeps producing output.
    reason_path2 = Path(tmp) / 'overall.txt'
    res_overall = subprocess.run(
        [
            sys.executable,
            '-B',
            str(WATCHDOG_SCRIPT),
            '--overall-timeout',
            '1',
            '--idle-timeout',
            '5',
            '--reason-file',
            str(reason_path2),
            '--',
            sys.executable,
            '-c',
            (
                'import sys, time\n'
                'for _ in range(30):\n'
                '    print("tick", flush=True)\n'
                '    time.sleep(0.1)\n'
            ),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res_overall.returncode == 124, f'Expected 124, got {res_overall.returncode}'
    reason2 = reason_path2.read_text(encoding='utf-8').strip()
    assert reason2 == 'overall timeout (1s)', f'Unexpected overall reason: {reason2!r}'
    assert 'tick' in res_overall.stdout

    # 4b. Child that closes stdout/stderr before exiting 0 is waited on cleanly (no SIGTERM/143).
    res_eof_ok = subprocess.run(
        [
            sys.executable,
            '-B',
            str(WATCHDOG_SCRIPT),
            '--overall-timeout',
            '10',
            '--idle-timeout',
            '5',
            '--',
            sys.executable,
            '-c',
            'import os, time; os.close(1); os.close(2); time.sleep(0.2)',
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res_eof_ok.returncode == 0, (
        f'Expected rc=0 after EOF-then-exit, got {res_eof_ok.returncode}:'
        f' {res_eof_ok.stderr}'
    )

    # 4c. Child that closes stdout/stderr and hangs past timeout still exits 124.
    reason_path3 = Path(tmp) / 'eof_hang.txt'
    res_eof_hang = subprocess.run(
        [
            sys.executable,
            '-B',
            str(WATCHDOG_SCRIPT),
            '--overall-timeout',
            '1',
            '--idle-timeout',
            '5',
            '--reason-file',
            str(reason_path3),
            '--',
            sys.executable,
            '-c',
            'import os, time; os.close(1); os.close(2); time.sleep(10)',
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res_eof_hang.returncode == 124, (
        f'Expected 124 after EOF-then-hang, got {res_eof_hang.returncode}'
    )
    assert reason_path3.read_text(encoding='utf-8').strip() == 'overall timeout (1s)'

  # 5. Invalid CLI arguments fail with exit code 2.
  for bad_args in (
      ['--overall-timeout', '0', '--', sys.executable, '-c', 'pass'],
      ['--overall-timeout', '5', '--idle-timeout', '-1', '--', sys.executable, '-c', 'pass'],
      ['--overall-timeout', '5', '--'],
  ):
    res_bad = subprocess.run(
        [sys.executable, '-B', str(WATCHDOG_SCRIPT), *bad_args],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res_bad.returncode == 2, f'Expected rc=2 for {bad_args}, got {res_bad.returncode}'


def test_write_bench_config() -> None:
  """Verifies target deduplication, need_v2/need_v3 flags, and input validation."""
  base_env = {
      **os.environ,
      'BENCH_PROFILE': 'quick',
      'BENCH_TARGETS': 'ntfs, dokan3_memfs, ntfs, dokan2_mirror',
      'BENCH_FILTER': 'Metadata.*',
      'BENCH_REPS': '5',
      'BENCH_WARMUP_REPS': '',
      'BENCH_TARGET_REP_MS': '200',
      'BENCH_IO_FILE_MB': '',
      'BENCH_SEED': '0x1234',
      'BENCH_MEMFS_CASE_INSENSITIVE': 'true',
      'BENCH_MIRROR_IMPERSONATE': 'false',
      'BENCH_DOKAN3_MEMFS_EXTRA_ARGS': '/t 4 --flag=1',
      'BENCH_DOKAN3_MIRROR_EXTRA_ARGS': '',
      'BENCH_EXTRA_LABEL': 'baseline',
  }
  with tempfile.TemporaryDirectory() as tmp:
    out_json = Path(tmp) / 'bench_config.json'
    res = subprocess.run(
        [sys.executable, '-B', str(BENCH_CFG_SCRIPT), str(out_json)],
        env=base_env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, f'Expected rc=0, got {res.returncode}: {res.stderr}'
    assert res.stdout.strip() == 'true true', f'Unexpected summary: {res.stdout!r}'
    cfg = json.loads(out_json.read_text(encoding='utf-8'))
    assert cfg['targets'] == ['ntfs', 'dokan3_memfs', 'dokan2_mirror']
    assert cfg['reps'] == 5
    assert cfg['warmup_reps'] is None
    assert cfg['memfs_case_insensitive'] is True
    assert cfg['mirror_impersonate'] is False
    assert cfg['dokan3_memfs_extra_args'] == ['/t', '4', '--flag=1']
    assert cfg['dokan3_mirror_extra_args'] == []

    # Invalid targets, enums, booleans, regexes, bounds, and unsafe tokens fail closed with rc=2.
    for env_override in (
        {'BENCH_TARGETS': 'bogus_target'},
        {'BENCH_TARGETS': ' , '},
        {'BENCH_DOKAN3_MEMFS_EXTRA_ARGS': '/t;whoami'},
        {'BENCH_PROFILE': 'turbo'},
        {'BENCH_MEMFS_CASE_INSENSITIVE': 'True'},
        {'BENCH_MIRROR_IMPERSONATE': 'yes'},
        {'BENCH_EXTRA_LABEL': 'bad label!'},
        {'BENCH_EXTRA_LABEL': 'baseline\n'},
        {'BENCH_FILTER': 'Metadata;rm'},
        {'BENCH_FILTER': 'Metadata.*\n'},
        {'BENCH_FILTER': '\n'},
        {'BENCH_REPS': '0'},
        {'BENCH_WARMUP_REPS': '-1'},
        {'BENCH_TARGET_REP_MS': '0'},
        {'BENCH_IO_FILE_MB': '0'},
        {'BENCH_SEED': '0xZZ'},
        {'BENCH_SEED': '0x1234\n'},
    ):
      res_bad = subprocess.run(
          [sys.executable, '-B', str(BENCH_CFG_SCRIPT), str(out_json)],
          env={**base_env, **env_override},
          capture_output=True,
          text=True,
          check=False,
      )
      assert res_bad.returncode == 2, (
          f'Expected rc=2 for {env_override}, got {res_bad.returncode}'
      )


def main() -> int:
  test_run_with_watchdog()
  test_write_bench_config()
  print('run_with_watchdog.py and write_bench_config.py unit tests passed.')
  return 0


if __name__ == '__main__':
  sys.exit(main())
