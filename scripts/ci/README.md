# Continuous integration

Dokan's CI is the GitHub Actions workflow
[`.github/workflows/build-and-test.yml`](../../.github/workflows/build-and-test.yml) ("Build and Test").
It runs on pull requests, on pushes to `master`, on a 5-day `schedule:` keep-alive on `master`
(which restores cached VM images to prevent 7-day inactivity eviction without running tests), and on
demand (`workflow_dispatch`, with optional `os` and `crash_selftest` inputs). An in-workflow `changes`
job classifies modified paths into `validate`, `code`, and `bench` outputs:
docs-only changes skip all jobs, CI-test/lint/companion-workflow,
`CHANGELOG.md`, and `KNOWN_ISSUES.md` edits run only `Validate CI scripts`, and
`tests/bench/`
build-source edits (plus `scripts/build_bench.ps1`) run `Validate CI scripts`
and `Build and test dokan_bench` without triggering full Dokan builds or VM
tests, while the final
`CI Gate` (`ci-gate`) aggregator job still reports a clean green check for
branch rulesets. All five path-filtered workflows (`build-and-test.yml`,
`codeql.yml`, `codeql-driver.yml`, `sonarcloud.yml`, and `fstest-ntfs.yml`)
set `cancel-in-progress` only for `pull_request` runs so later `master` pushes
do not abort in-flight builds or scans, and their `changes` job resolves the
`push` diff base via `classify_changes.py --resolve-push-base` to the closest
prior successful `push` run on the branch's first-parent history (failing open
when none can be verified) and unions per-commit first-parent touched paths so
dropped pending runs or reverts after a failed run cannot skip a change. A
companion workflow,
[`.github/workflows/cleanup-pr-caches.yml`](../../.github/workflows/cleanup-pr-caches.yml),
cancels in-flight `pull_request` runs and deletes `refs/pull/<N>/merge` caches
when a same-repo PR is closed or merged (`pull_request: [closed]`), and prunes
superseded `refs/heads/master` caches (keeping the newest per logical family,
or 2 for `fstest-tools-bin`, `driver-test-bin`, and `msys2`, with a 48-hour
access grace window for superseded `vm-image-*` caches and 2 hours for all
other families, deferring `vm-image-*` deletes while any `Build and Test` or
`Benchmark Suite` run is active; `codeql-trap-*` caches are grouped per
language across schema and CLI versions), evicts `vm-image-win11-26h2-*`
caches on `master`
older than 75 days when idle for 2 hours and no `Build and Test` run is active,
and sweeps any remaining closed-PR `refs/pull/<N>/merge` caches (including fork
PRs) after `master` builds complete and on a daily schedule. Kernel driver
static analysis
against Microsoft's WHCP 26H1 CodeQL suites runs in a 2-config matrix (`full`
and minimal `{0,0}` with `DOKAN_ENABLE_NETWORK_FS=0` and
`DOKAN_ENABLE_OPTIONAL_FSCTLS=0`) in
[`.github/workflows/codeql-driver.yml`](../../.github/workflows/codeql-driver.yml)
(`mustfix.qls` blocking + uploaded to GitHub Code Scanning under
`dokan3-whcp-mustfix` and `dokan3-whcp-mustfix-minimal` on same-repo runs, plus
per-config raw `mustfix.qls` and `recommended.qls` SARIF artifacts).
Repository-wide CodeQL (`security-extended`) for `dokan.sln`,
`dokan_wix/WiXCA/`, `tests/fstest/`, `tests/driver_test/`, Python scripts, and
GitHub Actions workflows runs under separate SARIF categories in
[`.github/workflows/codeql.yml`](../../.github/workflows/codeql.yml), while
SonarCloud (`Debug|x64`, covering `dokan.sln` and `dokan_wix/WiXCA/`) runs in
[`.github/workflows/sonarcloud.yml`](../../.github/workflows/sonarcloud.yml).
On-demand side-by-side Dokan v2 vs. v3 vs. NTFS benchmarks run via
[`.github/workflows/benchmark.yml`](../../.github/workflows/benchmark.yml)
(`workflow_dispatch`).

<!-- markdownlint-disable MD013 -->

```text
            ┌────────────────────────────────────┐
            │ Validate CI scripts (Linux)        │  (CI tests + sys/ hygiene; validate)
            ├────────────────────────────────────┤
            │ Build and test dokan_bench (Win)   │  (dokan_bench + self-test; bench)
            ├────────────────────────────────────┤
            │ Test sys/core (Linux, GCC + Clang) │──┐ (ASan + UBSan; gates vm-test-*)
            ├────────────────────────────────────┤  │
            │ Build Debug (Win32/x64/ARM64, Win) │  │ (Debug + minimal /WX + ASan)
            ├────────────────────────────────────┤  │
            │ Build, sign and package (Windows)  │──┼─► DokanSetup-<ver>.exe, dokan-<ver>.zip
            │                                    │──┼─► dokan-msi-packages ─► Smoke-test CMake & Chocolatey
            │                                    │──┼─► dokan-test-payload ─────┐
 push / PR ─┼────────────────────────────────────┤  │                           │ (needs +
            │ Build test tools (Windows)         │──┼─► dokan-fstest-<ver>.zip  │  download-artifact)
            │                                    │──┼─► dokan-test-tools ───────┤
            ├────────────────────────────────────┤  │                           │
            │ Build driver test (Windows)        │──┼─► dokan-driver-test ──────┤
            ├────────────────────────────────────┤  └───────────────────────────┤
            │ Prepare VM image (<os>, ×5 jobs)   │─── per-OS (no barrier) ─────►▼ Test (<os>, shard1|shard2|shard3)
            └────────────────────────────────────┘                            (×15, Linux + QEMU/KVM)
                                                 │ (server2022 only)          Test installer & coexistence
                                                 └──────────────────────────► (server2022, Linux + QEMU/KVM)
                                                                                        │ crash or hang
                                                                                        ▼
                                                                                Find crash dumps
                                                                                        │ if any dump exists
                                                                                        ▼
                                                                         Analyze crash dumps (kd.exe)
```

<!-- markdownlint-enable MD013 -->

## Jobs

<!-- markdownlint-disable MD013 -->

