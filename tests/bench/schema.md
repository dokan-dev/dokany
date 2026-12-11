# `dokan_bench` JSON Output Schema (`schema_version: 1`)

`dokan_bench.exe --json-out=<path>` emits a single UTF-8 JSON document per
target run. All fields described below are guaranteed present when
`schema_version == 1`.

## Top-Level Structure

<!-- markdownlint-disable MD013 -->

| Field | Type | Description |
| :--- | :--- | :--- |
| `schema_version` | integer | Always `1` for this schema. |
| `tool` | object | `{ "name": "dokan_bench", "version": "1.0.0" }`. |
| `run_id` | string | Compact UTC timestamp + label (`YYYYMMDDTHHMMSSZ-<label>`). |
| `timestamp_utc` | string | ISO-8601 UTC start timestamp (`YYYY-MM-DDTHH:MM:SSZ`). |
| `target` | object | Target path, probed volume geometry, Dokan metadata, and optional FS PID. |
| `environment` | object | OS version, CPU brand/cores, RAM, and Driver Verifier registry state. |
| `config` | object | Effective profile, PRNG seed (`0x...`), repetition counts, sizes, threads, and filter. |
| `benchmarks` | array | Ordered array of per-workload result objects. |

<!-- markdownlint-enable MD013 -->

## `target` Object

- `label` (string): Caller-supplied target identifier (e.g., `ntfs`,
  `dokan2_memfs`, `dokan3_mirror`).
- `root_path` (string): Normalized Win32 root directory passed via `--root`.
- `filesystem_name` (string): Reported by `GetVolumeInformationW`.
- `volume_bytes_per_sector` (integer): Reported by `GetDiskFreeSpaceW`.
- `volume_allocation_unit_bytes` (integer): Cluster size in bytes.
- `fs_impl` (string or `null`): Optional implementation tag (`ntfs`, `memfs`,
  `mirror`).
- `dokan_version` (string or `null`): Optional Dokan version string.
- `mount_options` (array of strings): Repeatable `--mount-opt` entries.
- `target_pid` (integer or `null`): Target FS process PID if `--target-pid`
  was supplied.
- `target_process_name` (string or `null`): Leaf executable name of
  `target_pid`.

## `environment` Object

- `os`: `major`, `minor`, `build`, `ubr`, `is_server`, `host_arch`,
  `process_arch`, `is_elevated`, `version_string`.
- `cpu`: `brand`, `logical_processors`, `physical_cores`.
- `total_ram_bytes` (integer): Physical memory from `GlobalMemoryStatusEx`.
- `driver_verifier`: `configured` (bool), `verify_drivers` (array of strings),
  `verify_level_hex` (string), `warnings` (array of strings).

## `benchmarks[]` Entry

- `id` (string): Stable canonical workload identifier (e.g.,
  `meta.get_file_attributes.warm`, `dir_enum.full.10k`,
  `io.seq_read.unbuffered.1m`, `micro.create_close`, `mt.meta_stat_shared.t4`).
- `category` (string): One of `metadata`, `dir_enum`, `data_io`, `micro_ops`,
  `concurrency`.
- `status` (string): `"ok"`, `"error"`, or `"skipped"` (reserved; not currently
  emitted). Non-`"ok"` entries also include `error_message`, `win32_error`, and
  `ntstatus`. Consumers must check `status == "ok"` before reading `summary`:
  on `"error"`, `repetitions` may contain earlier completed repetitions while
  `summary` remains zeroed.
- `primary_metric` (string): `"ops_per_sec"`, `"mb_per_sec"`, or `"p50_us"`.
  Resolution contract for downstream comparators:
  - `"ops_per_sec"`: summary `summary.ops_per_sec.median` (IQR
    `summary.ops_per_sec.iqr`), per-rep `repetitions[].ops_per_sec`.
  - `"mb_per_sec"`: summary `summary.mb_per_sec.median` (IQR
    `summary.mb_per_sec.iqr`), per-rep `repetitions[].mb_per_sec`.
  - `"p50_us"`: derived as `summary.latency_ns.p50_median / 1000.0` (IQR
    `summary.latency_ns.p50_iqr / 1000.0`), per-rep
    `repetitions[].latency_ns.p50 / 1000.0`.
- `higher_is_better` (bool): `true` for throughput metrics, `false` for latency
  metrics (`dir_enum.ttfe.*`, `dir_enum.first_page.*`).
- `params` (object): Workload parameters (block size, file size, buffering,
  entry count, thread count, cold flag, etc.).
- `summary`:
  - `ops_per_sec` (`ScalarStats`): `median`, `iqr`, `q25`, `q75`, `min`, `max`,
    `mean`, `stddev`, `cv_pct`.
  - `mb_per_sec` (`ScalarStats` or `null`): Present for bandwidth-reporting
    workloads (`data_io` and concurrent I/O `mt.io_*`, where
    `primary_metric == "mb_per_sec"`).
  - `latency_ns`: `p50_median`, `p95_median`, `p99_median`, `p50_iqr`,
    `p95_iqr`, `p99_iqr`, `pooled_min`, `pooled_p50`, `pooled_p95`,
    `pooled_p99`, `pooled_max`. Percentiles use NIST R-7 linear interpolation.
  - `fs_process` (object or `null`): Aggregated target FS process metrics when
    `--target-pid` is set: `cpu_total_ms_median`, `cpu_user_ms_median`,
    `cpu_kernel_ms_median`, `cpu_us_per_op_median`, `rss_steady_bytes_median`,
    `rss_peak_bytes_max`, `private_peak_bytes_max`, `rss_delta_bytes_median`
    (median of per-repetition `rss_peak_bytes - rss_start_bytes`),
    `page_faults_delta_median`, `context_switches_delta_median` (nullable if
    unavailable or if worker threads contracted), `io_other_ops_delta_median`.
- `repetitions` (array): Raw per-repetition records (`rep_index`, `elapsed_ns`,
  `ops`, `bytes`, `ops_per_sec`, `mb_per_sec`, `latency_ns`, `fs_process`) so
  downstream statistical comparators can run nonparametric tests directly on
  per-repetition samples.
