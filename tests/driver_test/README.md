# Dokan Driver Integration Tests (`tests/driver_test/`)

Standalone C++20 + GoogleTest integration suite for exercising `dokan3.sys`
under Driver Verifier (Pool Tracking, Special Pool, Force IRQL Checking,
Deadlock Detection, and I/O Verification). Unlike `tests/fstest/`, which stays
strictly driver-agnostic, this suite mounts an in-process controllable
`DOKAN_OPERATIONS` filesystem via dynamically loaded `dokan3.dll` and sends raw
FSCTL/IOCTL calls to `\\.\Dokan_3` and mounted volume/disk devices.

## Reuse & Encoding Conventions

- Excluded from `dokan.sln` (matching `tests/fstest/`).
- Reuses `ntfs_helpers` (`tests/fstest/core/`), `fstest_cli_lib` (JSON
  baseline/xfail engine and scorecard), and the pinned GoogleTest and
  `nlohmann/json` definitions from `tests/fstest/deps.json` via
  `add_subdirectory(... EXCLUDE_FROM_ALL)` without compiling `ntfs_suite`,
  `dokan_fstest`, or `fstest_self_test`.
- Compiles the `samples/dokan_memfs` and `samples/dokan_mirror` callback layers
  as `OBJECT` libraries (`dokan_memfs_obj`, `dokan_mirror_obj`) with
  `DOKAN_EXPORTING` and a minimal no-op `spdlog` stub under
  `src/sample_stubs/spdlog` (so the `spdlog` submodule is not required).
  `SampleOpenCancelSuite` forwards their `Dokan*` calls through the dynamically
  loaded `dokan3.dll` table (preserving zero static `dokan3.dll` imports) and
  backs its `dokan_mirror` tests with a temporary directory under `%TEMP%`.
- Built with `/utf-8` (matching `tests/fstest/` and its linked `ntfs_helpers` /
  `fstest_cli_lib` targets, so third-party `<nlohmann/json.hpp>` and shared
  headers stay safe on DBCS code pages); `driver_test`'s own `.h`/`.cpp`
  sources and `baselines/dokan_driver.json` remain pure ASCII (`<= 0x7F`, no
  UTF-8 BOM) per `CONTRIBUTING.md`.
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

Requires an elevated (Administrator) shell for the full suite, `dokan3.sys` and
`dokan3.dll` installed on the machine, and `dokanctl.exe` located in the same
directory as the loaded `dokan3.dll` (used by
`HarnessSmokeTest.DokanCtlVersionListAndPrivateUnloadSmoke`, including
`dokanctl.exe /s`), ideally inside a test VM with
`verifier.exe /standard /driver dokan3.sys`:

```powershell
.\tests\driver_test\build\bin\Release\dokan_driver_test.exe `
  --dokan-dll="$env:DokanLibrary3\dokan3.dll" `
  --baseline=tests\driver_test\baselines\dokan_driver.json `
  --xpass-policy=fail
