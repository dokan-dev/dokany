# Dokan Benchmark Suite (`dokan_bench`)

`dokan_bench.exe` is a standalone, zero-Dokan-linkage C++20 Win32/NT benchmark
binary designed to run unmodified against raw NTFS, Dokan 2.x mounts, and
Dokan 3.x mounts.

## Design Goals

- **Zero Dokan linkage & static CRT:** Compiled with `/MT` (Release) and gated
  against the Windows Server 2016 base-OS import allowlist (`KERNEL32.dll`,
  `ADVAPI32.dll`, `ntdll.dll`, `bcrypt.dll`, `bcryptprimitives.dll`) with
  `dokan*` and dynamic CRT DLLs explicitly rejected.
- **Deterministic & reproducible:** Uses `QueryPerformanceCounter`, a fixed
  `SplitMix64` PRNG seed (`0x444f4b414e330001`), NIST R-7 linear-interpolated
  percentiles, explicit warmup and measured repetitions, and isolated per-run
  scratch directories cleaned up via `fstest::core::ScopedTempDir`.
- **Target FS process telemetry:** When `--target-pid=<pid>` is supplied, a
  25 ms sampler thread records per-workload Working Set peak/steady RSS,
  Private Usage peak, CPU user/kernel time (`GetProcessTimes`), I/O operation
  counters (`GetProcessIoCounters`, where `OtherOperationCount` includes Dokan
  FSCTL round-trips and, for `mirror`, backing-volume non-read/write I/O), and
  thread context switches via dynamic
  `NtQuerySystemInformation(SystemProcessInformation)`.
- **Driver Verifier hygiene:** Probes `VerifyDrivers` and `VerifyDriverLevel`
  in the Windows registry, records the configuration in JSON, prints a warning
  to stderr, and supports `--fail-on-verifier` to prevent publishing distorted
  timing runs.

## Building & Running Unit Tests

Build `dokan_bench.exe`, run hermetic `bench_self_test.exe`, verify static CRT
and Server 2016 base-OS imports, and run the `--list` smoke check:

```powershell
.\scripts\build_bench.ps1 `
  -Configuration Release `
  -VerifyStaticCrt `
  -WarningsAsErrors
```

To build with `clang-cl` or Debug:

```powershell
.\scripts\build_bench.ps1 -Configuration Debug -WarningsAsErrors
.\scripts\build_bench.ps1 `
  -Configuration Release `
  -Compiler clang-cl `
  -VerifyStaticCrt `
  -WarningsAsErrors
```

## Usage

List all workloads in the selected profile:

```powershell
.\tests\bench\build\bin\Release\dokan_bench.exe --list --profile=standard
```

Run a quick benchmark against a mounted drive (with target FS PID sampling) and
write a schema v1 JSON report (see [`schema.md`](schema.md)):

```powershell
.\tests\bench\build\bin\Release\dokan_bench.exe `
  --root=M:\ `
  --label=dokan3_memfs `
  --fs-impl=memfs `
  --dokan-version=3.0.0 `
  --target-pid=4120 `
  --profile=quick `
  --json-out=C:\BenchResults\dokan3_memfs.json
```

## Workload Categories

1. **Metadata & FastIO (`meta.*`):** `GetFileAttributesW` (warm & cold),
   `CreateFileW` + `GetFileInformationByHandle` + `CloseHandle` (warm & cold),
   open-handle `NtQueryInformationFile` (`FileBasicInformation`,
   `FileStandardInformation`, `FileNetworkOpenInformation`), and negative
   lookups (`ERROR_FILE_NOT_FOUND`).
2. **Directory Enumeration (`dir_enum.*`):** 1k / 10k / 50k directories
   measuring time-to-first-entry (`ReturnSingleEntry=TRUE`), first 64 KiB page,
   full scan throughput + peak FS RSS, and wildcard-filtered scan
   (`match_*.txt`).
3. **Sequential & Random Data I/O (`io.*`):** 4 KiB, 64 KiB, 256 KiB, 1 MiB,
   and 4 MiB reads and writes (buffered and `FILE_FLAG_NO_BUFFERING` with 4 KiB
   aligned buffers and incompressible seeded payloads).
4. **Create / Delete / Rename Micro-Ops (`micro.*`):** Burst empty-file
   create/close, 4 KiB file create/write/close, symmetric rename, delete, and
   combined create/rename/delete lifecycle.
