# Dokan Driver Integration Tests (`tests/driver_test/`)

Standalone C++20 + GoogleTest integration suite for exercising `dokan3.sys`
under Driver Verifier (Pool Tracking, Special Pool, Force IRQL Checking,
Deadlock Detection, and I/O Verification). Unlike `tests/fstest/`, which stays
strictly driver-agnostic, this suite mounts an in-process controllable
`DOKAN_OPERATIONS` filesystem via dynamically loaded `dokan3.dll` and sends raw
FSCTL/IOCTL calls to `\\.\Dokan_3` and mounted volume/disk devices.

## Reuse & Encoding Conventions

- Excluded from `dokan.sln` (matching `tests/fstest/`).
- Reuses `ntfs_helpers` (`tests/fstest/core/`) and the pinned GoogleTest version
  from `tests/fstest/deps.json` via `add_subdirectory(... EXCLUDE_FROM_ALL)`
  with `FSTEST_BUILD_CLI=OFF`.
- Built without `/utf-8`; keep every `.h` and `.cpp` file strictly pure ASCII
  (`<= 0x7F`, no UTF-8 BOM).
- Built with static CRT (`/MT`) and dynamic `LoadLibraryExW` loading of
  `dokan3.dll` so it stays independent of the driver build job and adheres to
  the Windows Server 2016 base-OS import allowlist.

## Building

```powershell
.\scripts\build_driver_test.ps1 `
  -Configuration Release `
  -VerifyStaticCrt `
  -WarningsAsErrors
```

Output: `tests\driver_test\build\bin\Release\dokan_driver_test.exe`.

## Running

Requires `dokan3.sys` and `dokan3.dll` installed on the machine (ideally inside
a test VM with `verifier.exe /standard /driver dokan3.sys`):

```powershell
.\tests\driver_test\build\bin\Release\dokan_driver_test.exe `
  --dokan-dll="$env:DokanLibrary3\dokan3.dll"
```

### CLI Flags

- `--dokan-dll=<path>`: explicit path to `dokan3.dll` (defaults to
  `%DokanLibrary3%\dokan3.dll`, then executable directory).
- `--timeout-ms=<N>`: bounded hang-detection timeout in ms (default `15000`).
- `--helper=<mode>`: internal self-re-exec entrypoint for isolated child
  helpers (bound to a kill-on-close Job Object).
- All remaining flags (such as `--gtest_filter`, `--gtest_repeat`, and
  `--gtest_output`) are forwarded to GoogleTest; unrecognized arguments exit
  with code `2`.

## Adding Suites (Extension Hooks)

Drop a new `src/suites/<name>_test.cpp` file and append it to
`DRIVER_TEST_SUITE_SOURCES` in `tests/driver_test/CMakeLists.txt`. Helper child
modes self-register via `ScopedHelperRegistration`. Planned follow-up areas
that fit directly onto the existing harness seams include:

- Pull-queue teardown and alertable worker cancellation (`RawDriverSession`).
- Handle-based I/O racing against concurrent rename (`ControllableFs` keys open
  handles by opaque node ID rather than path).
- Wire-ABI framing validation, keepalive-handle teardown, and Win32 (`-Platform
  Win32`) WoW64 helper checks (`RawDriverSession` + `ChildHelperProcess`).
- Direct-MDL data-path reply validation (`RawDriverSession` custom
  `SerialNumber` framing and overlapped cancellation).
- Pre-queue byte-range lock checks and VCB/DCB/VPB teardown lifecycle suites
  (`CallbackGate` + `ScopedMount`).
