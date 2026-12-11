#!/usr/bin/env python3
"""Mechanical hygiene and layering checks for the Dokan kernel driver (sys/).

Enforces:
  1. Pure-C11 Layer 1 include and token firewall under sys/core/.
  2. Self-containment of sys/public.h (no local quoted #include directives).
  3. Pure ASCII (<= 0x7F), zero UTF-8 BOM, and LF-only line endings in
     sys/**/*.{c,h} (inspects working-tree bytes; intended for LF checkouts /
     Linux CI).
  4. Default compile-time feature toggles (= 1) and overridable /WX property in
     sys/dokan.h and sys/sys.vcxproj.
  5. 1:1 source/header manifest parity across sys/**/*.{c,h}, sys/sys.vcxproj,
     and sys/sys.vcxproj.filters.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
from pathlib import Path
import re
import sys
import tempfile
import xml.etree.ElementTree as ET

_MSBUILD_NS = {'ms': 'http://schemas.microsoft.com/developer/msbuild/2003'}

_ALLOWED_CORE_SYSTEM_HEADERS: frozenset[str] = frozenset({
    'stdbool.h',
    'stddef.h',
})
_ALLOWED_CORE_TYPES_HEADERS: frozenset[str] = _ALLOWED_CORE_SYSTEM_HEADERS | {
    'stdint.h',
}

_EXCLUDED_SYS_DIRS: frozenset[str] = frozenset({
    'ARM64',
    'Debug',
    'Release',
    'Win32',
    'tools',
    'x64',
})
_GENERATED_SYS_FILES: frozenset[str] = frozenset({'dokanfs_msg.h'})

_FORBIDDEN_CORE_TOKEN_RE = re.compile(
    r'\b(?:'
    r'WCHAR|PWCHAR|LPWSTR|LPCWSTR|PWSTR|PCWSTR|wchar_t|'
    r'UNICODE_STRING|PUNICODE_STRING|NTSTATUS|KIRQL|IRP|PIRP|'
    r'ERESOURCE|KSPIN_LOCK|KQUEUE|EX_RUNDOWN_REF'
    r')\b'
)
_INCLUDE_RE = re.compile(
    r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"]+)[>"]', re.MULTILINE
)
_LOCAL_INCLUDE_RE = re.compile(
    r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.MULTILINE
)

_C_LEXER_RE = re.compile(
    r'//[^\n]*'
    r'|/\*[\s\S]*?\*/'
    r'|(?P<wide>(?<![A-Za-z0-9_])L(?:"(?:\\[\s\S]|[^"\\\n])*"|\'(?:\\[\s\S]|[^\'\\\n])*\'))'
    r'|"(?:\\[\s\S]|[^"\\\n])*"'
    r"|'(?:\\[\s\S]|[^'\\\n])*'"
)


def _strip_comments(text: str, *, strip_strings: bool = False) -> str:
  """Replaces C comments (and optionally string literals) preserving newlines."""

  def _replace(match: re.Match[str]) -> str:
    token = match.group(0)
    is_literal = match.group('wide') is not None or token.startswith(('"', "'"))
    if is_literal and not strip_strings:
      return token
    newlines = token.count('\n')
    return '\n' * newlines if newlines else ' '

  return _C_LEXER_RE.sub(_replace, text)


def _find_wide_literals(text: str) -> list[int]:
  """Returns 1-based line numbers of wide L\"...\" / L'...' literals outside comments."""
  lines: list[int] = []
  for match in _C_LEXER_RE.finditer(text):
    if match.group('wide') is not None:
      lines.append(_line_number(text, match.start()))
  return lines


def _line_number(text: str, offset: int) -> int:
  return text.count('\n', 0, offset) + 1


def _collect_sys_sources(sys_dir: Path) -> list[Path]:
  """Returns sorted sys/**/*.{c,h} files excluding tools/ and build outputs."""
  results: list[Path] = []
  for path in sys_dir.rglob('*'):
    if not path.is_file() or path.suffix not in ('.c', '.h'):
      continue
    rel = path.relative_to(sys_dir)
    if rel.as_posix() in _GENERATED_SYS_FILES:
      continue
    if any(part in _EXCLUDED_SYS_DIRS for part in rel.parts[:-1]):
      continue
    results.append(path)
  return sorted(results)