5. **Multi-Threaded Concurrency Scaling (`mt.*`):** Barrier-synchronized
   1 / 4 / N-thread scaling across shared metadata stat, unbuffered 64 KiB
   random read, unbuffered 1 MiB sequential read, disjoint create/delete, and
   shared 1k directory enumeration.

## Measurement Semantics

- **Cold metadata (`meta.*.cold`):** Each repetition creates a fresh file
  corpus through the target mount in `PrepareRepetition`, optionally sleeps
  `--cold-wait-ms` (default `0`, useful for letting userland/FSD metadata TTLs
  expire), and probes each path once. On raw NTFS, freshly created files remain
  warm in the OS cache, so `.cold` measures first-touch lookup after creation
  rather than a purged OS standby list.
- **Buffered writes (`io.*_write.buffered.*`):** `FlushFileBuffers` executes in
  `CleanupRepetition` outside the timed window and after FS process sampling
  stops, so buffered write throughput reflects OS cache absorption plus any
  background lazy-writer flush during the window. Use
  `io.*_write.unbuffered.*` (`FILE_FLAG_NO_BUFFERING`) to measure direct
  end-to-end FSD write throughput.
- **Directory TTFE / first-page (`dir_enum.ttfe.*`, `dir_enum.first_page.*`):**
  Each timed operation includes `CreateFileW`, the initial
  `NtQueryDirectoryFile` call (`ReturnSingleEntry=TRUE` for `ttfe`, `FALSE` for
  `first_page`), and `CloseHandle` on the directory handle.

## Exit Codes

- `0`: All selected workloads succeeded (or `--help` / `--list` completed).
- `1`: Run completed and JSON report was written, but one or more workloads
  reported `status == "error"`.
- `2`: Usage error, `--filter` matched zero workloads, `--fail-on-verifier`
  triggered, `--root` / `--target-pid` / scratch setup failed, or JSON output
  write failed.

## Profiles

- `quick`: `warmup=1`, `reps=5` (minimum odd sample count with exact two-sided
  Mann-Whitney U power at `p < 0.05`), 1k dir, 4k/64k/1m I/O (16 MiB file),
  1/4 threads.
- `standard` (default): `warmup=2`, `reps=7`, 1k/10k/50k dirs,
  4k/64k/256k/1m/4m I/O (64 MiB file), 1/4/auto threads.
- `full`: `warmup=2`, `reps=9`, 1k/10k/50k dirs, all I/O sizes (128 MiB file),
  1/4/auto threads.

## Side-by-Side v2 vs. v3 vs. NTFS Harness (`scripts/run_bench.ps1`)

`scripts/run_bench.ps1` runs the exact same `dokan_bench.exe` binary across raw
NTFS, pinned Dokan `v2.3.1.1000` (`tests/bench/v2_baseline.json`, SHA-256
verified), and Dokan 3.x (`memfs` and `mirror`), then generates a Markdown delta
table and JSON summary:

```powershell
.\scripts\run_bench.ps1 `
  -Profile quick `
  -EnsureDokan2 `
  -OutputDir C:\BenchResults\run1
