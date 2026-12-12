#!/usr/bin/env python3
"""Filters third-party artifact findings out of CodeQL SARIF files.

Compiled C/C++ manual builds ignore CodeQL paths-ignore rules, so this helper
drops results whose primary artifactLocation URI starts with any supplied
--ignore-prefix before uploading SARIF to GitHub Code Scanning.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
from typing import Any


def _normalize_prefix(prefix: str) -> str:
  norm = prefix.replace('\\', '/').lstrip('/')
  while norm.startswith('./'):
    norm = norm[2:]
  return norm.lower()


def _is_ignored(result: Any, ignored_prefixes: tuple[str, ...]) -> bool:
  if not isinstance(result, dict):
    return False
  locs = result.get('locations') or []
  if not locs or not isinstance(locs[0], dict):
    return False
  phys = locs[0].get('physicalLocation')
  if not isinstance(phys, dict):
    return False
  artifact = phys.get('artifactLocation')
  if not isinstance(artifact, dict):
    return False
  uri = artifact.get('uri', '')
  if not isinstance(uri, str):
    return False
  norm = _normalize_prefix(uri)
  return norm.startswith(ignored_prefixes)


def filter_sarif_dir(
    src_dir: str,
    dst_dir: str,
    ignore_prefixes: list[str],
) -> tuple[int, int, int]:
  """Copies *.sarif from src_dir to dst_dir, dropping matching primary URIs."""
  normalized = tuple(p for p in (_normalize_prefix(x) for x in ignore_prefixes) if p)
  if not normalized:
    raise ValueError('At least one non-empty --ignore-prefix is required')
  sarif_files = sorted(glob.glob(os.path.join(src_dir, '*.sarif')))
  if not sarif_files:
    raise FileNotFoundError(f'No SARIF files found in {src_dir}')

  os.makedirs(dst_dir, exist_ok=True)
  total_kept = 0
  total_dropped = 0
  for src_path in sarif_files:
    with open(src_path, encoding='utf-8') as f:
      sarif = json.load(f)
    for run in sarif.get('runs') or []:
      results = run.get('results')
      if not isinstance(results, list):
        continue
      kept = [r for r in results if not _is_ignored(r, normalized)]
      total_kept += len(kept)
      total_dropped += len(results) - len(kept)
      run['results'] = kept
    dst_path = os.path.join(dst_dir, os.path.basename(src_path))
    with open(dst_path, 'w', encoding='utf-8') as f:
      json.dump(sarif, f)
  return len(sarif_files), total_kept, total_dropped


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument('--src-dir', required=True, help='Input directory containing *.sarif files.')
  parser.add_argument('--dst-dir', required=True, help='Output directory for filtered *.sarif files.')
  parser.add_argument(
      '--ignore-prefix',
      action='append',
      required=True,
      help='Case-insensitive repo-relative URI prefix to drop (repeatable).',
  )
  args = parser.parse_args(argv)
  try:
    file_count, kept, dropped = filter_sarif_dir(args.src_dir, args.dst_dir, args.ignore_prefix)
  except (FileNotFoundError, ValueError) as exc:
    raise SystemExit(str(exc)) from exc
  print(f'Filtered {file_count} SARIF file(s): kept={kept}, dropped={dropped}')
  return 0


if __name__ == '__main__':
  raise SystemExit(main())