def _check_encoding_and_eol(
    sys_dir: Path, files: list[Path], *, check_eol: bool = True
) -> list[str]:
  errors: list[str] = []
  for path in files:
    rel = f'sys/{path.relative_to(sys_dir).as_posix()}'
    raw = path.read_bytes()
    if raw.startswith(b'\xef\xbb\xbf'):
      errors.append(f'{rel}:1: UTF-8 BOM is forbidden in kernel sources')
    if check_eol and b'\r' in raw:
      line = raw[: raw.index(b'\r')].count(b'\n') + 1
      errors.append(f'{rel}:{line}: CRLF/CR line ending found (expected LF)')
    for idx, byte in enumerate(raw):
      if byte >= 0x80:
        line = raw[:idx].count(b'\n') + 1
        errors.append(
            f'{rel}:{line}: non-ASCII byte 0x{byte:02x} (triggers MSVC C4819)'
        )
        break
  return errors


def _check_core_layer(sys_dir: Path) -> list[str]:
  core_dir = sys_dir / 'core'
  if not core_dir.is_dir():
    return ['sys/core: directory missing']
  core_files = sorted(
      p for p in core_dir.rglob('*') if p.is_file() and p.suffix in ('.c', '.h')
  )
  if not core_files:
    return ['sys/core: no .c/.h files found']

  errors: list[str] = []
  for path in core_files:
    rel = f'sys/{path.relative_to(sys_dir).as_posix()}'
    text = path.read_text(encoding='ascii', errors='replace')
    no_comments = _strip_comments(text, strip_strings=False)
    for m in _INCLUDE_RE.finditer(no_comments):
      delim, header = m.group(1), m.group(2)
      line = _line_number(no_comments, m.start())
      if delim == '<':
        allowed_headers = (
            _ALLOWED_CORE_TYPES_HEADERS
            if path.name == 'core_types.h'
            else _ALLOWED_CORE_SYSTEM_HEADERS
        )
        if header not in allowed_headers:
          hint = (
              'route fixed-width integer types through "core_types.h"'
              if header == 'stdint.h'
              else 'Layer 1 must stay WDK/Win32-free pure C11'
          )
          errors.append(
              f'{rel}:{line}: forbidden system header <{header}> in sys/core/ '
              f'({hint})'
          )
      else:
        if '/' in header or '\\' in header or '..' in header:
          errors.append(
              f'{rel}:{line}: forbidden relative/parent include "{header}" '
              'in sys/core/'
          )
        elif not (core_dir / header).is_file():
          errors.append(
              f'{rel}:{line}: local include "{header}" not found in sys/core/'
          )

    for line in _find_wide_literals(text):
      errors.append(
          f'{rel}:{line}: wide string/char literal is forbidden in sys/core/ '
          '(use uint16_t arrays)'
      )

    code_only = _strip_comments(text, strip_strings=True)
    for m in _FORBIDDEN_CORE_TOKEN_RE.finditer(code_only):
      line = _line_number(code_only, m.start())
      errors.append(
          f'{rel}:{line}: forbidden Windows/WDK type token {m.group(0)!r} in '
          'sys/core/ (use C11 fixed-width types such as uint16_t)'
      )
  return errors


def _check_public_h(sys_dir: Path) -> list[str]:
  public_h = sys_dir / 'public.h'
  if not public_h.is_file():
    return ['sys/public.h: file missing']
  text = _strip_comments(
      public_h.read_text(encoding='ascii', errors='replace'),
      strip_strings=False,
  )
  errors: list[str] = []
  for m in _LOCAL_INCLUDE_RE.finditer(text):
    line = _line_number(text, m.start())
    errors.append(
        f'sys/public.h:{line}: local include "{m.group(1)}" breaks header '
        'self-containment'
    )
  return errors


