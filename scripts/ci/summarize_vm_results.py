#!/usr/bin/env python3
"""Summarizes VM test JSON scorecards into GitHub-Flavored Markdown.

Reads JSON scorecards produced inside a CI VM shard (dokan_fstest,
dokan_driver_test, HLK IFSTest, or installer_coexistence) and writes Markdown
tables plus FAIL/XPASS/truncation diagnostics to ``$GITHUB_STEP_SUMMARY`` (or
stdout when ``--summary-file`` is omitted).
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import sys
from typing import Any


def _clean_single_line(text: str, max_len: int = 240) -> str:
  cleaned = ' '.join(str(text).replace('\r', ' ').replace('\n', ' ').split())
  if len(cleaned) > max_len:
    return cleaned[: max_len - 3] + '...'
  return cleaned


def _escape_md_cell(text: str) -> str:
  s = _clean_single_line(text, max_len=120)
  return (
      s.replace('\\', '\\\\')
      .replace('|', '\\|')
      .replace('<', '&lt;')
      .replace('>', '&gt;')
      .replace('`', "'")
  )


def _escape_md_inline(text: str, max_len: int = 240) -> str:
  s = _clean_single_line(text, max_len=max_len)
  return s.replace('<', '&lt;').replace('>', '&gt;').replace('`', "'")


def _format_score(score_pct: Any) -> str:
  if isinstance(score_pct, (int, float)) and not isinstance(score_pct, bool):
    val = float(score_pct)
    if math.isfinite(val):
      return f'{val:.1f}%'
  return 'N/A'


def _as_int(value: Any, default: int = 0) -> int:
  if isinstance(value, int) and not isinstance(value, bool):
    return value
  return default


def _format_result(
    exit_code: Any,
    summary: dict[str, Any],
    failure_policy: str = '',
    xpass_policy: str = '',
    filtered_run: bool = False,
    native_exit_code: int = 0,
) -> str:
  if not isinstance(exit_code, int) or isinstance(exit_code, bool):
    return 'UNKNOWN'
  if native_exit_code != 0 and exit_code != 0:
    return f'FAIL (exit {exit_code})'
  unobserved_gated = (not filtered_run) and _as_int(summary.get('unobserved_xfails')) > 0
  if exit_code == 0:
    has_warned_issue = (
        (
            failure_policy == 'warn'
            and (_as_int(summary.get('fail')) > 0 or _as_int(summary.get('xpass')) > 0 or unobserved_gated)
        )
        or (
            xpass_policy == 'warn'
            and (_as_int(summary.get('xpass')) > 0 or unobserved_gated)
        )
    )
    return 'PASS (warn)' if has_warned_issue else 'PASS'
  if exit_code == 1:
    return 'FAIL (exit 1)'
  if exit_code == 2:
    return 'ERROR (exit 2)'
  if exit_code == 3:
    if _as_int(summary.get('xpass')) == 0 and _as_int(summary.get('unobserved_xfails')) > 0:
      return 'UNOBSERVED (exit 3)'
    return 'XPASS (exit 3)'
  return f'EXIT {exit_code}'


def _load_scorecards(
    results_dir: Path,
) -> tuple[
    list[tuple[str, dict[str, Any]]],
    list[tuple[str, dict[str, Any]]],
    list[tuple[str, dict[str, Any]]],
    list[tuple[str, dict[str, Any]]],
    list[str],
]:
  fstest_cards: list[tuple[str, dict[str, Any]]] = []
  driver_test_cards: list[tuple[str, dict[str, Any]]] = []
  ifstest_cards: list[tuple[str, dict[str, Any]]] = []
  installer_cards: list[tuple[str, dict[str, Any]]] = []
  parse_errors: list[str] = []

  if not results_dir.is_dir():
    return fstest_cards, driver_test_cards, ifstest_cards, installer_cards, parse_errors

  for path in sorted(results_dir.glob('*.json'), key=lambda p: p.name):
    try:
      with path.open('r', encoding='utf-8') as f:
        data = json.load(f)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
      parse_errors.append(f'{path.name}: failed to parse JSON ({exc})')
      continue

    if not isinstance(data, dict) or not isinstance(data.get('summary'), dict):
      parse_errors.append(f'{path.name}: missing top-level scorecard object or summary')
      continue

    suite = data.get('suite')
    if suite == 'hlk_ifstest':
      ifstest_cards.append((path.name, data))
    elif suite == 'dokan_driver_test':
      driver_test_cards.append((path.name, data))
    elif suite == 'installer_coexistence':
      installer_cards.append((path.name, data))
    else:
      fstest_cards.append((path.name, data))

  installer_cards.sort(
      key=lambda item: (
          _installer_card_label(item[0], item[1])[0],
          {'PreReboot': 0, 'PostReboot': 1}.get(_installer_card_label(item[0], item[1])[1], 2),
          item[0],
      )
  )
  return fstest_cards, driver_test_cards, ifstest_cards, installer_cards, parse_errors


def _card_label(filename: str, data: dict[str, Any]) -> tuple[str, str]:
  target = str(data.get('target') or '').strip()
  if not target:
    target = Path(filename).stem
  arch = str(data.get('target_arch') or '').strip()
  if not arch:
    os_obj = data.get('os')
    if isinstance(os_obj, dict):
      arch = str(os_obj.get('process_arch') or '').strip()
  return target, (arch or '-')


def _collect_card_diagnostics(
    suite_label: str,
    filename: str,
    data: dict[str, Any],
) -> list[str]:
  target, arch = _card_label(filename, data)
  tests = data.get('tests')
  tests_list = tests if isinstance(tests, list) else []

  fails = [t for t in tests_list if isinstance(t, dict) and t.get('outcome') == 'FAIL']
  xpasses = [t for t in tests_list if isinstance(t, dict) and t.get('outcome') == 'XPASS']
  raw_incomplete = data.get('incomplete_groups')
  incomplete = [str(g) for g in raw_incomplete] if isinstance(raw_incomplete, list) else []
  raw_missing = data.get('missing_groups')
  missing = [str(g) for g in raw_missing] if isinstance(raw_missing, list) else []
  raw_malformed = data.get('malformed_blocks')
  malformed = [str(m) for m in raw_malformed] if isinstance(raw_malformed, list) else []
  raw_unobserved = data.get('unobserved_xfails')
  unobserved = [str(u) for u in raw_unobserved] if isinstance(raw_unobserved, list) else []
  exit_code = _as_int(data.get('exit_code'), 0)
  native_exit_code = _as_int(data.get('native_exit_code'), 0)

  if not fails and not xpasses and not incomplete and not missing and not malformed and not unobserved and exit_code == 0 and native_exit_code == 0:
    return []

  lines: list[str] = [f'#### {_escape_md_inline(suite_label)}: `{_escape_md_inline(target)}` ({_escape_md_inline(arch)})']
  if native_exit_code != 0:
    lines.append(f'- Native process exited with code `{native_exit_code}`.')
  if exit_code == 2 and _as_int(data.get('summary', {}).get('total')) == 0:
    lines.append('- Exited with code `2` (zero parsed test results).')
  elif (
      exit_code != 0
      and native_exit_code == 0
      and not fails
      and not xpasses
      and not incomplete
      and not missing
      and not malformed
      and not (exit_code == 3 and unobserved)
  ):
    lines.append(f'- Exited with code `{exit_code}`.')

  for t in fails:
    tid = _escape_md_inline(str(t.get('id') or '<unknown>'))
    tags: list[str] = []
    if t.get('unmaskable'):
      tags.append('unmaskable')
    if t.get('status_mismatch'):
      exp = t.get('expected_statuses')
      if isinstance(exp, list) and exp:
        tags.append(f"status mismatch; expected {', '.join(str(x) for x in exp)}")
      else:
        tags.append('status mismatch')
    if t.get('variant_mismatch'):
      exp_v = t.get('expected_variants')
      if isinstance(exp_v, list) and exp_v:
        tags.append(f"variant mismatch; expected {', '.join(str(x) for x in exp_v)}")
      else:
        tags.append('variant mismatch')
    for flag, label in (
        ('fatal_setup', 'fatal setup'),
        ('fatal_teardown', 'fatal teardown'),
        ('exception', 'exception'),
    ):
      if t.get(flag):
        tags.append(label)

    statuses = t.get('statuses')
    non_zero_statuses = (
        [str(s) for s in statuses if str(s) != '00000000']
        if isinstance(statuses, list)
        else []
    )
    status_part = f" [`{', '.join(_escape_md_inline(s) for s in non_zero_statuses)}`]" if non_zero_statuses else ''
    tag_part = f" ({'; '.join(_escape_md_inline(tag) for tag in tags)})" if tags else ''

    diag = ''
    for key in ('diagnostics', 'failure_messages'):
      msgs = t.get(key)
      if isinstance(msgs, list) and msgs:
        first = _escape_md_inline(str(msgs[0]))
        if first:
          diag = f' — {first}'
          break
    lines.append(f'- **FAIL** `{tid}`{status_part}{tag_part}{diag}')

  for t in xpasses:
    tid = _escape_md_inline(str(t.get('id') or '<unknown>'))
    reason = _escape_md_inline(str(t.get('xfail_reason') or ''))
    reason_part = f' — {reason}' if reason else ''
    lines.append(f'- **XPASS** `{tid}`{reason_part}')

  if incomplete:
    joined = ', '.join(f'`{_escape_md_inline(g)}`' for g in incomplete)
    lines.append(f'- **Incomplete groups** (missing `40000006` trailer): {joined}')

  if missing:
    joined = ', '.join(f'`{_escape_md_inline(g)}`' for g in missing)
    lines.append(f'- **Missing expected groups**: {joined}')

  if malformed:
    for msg in malformed:
      lines.append(f'- **Malformed record**: {_escape_md_inline(msg)}')

  if unobserved:
    joined = ', '.join(f'`{_escape_md_inline(u)}`' for u in unobserved)
    lines.append(f'- **Unobserved active baseline entries**: {joined}')

  lines.append('')
  return lines


def _append_gtest_table_section(
    lines: list[str],
    heading: str,
    cards: list[tuple[str, dict[str, Any]]],
) -> None:
  if not cards:
    return
  lines.append(f'### {heading}')
  lines.append('')
  lines.append('| Target | Arch | Mode | Total | Pass | XFail | XPass | Fail | Skip | Score | Result |')
  lines.append('| :--- | :---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |')
  any_xpass_allowed = False
  any_crash_skipped = False
  for fname, data in cards:
    target, arch = _card_label(fname, data)
    mode = str(data.get('mode') or '-')
    summary = data['summary']
    total = _as_int(summary.get('total'))
    xpass_allowed = _as_int(summary.get('xpass_allowed'))
    pass_col = _as_int(summary.get('pass')) + xpass_allowed
    xfail = _as_int(summary.get('xfail'))
    crash_skipped = _as_int(summary.get('crash_skipped'))
    xpass = _as_int(summary.get('xpass'))
    fail = _as_int(summary.get('fail'))
    skip = _as_int(summary.get('skip'))
    score = _format_score(summary.get('score_pct'))
    result = _format_result(
        data.get('exit_code'),
        summary,
        xpass_policy=str(data.get('xpass_policy') or ''),
    )
    any_xpass_allowed = any_xpass_allowed or (xpass_allowed > 0)
    any_crash_skipped = any_crash_skipped or (crash_skipped > 0)
    lines.append(
        f'| `{_escape_md_cell(target)}` | {_escape_md_cell(arch)} | {_escape_md_cell(mode)} '
        f'| {total} | {pass_col} | {xfail} | {xpass} | {fail} | {skip} | {score} | {_escape_md_cell(result)} |'
    )
  notes: list[str] = []
  if any_xpass_allowed:
    notes.append('`Pass` includes `xpass_allowed`')
  if any_crash_skipped:
    notes.append('`XFail` includes `crash_skipped`')
  if notes:
    lines.append('')
    lines.append(f"_{'; '.join(notes)}._")
  lines.append('')


def _installer_card_label(filename: str, data: dict[str, Any]) -> tuple[str, str, str]:
  scenario = str(data.get('scenario') or '').strip() or Path(filename).stem
  phase = str(data.get('phase') or '').strip() or '-'
  arch = str(data.get('arch') or '').strip() or '-'
  return scenario, phase, arch


def _collect_installer_diagnostics(
    filename: str,
    data: dict[str, Any],
) -> list[str]:
  scenario, phase, arch = _installer_card_label(filename, data)
  checks = data.get('checks')
  checks_list = checks if isinstance(checks, list) else []
  fails = [c for c in checks_list if isinstance(c, dict) and c.get('status') == 'FAIL']
  raw_exit = data.get('exit_code')
  exit_code = _as_int(raw_exit, 0)
  if not fails and exit_code == 0 and isinstance(raw_exit, int) and not isinstance(raw_exit, bool):
    return []

  lines: list[str] = [
      f'#### Installer & Coexistence: `{_escape_md_inline(scenario)}` '
      f'({_escape_md_inline(phase)}, {_escape_md_inline(arch)})'
  ]
  if not fails:
    if not isinstance(raw_exit, int) or isinstance(raw_exit, bool):
      lines.append('- Missing or non-integer `exit_code`.')
    else:
      lines.append(f'- Exited with code `{exit_code}`.')
  for c in fails:
    name = _escape_md_inline(str(c.get('name') or '<unknown>'))
    detail = _escape_md_inline(str(c.get('detail') or ''))
    detail_part = f' — {detail}' if detail else ''
    lines.append(f'- **FAIL** `{name}`{detail_part}')
  lines.append('')
  return lines


def _append_installer_table_section(
    lines: list[str],
    cards: list[tuple[str, dict[str, Any]]],
) -> None:
  if not cards:
    return
  lines.append('### Installer & Coexistence')
  lines.append('')
  lines.append('| Scenario | Phase | Arch | Total | Pass | Fail | Skip | Result |')
  lines.append('| :--- | :---: | :---: | ---: | ---: | ---: | ---: | :--- |')
  for fname, data in cards:
    scenario, phase, arch = _installer_card_label(fname, data)
    summary = data['summary']
    total = _as_int(summary.get('total'))
    passed = _as_int(summary.get('pass'))
    fail = _as_int(summary.get('fail'))
    skipped = _as_int(summary.get('skipped'))
    result = _format_result(data.get('exit_code'), summary)
    lines.append(
        f'| `{_escape_md_cell(scenario)}` | {_escape_md_cell(phase)} | {_escape_md_cell(arch)} '
        f'| {total} | {passed} | {fail} | {skipped} | {_escape_md_cell(result)} |'
    )
  lines.append('')


def render_summary_markdown(results_dir: Path, title: str) -> str:
  """Renders a GitHub-Flavored Markdown summary for all scorecards in results_dir."""
  fstest_cards, driver_test_cards, ifstest_cards, installer_cards, parse_errors = _load_scorecards(results_dir)
  lines: list[str] = [f'## {_escape_md_inline(title)}', '']

  if not fstest_cards and not driver_test_cards and not ifstest_cards and not installer_cards and not parse_errors:
    lines.append('_No test scorecard JSON files were found._')
    lines.append('')
    return '\n'.join(lines)

  _append_gtest_table_section(lines, 'dokan_fstest', fstest_cards)
  _append_gtest_table_section(lines, 'dokan_driver_test', driver_test_cards)
  _append_installer_table_section(lines, installer_cards)

  if ifstest_cards:
    lines.append('### HLK IFSTest')
    lines.append('')
    lines.append('| Target | Arch | Policy | Total | Pass | XFail | XPass | Fail | Score | Result |')
    lines.append('| :--- | :---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |')
    any_ifs_xpass_allowed = False
    for fname, data in ifstest_cards:
      target, arch = _card_label(fname, data)
      failure_policy = str(data.get('failure_policy') or 'enforce')
      xpass_policy = str(data.get('xpass_policy') or 'fail')
      policy = f'{failure_policy}/{xpass_policy}'
      summary = data['summary']
      total = _as_int(summary.get('total'))
      xpass_allowed = _as_int(summary.get('xpass_allowed'))
      pass_col = _as_int(summary.get('pass')) + xpass_allowed
      xfail = _as_int(summary.get('xfail'))
      xpass = _as_int(summary.get('xpass'))
      fail = _as_int(summary.get('fail'))
      score = _format_score(summary.get('score_pct'))
      if data.get('mode') == 'skipped':
        result = 'SKIPPED'
      else:
        result = _format_result(
            data.get('exit_code'),
            summary,
            failure_policy=failure_policy,
            xpass_policy=xpass_policy,
            filtered_run=bool(data.get('filtered_run')),
            native_exit_code=_as_int(data.get('native_exit_code'), 0),
        )
      any_ifs_xpass_allowed = any_ifs_xpass_allowed or (xpass_allowed > 0)
      lines.append(
          f'| `{_escape_md_cell(target)}` | {_escape_md_cell(arch)} | {_escape_md_cell(policy)} '
          f'| {total} | {pass_col} | {xfail} | {xpass} | {fail} | {score} | {_escape_md_cell(result)} |'
      )
    if any_ifs_xpass_allowed:
      lines.append('')
      lines.append('_`Pass` includes `xpass_allowed`._')
    lines.append('')

  detail_lines: list[str] = []
  for fname, data in fstest_cards:
    detail_lines.extend(_collect_card_diagnostics('dokan_fstest', fname, data))
  for fname, data in driver_test_cards:
    detail_lines.extend(_collect_card_diagnostics('dokan_driver_test', fname, data))
  for fname, data in ifstest_cards:
    detail_lines.extend(_collect_card_diagnostics('HLK IFSTest', fname, data))
  for fname, data in installer_cards:
    detail_lines.extend(_collect_installer_diagnostics(fname, data))
  if parse_errors:
    detail_lines.append('#### Unreadable Scorecards')
    for err in parse_errors:
      detail_lines.append(f'- {_escape_md_inline(err)}')
    detail_lines.append('')

  if detail_lines:
    lines.append('### Diagnostics')
    lines.append('')
    lines.extend(detail_lines)

  return '\n'.join(lines)


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument(
      '--results-dir',
      required=True,
      help='Directory containing VM test JSON scorecards.',
  )
  parser.add_argument(
      '--title',
      default='VM Test Scorecards',
      help='Markdown heading for the emitted summary section.',
  )
  parser.add_argument(
      '--summary-file',
      default='',
      help='Optional file path (e.g. $GITHUB_STEP_SUMMARY) to append Markdown to.',
  )
  args = parser.parse_args(argv)

  markdown = render_summary_markdown(Path(args.results_dir), args.title)
  if args.summary_file:
    summary_path = Path(args.summary_file)
    summary_path.parent.mkdir(parents=True, exist_ok=True)
    with summary_path.open('a', encoding='utf-8') as f:
      f.write(markdown)
      if not markdown.endswith('\n'):
        f.write('\n')
  else:
    sys.stdout.write(markdown)
    if not markdown.endswith('\n'):
      sys.stdout.write('\n')
  return 0


if __name__ == '__main__':
  raise SystemExit(main())
