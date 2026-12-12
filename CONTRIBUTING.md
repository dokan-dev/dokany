# Contributing to Dokany

Thank you for contributing to Dokan. This guide covers the local build/test
workflow and the C/C++ coding guidelines used across the repository.

## Build & Test Workflow

### Prerequisites

- **Visual Studio 2026** (or 2022) with **Desktop development with C++**,
  Spectre-mitigated libraries, the **Windows SDK**, and the **Windows Driver
  Kit** (or restore WDK NuGet packages:
  `nuget restore sys\packages.config -PackagesDirectory packages`).
- **Python 3** (for `tests/fstest/scripts/check_conformance_docs.py`).
- **LLVM 21 `clang-format`** (and `git-clang-format`, matching the pinned CI
  check on `ubuntu-latest`) for formatting C/C++ diffs, and **LLVM 22+
  `clang-tidy`** (bundled with Visual Studio 2026; older LLVM versions ignore
  or warn on `bugprone-use-after-move.InvalidationFunctions`).

### Local Verification Commands

Before opening or updating a pull request, run the checks relevant to your
changes:

1. **Build `dokan.sln`** (x64, Win32, ARM64) via Visual Studio or
   `.\scripts\build.ps1`.
2. **Build and run `dokan_fstest` self-tests** (`tests/fstest/`):

   ```powershell
   .\scripts\build_fstest.ps1 -Configuration Release -VerifyStaticCrt -WarningsAsErrors
   ```

3. **Build and run `sys/core/` pure-C11 unit tests** (`tests/sys_core/`,
   Linux or Windows; on Windows add `--config Release` / `-C Release`, see
   [`sys/core/README.md`](sys/core/README.md)):

   ```bash
   cmake -S tests/sys_core -B tests/sys_core/build -DSYS_CORE_SANITIZERS=ON
   cmake --build tests/sys_core/build
   ctest --test-dir tests/sys_core/build --output-on-failure
   ```

4. **Validate conformance documentation, baselines, and SPDX headers** whenever
   touching `tests/fstest/`:

   ```bash
   python3 tests/fstest/scripts/check_conformance_docs.py
   ```

5. **Format modified C/C++ lines** against `.clang-format`:

   ```bash
   git clang-format --style=file --extensions c,h,cc,cpp,cxx,hpp,hxx origin/master
   ```

   CI pins LLVM 21. If your default `clang-format` is a different major
   version, add `--binary <path to LLVM 21 clang-format>` (for example
   `--binary clang-format-21` on Ubuntu).

6. **Run `sys/` hygiene checks** when adding, renaming, or editing kernel
   sources or `sys/sys.vcxproj*` (pass `--skip-eol` on Windows checkouts with
   `core.autocrlf=true`; CI enforces LF strictly on Linux):

   ```bash
   python3 sys/tools/ci_hygiene_check.py
   ```

7. **Run CI script unit tests** when modifying CI scripts or workflows:

   ```bash
   ./scripts/ci/test_ci_scripts.sh
   ```

8. **Run `clang-tidy` locally** against `.clang-tidy`:
   - In Visual Studio, enable Clang-Tidy code analysis on edited files (Visual
     Studio discovers the root `.clang-tidy` automatically).
   - For `tests/fstest/`, pass `-CMakeExtraArgs @('-DCMAKE_EXPORT_COMPILE_COMMANDS=ON')`
     to `scripts\build_fstest.ps1` and run `clang-tidy -p tests\fstest\build <file>`.

See [`scripts/ci/README.md`](scripts/ci/README.md) and
[`tests/fstest/README.md`](tests/fstest/README.md) for the full CI matrix and
real-OS VM testing architecture.

### Local Releases

Official releases are built and signed locally on Windows (not in GitHub
Actions) because the EV signing key is held on local maintainer hardware and
Microsoft Hardware Dev Center submission is a manual step. See
[`RELEASING.md`](RELEASING.md) before changing release, signing, WiX, or
Chocolatey scripts, and keep them independent of GitHub Actions.