def _check_feature_toggle_defaults(sys_dir: Path) -> list[str]:
  errors: list[str] = []
  dokan_h = sys_dir / 'dokan.h'
  if not dokan_h.is_file():
    errors.append('sys/dokan.h: file missing')
  else:
    text = _strip_comments(
        dokan_h.read_text(encoding='ascii', errors='replace'),
        strip_strings=False,
    )
    for macro in ('DOKAN_ENABLE_NETWORK_FS', 'DOKAN_ENABLE_OPTIONAL_FSCTLS'):
      pat = re.compile(
          rf'^[ \t]*#[ \t]*ifndef[ \t]+{macro}[ \t]*\n'
          rf'[ \t]*#[ \t]*define[ \t]+{macro}[ \t]+1\b',
          re.MULTILINE,
      )
      if not pat.search(text):
        errors.append(
            f'sys/dokan.h: expected #ifndef {macro} / #define {macro} 1 default'
        )

  vcxproj = sys_dir / 'sys.vcxproj'
  if not vcxproj.is_file():
    errors.append('sys/sys.vcxproj: file missing')
    return errors

  root = ET.parse(vcxproj).getroot()
  for prop, expected in (
      ('DOKAN_ENABLE_NETWORK_FS', '1'),
      ('DOKAN_ENABLE_OPTIONAL_FSCTLS', '1'),
      ('DOKAN_TREAT_WARNING_AS_ERROR', 'false'),
  ):
    elems = root.findall(f'.//ms:PropertyGroup/ms:{prop}', _MSBUILD_NS)
    if not elems or (elems[0].text or '').strip() != expected:
      errors.append(
          f'sys/sys.vcxproj: expected <{prop}> defaulting to {expected!r}'
      )

  werror_elems = root.findall(
      './/ms:ItemDefinitionGroup/ms:ClCompile/ms:TreatWarningAsError',
      _MSBUILD_NS,
  )
  if not werror_elems:
    errors.append('sys/sys.vcxproj: missing <TreatWarningAsError> metadata')
  else:
    for el in werror_elems:
      val = (el.text or '').strip()
      if val != '$(DOKAN_TREAT_WARNING_AS_ERROR)':
        errors.append(
            'sys/sys.vcxproj: <TreatWarningAsError> must reference '
            f'$(DOKAN_TREAT_WARNING_AS_ERROR), got {val!r}'
        )
  return errors


def _read_vcxproj_sources(xml_path: Path) -> tuple[set[str], set[str]]:
  root = ET.parse(xml_path).getroot()
  by_tag: dict[str, set[str]] = {'ClCompile': set(), 'ClInclude': set()}
  for tag, entries in by_tag.items():
    for el in root.findall(f'.//ms:{tag}', _MSBUILD_NS):
      inc = el.attrib.get('Include', '').replace('\\', '/').strip()
      if inc:
        entries.add(inc)
  return by_tag['ClCompile'], by_tag['ClInclude']


def _check_project_manifest_parity(
    sys_dir: Path, files: list[Path]
) -> list[str]:
  errors: list[str] = []
  disk_c = {p.relative_to(sys_dir).as_posix() for p in files if p.suffix == '.c'}
  disk_h = {p.relative_to(sys_dir).as_posix() for p in files if p.suffix == '.h'}
  for proj_name in ('sys.vcxproj', 'sys.vcxproj.filters'):
    proj_path = sys_dir / proj_name
    if not proj_path.is_file():
      errors.append(f'sys/{proj_name}: file missing')
      continue
    proj_c, proj_h = _read_vcxproj_sources(proj_path)
    for tag, disk_set, proj_set in (
        ('ClCompile', disk_c, proj_c),
        ('ClInclude', disk_h, proj_h),
    ):
      for missing in sorted(disk_set - proj_set):
        errors.append(f'sys/{proj_name}: missing {tag} entry sys/{missing}')
      for extra in sorted(proj_set - disk_set):
        errors.append(
            f'sys/{proj_name}: stale/mismatched {tag} entry {extra}'
        )
  return errors


def run_checks(repo_root: Path, *, check_eol: bool = True) -> list[str]:
  sys_dir = repo_root / 'sys'
  if not sys_dir.is_dir():
    return [f'{sys_dir}: sys/ directory missing']
  files = _collect_sys_sources(sys_dir)
  if not files:
    return ['sys: no .c/.h files found']
  errors: list[str] = []
  errors.extend(_check_encoding_and_eol(sys_dir, files, check_eol=check_eol))
  errors.extend(_check_core_layer(sys_dir))
  errors.extend(_check_public_h(sys_dir))
  errors.extend(_check_feature_toggle_defaults(sys_dir))
  errors.extend(_check_project_manifest_parity(sys_dir, files))
  return errors