```

### CLI Flags

- `--dokan-dll=<path>`: explicit path to `dokan3.dll` (defaults to
  `%DokanLibrary3%\dokan3.dll`, then executable directory).
- `--iterations=<N>`: race-loop iterations for `CancelSuite` (oplock cancel race
  is capped at `25`, large-write cancel race at `50`), `NotificationSuite`'s
  watcher-close race (capped at `100`) and same-handle close race (capped at
  `200`),
  `DokanOpenTableSuite.BatchedCancelReadAndCloseReopenNeverDispatchesAfterClose`
  (clamped to `[16, 100]`),
  `TeardownAndMountSuite.MountUnmountRacesArmedPullExpiryTimer` (capped at
  `12`),
  `IoctlSecurityAndBoundsSuite.MountDevLinkCreatedRacesCreateAndQueries`
  (capped at `20`),
  `IoctlSecurityAndBoundsSuite.MountDevLinkCreatedRacesDebugLockAndVolumeGuid`
  (capped at `20`),
  `IoctlSecurityAndBoundsSuite.LargeEventWriteConcurrentDuplicateAndUnmatchedSerial`
  (capped at `4`),
  `IoctlSecurityAndBoundsSuite.LargeEventWriteRacesCancel` (capped at `6`),
  `IoctlSecurityAndBoundsSuite.LargeEventWriteRacesTimeout` (capped at `3`),
  `IoctlSecurityAndBoundsSuite.LargeEventWriteRacesUnmount` (capped at `3`),
  `PagingAndFcbLockSuite.UserModeLockAndCleanupOrderingNeverEnqueuesLockAfterCleanup`
  (clamped to `[1, 50]`, stopping new iterations after the first once
  `min(--timeout-ms, 10000)` ms elapse),
  per-phase round budget for
  `UnloadSuite.NetworkMountUncFailureUnwindsAndAllowsRemount` (floored at
  `1000`, i.e., `max(1000, N)`, with early exit once coverage targets are met;
  skipped unless Driver Verifier Low Resources Simulation `0x4` is active on
  `dokan3.sys`), and file count for
  `PagingAndFcbLockSuite.ByteRangeLockFcbChurn` (uncapped; default `200`).
- `--churn-mounts=<N>`: concurrent volumes during mount churn (default `3`).
- `--churn-rounds=<N>`: rounds per mount-churn worker and `NotificationSuite`
  unmount/close races (`NotificationSuite` caps at `6`; default `5`).
- `--timeout-ms=<N>`: bounded hang-detection timeout in ms (default `15000`).
- `--negative-wait-ms=<N>`: wait window for negative checks in ms (default
  `250`).
- `--unprivileged-user=<name>`: optional local standard account name exercised
  by `IoctlSecurityAndBoundsSuite` `FSCTL_EVENT_RELEASE`,
  `FSCTL_SET_DEBUG_MODE`, and volume control FSCTL authorization checks.
- `--unprivileged-password-env=<var>`: environment variable holding the
  password for `--unprivileged-user` (never passed directly on argv).
- `--rename-iters=<N>`: iterations for `PagingAndFcbLockSuite`'s rename-replace
  FCB lifetime loop and `NotificationSuite`'s rename-notify races (rounded up
  to odd in `NotificationSuite`; default `50`).
- `--baseline=<path>`: path to a `schema_version: 1` JSON baseline manifest
  (such as `tests/driver_test/baselines/dokan_driver.json`).
- `--target=<name>`: target profile inside `--baseline` (auto-selects the sole
  concrete target `dokan_driver` when omitted).
- `--xpass-policy=<fail|warn>`: exit `3` on unexpected pass (`fail`, default)
  or warn and exit `0` (`warn`).
- `--validate-baseline=<path>`: standalone utility mode validating a baseline
  manifest against all compiled test IDs (exits `0` or `2` without loading
  `dokan3.dll`).
- `--json-out=<path>`: write a structured `schema_version: 1` JSON scorecard
  (`"suite": "dokan_driver_test"`).
- `--verbose`: print full failure traces for expected `XFAIL` tests.
- `--helper=<mode>`: standalone helper entrypoint (exits before GTest init and
  skips default `DokanRuntime` loading of `dokan3.dll`; individual helpers such
  as `--helper=init-lifecycle` may load `dokan3.dll` explicitly). Helpers
  launched via `ChildHelperProcess` are bound to a kill-on-close Job Object,
  while output-capturing helpers such as `--helper=init-lifecycle` run via
  `RunConsoleCommand` (bounded wait with `TerminateProcess` on timeout, without
  a Job Object). Also used for CI post-unload inspection via
  `--helper=list-nt-dir --dir=<nt_path>` (consumed by
  `scripts/ci/vm/run_guest_tests.ps1`).
- All remaining flags (such as `--gtest_filter`, `--gtest_repeat`, and
  `--gtest_output`) are forwarded to GoogleTest; unrecognized arguments exit
  with code `2`.

### Known Issues & Baseline Maintenance

Known driver or OS-specific defects are tracked in
[`baselines/dokan_driver.json`](baselines/dokan_driver.json) and cataloged in
[`KNOWN_ISSUES.md`](KNOWN_ISSUES.md) (`GAP-XX` IDs in this directory are scoped
to `tests/driver_test/`, independent of `tests/fstest/CONFORMANCE_GAPS.md`)
instead of GTest `DISABLED_` prefixes, so every non-`skip_crash` regression
still executes in CI and fails with exit `3` (`XPASS`) once fixed. After editing
`baselines/dokan_driver.json`, sync and validate:

```sh
python3 tests/driver_test/scripts/check_known_issues.py --sync
python3 tests/driver_test/scripts/check_known_issues.py --self-test
```

## Adding Suites (Extension Hooks)

Drop a new `src/suites/<name>_test.cpp` file and append it to
`DRIVER_TEST_SUITE_SOURCES` in `tests/driver_test/CMakeLists.txt`. Helper child
modes self-register via `ScopedHelperRegistration`. Planned follow-up areas
that fit directly onto the existing harness seams include:

- Wire-ABI framing validation and Win32 (`-Platform Win32`) WoW64 helper checks
  (`RawDriverSession` + `ChildHelperProcess`).
- Direct-MDL data-path reply validation (`RawDriverSession` custom
  `SerialNumber` framing and overlapped cancellation).
- Pre-queue byte-range lock checks and VCB/DCB/VPB teardown lifecycle suites
  (`CallbackGate` + `ScopedMount`).
