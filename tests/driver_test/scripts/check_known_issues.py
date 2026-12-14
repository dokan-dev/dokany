#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
# Copyright (C) 2026 Dokan Project Contributors
"""Validate tests/driver_test/baselines/dokan_driver.json and KNOWN_ISSUES.md.

Verifies five invariants across tests/driver_test/:
  1. baselines/dokan_driver.json is strict RFC 8259 JSON (pure ASCII, LF,
     trailing newline, no BOM, no NUL escapes, no NaN/Infinity, no duplicate
     keys, canonical 2-space indentation, sorted xfail IDs).
  2. Every xfail entry complies with schema_version 1 (`reason`, mandatory
     `gap` matching `^GAP-[0-9]{2,}$`, valid `os_min_build`/`os_max_build`,
     `arch`, `allow_xpass`, `skip_crash`, and never both `skip_crash` and
     `allow_xpass`).
  3. Every baselined test ID exists as an uncommented `TEST(...)` or
     `TEST_F(...)` inside tests/driver_test/src/suites/*.cpp (zero orphan IDs),
     no unsupported parameterized/typed test macros (`TEST_P`, `TYPED_TEST`,
     `TYPED_TEST_P`) appear, and zero suites use GTest's `DISABLED_` prefix
     (known issues belong in baselines/dokan_driver.json so XPASS detection
     stays active).
  4. KNOWN_ISSUES.md Executive Summary rows match all `### GAP-XX:` sections
     1-to-1 with valid GitHub heading anchors and matching tracking-issue links,
     every JSON `"gap"` references an existing section, filed gaps' `#NNN`
     issue numbers appear in their JSON `"reason"` strings, `allow_xpass` and
     `skip_crash` entries cite a filed `#NNN` tracking issue (never `Unfiled`),
     and every section's `**Covered Tests:**` block matches the manifest
     (regenerable via `--sync`).
  5. `--self-test` verifies rejection of malformed JSON, invalid schema fields,
     orphan IDs, commented-out tests, unsupported macros, DISABLED_ tests,
     broken anchors, tracking-issue mismatches, unfiled `allow_xpass` /
     `skip_crash` entries, missing/extra GAP sections, and Covered Tests drift.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
import json
from pathlib import Path
import re
import sys
import tempfile
from typing import Any

CPP_NON_CODE_RE = re.compile(
    r'(?<![0-9A-Za-z_])(?:u8|[uUL])?R"([^\s()\\]*)\(.*?\)\1"'
    r'|"(?:\\\r?\n|\\[^\r\n]|[^"\\\r\n])*"'
    r"|(?<![0-9A-Za-z_])(?:u8|[uUL])?'(?:\\\r?\n|\\[^\r\n]|[^'\\\r\n])+'"
    r"|//(?:\\\r?\n|[^\n])*"
    r"|/\*.*?\*/",
    re.DOTALL,
)
TEST_DECL_RE = re.compile(
    r"^[ \t]*TEST(?:_F)?\s*\(\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)\s*\)",
    re.MULTILINE,
)
UNSUPPORTED_TEST_RE = re.compile(
    r"^[ \t]*(TEST_P|TYPED_TEST|TYPED_TEST_P)\s*\("
    r"\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)\s*\)",
    re.MULTILINE,
)
GAP_ID_RE = re.compile(r"^GAP-[0-9]{2,}$")
SUMMARY_ROW_RE = re.compile(
    r"^\|\s*\[(GAP-[0-9]{2,})\]\(#([^)\n]+)\)\s*\|[^|\n]*\|([^|\n]*)\|",
    re.MULTILINE,
)
SECTION_HEADING_RE = re.compile(
    r"^###\s+(GAP-[0-9]{2,}):\s+(.+)$", re.MULTILINE
)
TRACKING_ISSUE_LINE_RE = re.compile(
    r"^\*\*Tracking Issue:\*\*\s*(.+)$", re.MULTILINE
)
ISSUE_REF_RE = re.compile(r"(?<![0-9A-Za-z_])#([0-9]+)\b")
COVERED_BLOCK_RE = re.compile(
    r"(\*\*Covered Tests:\*\*\n\n)(?:- [^\n]+(?:\n|$)(?:[ \t]+[^\n]+(?:\n|$))*)*",
    re.MULTILINE,
)

ALLOWED_ARCHS = frozenset({"x64", "x86", "arm64"})
ALLOWED_ROOT_KEYS = frozenset({"schema_version", "description", "targets"})
ALLOWED_ENTRY_KEYS = frozenset({
    "reason",
    "gap",
    "os_min_build",
    "os_max_build",
    "arch",
    "allow_xpass",
    "skip_crash",
})
ALLOWED_TARGET_KEYS = frozenset({
    "abstract",
    "description",
    "extends",
    "extends_file",
    "xfails",
    "remove_xfails",
})
UINT32_MAX = (1 << 32) - 1


def _is_uint32(val: Any) -> bool:
  return (
      not isinstance(val, bool)
      and isinstance(val, int)
      and (0 <= val <= UINT32_MAX)
  )


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
  obj: dict[str, Any] = {}
  for k, v in pairs:
    if k in obj:
      raise ValueError(f"Duplicate JSON key '{k}'")
    obj[k] = v
  return obj


def _reject_non_rfc_constant(token: str) -> Any:
  raise ValueError(f"Non-RFC-8259 constant '{token}' is not allowed")


def _has_nul_char(obj: Any) -> bool:
  if isinstance(obj, str):
    return "\x00" in obj
  if isinstance(obj, dict):
    return any(_has_nul_char(k) or _has_nul_char(v) for k, v in obj.items())
  if isinstance(obj, list):
    return any(_has_nul_char(item) for item in obj)
  return False


def _is_valid_test_id(tid: str) -> bool:
  if not tid or tid.startswith("-"):
    return False
  if any(ord(ch) < 0x21 or ord(ch) > 0x7E or ch in "*?:" for ch in tid):
    return False
  dot = tid.find(".")
  return 0 < dot < len(tid) - 1


def _mask_cpp_comments_and_literals(text: str) -> str:
  """Replace C++ comments and literals with spaces, preserving newlines."""
  return CPP_NON_CODE_RE.sub(
      lambda m: re.sub(r"[^\n]", " ", m.group(0)),
      text,
  )


def _github_heading_slug(heading_text: str) -> str:
  """Compute the GitHub Flavored Markdown anchor slug for an ASCII heading."""
  lowered = heading_text.strip().lower()
  stripped = re.sub(r"[^a-z0-9 _-]", "", lowered)
  return stripped.replace(" ", "-")


def _extract_issue_refs(text: str) -> frozenset[str]:
  return frozenset(f"#{m.group(1)}" for m in ISSUE_REF_RE.finditer(text))


def _collect_suite_tests(
    suites_dir: Path,
) -> tuple[set[str], list[str], list[str]]:
  test_ids: set[str] = set()
  disabled: list[str] = []
  unsupported: list[str] = []
  if not suites_dir.is_dir():
    return test_ids, disabled, unsupported
  for cpp in sorted(suites_dir.glob("*.cpp")):
    scan_text = _mask_cpp_comments_and_literals(cpp.read_text(encoding="utf-8"))
    for match in UNSUPPORTED_TEST_RE.finditer(scan_text):
      macro, suite, name = match.group(1), match.group(2), match.group(3)
      tid = f"{suite}.{name}"
      unsupported.append(f"{cpp.name}: {macro}({suite}, {name})")
      if suite.startswith("DISABLED_") or name.startswith("DISABLED_"):
        disabled.append(f"{cpp.name}: {tid}")
    for match in TEST_DECL_RE.finditer(scan_text):
      suite, name = match.group(1), match.group(2)
      tid = f"{suite}.{name}"
      test_ids.add(tid)
      if suite.startswith("DISABLED_") or name.startswith("DISABLED_"):
        disabled.append(f"{cpp.name}: {tid}")
  return test_ids, disabled, unsupported


def _format_build_modifier(lo: Any, hi: Any) -> str | None:
  if lo is not None and hi is not None:
    return f"build `== {lo}`" if lo == hi else f"builds `{lo}`-`{hi}`"
  if lo is not None:
    return f"build `>= {lo}`"
  if hi is not None:
    return f"build `<= {hi}`"
  return None


def _format_modifiers(entry: dict[str, Any]) -> str:
  parts: list[str] = []
  if entry.get("skip_crash"):
    parts.append("`skip_crash`")
  if entry.get("allow_xpass"):
    parts.append("`allow_xpass`")
  build_mod = _format_build_modifier(
      entry.get("os_min_build"), entry.get("os_max_build")
  )
  if build_mod:
    parts.append(build_mod)
  arch = entry.get("arch")
  if isinstance(arch, list) and arch:
    parts.append("arch `" + "/".join(sorted(arch)) + "`")
  return f" ({', '.join(parts)})" if parts else ""


def _validate_entry_booleans(
    ctx: str, entry: dict[str, Any], errors: list[str]
) -> None:
  for bkey in ("skip_crash", "allow_xpass"):
    if bkey in entry and not isinstance(entry[bkey], bool):
      errors.append(f"{ctx}: '{bkey}' must be a boolean")
  if entry.get("skip_crash") is True and entry.get("allow_xpass") is True:
    errors.append(f"{ctx}: cannot set both 'skip_crash' and 'allow_xpass'")


def _validate_entry_builds(
    ctx: str, entry: dict[str, Any], errors: list[str]
) -> None:
  has_lo = "os_min_build" in entry
  has_hi = "os_max_build" in entry
  lo = entry.get("os_min_build")
  hi = entry.get("os_max_build")
  if has_lo and not _is_uint32(lo):
    errors.append(f"{ctx}: 'os_min_build' must be uint32")
  if has_hi and not _is_uint32(hi):
    errors.append(f"{ctx}: 'os_max_build' must be uint32")
  if has_lo and has_hi and _is_uint32(lo) and _is_uint32(hi) and lo > hi:
    errors.append(f"{ctx}: os_min_build ({lo}) > os_max_build ({hi})")


def _validate_entry_arch(
    ctx: str, entry: dict[str, Any], errors: list[str]
) -> None:
  if "arch" not in entry:
    return
  arch = entry["arch"]
  valid = (
      isinstance(arch, list)
      and bool(arch)
      and all(isinstance(a, str) and a in ALLOWED_ARCHS for a in arch)
      and len(set(arch)) == len(arch)
  )
  if not valid:
    errors.append(
        f"{ctx}: 'arch' must be a non-empty unique subset of x64/x86/arm64"
    )


def _validate_entry(
    target_name: str,
    tid: str,
    entry: Any,
    known_tests: set[str],
    errors: list[str],
) -> None:
  ctx = f"target '{target_name}' entry '{tid}'"
  if not _is_valid_test_id(tid):
    errors.append(f"{ctx}: invalid test ID")
  elif tid not in known_tests:
    errors.append(f"{ctx}: test ID not found in src/suites/*.cpp")
  if not isinstance(entry, dict):
    errors.append(f"{ctx}: must be a JSON object")
    return
  extra = set(entry) - ALLOWED_ENTRY_KEYS
  if extra:
    errors.append(f"{ctx}: unknown keys {sorted(extra)}")
  reason = entry.get("reason")
  if not isinstance(reason, str) or not reason.strip():
    errors.append(f"{ctx}: 'reason' must be a non-empty string")
  gap = entry.get("gap")
  if not isinstance(gap, str) or not GAP_ID_RE.match(gap):
    errors.append(f"{ctx}: 'gap' must match ^GAP-[0-9]{{2,}}$")
  _validate_entry_booleans(ctx, entry, errors)
  _validate_entry_builds(ctx, entry, errors)
  _validate_entry_arch(ctx, entry, errors)


def _check_raw_ascii_lf(path: Path, raw: bytes, errors: list[str]) -> bool:
  if raw.startswith(b"\xef\xbb\xbf"):
    errors.append(f"{path}: UTF-8 BOM is not allowed")
  if b"\r" in raw:
    errors.append(f"{path}: CRLF line endings are not allowed")
  if any(b > 0x7F for b in raw):
    errors.append(f"{path}: non-ASCII byte found")
    return False
  if raw and not raw.endswith(b"\n"):
    errors.append(f"{path}: file must end with a trailing LF newline")
  return True


def _validate_root_object(
    path: Path, data: Any, errors: list[str]
) -> dict[str, Any] | None:
  if not isinstance(data, dict):
    errors.append(f"{path}: top-level value must be an object")
    return None
  if _has_nul_char(data):
    errors.append(f"{path}: NUL character escape is not allowed in strings")
  extra = set(data) - ALLOWED_ROOT_KEYS
  if extra:
    errors.append(f"{path}: unknown top-level keys {sorted(extra)}")
  sv = data.get("schema_version")
  if isinstance(sv, bool) or sv != 1:
    errors.append(f"{path}: schema_version must be integer 1")
  if "description" in data and not isinstance(data["description"], str):
    errors.append(f"{path}: 'description' must be a string")
  targets = data.get("targets")
  if not isinstance(targets, dict) or not targets:
    errors.append(f"{path}: 'targets' must be a non-empty object")
    return None
  return data


def _load_manifest(path: Path, errors: list[str]) -> dict[str, Any] | None:
  if not path.is_file():
    errors.append(f"Missing baseline manifest: {path}")
    return None
  raw = path.read_bytes()
  if not _check_raw_ascii_lf(path, raw, errors):
    return None
  text = raw.decode("ascii")
  try:
    data = json.loads(
        text,
        object_pairs_hook=_reject_duplicate_keys,
        parse_constant=_reject_non_rfc_constant,
    )
  except ValueError as exc:
    errors.append(f"{path}: invalid JSON: {exc}")
    return None
  canonical = json.dumps(data, indent=2) + "\n"
  if text != canonical:
    errors.append(f"{path}: JSON must use canonical 2-space indentation")
  return _validate_root_object(path, data, errors)


def _validate_target_fields(
    target_name: str, target_obj: dict[str, Any], errors: list[str]
) -> None:
  extra = set(target_obj) - ALLOWED_TARGET_KEYS
  if extra:
    errors.append(f"target '{target_name}': unknown keys {sorted(extra)}")
  if "abstract" in target_obj and not isinstance(target_obj["abstract"], bool):
    errors.append(f"target '{target_name}': 'abstract' must be a boolean")
  for skey in ("description", "extends", "extends_file"):
    if skey in target_obj and not isinstance(target_obj[skey], str):
      errors.append(f"target '{target_name}': '{skey}' must be a string")
  if "remove_xfails" in target_obj:
    rem = target_obj["remove_xfails"]
    if not isinstance(rem, list) or any(not isinstance(x, str) for x in rem):
      errors.append(
          f"target '{target_name}': 'remove_xfails' must be a list of strings"
      )


def _validate_target(
    target_name: str,
    target_obj: Any,
    known_tests: set[str],
    gap_to_entries: dict[str, list[tuple[str, str, dict[str, Any]]]],
    errors: list[str],
) -> bool:
  if not isinstance(target_obj, dict):
    errors.append(f"target '{target_name}': must be an object")
    return False
  _validate_target_fields(target_name, target_obj, errors)
  is_concrete = target_obj.get("abstract") is not True
  xfails = target_obj.get("xfails", {})
  if not isinstance(xfails, dict):
    errors.append(f"target '{target_name}': 'xfails' must be an object")
    return is_concrete
  keys = list(xfails.keys())
  if keys != sorted(keys):
    errors.append(f"target '{target_name}': 'xfails' keys must be sorted")
  for tid, entry in xfails.items():
    _validate_entry(target_name, tid, entry, known_tests, errors)
    if isinstance(entry, dict) and isinstance(entry.get("gap"), str):
      gap_to_entries[entry["gap"]].append((target_name, tid, entry))
  return is_concrete


def _build_covered_lines(
    entries: list[tuple[str, str, dict[str, Any]]],
) -> str:
  lines: list[str] = []
  for target, tid, entry in sorted(entries, key=lambda x: (x[1], x[0])):
    mod = _format_modifiers(entry)
    lines.append(f"- `{tid}` (`{target}`){mod}\n")
  return "".join(lines)


def _read_markdown_text(md_path: Path, errors: list[str]) -> str | None:
  if not md_path.is_file():
    errors.append(f"Missing KNOWN_ISSUES.md: {md_path}")
    return None
  raw = md_path.read_bytes()
  if raw.startswith(b"\xef\xbb\xbf"):
    errors.append(f"{md_path}: UTF-8 BOM is not allowed")
  if b"\r" in raw:
    errors.append(f"{md_path}: CRLF line endings are not allowed")
  if raw and not raw.endswith(b"\n"):
    errors.append(f"{md_path}: file must end with a trailing LF newline")
  try:
    return raw.decode("utf-8")
  except UnicodeDecodeError as exc:
    errors.append(f"{md_path}: invalid UTF-8: {exc}")
    return None


def _validate_markdown_structure(
    md_path: Path,
    text: str,
    gap_to_entries: dict[str, list[tuple[str, str, dict[str, Any]]]],
    errors: list[str],
) -> tuple[list[re.Match[str]], dict[str, frozenset[str] | None]]:
  summary_matches = list(SUMMARY_ROW_RE.finditer(text))
  summary_gaps = [m.group(1) for m in summary_matches]
  section_matches = list(SECTION_HEADING_RE.finditer(text))
  section_gaps = [m.group(1) for m in section_matches]

  if len(set(summary_gaps)) != len(summary_gaps):
    errors.append(f"{md_path}: duplicate GAP ID in Executive Summary")
  if len(set(section_gaps)) != len(section_gaps):
    errors.append(f"{md_path}: duplicate ### GAP-XX section heading")
  if summary_gaps != section_gaps:
    errors.append(
        f"{md_path}: Executive Summary GAPs {summary_gaps} != section GAPs {section_gaps}"
    )

  expected_slugs = {
      m.group(1): _github_heading_slug(f"{m.group(1)}: {m.group(2)}")
      for m in section_matches
  }
  summary_issues: dict[str, frozenset[str] | None] = {}
  for m in summary_matches:
    gap_id, anchor, tracking_cell = m.group(1), m.group(2), m.group(3).strip()
    expected_slug = expected_slugs.get(gap_id)
    if expected_slug is not None and anchor != expected_slug:
      errors.append(
          f"{md_path}: Executive Summary anchor '#{anchor}' for {gap_id} "
          f"does not match heading slug '#{expected_slug}'"
      )
    if tracking_cell == "Unfiled":
      summary_issues[gap_id] = None
    else:
      refs = _extract_issue_refs(tracking_cell)
      if not refs:
        errors.append(
            f"{md_path}: Executive Summary Tracking Issue for {gap_id} must "
            f"be 'Unfiled' or cite '#<digits>', got {tracking_cell!r}"
        )
      summary_issues[gap_id] = refs

  json_gaps = set(gap_to_entries)
  doc_gaps = set(section_gaps)
  missing_in_doc = sorted(json_gaps - doc_gaps)
  unused_in_doc = sorted(doc_gaps - json_gaps)
  if missing_in_doc:
    errors.append(
        f"{md_path}: missing section(s) for JSON gap(s): {missing_in_doc}"
    )
  if unused_in_doc:
    errors.append(
        f"{md_path}: unused section(s) absent from JSON: {unused_in_doc}"
    )
  return section_matches, summary_issues


def _validate_section_tracking_issue(
    md_path: Path,
    gap_id: str,
    section_body: str,
    summary_issues: dict[str, frozenset[str] | None],
    entries: list[tuple[str, str, dict[str, Any]]],
    errors: list[str],
) -> None:
  ti_match = TRACKING_ISSUE_LINE_RE.search(section_body)
  if ti_match is None:
    errors.append(f"{md_path}: section {gap_id} missing '**Tracking Issue:**'")
    return
  ti_value = ti_match.group(1).strip()
  if ti_value == "Unfiled":
    sec_refs: frozenset[str] | None = None
  else:
    sec_refs = _extract_issue_refs(ti_value)
    if not sec_refs:
      errors.append(
          f"{md_path}: section {gap_id} '**Tracking Issue:**' must be "
          f"'Unfiled' or cite '#<digits>', got {ti_value!r}"
      )
      return

  summary_val = summary_issues.get(gap_id, False)
  if summary_val is not False and summary_val != frozenset() and (
      summary_val != sec_refs
  ):
    summary_fmt = sorted(summary_val) if summary_val else "Unfiled"
    sec_fmt = sorted(sec_refs) if sec_refs else "Unfiled"
    errors.append(
        f"{md_path}: {gap_id} Executive Summary Tracking Issue "
        f"({summary_fmt}) != section Tracking Issue ({sec_fmt})"
    )

  for target, tid, entry in entries:
    ctx = f"target '{target}' entry '{tid}' ({gap_id})"
    reason = entry.get("reason", "")
    reason_refs = _extract_issue_refs(reason) if isinstance(reason, str) else frozenset()
    needs_issue = (
        entry.get("allow_xpass") is True or entry.get("skip_crash") is True
    )
    if needs_issue and not sec_refs:
      errors.append(
          f"{ctx}: entries with 'allow_xpass' or 'skip_crash' must link a "
          "filed '#<digits>' tracking issue in KNOWN_ISSUES.md (not Unfiled)"
      )
    if sec_refs and not sec_refs.issubset(reason_refs):
      missing = sorted(sec_refs - reason_refs)
      errors.append(
          f"{ctx}: 'reason' must cite KNOWN_ISSUES.md tracking issue(s) "
          f"{missing}"
      )


def _sync_single_section(
    md_path: Path,
    gap_id: str,
    section_body: str,
    entries: list[tuple[str, str, dict[str, Any]]],
    sync: bool,
    errors: list[str],
) -> str:
  covered_match = COVERED_BLOCK_RE.search(section_body)
  if covered_match is None:
    errors.append(f"{md_path}: section {gap_id} missing '**Covered Tests:**' block")
    return section_body
  expected = covered_match.group(1) + _build_covered_lines(entries)
  if covered_match.group(0) == expected:
    return section_body
  if not sync:
    errors.append(
        f"{md_path}: section {gap_id} '**Covered Tests:**' is out of sync "
        "(run with --sync)"
    )
    return section_body
  return (
      section_body[: covered_match.start()]
      + expected
      + section_body[covered_match.end() :]
  )


def _check_or_sync_markdown(
    md_path: Path,
    gap_to_entries: dict[str, list[tuple[str, str, dict[str, Any]]]],
    sync: bool,
    errors: list[str],
) -> None:
  text = _read_markdown_text(md_path, errors)
  if text is None:
    return
  section_matches, summary_issues = _validate_markdown_structure(
      md_path, text, gap_to_entries, errors
  )
  if not section_matches:
    return

  new_chunks: list[str] = []
  cursor = 0
  for idx, match in enumerate(section_matches):
    start = match.start()
    end = (
        section_matches[idx + 1].start()
        if idx + 1 < len(section_matches)
        else len(text)
    )
    new_chunks.append(text[cursor:start])
    gap_id = match.group(1)
    section_body = text[start:end]
    gap_entries = gap_to_entries.get(gap_id, [])
    _validate_section_tracking_issue(
        md_path, gap_id, section_body, summary_issues, gap_entries, errors
    )
    updated_body = _sync_single_section(
        md_path,
        gap_id,
        section_body,
        gap_entries,
        sync,
        errors,
    )
    new_chunks.append(updated_body)
    cursor = end

  new_chunks.append(text[cursor:])
  if sync:
    updated = "".join(new_chunks)
    if updated != text:
      md_path.write_text(updated, encoding="utf-8", newline="\n")


def validate_driver_test_dir(
    driver_test_dir: Path, sync: bool = False
) -> list[str]:
  errors: list[str] = []
  known_tests, disabled_tests, unsupported_tests = _collect_suite_tests(
      driver_test_dir / "src" / "suites"
  )
  for u in unsupported_tests:
    errors.append(
        f"Unsupported parameterized/typed test macro ({u}); use TEST or TEST_F"
    )
  for d in disabled_tests:
    errors.append(
        f"DISABLED_ test found ({d}); track known issues in "
        "baselines/dokan_driver.json instead"
    )

  manifest_path = driver_test_dir / "baselines" / "dokan_driver.json"
  data = _load_manifest(manifest_path, errors)
  gap_to_entries: dict[str, list[tuple[str, str, dict[str, Any]]]] = defaultdict(
      list
  )

  if data is not None:
    concrete_count = 0
    for target_name, target_obj in data["targets"].items():
      if _validate_target(
          target_name, target_obj, known_tests, gap_to_entries, errors
      ):
        concrete_count += 1
    if concrete_count == 0:
      errors.append(
          f"{manifest_path}: must define at least one concrete target"
      )

  _check_or_sync_markdown(
      driver_test_dir / "KNOWN_ISSUES.md", gap_to_entries, sync, errors
  )
  return errors


def _assert_rejected(root: Path, expected_substring: str) -> None:
  errs = validate_driver_test_dir(root)
  assert any(expected_substring in e for e in errs), (
      f"Expected error matching {expected_substring!r}, got: {errs}"
  )


def _run_json_malformed_self_tests(root: Path, valid_json: dict[str, Any]) -> None:
  manifest = root / "baselines" / "dokan_driver.json"
  good_text = json.dumps(valid_json, indent=2) + "\n"

  # Duplicate keys, BOM, CRLF, NaN, non-2-space indent, NUL escape
  manifest.write_bytes(b"\xef\xbb\xbf" + good_text.encode("ascii"))
  _assert_rejected(root, "BOM")
  manifest.write_bytes(good_text.replace("\n", "\r\n").encode("ascii"))
  _assert_rejected(root, "CRLF")
  manifest.write_text('{"a": 1, "a": 2}\n', encoding="ascii")
  _assert_rejected(root, "Duplicate JSON key")
  manifest.write_text('{"schema_version": NaN}\n', encoding="ascii")
  _assert_rejected(root, "Non-RFC-8259")
  manifest.write_text(json.dumps(valid_json, indent=4) + "\n", encoding="ascii")
  _assert_rejected(root, "canonical 2-space")

  bad_sv = dict(valid_json, schema_version=True)
  manifest.write_text(json.dumps(bad_sv, indent=2) + "\n", encoding="ascii")
  _assert_rejected(root, "schema_version must be integer 1")

  bad_null = json.loads(good_text)
  bad_null["targets"]["dokan_driver"]["xfails"]["SampleSuite.CaseA"][
      "os_min_build"
  ] = None
  manifest.write_text(json.dumps(bad_null, indent=2) + "\n", encoding="ascii")
  _assert_rejected(root, "'os_min_build' must be uint32")

  bad_nul = json.loads(good_text)
  bad_nul["targets"]["dokan_driver"]["xfails"]["SampleSuite.CaseA"][
      "reason"
  ] = "bad\x00reason"
  manifest.write_text(json.dumps(bad_nul, indent=2) + "\n", encoding="ascii")
  _assert_rejected(root, "NUL character")

  manifest.write_text(good_text, encoding="ascii")


def _run_self_tests() -> None:
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "src" / "suites").mkdir(parents=True)
    (root / "baselines").mkdir(parents=True)
    (root / "src" / "suites" / "sample_test.cpp").write_text(
        "TEST(SampleSuite, CaseA) {}\nTEST(SampleSuite, CaseB) {}\n",
        encoding="utf-8",
    )
    valid_json: dict[str, Any] = {
        "schema_version": 1,
        "description": "test",
        "targets": {
            "dokan_driver": {
                "description": "test",
                "xfails": {
                    "SampleSuite.CaseA": {
                        "reason": "Known race (#1)",
                        "gap": "GAP-01",
                        "os_min_build": 26100,
                        "os_max_build": 26100,
                        "skip_crash": True,
                    }
                },
            }
        },
    }
    (root / "baselines" / "dokan_driver.json").write_text(
        json.dumps(valid_json, indent=2) + "\n", encoding="utf-8"
    )
    valid_md = (
        "# Known Issues\n\n"
        "## Executive Summary\n\n"
        "| Cluster | Title | Tracking Issue | Severity |\n"
        "| :--- | :--- | :--- | :--- |\n"
        "| [GAP-01](#gap-01-sample) | Sample | #1 | Crash |\n\n"
        "### GAP-01: Sample\n\n"
        "**Tracking Issue:** #1\n\n"
        "**Covered Tests:**\n\n"
        "- `SampleSuite.CaseA` (`dokan_driver`) (`skip_crash`, build `== 26100`)\n"
    )
    (root / "KNOWN_ISSUES.md").write_text(valid_md, encoding="utf-8")
    errs = validate_driver_test_dir(root)
    assert not errs, f"Expected valid fixture, got: {errs}"

    _run_json_malformed_self_tests(root, valid_json)

    # Reject missing trailing LF and missing/extra GAP sections in KNOWN_ISSUES.md
    (root / "KNOWN_ISSUES.md").write_text(valid_md.rstrip("\n"), encoding="utf-8")
    _assert_rejected(root, "trailing LF")
    (root / "KNOWN_ISSUES.md").write_text(
        "# Known Issues\n\n## Executive Summary\n\n", encoding="utf-8"
    )
    _assert_rejected(root, "missing section(s)")
    (root / "KNOWN_ISSUES.md").write_text(
        valid_md
        + "\n### GAP-99: Unused\n\n**Covered Tests:**\n\n- `SampleSuite.CaseA`\n",
        encoding="utf-8",
    )
    _assert_rejected(root, "unused section(s)")
    (root / "KNOWN_ISSUES.md").write_text(valid_md, encoding="utf-8")

    # Reject broken Executive Summary anchor and tracking-issue mismatches
    (root / "KNOWN_ISSUES.md").write_text(
        valid_md.replace("#gap-01-sample", "#gap-01-wrong"), encoding="utf-8"
    )
    _assert_rejected(root, "does not match heading slug")
    (root / "KNOWN_ISSUES.md").write_text(
        valid_md.replace("**Tracking Issue:** #1", "**Tracking Issue:** #99"),
        encoding="utf-8",
    )
    _assert_rejected(root, "!= section Tracking Issue")
    (root / "KNOWN_ISSUES.md").write_text(
        valid_md.replace("| #1 |", "| Unfiled |").replace(
            "**Tracking Issue:** #1", "**Tracking Issue:** Unfiled"
        ),
        encoding="utf-8",
    )
    _assert_rejected(root, "must link a filed")
    (root / "KNOWN_ISSUES.md").write_text(valid_md, encoding="utf-8")

    missing_ref = json.loads(json.dumps(valid_json))
    missing_ref["targets"]["dokan_driver"]["xfails"]["SampleSuite.CaseA"][
        "reason"
    ] = "Known race without issue ref"
    (root / "baselines" / "dokan_driver.json").write_text(
        json.dumps(missing_ref, indent=2) + "\n", encoding="utf-8"
    )
    _assert_rejected(root, "must cite KNOWN_ISSUES.md tracking issue")
    (root / "baselines" / "dokan_driver.json").write_text(
        json.dumps(valid_json, indent=2) + "\n", encoding="utf-8"
    )

    # Ignore commented-out and string-literal TEST() declarations
    (root / "src" / "suites" / "sample_test.cpp").write_text(
        "// TEST(SampleSuite, CaseA) {}\n"
        "/* TEST(SampleSuite, DISABLED_Ghost) {} */\n"
        'const char* kDoc = "TEST(SampleSuite, CaseA) {}";\n'
        "TEST(SampleSuite, CaseB) {}\n",
        encoding="utf-8",
    )
    errs = validate_driver_test_dir(root)
    assert any("not found" in e for e in errs), f"Expected orphan, got: {errs}"
    assert not any("DISABLED_" in e for e in errs), (
        f"Commented DISABLED_ should be ignored, got: {errs}"
    )

    # Reject DISABLED_ test and unsupported TEST_P / TYPED_TEST macros
    (root / "src" / "suites" / "sample_test.cpp").write_text(
        "TEST(SampleSuite, CaseA) {}\nTEST(SampleSuite, DISABLED_CaseB) {}\n",
        encoding="utf-8",
    )
    _assert_rejected(root, "DISABLED_")
    (root / "src" / "suites" / "sample_test.cpp").write_text(
        "TEST(SampleSuite, CaseA) {}\nTEST_P(ParamSuite, DISABLED_CaseP) {}\n",
        encoding="utf-8",
    )
    errs = validate_driver_test_dir(root)
    assert any("Unsupported parameterized/typed" in e for e in errs), errs
    assert any("DISABLED_" in e for e in errs), errs

    # Multi-bullet --sync preserves markdownlint comments and '---' separators
    (root / "src" / "suites" / "sample_test.cpp").write_text(
        "TEST(SampleSuite, CaseA) {}\n"
        "TEST(SampleSuite, CaseB) {}\n"
        "TEST(SampleSuite, CaseC) {}\n",
        encoding="utf-8",
    )
    valid_json["targets"]["dokan_driver"]["xfails"]["SampleSuite.CaseB"] = {
        "reason": "Second test on GAP-01 (#1)",
        "gap": "GAP-01",
    }
    valid_json["targets"]["dokan_driver"]["xfails"]["SampleSuite.CaseC"] = {
        "reason": "Second gap (unfiled allowed without allow_xpass/skip_crash)",
        "gap": "GAP-02",
    }
    (root / "baselines" / "dokan_driver.json").write_text(
        json.dumps(valid_json, indent=2) + "\n", encoding="utf-8"
    )
    multi_md = (
        "# Known Issues\n\n"
        "## Executive Summary\n\n"
        "| Cluster | Title | Tracking Issue | Severity |\n"
        "| :--- | :--- | :--- | :--- |\n"
        "| [GAP-01](#gap-01-sample) | Sample | #1 | Crash |\n"
        "| [GAP-02](#gap-02-other) | Other | Unfiled | Medium |\n\n"
        "---\n\n"
        "### GAP-01: Sample\n\n"
        "**Tracking Issue:** #1\n\n"
        "<!-- markdownlint-disable MD013 -->\n\n"
        "**Covered Tests:**\n\n"
        "- `SampleSuite.CaseA` (`dokan_driver`) (`skip_crash`, build `== 20348`)\n"
        "- `SampleSuite.CaseB` (`dokan_driver`)\n\n"
        "<!-- markdownlint-enable MD013 -->\n\n"
        "---\n\n"
        "### GAP-02: Other\n\n"
        "**Tracking Issue:** Unfiled\n\n"
        "**Covered Tests:**\n\n"
        "- `SampleSuite.CaseC` (`dokan_driver`)\n"
    )
    (root / "KNOWN_ISSUES.md").write_text(multi_md, encoding="utf-8")
    _assert_rejected(root, "out of sync")
    errs = validate_driver_test_dir(root, sync=True)
    assert not errs, f"Expected clean sync, got {errs}"
    synced = (root / "KNOWN_ISSUES.md").read_text(encoding="utf-8")
    assert "<!-- markdownlint-enable MD013 -->\n\n---\n\n### GAP-02: Other" in synced, (
        f"Sync corrupted section separator: {synced}"
    )
    assert not validate_driver_test_dir(root)

    # Reject orphan ID
    valid_json["targets"]["dokan_driver"]["xfails"]["SampleSuite.Missing"] = {
        "reason": "orphan",
        "gap": "GAP-01",
    }
    (root / "baselines" / "dokan_driver.json").write_text(
        json.dumps(valid_json, indent=2) + "\n", encoding="utf-8"
    )
    _assert_rejected(root, "not found")


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument(
      "--root",
      default=str(Path(__file__).resolve().parents[1]),
      help="Path to tests/driver_test directory.",
  )
  parser.add_argument(
      "--sync",
      action="store_true",
      help="Rewrite **Covered Tests:** blocks in KNOWN_ISSUES.md from JSON.",
  )
  parser.add_argument(
      "--self-test",
      action="store_true",
      help="Run built-in unit tests in a temporary directory before checking.",
  )
  args = parser.parse_args(argv)
  if args.self_test:
    _run_self_tests()
  errors = validate_driver_test_dir(Path(args.root), sync=args.sync)
  if errors:
    for err in errors:
      print(f"ERROR: {err}", file=sys.stderr)
    return 1
  print("tests/driver_test baseline and KNOWN_ISSUES.md checks passed.")
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