def _write_minimal_valid_repo(root: Path) -> None:
  sys_dir = root / 'sys'
  core_dir = sys_dir / 'core'
  core_dir.mkdir(parents=True, exist_ok=True)
  (sys_dir / 'public.h').write_text(
      '#ifndef PUBLIC_H_\n#define PUBLIC_H_\n#endif\n', encoding='ascii'
  )
  (sys_dir / 'dokan.h').write_text(
      '#ifndef DOKAN_ENABLE_NETWORK_FS\n'
      '#define DOKAN_ENABLE_NETWORK_FS 1\n'
      '#endif\n'
      '#ifndef DOKAN_ENABLE_OPTIONAL_FSCTLS\n'
      '#define DOKAN_ENABLE_OPTIONAL_FSCTLS 1\n'
      '#endif\n',
      encoding='ascii',
  )
  (core_dir / 'core_types.h').write_text(
      '// Comments mentioning WCHAR and <ntifs.h> are allowed.\n'
      '#include <stdint.h>\n',
      encoding='ascii',
  )
  (core_dir / 'sample.c').write_text(
      '#include "core_types.h"\n'
      'uint16_t dokan_core_ok(uint16_t x) {\n'
      '  const char *label = "drive L";\n'
      "  return (uint16_t)(x + (label[6] == 'L'));\n"
      '}\n',
      encoding='ascii',
  )
  proj_xml = (
      '<?xml version="1.0" encoding="utf-8"?>\n'
      '<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">\n'
      '  <PropertyGroup Label="UserMacros">\n'
      "    <DOKAN_ENABLE_NETWORK_FS Condition=\"'$(DOKAN_ENABLE_NETWORK_FS)' == ''\">1</DOKAN_ENABLE_NETWORK_FS>\n"
      "    <DOKAN_ENABLE_OPTIONAL_FSCTLS Condition=\"'$(DOKAN_ENABLE_OPTIONAL_FSCTLS)' == ''\">1</DOKAN_ENABLE_OPTIONAL_FSCTLS>\n"
      "    <DOKAN_TREAT_WARNING_AS_ERROR Condition=\"'$(DOKAN_TREAT_WARNING_AS_ERROR)' == ''\">false</DOKAN_TREAT_WARNING_AS_ERROR>\n"
      '  </PropertyGroup>\n'
      '  <ItemDefinitionGroup>\n'
      '    <ClCompile>\n'
      '      <TreatWarningAsError>$(DOKAN_TREAT_WARNING_AS_ERROR)</TreatWarningAsError>\n'
      '    </ClCompile>\n'
      '  </ItemDefinitionGroup>\n'
      '  <ItemGroup>\n'
      '    <ClInclude Include="dokan.h" />\n'
      '    <ClInclude Include="public.h" />\n'
      '    <ClInclude Include="core\\core_types.h" />\n'
      '    <ClCompile Include="core\\sample.c" />\n'
      '  </ItemGroup>\n'
      '</Project>\n'
  )
  (sys_dir / 'sys.vcxproj').write_text(proj_xml, encoding='ascii')
  (sys_dir / 'sys.vcxproj.filters').write_text(proj_xml, encoding='ascii')


def _expect_failure(
    mutate: Callable[[Path], object], needle: str, label: str
) -> None:
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    _write_minimal_valid_repo(root)
    mutate(root)
    errs = run_checks(root)
    if not any(needle in e for e in errs):
      raise AssertionError(
          f'Self-test {label!r} expected error containing {needle!r}, '
          f'got: {errs}'
      )


