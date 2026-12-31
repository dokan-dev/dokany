#!/usr/bin/env python3
"""Verifies export parity across dokan.def, dokan.h, dokanc.h, and binaries.

Checks that:
  1. ``dokan/dokan.def`` has no UTF-8 BOM, ends with a trailing newline (and has
     no CR bytes when ``--strict-lf`` is passed), contains only valid unique
     export entries (bare public names or ``<name> PRIVATE``), and lists the
     exact expected public and ``PRIVATE`` counts.
  2. Public exports in ``dokan/dokan.def`` match ``DOKANAPI`` declarations in
     ``dokan/dokan.h`` 1:1 (25 functions).
  3. ``PRIVATE`` exports in ``dokan/dokan.def`` match ``DOKANAPI`` declarations
     in ``dokan/dokanc.h`` and ``EXPECTED_PRIVATE_EXPORTS`` 1:1 (6 functions).
  4. Removed/internal symbols (``DokanUseStdErr``, ``DokanDebugMode``,
     ``DokanMountPointsCleanUp``) appear in none of those sets.
  5. For each optional ``--pair ARCH LIB DLL`` (Windows builds), runs
     ``dumpbin /nologo /exports`` and asserts ``dokan3.lib`` contains the exact
     public set and ``dokan3.dll`` contains the exact public + ``PRIVATE`` set
     with zero unnamed ordinal-only exports.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys

EXPECTED_PUBLIC_COUNT = 25
EXPECTED_PRIVATE_EXPORTS: frozenset[str] = frozenset({
    'DokanServiceInstall',
    'DokanServiceDelete',
    'DokanNetworkProviderInstall',
    'DokanNetworkProviderUninstall',
    'DokanSetDebugMode',
    'DokanDriverUnload',
})
FORBIDDEN_EXPORTS: frozenset[str] = frozenset({
    'DokanUseStdErr',
    'DokanDebugMode',
    'DokanMountPointsCleanUp',
})
VALID_ARCHS: frozenset[str] = frozenset({'Win32', 'x64', 'ARM64'})

_IDENT_RE = re.compile(r'^[A-Za-z_][A-Za-z0-9_]*$')
_WIN32_STDCALL_RE = re.compile(r'^_([A-Za-z_][A-Za-z0-9_]*)@\d+$')
_DOKANAPI_DECL_RE = re.compile(r'\bDOKANAPI\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(')
_C_TOKEN_RE = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
    re.DOTALL,
)
_PREPROC_RE = re.compile(r'^[ \t]*#(?:[^\n\\]|\\(?:\n|.))*', re.MULTILINE)
_DEF_SECTION_KEYWORDS: frozenset[str] = frozenset({
    'NAME',
    'LIBRARY',
    'DESCRIPTION',
    'STACKSIZE',
    'SECTIONS',
    'EXPORTS',
    'VERSION',
    'HEAPSIZE',
    'STUB',
})
_DLL_NUM_FUNCS_RE = re.compile(r'^\s*(\d+)\s+number of functions\s*$', re.M)
_DLL_NUM_NAMES_RE = re.compile(r'^\s*(\d+)\s+number of names\s*$', re.M)
_DLL_HEADER_RE = re.compile(r'^\s*ordinal\s+hint\s+RVA\s+name\s*$')
# With an adjacent PDB, dumpbin appends "= <symbol>" and, when /OPT:ICF folds
# an export with a decorated C++ symbol (e.g. operator delete), " (<demangled>)".
_DLL_ROW_RE = re.compile(
    r'^\s*\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)'
    r'(?:\s+=\s+\S+(?:\s+\(.+\))?)?\s*$'
)
_LIB_HEADER_RE = re.compile(r'^\s*ordinal\s+name\s*$')
_LIB_ROW_RE = re.compile(r'^\s*(?:\d+\s+)?(\S+)\s*$')


def _strip_comments_and_literals(text: str) -> str:
  # Match C translation phase 3: replace each comment/literal with one space so
  # adjacent tokens do not glue and multi-line block comments do not split
  # preprocessor directives (//[^\n]* keeps its trailing newline).
  return _C_TOKEN_RE.sub(' ', text)


def parse_header_dokanapi(text: str, label: str) -> set[str]:
  """Extracts unique ``DOKANAPI`` function declarations from a C header."""
  cleaned = _strip_comments_and_literals(text.replace('\r\n', '\n'))
  cleaned = _PREPROC_RE.sub('', cleaned)
  found: set[str] = set()
  for match in _DOKANAPI_DECL_RE.finditer(cleaned):
    name = match.group(1)
    if name in found:
      raise ValueError(f'Duplicate DOKANAPI declaration {name!r} in {label}')
    found.add(name)
  return found


def parse_def_bytes(
    raw: bytes, label: str, *, strict_lf: bool = False
) -> tuple[set[str], set[str]]:
  """Parses ``dokan.def`` into ``(public_exports, private_exports)``."""
  if raw.startswith(b'\xef\xbb\xbf'):
    raise ValueError(f'UTF-8 BOM not allowed in {label}')
  if strict_lf and b'\r' in raw:
    raise ValueError(f'CR/CRLF line endings not allowed in {label}')
  if not raw.endswith(b'\n'):
    raise ValueError(f'Missing trailing newline in {label}')
  try:
    text = raw.decode('ascii')
  except UnicodeDecodeError as exc:
    raise ValueError(f'Non-ASCII byte in {label}: {exc}') from exc

  in_exports = False
  saw_library = False
  public: set[str] = set()
  private: set[str] = set()
  for lineno, raw_line in enumerate(text.splitlines(), start=1):
    line = raw_line.split(';', 1)[0].strip()
    if not line:
      continue
    parts = line.split()
    head_upper = parts[0].upper()
    if not in_exports:
      if head_upper == 'LIBRARY' and len(parts) == 2 and parts[1] == 'dokan3':
        saw_library = True
      elif head_upper == 'EXPORTS' and len(parts) == 1:
        in_exports = True
      else:
        raise ValueError(f'{label}:{lineno}: unexpected header line {line!r}')
      continue

    if head_upper in _DEF_SECTION_KEYWORDS:
      raise ValueError(f'{label}:{lineno}: unexpected section {line!r}')
    if len(parts) not in (1, 2) or not _IDENT_RE.match(parts[0]):
      raise ValueError(f'{label}:{lineno}: unsupported export entry {line!r}')
    name = parts[0]
    if len(parts) == 2 and parts[1] != 'PRIVATE':
      raise ValueError(
          f'{label}:{lineno}: unsupported export modifier {parts[1]!r}'
      )
    if name in public or name in private:
      raise ValueError(f'{label}:{lineno}: duplicate export {name!r}')
    if len(parts) == 2:
      private.add(name)
    else:
      public.add(name)

  if not saw_library:
    raise ValueError(f'{label}: missing "LIBRARY dokan3" directive')
  if not in_exports:
    raise ValueError(f'{label}: missing EXPORTS section')
  return public, private


def _format_diff(expected: set[str] | frozenset[str], actual: set[str]) -> str:
  missing = sorted(expected - actual)
  extra = sorted(actual - expected)
  parts: list[str] = []
  if missing:
    parts.append(f'missing={missing}')
  if extra:
    parts.append(f'extra={extra}')
  return ', '.join(parts)


def verify_source_parity(
    def_raw: bytes,
    dokan_h_text: str,
    dokanc_h_text: str,
    *,
    strict_lf: bool = False,
) -> tuple[set[str], set[str]]:
  """Validates ``dokan.def`` against ``dokan.h`` and ``dokanc.h``."""
  def_public, def_private = parse_def_bytes(
      def_raw, 'dokan/dokan.def', strict_lf=strict_lf
  )
  header_public = parse_header_dokanapi(dokan_h_text, 'dokan/dokan.h')
  dokanc_decls = parse_header_dokanapi(dokanc_h_text, 'dokan/dokanc.h')

  all_seen = def_public | def_private | header_public | dokanc_decls
  forbidden_hit = sorted(all_seen & FORBIDDEN_EXPORTS)
  if forbidden_hit:
    raise ValueError(f'Forbidden symbol(s) present: {forbidden_hit}')

  if def_public != header_public:
    raise ValueError(
        'dokan.def public exports != dokan.h DOKANAPI declarations: '
        + _format_diff(header_public, def_public)
    )
  if len(def_public) != EXPECTED_PUBLIC_COUNT:
    raise ValueError(
        f'Expected {EXPECTED_PUBLIC_COUNT} public exports, '
        f'found {len(def_public)}'
    )
  if def_private != EXPECTED_PRIVATE_EXPORTS:
    raise ValueError(
        'dokan.def PRIVATE exports mismatch: '
        + _format_diff(EXPECTED_PRIVATE_EXPORTS, def_private)
    )
  if dokanc_decls != EXPECTED_PRIVATE_EXPORTS:
    raise ValueError(
        'dokanc.h DOKANAPI declarations mismatch: '
        + _format_diff(EXPECTED_PRIVATE_EXPORTS, dokanc_decls)
    )
  return def_public, def_private


def parse_dumpbin_lib_exports(output: str, arch: str, label: str) -> set[str]:
  """Parses ``dumpbin /nologo /exports`` output for an import ``.lib``."""
  if arch not in VALID_ARCHS:
    raise ValueError(f'Unsupported architecture {arch!r} for {label}')
  if 'File Type: LIBRARY' not in output:
    raise ValueError(f'{label}: expected "File Type: LIBRARY" in dumpbin output')

  in_table = False
  saw_entry = False
  exports: set[str] = set()
  for raw_line in output.replace('\r\n', '\n').splitlines():
    if not in_table:
      if _LIB_HEADER_RE.match(raw_line):
        in_table = True
      continue
    stripped = raw_line.strip()
    if not stripped:
      if saw_entry:
        break
      continue
    if stripped == 'Summary':
      break
    match = _LIB_ROW_RE.match(raw_line)
    if not match:
      raise ValueError(f'{label}: unexpected dumpbin .lib row {raw_line!r}')
    symbol = match.group(1)
    if arch == 'Win32':
      dec = _WIN32_STDCALL_RE.match(symbol)
      if not dec:
        raise ValueError(
            f'{label}: expected Win32 __stdcall decoration _Name@N, '
            f'got {symbol!r}'
        )
      name = dec.group(1)
    else:
      if not _IDENT_RE.match(symbol):
        raise ValueError(f'{label}: unexpected decorated symbol {symbol!r}')
      name = symbol
    if name in exports:
      raise ValueError(f'{label}: duplicate import-library export {name!r}')
    exports.add(name)
    saw_entry = True

  if not in_table or not saw_entry:
    raise ValueError(f'{label}: no exports parsed from dumpbin .lib output')
  return exports


def parse_dumpbin_dll_exports(output: str, label: str) -> set[str]:
  """Parses ``dumpbin /nologo /exports`` output for a ``.dll``."""
  normalized = output.replace('\r\n', '\n')
  if 'File Type: DLL' not in normalized:
    raise ValueError(f'{label}: expected "File Type: DLL" in dumpbin output')
  funcs_match = _DLL_NUM_FUNCS_RE.search(normalized)
  names_match = _DLL_NUM_NAMES_RE.search(normalized)
  if not funcs_match or not names_match:
    raise ValueError(f'{label}: missing export count headers in dumpbin output')
  num_funcs = int(funcs_match.group(1))
  num_names = int(names_match.group(1))
  if num_funcs != num_names:
    raise ValueError(
        f'{label}: unnamed/ordinal-only exports detected '
        f'(functions={num_funcs}, names={num_names})'
    )

  in_table = False
  saw_entry = False
  exports: set[str] = set()
  for raw_line in normalized.splitlines():
    if not in_table:
      if _DLL_HEADER_RE.match(raw_line):
        in_table = True
      continue
    stripped = raw_line.strip()
    if not stripped:
      if saw_entry:
        break
      continue
    if stripped == 'Summary':
      break
    match = _DLL_ROW_RE.match(raw_line)
    if not match:
      raise ValueError(f'{label}: unexpected dumpbin .dll row {raw_line!r}')
    name = match.group(1)
    if name == '[NONAME]' or not _IDENT_RE.match(name):
      raise ValueError(f'{label}: invalid DLL export name {name!r}')
    if name in exports:
      raise ValueError(f'{label}: duplicate DLL export {name!r}')
    exports.add(name)
    saw_entry = True

  if not in_table or len(exports) != num_names:
    raise ValueError(
        f'{label}: parsed {len(exports)} DLL exports, expected {num_names}'
    )
  return exports


def _run_dumpbin(dumpbin_exe: str, target: Path) -> str:
  if not target.is_file():
    raise ValueError(f'Binary not found: {target}')
  proc = subprocess.run(
      [dumpbin_exe, '/nologo', '/exports', str(target)],
      capture_output=True,
      text=True,
      encoding='utf-8',
      errors='replace',
      check=False,
  )
  if proc.returncode != 0:
    raise ValueError(
        f'dumpbin /exports failed for {target} (exit {proc.returncode}):\n'
        f'{proc.stdout}\n{proc.stderr}'
    )
  return proc.stdout


def verify_binary_pair(
    dumpbin_exe: str,
    arch: str,
    lib_path: Path,
    dll_path: Path,
    expected_public: set[str],
    expected_private: set[str],
) -> None:
  """Verifies one built ``(dokan3.lib, dokan3.dll)`` pair via ``dumpbin``."""
  lib_exports = parse_dumpbin_lib_exports(
      _run_dumpbin(dumpbin_exe, lib_path), arch, f'{arch} {lib_path}'
  )
  dll_exports = parse_dumpbin_dll_exports(
      _run_dumpbin(dumpbin_exe, dll_path), f'{arch} {dll_path}'
  )
  forbidden_bin = sorted((lib_exports | dll_exports) & FORBIDDEN_EXPORTS)
  if forbidden_bin:
    raise ValueError(f'{arch}: forbidden export(s) in binary: {forbidden_bin}')
  if lib_exports != expected_public:
    raise ValueError(
        f'{arch} {lib_path}: import-library exports mismatch: '
        + _format_diff(expected_public, lib_exports)
    )
  expected_dll = expected_public | expected_private
  if dll_exports != expected_dll:
    raise ValueError(
        f'{arch} {dll_path}: DLL exports mismatch: '
        + _format_diff(expected_dll, dll_exports)
    )


def _assert_raises(fn, substr: str) -> None:
  try:
    fn()
  except ValueError as exc:
    if substr not in str(exc):
      raise AssertionError(
          f'Expected {substr!r} in ValueError, got: {exc}'
      ) from exc
    return
  raise AssertionError(f'Expected ValueError containing {substr!r}')


def run_self_test() -> None:
  """Runs deterministic unit tests for the parsers and parity checks."""
  pub, priv = parse_def_bytes(
      b'LIBRARY\tdokan3\nEXPORTS\n; comment\nDokanInit\n'
      b'DokanSetDebugMode PRIVATE ; ctl\n',
      'ok.def',
      strict_lf=True,
  )
  assert pub == {'DokanInit'} and priv == {'DokanSetDebugMode'}

  _assert_raises(
      lambda: parse_def_bytes(b'LIBRARY dokan3\nEXPORTS\nDokanInit', 'no_lf'),
      'trailing newline',
  )
  _assert_raises(
      lambda: parse_def_bytes(
          b'LIBRARY dokan3\r\nEXPORTS\r\nDokanInit\r\n', 'crlf', strict_lf=True
      ),
      'CRLF',
  )
  # Non-strict mode accepts Windows core.autocrlf checkouts.
  pub_crlf, _ = parse_def_bytes(
      b'LIBRARY dokan3\r\nEXPORTS\r\nDokanInit\r\n', 'crlf', strict_lf=False
  )
  assert pub_crlf == {'DokanInit'}
  _assert_raises(
      lambda: parse_def_bytes(
          b'\xef\xbb\xbfLIBRARY dokan3\nEXPORTS\nDokanInit\n', 'bom'
      ),
      'BOM',
  )
  _assert_raises(
      lambda: parse_def_bytes(
          b'LIBRARY dokan3\nEXPORTS\nDokanInit\nDokanInit PRIVATE\n', 'dup'
      ),
      'duplicate',
  )
  _assert_raises(
      lambda: parse_def_bytes(
          b'LIBRARY dokan3\nEXPORTS\nDokanInit @1\n', 'ord'
      ),
      'modifier',
  )

  hdr = (
      '/* BOOL DOKANAPI FakeComment(void); */\n'
      '// BOOL DOKANAPI FakeLine(void);\n'
      '#define DOKANAPI __stdcall\n'
      '#define FAKE_DECL() \\\n'
      '  BOOL DOKANAPI FakeMacro(VOID); \\\n'
      '  BOOL DOKANAPI FakeMacro2(VOID);\n'
      '#define FAKE_MULTI() /* a\n'
      '  b */ BOOL DOKANAPI FakeMulti(VOID);\n'
      'int DOKANAPI DokanInit(const DOKAN_INIT_OPTIONS *Options);\n'
      'int DOKANAPI\nDokanShutdown(VOID);\n'
      'BOOL DOKANAPI/*sep*/DokanVersion(VOID);\n'
  )
  assert parse_header_dokanapi(hdr, 'h') == {
      'DokanInit',
      'DokanShutdown',
      'DokanVersion',
  }

  x64_lib = (
      'File Type: LIBRARY\n\n     Exports\n\n       ordinal    name\n\n'
      '                  DokanInit\n                  DokanShutdown\n\n'
      '  Summary\n'
  )
  assert parse_dumpbin_lib_exports(x64_lib, 'x64', 'x64.lib') == {
      'DokanInit',
      'DokanShutdown',
  }
  win32_lib = (
      'File Type: LIBRARY\n\n     Exports\n\n       ordinal    name\n\n'
      '                  _DokanInit@4\n                  _DokanShutdown@0\n\n'
      '  Summary\n'
  )
  assert parse_dumpbin_lib_exports(win32_lib, 'Win32', 'w32.lib') == {
      'DokanInit',
      'DokanShutdown',
  }
  _assert_raises(
      lambda: parse_dumpbin_lib_exports(x64_lib, 'Win32', 'bad_w32.lib'),
      '__stdcall',
  )

  dll_ok = (
      'File Type: DLL\n'
      '          3 number of functions\n'
      '          3 number of names\n\n'
      '    ordinal hint RVA      name\n\n'
      '          1    0 00001000 DokanInit = _DokanInit@4\n'
      '          2    1 00001020 DokanSetDebugMode\n'
      '          3    2 00009E70 DokanReleaseMountPointList = '
      '??3@YAXPEAX@Z (void __cdecl operator delete(void *))\n\n'
      '  Summary\n'
  )
  assert parse_dumpbin_dll_exports(dll_ok, 'ok.dll') == {
      'DokanInit',
      'DokanSetDebugMode',
      'DokanReleaseMountPointList',
  }
  dll_noname = dll_ok.replace('3 number of names', '2 number of names')
  _assert_raises(
      lambda: parse_dumpbin_dll_exports(dll_noname, 'noname.dll'),
      'ordinal-only',
  )
  dll_noname_row = dll_ok.replace('DokanSetDebugMode', '[NONAME]')
  _assert_raises(
      lambda: parse_dumpbin_dll_exports(dll_noname_row, 'noname_row.dll'),
      'invalid DLL export name',
  )

  # Forbidden symbol and missing PRIVATE checks in verify_source_parity.
  _assert_raises(
      lambda: verify_source_parity(
          b'LIBRARY dokan3\nEXPORTS\nDokanUseStdErr\n',
          'VOID DOKANAPI DokanUseStdErr(BOOL);\n',
          '',
      ),
      'Forbidden',
  )
  fake_pubs = [f'DokanFn{i}' for i in range(EXPECTED_PUBLIC_COUNT)]
  fake_def = (
      'LIBRARY dokan3\nEXPORTS\n'
      + ''.join(f'{n}\n' for n in fake_pubs)
      + ''.join(f'{n} PRIVATE\n' for n in sorted(EXPECTED_PRIVATE_EXPORTS))
  ).encode('ascii')
  fake_h = ''.join(f'BOOL DOKANAPI {n}(VOID);\n' for n in fake_pubs)
  fake_ch = ''.join(
      f'BOOL DOKANAPI {n}(VOID);\n' for n in sorted(EXPECTED_PRIVATE_EXPORTS)
  )
  verify_source_parity(fake_def, fake_h, fake_ch, strict_lf=True)
  _assert_raises(
      lambda: verify_source_parity(
          fake_def.replace(b'DokanDriverUnload PRIVATE', b'DokanDriverUnload'),
          fake_h,
          fake_ch,
      ),
      'public exports !=',
  )


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument(
      '--repo-root',
      type=Path,
      default=Path(__file__).resolve().parents[2],
      help='Path to the dokany repository root.',
  )
  parser.add_argument(
      '--strict-lf',
      action='store_true',
      help='Reject CR/CRLF line endings in dokan/dokan.def.',
  )
  parser.add_argument(
      '--dumpbin',
      default='',
      help='Path to dumpbin.exe (defaults to searching PATH).',
  )
  parser.add_argument(
      '--pair',
      nargs=3,
      action='append',
      default=[],
      metavar=('ARCH', 'LIB', 'DLL'),
      help='Verify a built (dokan3.lib, dokan3.dll) pair for Win32/x64/ARM64.',
  )
  parser.add_argument(
      '--self-test',
      action='store_true',
      help='Run parser and parity self-tests before checking the repository.',
  )
  args = parser.parse_args(argv)

  try:
    if args.self_test:
      run_self_test()

    root: Path = args.repo_root
    def_raw = (root / 'dokan' / 'dokan.def').read_bytes()
    dokan_h = (root / 'dokan' / 'dokan.h').read_text(encoding='utf-8')
    dokanc_h = (root / 'dokan' / 'dokanc.h').read_text(encoding='utf-8')
    pub, priv = verify_source_parity(
        def_raw, dokan_h, dokanc_h, strict_lf=args.strict_lf
    )
    print(
        f'Source export parity OK: {len(pub)} public + {len(priv)} PRIVATE '
        f'= {len(pub) + len(priv)} exports.'
    )

    if args.pair:
      dumpbin_exe = args.dumpbin or shutil.which('dumpbin.exe') or ''
      if not dumpbin_exe:
        raise ValueError('dumpbin.exe not found; pass --dumpbin <path>')
      for arch, lib_str, dll_str in args.pair:
        verify_binary_pair(
            dumpbin_exe, arch, Path(lib_str), Path(dll_str), pub, priv
        )
        print(
            f'Binary export parity OK ({arch}): '
            f'lib={len(pub)}, dll={len(pub) + len(priv)}.'
        )
  except (OSError, ValueError, AssertionError) as exc:
    print(f'ERROR: {exc}', file=sys.stderr)
    return 1
  return 0


if __name__ == '__main__':
  sys.exit(main())