| Job | Runner | What it does |
| :--- | :--- | :--- |
| `Validate CI scripts` | `ubuntu-latest` | Runs `shellcheck` on CI shell scripts, checks non-`/utf-8` C/C++ files are pure ASCII, runs [`sys/tools/ci_hygiene_check.py`](../../sys/tools/ci_hygiene_check.py) (Layer 1 `sys/core/` header/token/wide-literal firewall, `sys/public.h` self-containment, pure ASCII/no-BOM/LF, default `DOKAN_ENABLE_*`/`DOKAN_TREAT_WARNING_AS_ERROR` toggles, and `sys/sys.vcxproj*` manifest parity), and executes [`test_ci_scripts.sh`](test_ci_scripts.sh): [`test_cleanup_pr_caches.py`](test_cleanup_pr_caches.py) (`cleanup-pr-caches.yml` `jq` run matcher, `cleanup` PR-state guard, & `prune-master-caches`), [`test_ifstest_baseline.ps1`](test_ifstest_baseline.ps1) (HLK IFSTest parser, baseline resolver, evaluator, `expected_groups`, `fstest_common.ps1` helpers, PowerShell AST `-t`/`-g`/`$Configs` cross-check, and live scorecard emission), [`test_ci_powershell.ps1`](test_ci_powershell.ps1) (`scripts/ci/install_cygwin.ps1` `Assert-CygwinGpgVerification`, Driver Verifier checks in `vm/provisioning/verifier_helpers.ps1`, the post-shard Driver Verifier & NT-object/`fltmc` unload gate (`Assert-DriverVerifierUnloadedClean`, `Invoke-DokanDriverUnload`, `Wait-DriverVerifierUnloaded`, `Get-NtDirectoryEntries`, `Test-IsDokanObjectName`, `Assert-NoLingeringDokanObjects`, `Assert-FltmcNoLingeringDokan`) & `Import-GuestNativeHelpers` in `vm/run_guest_tests.ps1`, Session-1 trampoline, `collect_guest_diagnostics.ps1 -MissingDumpOnly`, `scripts/run_bench.ps1` helpers, and local-release contract checks for standalone PowerShell scripts, `build_helper.ps1`, `sign.ps1`, and `dokan_wix/dokan.ddf`), [`test_vm_helpers.py`](test_vm_helpers.py) ([`vm/run_with_watchdog.py`](vm/run_with_watchdog.py) & [`vm/write_bench_config.py`](vm/write_bench_config.py)) plus VM boot-retry/idle-watchdog/stall-diagnostics mock-QEMU suites, [`test_classify_changes.py`](test_classify_changes.py) ([`classify_changes.py`](classify_changes.py) `validate`/`code`/`bench`/`sonar`/`driver`/`fstest`/`fstest-build`/`codeql-*` path modes and `--resolve-push-base`), [`test_codeql_sarif.py`](test_codeql_sarif.py) (`codeql-driver.yml`'s SARIF `%SRCROOT%` path normalizer & [`filter_codeql_sarif.py`](filter_codeql_sarif.py)), [`lint_ifstest_baselines.py`](lint_ifstest_baselines.py) (strict RFC 8259 lint & canonical formatting for [`tests/ifstest/baselines/`](../../tests/ifstest/baselines/)), [`check_known_issues.py`](../../tests/driver_test/scripts/check_known_issues.py) (strict JSON/doc sync and zero-`DISABLED_` enforcement for [`tests/driver_test/baselines/dokan_driver.json`](../../tests/driver_test/baselines/dokan_driver.json) and [`KNOWN_ISSUES.md`](../../tests/driver_test/KNOWN_ISSUES.md)), [`test_summarize_vm_results.py`](test_summarize_vm_results.py) (Markdown summary plus live PowerShell and static C++ scorecard contract checks), `sys/tools/ci_hygiene_check.py --self-test`, [`check_dokan_exports.py`](check_dokan_exports.py) (`dokan/dokan.def` vs `dokan/dokan.h`/`dokan/dokanc.h` export parity, strict LF/trailing newline, and `dumpbin /exports` parser self-tests), [`tests/bench/scripts/test_compare_bench.py`](../../tests/bench/scripts/test_compare_bench.py), [`test_bench_baseline.py`](test_bench_baseline.py) ([`tests/bench/v2_baseline.json`](../../tests/bench/v2_baseline.json) schema & `benchmark.yml` pair detection), and [`vm/run_vm_bench.sh`](vm/run_vm_bench.sh) mock-QEMU tests. Skipped on `schedule` and `crash_selftest` runs. |
| `Test sys/core (Linux GCC + Clang ASan/UBSan)` | `ubuntu-latest` | Compiles and runs [`tests/sys_core/`](../../tests/sys_core/) with both GCC and Clang (`-Werror`, `-fsanitize=address,undefined -fno-sanitize-recover=all`, `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`), verifying portable Layer 1 `sys/core/` C11 logic on Linux. Skipped on `schedule` and `crash_selftest` runs. |
| `Build, sign and package` | `windows-2025-vs2026` | [`install_cygwin.ps1`](install_cygwin.ps1) + [`build_and_package.ps1`](build_and_package.ps1): builds Win32/x64/ARM64 and Cygwin + MSYS2 `dokan_fuse`, test-signs with `cert/DokanSign.pfx`, builds the WiX bundle, and verifies `dokan_wix/dokan.ddf` Release CAB inputs exist plus `dokan3.lib`/`dokan3.dll` export parity (`Win32`/`x64`/`ARM64`) via [`check_dokan_exports.py`](check_dokan_exports.py) and `dumpbin /exports`. Publishes direct (`archive: false`) release artifacts `DokanSetup-<version>.exe` and `dokan-<version>.zip` (prefixed `pr-<N>-` on pull requests), `dokan-test-payload`, and (outside `crash_selftest`) `dokan-msi-packages` (`Dokan_x64.msi` and `Dokan_ARM64.msi`). |
| `Smoke-test CMake & Chocolatey packages` | `windows-2025-vs2026` | Runs after `Build, sign and package` in parallel with the VM jobs (off the VM critical path). Downloads `dokan-msi-packages` to `dokan_wix/bin`, smoke-tests [`tests/packaging/test_cmake_config.ps1`](../../tests/packaging/test_cmake_config.ps1) (`-TestFuse`) against an `msiexec /a` administrative extract of `Dokan_x64.msi`, and packs + verifies `dokany3.<version>.nupkg` via [`chocolatey/package.ps1`](../../chocolatey/package.ps1). Skipped on `schedule` and `crash_selftest` runs. |
| `Build Debug (Win32, x64, ARM64)` | `windows-2025-vs2026` | Compiles `dokan.sln` `Debug` across `Win32`, `x64`, and `ARM64` (`/p:DOKAN_TREAT_WARNING_AS_ERROR=true /p:RunCodeAnalysis=false /p:SignMode=Off`), verifies `dokan_wix/dokan.ddf` Debug CAB inputs exist, rebuilds `sys/sys.vcxproj` across all 4 minimal `{0,0}` configs (`Release`/`Debug` × `x64`/`ARM64` with `/p:DOKAN_ENABLE_NETWORK_FS=0 /p:DOKAN_ENABLE_OPTIONAL_FSCTLS=0 /p:DOKAN_TREAT_WARNING_AS_ERROR=true`), compiles `sys/abi_static_asserts.c` and `dokan/dokan_abi_static_asserts.c` with `/WX` (user-mode `/Zp1` + `DOKAN_REQUIRE_ZP1` on `Win32`/`x64`/`ARM64` for both, and kernel-mode `NTDDI_VERSION=0x0A00000A` + `DOKAN_REQUIRE_MODERN_NTDDI_ASSERTS` on `x64`/`ARM64` for `sys/abi_static_asserts.c`), builds `dokan_wix/WiXCA/WiXCA.vcxproj` `Debug` for `x64` and `ARM64`, and builds/runs [`tests/sys_core/`](../../tests/sys_core/) under Windows MSVC ASan (`Release|x64`, `SYS_CORE_WERROR=ON`, `ctest --interactive-debug-mode 0`) via [`scripts/cmake_test_helper.ps1`](../cmake_test_helper.ps1). Skipped on `schedule` and `crash_selftest` runs. |
| `Build test tools` | `windows-2025-vs2026` | [`build_test_tools.ps1`](build_test_tools.ps1) (`-Component fstest`): builds `dokan_fstest.exe` (static CRT, Server 2016 import gate, self-tests, `/WX`) and `fsx.exe`, and is the only job in `build-and-test.yml` that saves the `fstest-deps` cache on non-PR runs. Publishes single-zipped (`archive: false`) `dokan-fstest-<version>.zip` (prefixed `pr-<N>-` on pull requests) and `dokan-test-tools`. Runs in parallel with the Dokan build; skipped on `schedule` and `crash_selftest` runs. |
| `Build driver test` | `windows-2025-vs2026` | [`build_test_tools.ps1`](build_test_tools.ps1) (`-Component driver_test`): builds `dokan_driver_test.exe` (static CRT, Server 2016 import gate, `--gtest_list_tests` smoke check, `/WX`) in parallel with `Build test tools`, validates `dokan_driver.json`, and publishes `dokan-driver-test` (restoring `fstest-deps` read-only). Skipped on `schedule` and `crash_selftest` runs. |
| `Build and test dokan_bench` | `windows-2025-vs2026` | Runs [`scripts/build_bench.ps1`](../build_bench.ps1) (`-Configuration Release -VerifyStaticCrt -WarningsAsErrors`) when `changes.outputs.bench == 'true'` (`tests/bench/` build sources, `scripts/build_bench.ps1`, shared `tests/fstest/core/` and CMake/helper inputs, `classify_changes.py`, or `build-and-test.yml`), compiling `dokan_bench.exe` and executing `bench_self_test.exe` and `--list`. Skipped on `schedule` and `crash_selftest` runs. |
| `Prepare VM image (<os>)` | `ubuntu-latest` | Five per-OS jobs (`vm-image-<os>`) calling [`.github/actions/prepare-vm-image`](../../.github/actions/prepare-vm-image/action.yml). Computes the per-OS cache key via [`vm/image_cache_key.sh`](vm/image_cache_key.sh). On a cache miss, [`vm/bake_image.sh`](vm/bake_image.sh) installs Windows (Server Core or Windows 11 Enterprise) from Microsoft's evaluation ISO, provisions it (see below), and saves it to the Actions cache. On the 5-day `schedule:` run on `master`, restores each cached image to refresh its last-accessed time. |
| `Test (<os>, <shard>)` | `ubuntu-latest` | Five per-OS jobs (`vm-test-<os>`, 3 shards each) calling [`.github/actions/run-vm-test`](../../.github/actions/run-vm-test/action.yml). Each depends on `Test sys/core`, `Build, sign and package`, `Build test tools`, `Build driver test`, and only its own `Prepare VM image (<os>)`. Restores the cached image, downloads `dokan-test-payload`, `dokan-test-tools`, and `dokan-driver-test` (needed on every shard for the post-unload `--helper=list-nt-dir` check), and runs [`vm/run_vm_tests.sh`](vm/run_vm_tests.sh) (QEMU/KVM) and [`vm/run_guest_tests.ps1`](vm/run_guest_tests.ps1) inside the guest. |
| `Test installer & coexistence (server2022)` | `ubuntu-latest` | Depends on `Build, sign and package` and `Prepare VM image (server2022)`. Restores the cached Server 2022 image, downloads `dokan-test-payload`, fetches/caches SHA-256-verified Dokan `2.3.1.1000` (staged as `DokanSetup_v2.exe`), and runs [`vm/run_vm_tests.sh`](vm/run_vm_tests.sh) (`installer` shard, `GUEST_TEST_TIMEOUT=900` per phase inside a 60-minute job timeout) executing [`tests/installer/verify_installer_coexistence.ps1`](../../tests/installer/verify_installer_coexistence.ps1) `All` and `CoexistenceUninstall2First` on separate fresh overlays with a clean reboot between `PreReboot` and `PostReboot`. |
| `Find crash dumps` / `Analyze crash dumps` | `ubuntu-latest` / `windows-2022` | When any `crash-dump-*-a<attempt>` artifact exists for the current run attempt, [`analyze_crash_dumps.ps1`](analyze_crash_dumps.ps1) runs `kd.exe` with `dokan3.sys`/`dokan3.pdb`, uploads the full reports in the `crash-analysis` artifact, and writes a summary to the job summary. |
| `Crash-capture self-test (<os>)` | `ubuntu-latest` | Manual only (`workflow_dispatch` `crash_selftest` input: `bugcheck` or `hang`; `os` = `all` selects `server2022`). Depends only on `Prepare VM image (<os>)` and `Build, sign and package` (skips `Build test tools` and `Build driver test`), crashes or hangs the selected Windows VM with Dokan loaded to verify the dump and `kd.exe` pipeline end to end, and uploads logs as `vm-logs-selftest-<os>-<simulate>`. |

<!-- markdownlint-enable MD013 -->

Each `vm-test-<os>` job declares `needs: [changes, sys-core-test, vm-image-<os>,
build, build-test-tools, build-driver-test]` and downloads `dokan-test-payload`,
`dokan-test-tools`, and `dokan-driver-test` directly via
`actions/download-artifact` (no API polling). Cached OSes start without waiting
for another OS to bake, and a failed bake skips only that OS's shards while
`CI Gate` still fails the run. Release artifacts
(`DokanSetup-<version>.exe`, `dokan-<version>.zip`, `dokan-fstest-<version>.zip`) are uploaded with
`archive: false` (no double-zipping) and prefixed with `pr-<N>-` on pull requests. Installer versions
use the formula `<BaseVersion>.<BuildVersion + 1000 + run number>` ([`get_version.ps1`](get_version.ps1)
with `BUILD_NUMBER_OFFSET=1000` and `BuildVersion=1000` in [`dokan_wix/version.xml`](../../dokan_wix/version.xml),
producing `3.0.0.2001+`), continuing after the last AppVeyor build (`3.0.0.1947`) while respecting
future `BuildVersion` hotfix bumps.

## Test coverage

Windows Server Core **2016 (14393)**, **2019 (17763)**, **2022 (20348)**, and
**2025 (26100.1742)**, plus **Windows 11 Enterprise 26H2 (26300.9457)**, x64,
with per-OS Driver Verifier settings active for `dokan3.sys` from first load
(`/standard`, `0x02000000` Code integrity, `0x00000200` Force pending I/O, and
`0x00004000` Invariant MDL checking for driver on all five OSes; plus
`0x00080000` additional DDI compliance on Server 2022, Server 2025, and Windows
11 26H2, retaining standard rule class `37` on Server 2025 and Windows 11
26H2). `server2025` stays on `26100.1742` to keep testing the unpatched
`fltmgr.sys` path for `#1496`/`#1497`, while `win11-26h2` covers a newer
`26300` desktop build (with `explorer.exe`, `Shell_TrayWnd`, Windows Search,
and default `NtfsDisableLastAccessUpdate=0x80000002` active; see `#1657`). Each
OS runs three shards in parallel (`win11-26h2` listed first):

<!-- markdownlint-disable MD013 -->

| Shard | Tests |
| :--- | :--- |
| `shard1` | Real NTFS `dokan_fstest --strict` gate; `dokan_driver_test.exe` kernel-integration suite; `samples/mirror_test.ps1` x64 (`driveIpcBatch`), x86 (`drive`) |
| `shard2` | `samples/memfs_test.ps1` (x86); `samples/mirror_test.ps1` x64 (`dirJunction`, `driveRemovableMntMgr`), x86 (`netUnc`) |
| `shard3` | `samples/memfs_test.ps1` (x64); `samples/mirror_test.ps1` x64 (`drive`, `driveMntMgr`, `netUnc`) |

<!-- markdownlint-enable MD013 -->

`driveIpcBatch` mounts `mirror.exe` with `/g /p`
(`DOKAN_OPTION_ALLOW_IPC_BATCHING`) in place of `driveRemovable` (`/m /p`).
`driveRemovable` stays in `samples/mirror_test.ps1` for manual runs, while CI
checks `DOKAN_OPTION_REMOVABLE` on all five OSes through `driveRemovableMntMgr`
and `RemovableMediaSuite` in `dokan_driver_test.exe` (fixed vs. removable on
both drive-letter and Mount Manager mounts).

Every shard ends by unloading `dokan3.sys` with `dokanctl.exe /s` (retrying
`ERROR_BUSY` for up to 15 s) and failing unless Driver Verifier reports Pool
Tracking (`0x00000008`), `Pool Allocations With No Tag: 0`, matching
`load == unload` counts (`>= 1`), zero live pool counters (or omitted per-module
pool stats once unloaded), no lingering Dokan or Dokan-volume objects in
`\Device` or `\GLOBAL??`, and clean `fltmc.exe instances` output.

Each mount runs `fsx`, `dokan_fstest` against the `tests/fstest/baselines` manifests, and HLK IFSTest
against the [`tests/ifstest/baselines`](../../tests/ifstest/baselines/schema.md) manifests,
using the same `samples/*.ps1` harnesses as local runs. Because Win32-OpenSSH executes in non-interactive
Session 0 (where IFSTest multi-process security tests using `CreateProcessWithLogonW` fail with
`C0000095`), [`vm/run_guest_tests.ps1`](vm/run_guest_tests.ps1) trampolines into interactive Session 1
(`AutoAdminLogon` / `WinSta0\Default`) via a one-shot Scheduled Task at
`-Priority 4` (`NORMAL_PRIORITY_CLASS`, with a 180s startup timeout once
`Running`) and streams output back over SSH. Before launching tests, it enables
`TaskScheduler/Operational` and Security Event `4688` command-line auditing
best-effort, sets `MaintenanceDisabled=1`, disables/stops `UsoSvc`, `DiagTrack`,
and `.NET Framework` `*NGEN*` scheduled tasks (keeping `WSearch` enabled on
Windows 11 for desktop indexer coverage), and logs an end-of-shard
`Guest background activity summary` line (`Disk153`, optional `Disk153Utc`
listing up to 10 sorted UTC timestamps when non-zero, `Storahci129`,
`NgenStarts`, `NgenEnds`, `SinceUtc`; `+` marks counts capped at `MaxEvents`,
`...` marks `Disk153Utc` capped past 10 or from a query truncated to the newest
`MaxEvents`, `<n/a>` marks a missing `TimeCreated`, `err` marks a query error,
and Windows Server `Ngen*` counts start only after `TaskScheduler/Operational`
is enabled).
[`scripts/run_ifstest.ps1`](../run_ifstest.ps1) and [`scripts/ifstest_baseline.ps1`](../ifstest_baseline.ps1)
evaluate every HLK IFSTest result against the target baseline (failing CI on unexpected failures,
status-code mismatches, disallowed `XPASS`es, unobserved active baseline entries, missing expected
groups, truncated groups, or unmaskable `C0000095` regressions on
`SetOwnerSecurityTest`, `DirectoryTraverseTest`, or `<unknown>`) and emit `ifstest_*.json` scorecards
alongside `dokan_fstest` scorecards.
Scorecards (`fstest-results/*.json`, summarized into the GitHub Actions job summary by
[`summarize_vm_results.py`](summarize_vm_results.py)), install logs,
`guest_tests.log`, the serial console log, `qemu-guest-errors.log`
(`qemu-guest-errors-<scenario>.log` for `installer`, recording Hyper-V crash
MSR parameters via `hv_crash` with `-action panic=none`), (on boot/SSH stalls,
even if a retry recovers) per-event `no-ssh-*.ppm` screenshots and
`boot-stall-diag.txt`
(host kernel/QEMU/`kvm_amd` parameters plus two QEMU monitor snapshots 5s
apart, including `info blockstats`; [`vm/common.sh`](vm/common.sh) omits
`hv_time` from `QEMU_CPU` to avoid an intermittent nested-AMD-KVM early-boot
`AP #2 TPR=0xf0` deadlock, selects `Broadwell-noTSX,vendor=GenuineIntel,-vmx`
on `kvm_amd` hosts to avoid a nested-AMD-SVM `int1` `#DB` `RIP+0` livelock in
Windows PatchGuard `0x109`/`0x115`, and enables `hv_vpindex,hv_tlbflush` on all
hosts for paravirtualized TLB shootdowns to speed up Driver Verifier runs and
reduce `0xE1` IPI exposure), and
(on test failures) `guest_diagnostics.txt` (host kernel/QEMU/`kvm_amd` context,
`StorPort\TelemetryDeviceHealthEnabled`, recent `System` split into
non-`Dokan3` and `Dokan3`, `Application`, `TaskScheduler` lifecycle,
`WMI-Activity`, `Storage-Storport` (`Operational` and `Health`),
`Storage-ClassPnP/Operational`, and `/U`-redacted `ifstest.exe`
Security `4688` events bounded from the initial test boot via `-SinceBootUtc`
when available, live test and maintenance processes, key services and
`fltmc filters`, and trampoline state) are uploaded as `vm-logs-<os>-<shard>`.

## Crashes and hangs

- **BugCheck:** the guest writes a kernel memory dump and reboots; the host copies `C:\Windows\MEMORY.DMP`.
  Test VMs set `CrashControl\AlwaysKeepMemoryDump=1` at runtime (alongside
  `ClearPageFileAtShutdown=0`) so Windows keeps `MEMORY.DMP` even on the 20 GiB
  Server Core disks.
  `run_vm_tests.sh` also logs the host kernel, QEMU version, loaded KVM modules,
  and `kvm_amd` parameters once per crash (when `HV crash parameters:` is
  recorded, a dump or minidump is found, or a WER `1001` bugcheck event is
  present), even when the guest reboots cleanly without creating
  `boot-stall-diag.txt`.
  On `server2016`,
  [`vm/os/server2016.provision.ps1`](vm/os/server2016.provision.ps1) bakes
  `CrashControl\DisplayDisabled=1` (read by `winload.exe` at boot),
  `EnableLogFile=1`, and `DumpLogLevel=1` (12 KiB `C:\DumpStack.log`) into the
  image. `DisplayDisabled=1` clears the bugcheck screen to black to avoid a
  build `14393.693` in-place 24-to-32-bpp QR-code buffer overrun under SeaBIOS
  that faults before `IoWriteCrashDump` runs (`#1658`); `hv_crash` still logs
  the stop code and parameters.
  If `MEMORY.DMP` is missing or cannot be collected after a crash,
  `run_vm_tests.sh` collects the newest non-empty `C:\Windows\Minidump\*.dmp`
  as `MINIDUMP.DMP.7z` (analyzed by `analyze_crash_dumps.ps1` as a fallback,
  though `crash-selftest` still requires `MEMORY.DMP`) and logs `C:` free space,
  pagefile usage, `CrashControl` (including `LastCrashdump`) and
  `Memory Management` values, minidump and `DumpStack.log*` state, and recent
  dump-related `System` (with `Kernel-Power` 41 `EventData`) and
  `Microsoft-Windows-Crashdump/Operational` events (using `-Oldest` on
  `Analytical` and `Debug` channels). `run_guest_tests.ps1` also
  logs loaded kernel module base addresses (plus on-disk PE `SizeOfImage` and
  `TimeDateStamp`) after installing Dokan, and a delta after
  `dokan_driver_test.exe`, so a dumpless `HV crash parameters:` RIP can still be
  mapped to a driver (a crash inside `UnloadSuite` after it reloads
  `dokan3.sys` predates the delta, so its logged base may be stale).
- **Hang:** if a shard exceeds its wall-clock timeout (`GUEST_TEST_TIMEOUT`,
  default 1800s; 2400s for `win11-26h2`) or
  produces no SSH output for `GUEST_IDLE_TIMEOUT` (default 300s), or SSH stops answering while the VM
  still runs, the host captures pre-NMI QEMU monitor diagnostics and injects an NMI through the QEMU
  monitor. The image sets `CrashControl\NMICrashDump=1`, so Windows bugchecks with `0x80` and the hang
  becomes a regular dump.
- **Post-crash reset recovery:** if SSH stays unreachable after the post-crash,
  post-NMI, or post-test SSH wait while QEMU is still running (for example, a
  BSOD stuck after finishing the pagefile dump), `run_vm_tests.sh` waits for
  `hd0` writes (`info blockstats`) to quiesce before each QEMU `system_reset`
  retry on the persisted overlay (`CRASH_RESET_ATTEMPTS`, default 3) so Windows
  SaveDump can flush `C:\Windows\MEMORY.DMP` and `scp` can recover guest logs.
  `run_vm_tests.sh` also enables `hv_crash` paired with `-action panic=none`
  and `-d guest_errors` (scoped away from `common.sh` so other VM launchers
  cannot hit QEMU's default `panic=shutdown`); when `HV crash parameters:` is
  already logged after a non-zero guest exit, recovery skips the redundant NMI
  and post-NMI wait and goes straight to disk quiesce and `system_reset`.

Dumps are uploaded as `crash-dump-<os>-<shard>-a<run_attempt>` and analyzed by `kd.exe` with
`.reload /f dokan3.sys`, `!analyze -v`, `kP 30`, `dv /t /i /V`, `lmvm dokan3`, `!running -it`, `!locks`,
`!stacks 2 dokan`, and `!verifier 0x1`. The full raw output is uploaded in the `crash-analysis` artifact,
and key bugcheck/stack/lock/Dokan/Verifier sections are posted to the job
summary. Every crash or hang on all 15 `vm-test-*` shard legs and
`vm-installer-test` fails hard.

## VM images

`bake_image.sh` reads per-OS settings (`ISO_URL`, `IMAGE_INDEX`, `VERIFIER_*`,
and optional `DISK_SIZE` defaulting to `20G`, `INSTALL_TIMEOUT` defaulting to
`1200` seconds, `UNATTEND_FILE` defaulting to `provisioning/autounattend.xml`,
and `EXTRA_PROVISION_SCRIPT`) from
`scripts/ci/vm/os/<os>.env`, generates a unique per-image `vm_uuid` (saved next
to `base.qcow2` and `id_ed25519` and mapped by
[`vm/vm_identity.sh`](vm/vm_identity.sh) to matching QEMU `-uuid`, SMBIOS Type
1/2/3 `DokanCI` serials, `ide-hd` serial, and `e1000e` MAC at bake and test
time so default QEMU Q35 hardware IDs cannot collide with third-party Windows
Autopilot registrations and Windows keeps the same hardware identity across
boots), writes `verifier_config.env` onto the seed ISO,
runs an unattended install
([`vm/provisioning/autounattend.xml`](vm/provisioning/autounattend.xml) for
Server Core, or
[`vm/os/win11-26h2.autounattend.xml`](vm/os/win11-26h2.autounattend.xml) with
`64G` sparse disk, `INSTALL_TIMEOUT=2100` inside a 90-minute
`vm-image-win11-26h2` job
timeout, and `LabConfig` `BypassTPMCheck`/`BypassSecureBootCheck`/
`BypassCPUCheck` on legacy BIOS/MBR for Windows 11 26H2, keeping Secure Boot
off for `testsigning on`, and running OOBE offline by disabling the NIC in
`specialize` and re-enabling it in `FirstLogonCommands` before provisioning to
skip ZDP updates and online Autopilot lookups), and invokes
[`vm/provisioning/provision_guest.ps1`](vm/provisioning/provision_guest.ps1)
inside the guest: test signing on, `cert/DokanCA.cer` trusted, Driver Verifier
armed for `dokan3.sys` (`verifier.exe /rc` on Server 2019-2025 and Windows 11
26H2 after logging the OS's `/standard` baseline and resetting, or `/standard`
plus `VERIFIER_EXTRA_FLAGS` via `VerifyDriverLevel` on Server 2016), kernel
memory dumps and NMI dumps enabled, console
`AutoAdminLogon` for interactive Session 1, Windows Update and Defender
real-time scanning off where permitted (logging `IsTamperProtected`,
`RealTimeProtectionEnabled`, and `ExclusionPath`; on Windows 11 26H2, Tamper
Protection keeps real-time protection on while the six test and mount path
exclusions apply), `StorPort\TelemetryDeviceHealthEnabled=0` (read only at boot
by `storport.sys`, preventing the `boot+11m` SATA `READ LOG EXT` `0x2F` probe,
which QEMU 10.2.1 AHCI aborts while leaving `ERR_STAT` set so the next NCQ
command triggers a port reset and `Disk` 153; see `#1695`), Win32-OpenSSH
(key-only for
`Administrator`) with a per-image key, the `dokan_ifstest` user with password
expiration disabled (`net accounts /maxpwage:unlimited` so cached images
outlive Windows' 42-day password limit), HLK IFSTest
([`scripts/install_wlk_ifstest.ps1`](../install_wlk_ifstest.ps1)), and any
per-OS `EXTRA_PROVISION_SCRIPT`
([`vm/os/server2016.provision.ps1`](vm/os/server2016.provision.ps1) sets the
Server 2016 `CrashControl` dump values described under Crashes and hangs;
[`vm/os/win11-26h2.provision.ps1`](vm/os/win11-26h2.provision.ps1) asserts the
`DOKAN-CI` hostname, no assigned Autopilot profile in `AutopilotPolicyCache` or
`AutopilotDDSZTDFile.json` (allowing only `ProfileAvailable=0`, unassigned
metadata with an empty `ZeroTouchConfig`, and the unregistered DDS response
`ErrorCode=807` / `ZtdDeviceIsNotRegistered`, redacting other JSON string
values in logs), an enabled
`Administrator` account, and an activated 90-day `EnterpriseEval` license,
retrying `slmgr.vbs /ato` via `cscript.exe` if needed; disables Smart App
Control via
`VerifiedAndReputablePolicyState=0` and `CiTool.exe -r -json` for `#1656` and
offline `restrict=on` startup; sets Defender `MAPSReporting=0` and
`SubmitSamplesConsent=2` while leaving `C:\Program Files\Dokan` scanned;
disables Reserved Storage and clears the Delivery Optimization cache; and logs
read-only storage diagnostics). Provisioning
cleans the component store with DISM, disables hibernation, clears the pagefile
at bake shutdown, and runs `Optimize-Volume -DriveLetter C -ReTrim` (with QEMU
`discard=unmap` and `rotation_rate=1`) before `qemu-img convert` compacts the
disk; `bake_image.sh` logs `df -h` and removes temporary bake files on both
success and failure (keeping `serial.log` and `diag*/` on failure when
`RUNNER_TEMP` is set), and
`actions/cache` compresses the result with `zstdmt` at `ZSTD_CLEVEL=9`
(~2.6-3.9 GiB per Server Core OS; ~9.6 GiB / 10.3 GB for Windows 11 26H2 from a
~12.1 GiB `base.qcow2`). At runtime,
`run_vm_tests.sh` prefixes SSH script calls with
`Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force` so Windows
11's default `Restricted` policy stays intact, and
[`.github/actions/run-vm-test`](../../.github/actions/run-vm-test/action.yml)
passes `BOOT_ATTEMPT_TIMEOUT=120` (~50-68s boot to SSH; also set on
`crash-selftest` in `build-and-test.yml`) and `GUEST_TEST_TIMEOUT=2400`
for `win11-26h2` inside a 90-minute `vm-test-win11-26h2` job timeout (versus
`60`,
`1800`, and 75 minutes for Server Core).

[`vm/image_cache_key.sh`](vm/image_cache_key.sh) computes the deterministic
per-OS cache key shared by `vm-image-*`, `vm-test-*`, `vm-installer-test`,
`crash-selftest`, and `benchmark`. It hashes `scripts/ci/vm/os/<os>.env`,
`scripts/ci/vm/os_env.sh`, `scripts/ci/vm/vm_identity.sh`,
`scripts/ci/vm/bake_image.sh`,
`scripts/ci/vm/provisioning/**` (excluding the default `autounattend.xml`), the
selected OS's `UNATTEND_FILE` and optional `EXTRA_PROVISION_SCRIPT`,
`scripts/install_wlk_ifstest.ps1`, and `cert/DokanCA.cer` (deliberately
omitting runtime-only `scripts/ci/vm/common.sh` so `QEMU_CPU` launch tweaks do
not rebake the cached images). Updating one OS's `.env`, unattend file, or
extra provisioning script
under `scripts/ci/vm/os/` only rebakes that OS; changing shared files rebakes
all five images in parallel.

**Evaluation ISO trade-offs, expiry, and fork cache quota:** Windows Update is
disabled during baking so images stay fast and reproducible, meaning VMs run
unpatched evaluation builds (note also that Windows Server 2016 reaches end of
extended support in January 2027). Windows 11 Enterprise Evaluation carries a
**90-day** evaluation period (versus **180 days** for Windows Server
Evaluation); because the 5-day `schedule:` keep-alive keeps cached images warm
past GitHub's 7-day inactivity eviction, `cleanup-pr-caches.yml` automatically
evicts `vm-image-win11-26h2-*` entries on `refs/heads/master` created more than
75 days ago (leaving a 15-day buffer) once unaccessed for 2 hours and when no
`Build and Test` run is `requested`, `pending`, `waiting`, `queued`, or
`in_progress` (failing closed on API errors), so the next run or scheduled
keep-alive rebakes it cleanly. Because `workflow_run` fires right after a
`master` build accesses the image, the daily `04:00 UTC` sweep normally
performs this rotation during a quiet window. All five cached images together
exceed GitHub's default 10 GB
repository cache limit on personal forks; forks can test one Server Core OS at
a time via the `workflow_dispatch` `os` input (`server2016`, `server2019`,
`server2022`, or `server2025`), while caching `win11-26h2` (~9.6 GiB / 10.3 GB
alone) exceeds 10 GB decimal and needs a raised repository cache limit.

### Adding a Windows version

1. Add `scripts/ci/vm/os/<os>.env` with the Microsoft evaluation `ISO_URL`,
   WIM `IMAGE_INDEX`, per-OS `VERIFIER_*` settings, and optional `DISK_SIZE`,
   `INSTALL_TIMEOUT`, `UNATTEND_FILE`, and `EXTRA_PROVISION_SCRIPT` (place
   OS-specific files under `scripts/ci/vm/os/` so edits do not invalidate other
   OS cache keys).
2. Check [`scripts/install_wlk_ifstest.ps1`](../install_wlk_ifstest.ps1) and add an OS-matched HLK kit
   entry (MSIs, CABs, and SHA-256 hashes) if the new Windows build requires a newer HLK.
3. Add `vm-image-<os>` and `vm-test-<os>` jobs (calling
   `./.github/actions/prepare-vm-image` and `./.github/actions/run-vm-test`),
   wire them into `crash-selftest`, `find-crash-dumps`, `ci-gate`, and
   `on.workflow_dispatch.inputs.os.options` in
   [`.github/workflows/build-and-test.yml`](../../.github/workflows/build-and-test.yml),
   and update the OS list in [`test_ci_scripts.sh`](test_ci_scripts.sh) and
   the per-OS shard-list count in
   [`test_ci_powershell.ps1`](test_ci_powershell.ps1).
4. Review [`tests/fstest/baselines/`](../../tests/fstest/baselines/),
   [`tests/driver_test/baselines/`](../../tests/driver_test/baselines/), and
   [`tests/ifstest/baselines/`](../../tests/ifstest/baselines/) for OS-build
   predicates (`os_min_build` / `os_max_build`) and confirm repository Actions
   cache quota can accommodate another ~2.6-3.9 GiB Server Core image (or
   ~9.6 GiB / 10.3 GB for a Windows 11 desktop image).

### Changing or rebalancing shards

1. Update [`vm/run_guest_tests.ps1`](vm/run_guest_tests.ps1): update
   `[ValidateSet(...)]` (note the standalone `driver` selector runs only
   `dokan_driver_test.exe`), the real-NTFS `--strict` gate condition
   (`if ($Shard -in @('all', 'shard1'))`; keep the literal
   `if ($Shard -in @('all', 'shardN'))` form expected by
   `scripts/ci/test_ci_scripts.sh`), the separate `dokan_driver_test.exe`
   gate (`if ($Shard -in @('all', 'shard1', 'driver'))`), and the
   `switch ($Shard)` block (keeping `all` equal to the disjoint union of all
   shards, which `test_ci_scripts.sh` verifies). Also update
   `$manualOnlyMirrorCfgs` in
   [`test_ci_powershell.ps1`](test_ci_powershell.ps1) if you change which
   `samples/mirror_test.ps1` x64 configs stay manual-only.
2. Update [`.github/workflows/build-and-test.yml`](../../.github/workflows/build-and-test.yml): update
   `strategy.matrix.shard` on every `vm-test-<os>` job (and the usage comment
   in [`vm/run_vm_tests.sh`](vm/run_vm_tests.sh)).

## Security model for pull requests

- **Runner trust boundary:** pull request code (build scripts, solutions, harnesses, and VM runner
  scripts) executes **directly on ephemeral GitHub-hosted Windows and Linux runners** — not only inside
  the guest VMs. Protection for the repository relies on GitHub's `pull_request` trigger isolation: zero
  secrets, top-level `permissions: {}` with minimal per-job read-only `GITHUB_TOKEN` (`contents: read` on
  build/test/analysis jobs; `actions: read` only on `changes`, where `GH_TOKEN`
  is passed solely on `push` for `--resolve-push-base`, and on
  `find-crash-dumps`), and `persist-credentials: false`
  on every checkout. Test signing uses only the public test certificate already checked into `cert/`.
  **Never run this workflow on self-hosted runners and never add secrets or production signing keys to
  it.** Official EV/WHQL releases are built and signed locally via
  [`scripts/build_and_release.ps1`](../build_and_release.ps1) (see
  [`RELEASING.md`](../../RELEASING.md)), which must stay independent of GitHub
  Actions.
- **Guest isolation:** QEMU/KVM copy-on-write overlays (discarded after each
  shard, with `discard=unmap` and `rotation_rate=1` so Windows issues SATA TRIM
  and keeps overlay growth bounded) and `restrict=on`
  user-mode networking (no outbound access; only SSH forwarded to `127.0.0.1`) isolate kernel-mode driver
  installation, test-signing, Driver Verifier, and BugChecks/NMIs from the runner OS and keep test runs
  offline. During image baking, `bake_image.sh` enables outbound NAT so the guest can download Microsoft
  HLK packages.
- **Download integrity and cache isolation:** `setup-x86_64.exe` is GPG-verified by [`install_cygwin.ps1`](install_cygwin.ps1) against Cygwin's pinned
  key (`56405CF6FCC81574682A5D561A698DE9E2E56300`, fetched fresh each run with cached outage fallback and `GOODSIG` + `VALIDSIG` enforcement); Win32-OpenSSH (`bake_image.sh`), HLK IFSTest MSIs/CABs
  (`scripts/install_wlk_ifstest.ps1`), and `dokan_fstest` dependencies
  ([`tests/fstest/deps.json`](../../tests/fstest/deps.json)) are SHA-256 verified. Build and analysis caches (`wdk-nuget` via [`.github/actions/restore-wdk-nuget`](../../.github/actions/restore-wdk-nuget/action.yml),
  `wix-nuget`, `wixca-nuget` (via
  [`.github/actions/restore-wixca-nuget`](../../.github/actions/restore-wixca-nuget/action.yml)),
  `dokan2-installer` (SHA-256 verified against pinned Dokan `2.3.1.1000`),
  `cygwin-installed`, `msys2-toolchains`, `fstest-tools-bin`,
  `driver-test-bin`, `fstest-deps`, `codeql-whcp`, `sonar-scanner`,
  `sonar-cache`, and `doxygen-linux`) are read-only on pull requests
  (`actions/cache/save` is skipped), and `codeql-trap-*` caches are uploaded
  only from the default branch by `github/codeql-action`; any
  VM-image caches created by a pull request are scoped to `refs/pull/<N>/merge`
  (so they cannot replace `master` images) and cleaned up by
  [`.github/workflows/cleanup-pr-caches.yml`](../../.github/workflows/cleanup-pr-caches.yml)
  on same-repo PR close/merge (re-checking that the PR is still closed before
  querying or cancelling in-flight runs and before deleting caches, skipping
  safely on reopen or API error) and via a post-`master`/daily closed-PR cache
  sweep (covering fork PRs and any skipped closes).

## Benchmark workflow

[`.github/workflows/benchmark.yml`](../../.github/workflows/benchmark.yml) is an
on-demand (`workflow_dispatch`) benchmark pipeline that compares raw NTFS,
pinned Dokan `v2.3.1.1000`, and Dokan 3.x (`memfs` and `mirror`, plus optional
extra Dokan 3.x A/B flag targets) on any cached Windows Server Core VM image
(`server2016`-`server2025`, default `server2022`; `win11-26h2` is intentionally
excluded to keep benchmarks on headless Server Core).

- [`build_bench_payload.ps1`](build_bench_payload.ps1) builds and test-signs
  only `Release|x64` (`dokan3.sys`, `dokan3.dll`, `dokannp3.dll`,
  `dokanctl.exe`, `memfs.exe`, `mirror.exe`) plus `dokan_bench.exe` (static
  CRT, `/WX`, `bench_self_test.exe`).
- The Linux runner downloads and SHA-256-verifies the pinned Dokan 2.x MSI from
  [`tests/bench/v2_baseline.json`](../../tests/bench/v2_baseline.json) before
  booting QEMU so the guest remains completely offline (`restrict=on`).
- [`vm/run_vm_bench.sh`](vm/run_vm_bench.sh) and
  [`vm/run_guest_bench.ps1`](vm/run_guest_bench.ps1) reset the baked image's
  Driver Verifier settings (`verifier /reset`), reboot the VM once, assert zero
  active Verifier drivers, activate High Performance power mode, stop noisy
  background services (`WSearch`, `SysMain`, `wuauserv`, `UsoSvc`,
  `TrustedInstaller`, `DiagTrack`), log `fltmc filters`, install Dokan 3.x via
  `dokanctl.exe /i d`, and run [`scripts/run_bench.ps1`](../run_bench.ps1)
  (multi-target runs default to 6 interleaved `A/B`/`B/A` outer mount rounds
  with 1 measured rep per round under `rounds/round_XX/`).
- Back on the Linux runner,
  [compare_bench.py](../../tests/bench/scripts/compare_bench.py)
  generates `report.md` (posted directly to `$GITHUB_STEP_SUMMARY`) and
  `comparison.json`, uploaded alongside the raw JSONs and VM logs as
  `bench-results-<os>-<profile>`. Because GitHub-hosted runners share host
  hypervisors, use CI runs for smoke validation, deterministic counters
  (`FS IO Other/op (b->c)`, `FS Peak RSS`), and gross regressions
  (`> 15-20%`), and use a dedicated quiet VM or bare-metal host for fine
  `3-10%` performance tuning.

## Running locally

Any x86-64 Linux machine with `/dev/kvm` works; install
`qemu-system-x86`, `qemu-utils`, `socat`, `openssh-client`, `genisoimage`,
`libxml2-utils`, and `p7zip-full` (the full bake + run package union from
[`.github/actions/setup-qemu-kvm/action.yml`](../../.github/actions/setup-qemu-kvm/action.yml)).
Do **not** copy the `MODE="0666"` udev rule from that action onto a multi-user
local Linux machine; instead add your user to the `kvm` group
(`sudo usermod -aG kvm "$USER"` and log back in).

```sh
scripts/ci/vm/bake_image.sh server2022 ~/dokan-vm/server2022
# Payload: dokan-test-payload, dokan-test-tools, and dokan-driver-test unzipped
# into one folder.
# Pass OS_ID to enforce the per-OS Driver Verifier mask from os/<os>.env:
OS_ID=server2022 scripts/ci/vm/run_vm_tests.sh \
  ~/dokan-vm/server2022 ~/dokan-payload ~/dokan-results-1 shard1
# Override SSH_PORT (default 2222) when running shards concurrently:
OS_ID=server2022 SSH_PORT=2223 scripts/ci/vm/run_vm_tests.sh \
  ~/dokan-vm/server2022 ~/dokan-payload ~/dokan-results-2 shard2
OS_ID=server2022 SSH_PORT=2224 scripts/ci/vm/run_vm_tests.sh \
  ~/dokan-vm/server2022 ~/dokan-payload ~/dokan-results-3 shard3
# Installer & coexistence (copy Dokan 2.3.1.1000 as DokanSetup_v2.exe):
scripts/ci/vm/run_vm_tests.sh \
  ~/dokan-vm/server2022 ~/dokan-payload ~/dokan-results-inst installer
```
