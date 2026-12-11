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