---

## C/C++ Coding Guidelines

### Formatting (`.clang-format`)

- Formatting follows **`BasedOnStyle: Google`** with **`ColumnLimit: 80`**,
  **`PointerAlignment: Right`**, and **`SortIncludes: Never`**.
- **Never reorder Windows or WDK `#include` blocks.** Headers such as
  `<windows.h>`, `<ntifs.h>`, `<winternl.h>`, `<sddl.h>`, `<dbt.h>`, and
  `<dokan/dokan.h>` have strict inclusion-order dependencies; `SortIncludes:
  Never` is intentional.
- Only format lines touched by your PR (`git clang-format`), avoiding unrelated
  formatting churn in untouched legacy code.

### Static Analysis (`.clang-tidy`)

- The root `.clang-tidy` defines a portable LLVM check set aligned with Google
  C/C++ style (excluding `google-runtime-int` so Win32/WDK `LONG`/`ULONG` types
  stay idiomatic).
- Notable enabled checks include `bugprone-use-after-move` (tracking Windows
  handle/memory invalidation via `CloseHandle`, `LocalFree`, `GlobalFree`, and
  `UnmapViewOfFile` on LLVM 22.1+), `readability-function-cognitive-complexity`
  (threshold `25`), and `google-readability-braces-around-statements`
  (`ShortStatementLines: 2`).
- In CI, pull requests are analyzed by SonarCloud, CodeQL, and MSVC `/W4`
  alongside `Clang-Format`.

### Win32 / WDK Booleans & Control Flow

- Use **`BOOL`** (`TRUE`/`FALSE`) in user-mode Win32 C (`dokan/`,
  `samples/dokan_mirror/`, `dokan_control/`, `dokan_np/`) and **`bool`**
  (`true`/`false`) in C++ for local boolean flags and helpers.
- Use **`BOOLEAN`** for kernel-mode WDK C (`sys/` outside `sys/core/`),
  `[MS-FSCC]`/WDK wire structures, and native NT API signatures
  (`NtQueryDirectoryFile`, `FILE_DISPOSITION_INFORMATION`, etc.). Inside
  portable pure-C11 `sys/core/`, use C11 **`bool`** (`true`/`false`) and
  fixed-width integer types (`sys/core/core_types.h`) with no WDK headers.
- **No boolean-ternary noise:** write `BOOL ok = (flags & BIT) != 0;` rather
  than `(flags & BIT) != 0 ? TRUE : FALSE` (or `(BOOLEAN)(cond)` when assigning
  a `BOOLEAN`).
- **Single-line value ternaries only:** use `cond ? a : b` strictly for short
  value selection on a single line; use `if`/`else` for branching logic or
  multi-line expressions.

### Structure, Macros & Encoding

- **Keep callbacks and entrypoints scannable:** decompose complex sample
  callbacks, IRP dispatchers, and `wmain` into small, single-purpose helpers
  rather than growing monolithic functions past cognitive complexity `25`.
- **Safe multi-statement C macros:** always wrap multi-statement C macros in
  `do { ... } while (0)` so they behave as a single statement inside `if`/`else`
  blocks (enforced by `bugprone-multiple-statement-macro`).
- **Pure-ASCII C/C++ sources:** keep all `.c`, `.h`, `.cpp`, and `.hpp` files
  strictly ASCII (`<= 0x7F`, no UTF-8 BOM). Most `.vcxproj` targets build
  without `/utf-8`, so non-ASCII bytes in comments or code trigger MSVC `C4819`
  on DBCS Windows code pages (enforced in `validate-ci`).

## Pull Request Checklist

- Keep commits focused and clean (rebase/squash fixups before review).
- Reference related issues (`Fixes #NNN` only when fully resolved; `Related
  #NNN` for partial work).
- Ensure CI checks (`Clang-Format`, `Validate CI scripts`, `Build and Test`,
  `CodeQL`, and `SonarCloud`) are green and no new compiler warnings are
  introduced.