def run_self_tests() -> None:
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    _write_minimal_valid_repo(root)
    # Generated mc header with CRLF and MSBuild output dir must be ignored.
    (root / 'sys/dokanfs_msg.h').write_bytes(b'// generated\r\n')
    (root / 'sys/x64/Release').mkdir(parents=True)
    (root / 'sys/x64/Release/generated.h').write_bytes(b'// build output\r\n')
    errs = run_checks(root)
    if errs:
      raise AssertionError(f'Valid fixture failed hygiene check: {errs}')

  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          '/*\n * License header\n */\n\n#include <ntifs.h>\n',
          encoding='ascii',
      ),
      'sys/core/sample.c:5: forbidden system header <ntifs.h>',
      'core-ntifs-header-exact-line',
  )
  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          '#include <stdint.h>\n', encoding='ascii'
      ),
      'sys/core/sample.c:1: forbidden system header <stdint.h>',
      'core-direct-stdint',
  )
  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          "#include \"core_types.h\"\n"
          "#error it's broken\n"
          "WCHAR c = 0;\n"
          "char q = 'x';\n",
          encoding='ascii',
      ),
      "sys/core/sample.c:3: forbidden Windows/WDK type token 'WCHAR'",
      'core-unterminated-apostrophe-newline',
  )
  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          '#include "../public.h"\n', encoding='ascii'
      ),
      'forbidden relative/parent include',
      'core-parent-include',
  )
  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          '#include "core_types.h"\nWCHAR c = 0;\n', encoding='ascii'
      ),
      "forbidden Windows/WDK type token 'WCHAR'",
      'core-wchar-token',
  )
  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          '#include "core_types.h"\nconst/*comment*/WCHAR c = 0;\n',
          encoding='ascii',
      ),
      "forbidden Windows/WDK type token 'WCHAR'",
      'core-wchar-block-comment-boundary',
  )
  _expect_failure(
      lambda r: (r / 'sys/core/sample.c').write_text(
          '#include "core_types.h"\nconst void *s = L"abc";\n',
          encoding='ascii',
      ),
      'wide string/char literal',
      'core-wide-literal',
  )
  _expect_failure(
      lambda r: (r / 'sys/public.h').write_text(
          '#include "dokan.h"\n', encoding='ascii'
      ),
      'breaks header self-containment',
      'public-local-include',
  )
  _expect_failure(
      lambda r: (r / 'sys/public.h').write_bytes(b'\xef\xbb\xbf// bom\n'),
      'UTF-8 BOM',
      'utf8-bom',
  )
  _expect_failure(
      lambda r: (r / 'sys/public.h').write_bytes(b'// caf\xc3\xa9\n'),
      'non-ASCII byte',
      'non-ascii',
  )
  _expect_failure(
      lambda r: (r / 'sys/public.h').write_bytes(b'// crlf\r\n'),
      'CRLF/CR',
      'crlf',
  )
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    _write_minimal_valid_repo(root)
    (root / 'sys/public.h').write_bytes(b'// crlf\r\n')
    errs = run_checks(root, check_eol=False)
    if errs:
      raise AssertionError(f'check_eol=False should ignore CRLF, got: {errs}')
  _expect_failure(
      lambda r: (r / 'sys/dokan.h').write_text(
          '#ifndef DOKAN_ENABLE_NETWORK_FS\n'
          '#define DOKAN_ENABLE_NETWORK_FS 0\n'
          '#endif\n',
          encoding='ascii',
      ),
      'DOKAN_ENABLE_NETWORK_FS 1',
      'toggle-default-0',
  )
  _expect_failure(
      lambda r: (r / 'sys/sys.vcxproj').write_text(
          (r / 'sys/sys.vcxproj')
          .read_text(encoding='ascii')
          .replace('$(DOKAN_TREAT_WARNING_AS_ERROR)', 'false'),
          encoding='ascii',
      ),
      '$(DOKAN_TREAT_WARNING_AS_ERROR)',
      'hardcoded-werror-false',
  )
  _expect_failure(
      lambda r: (r / 'sys/orphan.c').write_text(
          'int orphan(void) { return 0; }\n', encoding='ascii'
      ),
      'missing ClCompile entry sys/orphan.c',
      'vcxproj-parity',
  )
  _expect_failure(
      lambda r: (r / 'sys/sys.vcxproj').write_text(
          (r / 'sys/sys.vcxproj')
          .read_text(encoding='ascii')
          .replace(
              '<ClCompile Include="core\\sample.c" />',
              '<ClInclude Include="core\\sample.c" />',
          ),
          encoding='ascii',
      ),
      'missing ClCompile entry sys/core/sample.c',
      'vcxproj-tag-mismatch',
  )
  print('sys/tools/ci_hygiene_check.py self-tests passed.')


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument(
      '--repo-root',
      type=Path,
      default=Path(__file__).resolve().parents[2],
      help='Path to the dokany repository root.',
  )
  parser.add_argument(
      '--skip-eol',
      action='store_true',
      help=(
          'Skip working-tree CRLF/CR checks (useful on Windows checkouts with '
          'core.autocrlf=true; CI always enforces LF).'
      ),
  )
  parser.add_argument(
      '--self-test',
      action='store_true',
      help='Run built-in positive and negative unit tests.',
  )
  args = parser.parse_args(argv)

  if args.self_test:
    run_self_tests()
    return 0

  errors = run_checks(args.repo_root.resolve(), check_eol=not args.skip_eol)
  if errors:
    for err in errors:
      print(f'ERROR: {err}', file=sys.stderr)
    return 1
  print('sys/ hygiene checks passed.')
  return 0


if __name__ == '__main__':
  raise SystemExit(main())
