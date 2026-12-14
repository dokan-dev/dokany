#!/usr/bin/env python3
"""Strict RFC 8259 linter and canonical formatter for HLK IFSTest baselines.

Semantic schema and inheritance validation lives once in
``scripts/ifstest_baseline.ps1`` (exercised by
``scripts/ci/test_ifstest_baseline.ps1``). This tool enforces strict RFC 8259
JSON syntax (no UTF-8 BOM, LF-only, trailing newline, no duplicate object keys,
no comments/trailing commas), canonical key ordering, sorted lists/maps, and
committed xfail ``expected_statuses`` pinning -- and can canonically reformat
manifests in place via ``--write``.
"""

from __future__ import annotations

import argparse
import contextlib
import glob
import io
import json
from pathlib import Path
import sys
import tempfile
from typing import Any

TOP_KEY_ORDER = ('schema_version', 'description', 'targets')
TARGET_KEY_ORDER = (
    'abstract',
    'extends_file',
    'extends',
    'description',
    'expected_groups',
    'remove_xfails',
    'xfails',
)
ENTRY_KEY_ORDER = (
    'reason',
    'expected_statuses',
    'expected_variants',
    'os_min_build',
    'os_max_build',
    'arch',
    'allow_xpass',
)
EXPECTED_MANIFESTS = [
    'tests/ifstest/baselines/dokan_common.json',
    'tests/ifstest/baselines/dokan_memfs.json',
    'tests/ifstest/baselines/dokan_mirror.json',
]


