#!/usr/bin/env python3
"""Validates benchmark environment parameters and writes the guest bench_config.json.

Invoked by scripts/ci/vm/run_vm_bench.sh. Prints "<need_v2> <need_v3>" to stdout
so the caller knows which Dokan installers must be staged into the guest VM.
"""

from __future__ import annotations

import json
import os
import re
import sys
from typing import Mapping

ALLOWED_PROFILES: frozenset[str] = frozenset({'quick', 'standard', 'full'})

ALLOWED_TARGETS: frozenset[str] = frozenset({
    'ntfs',
    'dokan2_memfs',
    'dokan2_mirror',
    'dokan3_memfs',
    'dokan3_mirror',
})

SAFE_TOKEN_RE = re.compile(r'[A-Za-z0-9_/:.=-]+')
EXTRA_LABEL_RE = re.compile(r'[A-Za-z0-9_-]+')
FILTER_RE = re.compile(r'[A-Za-z0-9_.*,?-]*')
POSITIVE_INT_RE = re.compile(r'[1-9][0-9]*')
NON_NEGATIVE_INT_RE = re.compile(r'[0-9]+')
SEED_RE = re.compile(r'(?:0x[0-9a-fA-F]+|[0-9]+)')


def _parse_bool(env: Mapping[str, str], env_name: str) -> bool:
  val = env[env_name]
  if val == 'true':
    return True
  if val == 'false':
    return False
  raise ValueError(f"invalid {env_name} '{val}' (expected true|false).")


def _parse_extra_args(env: Mapping[str, str], env_name: str) -> list[str]:
  raw = env.get(env_name, '').strip()
  if not raw:
    return []
  tokens = raw.split()
  for tok in tokens:
    if not SAFE_TOKEN_RE.fullmatch(tok):
      raise ValueError(f"unsafe token '{tok}' in {env_name}")
  return tokens


def _parse_optional_int(
    env: Mapping[str, str], env_name: str, *, allow_zero: bool
) -> int | None:
  val = env.get(env_name, '').strip()
  if not val:
    return None
  pattern = NON_NEGATIVE_INT_RE if allow_zero else POSITIVE_INT_RE
  if not pattern.fullmatch(val):
    kind = 'non-negative' if allow_zero else 'positive'
    raise ValueError(f'{env_name} must be a {kind} integer.')
  return int(val)


def build_bench_config(
    env: Mapping[str, str],
) -> tuple[dict[str, object], bool, bool]:
  """Builds the guest JSON payload and `(need_v2, need_v3)` flags from `env`."""
  profile = env['BENCH_PROFILE']
  if profile not in ALLOWED_PROFILES:
    raise ValueError(
        f"invalid BENCH_PROFILE '{profile}' (expected quick|standard|full)."
    )

  memfs_ci = _parse_bool(env, 'BENCH_MEMFS_CASE_INSENSITIVE')
  mirror_imp = _parse_bool(env, 'BENCH_MIRROR_IMPERSONATE')

  extra_label = env['BENCH_EXTRA_LABEL']
  if not EXTRA_LABEL_RE.fullmatch(extra_label):
    raise ValueError(f"invalid BENCH_EXTRA_LABEL '{extra_label}'.")

  bench_filter = env['BENCH_FILTER']
  if not FILTER_RE.fullmatch(bench_filter):
    raise ValueError(f"invalid BENCH_FILTER '{bench_filter}'.")

  seed = env['BENCH_SEED']
  if seed and not SEED_RE.fullmatch(seed):
    raise ValueError(f"invalid BENCH_SEED '{seed}'.")

  reps = _parse_optional_int(env, 'BENCH_REPS', allow_zero=False)
  warmup_reps = _parse_optional_int(env, 'BENCH_WARMUP_REPS', allow_zero=True)
  target_rep_ms = _parse_optional_int(
      env, 'BENCH_TARGET_REP_MS', allow_zero=False
  )
  io_file_mb = _parse_optional_int(env, 'BENCH_IO_FILE_MB', allow_zero=False)

  raw_targets = [
      t.strip() for t in env['BENCH_TARGETS'].split(',') if t.strip()
  ]
  targets: list[str] = []
  seen: set[str] = set()
  for target in raw_targets:
    if target not in ALLOWED_TARGETS:
      raise ValueError(f"invalid benchmark target '{target}'")
    if target not in seen:
      seen.add(target)
      targets.append(target)
  if not targets:
    raise ValueError('BENCH_TARGETS must contain at least one valid target.')

  cfg: dict[str, object] = {
      'profile': profile,
      'targets': targets,
      'filter': bench_filter,
      'reps': reps,
      'warmup_reps': warmup_reps,
      'target_rep_ms': target_rep_ms,
      'io_file_mb': io_file_mb,
      'seed': seed,
      'memfs_case_insensitive': memfs_ci,
      'mirror_impersonate': mirror_imp,
      'dokan3_memfs_extra_args': _parse_extra_args(
          env, 'BENCH_DOKAN3_MEMFS_EXTRA_ARGS'
      ),
      'dokan3_mirror_extra_args': _parse_extra_args(
          env, 'BENCH_DOKAN3_MIRROR_EXTRA_ARGS'
      ),
      'extra_target_label': extra_label,
  }
  need_v2 = any(t.startswith('dokan2_') for t in targets)
  need_v3 = any(t.startswith('dokan3_') for t in targets)
  return cfg, need_v2, need_v3


def main(argv: list[str] | None = None) -> int:
  args = sys.argv[1:] if argv is None else argv
  if len(args) != 1 or not args[0]:
    print('Usage: write_bench_config.py <output_json_path>', file=sys.stderr)
    return 2
  out_path = args[0]
  try:
    cfg, need_v2, need_v3 = build_bench_config(os.environ)
  except (KeyError, ValueError) as exc:
    print(f'ERROR: {exc}', file=sys.stderr)
    return 2
  with open(out_path, 'w', encoding='utf-8') as f:
    json.dump(cfg, f, indent=2)
    f.write('\n')
  print(f"{'true' if need_v2 else 'false'} {'true' if need_v3 else 'false'}")
  return 0


if __name__ == '__main__':
  sys.exit(main())