```

Key defaults and safeguards:

- **Driver Verifier guard:** Checks `verifier.exe /query` and registry
  `VerifyDrivers` before running and aborts with `verifier /reset` + reboot
  guidance if any driver is verified (override with `-AllowDriverVerifier`).
- **Pinned Dokan 2.x opt-in (`-EnsureDokan2`):** Downloads and verifies
  `Dokan_x64.msi` (`v2.3.1.1000`) against `tests/bench/v2_baseline.json` and
  installs side-by-side (`INSTALLDEVFILES=1 /qn /norestart`) only when
  `-EnsureDokan2` is explicitly passed and Dokan 2.3.1 is absent.
- **Mount option parity:** Passes `/b` to Dokan 3.x `memfs.exe` by default for
  case-sensitivity parity with Dokan 2.3.1 (`-MemfsCaseInsensitive` opts out),
  and omits `/p` on `mirror.exe` by default (`-MirrorImpersonate` opts in).
- **Defender exclusions (`-AddDefenderExclusions`):** Disabled by default so
  local developer machines are never silently modified. Pass
  `-AddDefenderExclusions` (elevated; recommended on ephemeral CI VMs) to
  exclude `-ScratchDir` and the benchmark drive root.
- **Clean output directories:** `-OutputDir` must be empty or absent so stale
  JSON reports from earlier runs are never silently mixed into a suite report.
- **A/B flag testing:** Pass `-Dokan3MemfsExtraArgs` or
  `-Dokan3MirrorExtraArgs` with `-ExtraTargetLabel` to run an extra Dokan 3.x
  mount (for example, metadata/FastIO cache enabled vs. disabled) in the same
  suite directory.

## Comparison Report & Python Unit Tests (`compare_bench.py`)

`tests/bench/scripts/compare_bench.py` uses pure Python 3 stdlib (zero external
packages) to compare reports with an exact two-sided Mann-Whitney U test
(`p < 0.05`), IQR noise-floor check (`> 1.5x` max relative IQR), practical
threshold (`>= 5%`), informational peak FS RSS alerts (`>= 15%` and `>= 4 MiB`,
non-gating), and small-`n` power guard (`UNDERPOWERED` whenever
`2 / C(n1 + n2, n1) >= alpha`):

```bash
python3 tests/bench/scripts/compare_bench.py \
  --suite-dir C:\BenchResults\run1 \
  --markdown-out C:\BenchResults\run1\report.md \
  --json-out C:\BenchResults\run1\comparison.json
```

Pair mode compares any two reports with an optional NTFS reference:

```bash
python3 tests/bench/scripts/compare_bench.py \
  --baseline dokan2_memfs.json \
  --candidate dokan3_memfs.json \
  --reference ntfs.json \
  --fail-on-regression
```

With `--fail-on-regression`, `compare_bench.py` exits `0` when no gated
regressions occur, `1` if any gated pair has `REGRESSED` or any pair has
`ERROR`, and `2` if any pair is `UNDERPOWERED` or has zero overlapping
workloads (preventing low-`n` or mismatched runs from silently passing green).
Synthesized `<target> overhead vs ntfs (informational)` fallback pairs in
`--suite-dir` are non-gating for regression verdicts.

Run the hermetic Python unit tests (Linux or Windows):

```bash
python3 -m unittest discover -s tests/bench/scripts -v
```

## On-Demand GitHub Actions Workflow (`benchmark.yml`)

Trigger
[`.github/workflows/benchmark.yml`](../../.github/workflows/benchmark.yml)
manually via `workflow_dispatch` to run a clean Dokan v2 vs. v3 vs. NTFS
comparison on a cached Windows Server Core VM (`server2016`, `server2019`,
`server2022`, or `server2025`):

- **Fast x64 Release build (`scripts/ci/build_bench_payload.ps1`):** Builds and
  test-signs Dokan 3.x (`Release|x64`) and `dokan_bench.exe` (static CRT, `/WX`)
  without Win32/ARM64/FUSE/WiX overhead.
- **Driver Verifier reset & offline guest (`scripts/ci/vm/run_vm_bench.sh`,
  `run_guest_bench.ps1`):** Pre-fetches and SHA-256-verifies the pinned Dokan
  2.x MSI on the Linux host so the QEMU guest stays offline (`restrict=on`),
  resets the VM image's Driver Verifier settings and reboots once before
  benchmarking, and asserts zero active Verifier drivers prior to running
  `scripts/run_bench.ps1`.
- **Report & artifacts:** Runs `compare_bench.py` on the Linux runner, writes
  `report.md` directly into `$GITHUB_STEP_SUMMARY`, and uploads
  `bench-results-<os>-<profile>` (raw JSONs, `report.md`, `comparison.json`, and
  VM logs).
- **Inputs:** `os` (`server2022`), `profile` (`quick`/`standard`/`full`),
  `targets`, `filter`, `reps`, `memfs_case_insensitive`, `mirror_impersonate`,
  `dokan3_memfs_extra_args`, `dokan3_mirror_extra_args`, `extra_target_label`,
  and `fail_on_regression`.
- **Runner tiering:** Shared GitHub-hosted runners are suited for end-to-end
  smoke checks, deterministic counters (`FS IO Other`, `FS Peak RSS`), and
  gross regression detection (`> 15-20%`). Use a dedicated quiet VM (sole VM
  on host) or bare-metal machine for fine `3-10%` performance tuning.