def parse_strict_json_bytes(
    raw: bytes,
    label: str,
    *,
    allow_format_fixes: bool = False,
) -> Any:
  """Parses strict RFC 8259 UTF-8 JSON bytes without duplicate keys.

  When ``allow_format_fixes`` is False (default, used by ``--check``), UTF-8
  BOMs, CRLF line endings, and missing trailing newlines are rejected. When
  True (used by ``--write``), those whitespace/encoding issues are normalized
  before strict RFC 8259 parsing so Windows CRLF edits can be auto-formatted.
  """
  if allow_format_fixes:
    if raw.startswith(b'\xef\xbb\xbf'):
      raw = raw[3:]
    raw = raw.replace(b'\r\n', b'\n')
  else:
    if raw.startswith(b'\xef\xbb\xbf'):
      raise ValueError(f'UTF-8 BOM not allowed in {label}')
    if b'\r' in raw:
      raise ValueError(f'CRLF line endings not allowed in {label}')
    if not raw.endswith(b'\n'):
      raise ValueError(f'Missing trailing newline in {label}')

  def reject_dups(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k, v in pairs:
      if k in out:
        raise ValueError(f'Duplicate JSON key {k!r} in {label}')
      out[k] = v
    return out

  return json.loads(raw.decode('utf-8'), object_pairs_hook=reject_dups)


def _reorder_dict(data: dict[str, Any], order: tuple[str, ...]) -> dict[str, Any]:
  ordered = {k: data[k] for k in order if k in data}
  for k in data:
    if k not in ordered:
      ordered[k] = data[k]
  return ordered


def canonicalize_manifest(doc: dict[str, Any]) -> dict[str, Any]:
  """Returns a canonically ordered copy of a manifest dict."""
  out = _reorder_dict(doc, TOP_KEY_ORDER)
  targets = out.get('targets')
  if isinstance(targets, dict):
    new_targets: dict[str, Any] = {}
    for tname, tdef in targets.items():
      if not isinstance(tdef, dict):
        new_targets[tname] = tdef
        continue
      td = _reorder_dict(tdef, TARGET_KEY_ORDER)
      if isinstance(td.get('expected_groups'), list):
        td['expected_groups'] = sorted(td['expected_groups'])
      if isinstance(td.get('remove_xfails'), list):
        td['remove_xfails'] = sorted(td['remove_xfails'])
      xfails = td.get('xfails')
      if isinstance(xfails, dict):
        new_xfails: dict[str, Any] = {}
        for tid in sorted(xfails.keys()):
          entry = xfails[tid]
          if isinstance(entry, dict):
            new_xfails[tid] = _reorder_dict(entry, ENTRY_KEY_ORDER)
          else:
            new_xfails[tid] = entry
        td['xfails'] = new_xfails
      new_targets[tname] = td
    out['targets'] = new_targets
  return out


def serialize_manifest(doc: dict[str, Any]) -> bytes:
  return (json.dumps(canonicalize_manifest(doc), indent=2, ensure_ascii=False) + '\n').encode('utf-8')


def lint_manifest_bytes(raw: bytes, label: str) -> tuple[dict[str, Any], list[str]]:
  """Checks strict RFC 8259 formatting and committed-manifest conventions."""
  errors: list[str] = []
  doc = parse_strict_json_bytes(raw, label)
  if not isinstance(doc, dict) or not isinstance(doc.get('targets'), dict):
    raise ValueError(f'Manifest root or targets is not a JSON object in {label}')

  top_expected = [k for k in TOP_KEY_ORDER if k in doc]
  if list(doc.keys()) != top_expected:
    errors.append(f'{label}: top-level key order {list(doc.keys())} != {top_expected}')

  for tname, tdef in doc['targets'].items():
    if not isinstance(tdef, dict):
      errors.append(f'{label}:{tname}: target is not a JSON object')
      continue
    t_expected = [k for k in TARGET_KEY_ORDER if k in tdef]
    if list(tdef.keys()) != t_expected:
      errors.append(f'{label}:{tname}: target key order {list(tdef.keys())} != {t_expected}')
    for list_key in ('expected_groups', 'remove_xfails'):
      if list_key in tdef and isinstance(tdef[list_key], list):
        if tdef[list_key] != sorted(tdef[list_key]):
          errors.append(f'{label}:{tname}: {list_key} is not sorted lexicographically')
    xfails = tdef.get('xfails', {})
    if isinstance(xfails, dict):
      xkeys = list(xfails.keys())
      if xkeys != sorted(xkeys):
        errors.append(f'{label}:{tname}: xfails keys are not sorted lexicographically')
      for tid, entry in xfails.items():
        if not isinstance(entry, dict):
          continue
        e_expected = [k for k in ENTRY_KEY_ORDER if k in entry]
        if list(entry.keys()) != e_expected:
          errors.append(f'{label}:{tname}:{tid}: entry key order {list(entry.keys())} != {e_expected}')
        if 'expected_statuses' not in entry:
          errors.append(f'{label}:{tname}:{tid}: committed xfail entry must pin expected_statuses')

  expected_bytes = serialize_manifest(doc)
  if raw != expected_bytes and not errors:
    errors.append(f'{label}: non-canonical JSON formatting (run with --write to format)')

  return doc, errors


def run_self_tests() -> None:
  """Verifies strict RFC 8259 rejections and --write canonicalization."""
  for bad_raw in (
      b'\xef\xbb\xbf{}\n',
      b'{}\r\n',
      b'{}',
      b'{"a": 1, "a": 2}\n',
      b'{"nested": {"k": 1, "k": 2}}\n',
      b'{"a": 1,}\n',
      b'[1,]\n',
      b'{"a": 01}\n',
      b'// comment\n{}\n',
  ):
    rejected = False
    try:
      parse_strict_json_bytes(bad_raw, '<negative-test>')
    except (ValueError, json.JSONDecodeError, UnicodeDecodeError):
      rejected = True
    assert rejected, f'parse_strict_json_bytes unexpectedly accepted {bad_raw!r}'

  with tempfile.TemporaryDirectory() as tmp:
    sample = Path(tmp) / 'sample.json'
    unformatted = (
        '\ufeff{"targets": {"t": {"xfails": {"B.One": {"allow_xpass": true, "reason": "r", '
        '"expected_variants": ["00000002"], "expected_statuses": ["C000001E"]}, '
        '"A.Two": {"reason": "r2", "expected_statuses": ["C0000014"]}}, '
        '"expected_groups": ["Security", "FileInformation"]}}, "schema_version": 1}'
    ).replace('\n', '\r\n').encode('utf-8')
    # --check must reject BOM/missing-newline/key-order, while --write normalizes it cleanly.
    check_rejected = False
    try:
      lint_manifest_bytes(unformatted, str(sample))
    except ValueError:
      check_rejected = True
    assert check_rejected, 'Strict lint unexpectedly accepted BOM / missing trailing newline'

    sample.write_bytes(unformatted.replace(b' ', b' \r\n', 1))
    with contextlib.redirect_stdout(io.StringIO()):
      assert main(['--write', str(sample)]) == 0, '--write failed to normalize BOM/CRLF/missing-newline manifest'
      assert main(['--check', str(sample)]) == 0, '--check failed after --write normalization'

    bad_root = Path(tmp) / 'bad_root.json'
    bad_root.write_bytes(b'[]\n')
    err_buf = io.StringIO()
    with contextlib.redirect_stderr(err_buf):
      assert main(['--write', str(bad_root)]) == 1, '--write should return exit 1 on non-object root'
      assert main(['--check', str(bad_root)]) == 1, '--check should return exit 1 on non-object root'
    assert 'ERROR:' in err_buf.getvalue()

    dup_file = Path(tmp) / 'dup.json'
    dup_file.write_bytes(b'{"schema_version": 1, "targets": {"a": {}, "a": {}}}\n')
    err_buf = io.StringIO()
    with contextlib.redirect_stderr(err_buf):
      assert main(['--write', str(dup_file)]) == 1, '--write should reject duplicate keys'
    assert 'Duplicate JSON key' in err_buf.getvalue()

    missing_status_file = Path(tmp) / 'missing_status.json'
    missing_status_file.write_bytes(
        b'{"schema_version": 1, "targets": {"t": {"xfails": {"A.B": {"reason": "r"}}}}}\n'
    )
    err_buf = io.StringIO()
    with contextlib.redirect_stderr(err_buf):
      assert main(['--check', str(missing_status_file)]) == 1, '--check should reject missing expected_statuses'
    assert 'must pin expected_statuses' in err_buf.getvalue()


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  mode = parser.add_mutually_exclusive_group()
  mode.add_argument('--check', action='store_true', help='Verify manifests (default).')
  mode.add_argument('--write', action='store_true', help='Canonically format manifests in place.')
  parser.add_argument('--self-test', action='store_true', help='Run built-in negative and formatter tests.')
  parser.add_argument('paths', nargs='*', help='Optional explicit manifest paths.')
  args = parser.parse_args(argv)

  if args.self_test:
    run_self_tests()

  if args.paths:
    manifests = args.paths
  else:
    manifests = sorted(glob.glob('tests/ifstest/baselines/dokan_*.json'))
    if manifests != EXPECTED_MANIFESTS:
      print(
          f'ERROR: Unexpected baseline manifest set: {manifests} (expected {EXPECTED_MANIFESTS})',
          file=sys.stderr,
      )
      return 1

  all_errors: list[str] = []
  for mpath in manifests:
    path = Path(mpath)
    try:
      raw = path.read_bytes()
      if args.write:
        doc = parse_strict_json_bytes(raw, mpath, allow_format_fixes=True)
        if not isinstance(doc, dict) or not isinstance(doc.get('targets'), dict):
          raise ValueError(f'Manifest root or targets is not a JSON object in {mpath}')
        formatted = serialize_manifest(doc)
        if formatted != raw:
          path.write_bytes(formatted)
          print(f'Formatted {mpath}')
        _, errs = lint_manifest_bytes(formatted, mpath)
        all_errors.extend(errs)
      else:
        _, errs = lint_manifest_bytes(raw, mpath)
        all_errors.extend(errs)
    except (OSError, ValueError, UnicodeDecodeError, json.JSONDecodeError) as exc:
      all_errors.append(f'{mpath}: {exc}')

  if all_errors:
    for err in all_errors:
      print(f'ERROR: {err}', file=sys.stderr)
    return 1

  print('tests/ifstest/baselines strict RFC 8259 lint passed.')
  return 0


if __name__ == '__main__':
  raise SystemExit(main())
