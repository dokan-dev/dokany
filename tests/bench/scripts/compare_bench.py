#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Dokan Project Contributors
"""Noise-aware benchmark comparator and Markdown report generator for dokan_bench.

Compares schema_version 1 JSON reports produced by dokan_bench.exe across
baseline (e.g., Dokan 2.x), candidate (e.g., Dokan 3.x), and optional reference
(raw NTFS) targets in two modes:
  - Paired rounds (default for interleaved run_bench.ps1 output under rounds/
    or multi-run aggregation via --runs-dir / --round-dirs): computes per-round
    cand/base log-ratios, exact two-sided Wilcoxon signed-rank p-values, and
    Benjamini-Hochberg FDR q-values.
  - Unpaired repetitions (single-round --suite-dir or --baseline/--candidate):
    uses exact two-sided Mann-Whitney U p-values and Benjamini-Hochberg q-values
    with IQR noise-floor gating and small-n power checks.
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import re
import sys
from typing import Any

SCHEMA_VERSION = 1
DEFAULT_THRESHOLD_PCT = 5.0
DEFAULT_RSS_THRESHOLD_PCT = 15.0
DEFAULT_RSS_MIN_DELTA_BYTES = 4 * 1024 * 1024
DEFAULT_ALPHA = 0.05
DEFAULT_IQR_MULT = 1.5
EXACT_MWU_MAX_N = 30
EXACT_WILCOXON_MAX_N = 20

CATEGORY_ORDER = (
    "metadata",
    "dir_enum",
    "data_io",
    "micro_ops",
    "concurrency",
)

CATEGORY_TITLES = {
    "metadata": "Metadata & FastIO",
    "dir_enum": "Directory Enumeration",
    "data_io": "Sequential & Random Data I/O",
    "micro_ops": "Create / Delete / Rename Micro-Ops",
    "concurrency": "Multi-Threaded Concurrency Scaling",
}

MT_ID_RE = re.compile(r"^(mt\..+)\.t(\d+)$")

TELEMETRY_KEYS = (
    "p50_us",
    "p99_us",
    "cpu_us_per_op",
    "cpu_cycles_per_op",
    "client_cpu_us_per_op",
    "client_cpu_cycles_per_op",
    "io_read_ops",
    "io_write_ops",
    "io_other_ops",
    "io_read_ops_per_op",
    "io_write_ops_per_op",
    "io_other_ops_per_op",
    "io_read_bytes_per_op",
    "io_write_bytes_per_op",
    "io_other_bytes_per_op",
    "rss_peak_bytes",
    "rss_delta_bytes",
    "context_switches",
    "context_switches_per_op",
)

INT_TELEMETRY_KEYS = frozenset({
    "io_read_ops",
    "io_write_ops",
    "io_other_ops",
    "rss_peak_bytes",
    "rss_delta_bytes",
    "context_switches",
})


def _is_number(val: Any) -> bool:
  return isinstance(val, (int, float)) and not isinstance(val, bool)


def _opt_float(obj: Any, key: str) -> float | None:
  if isinstance(obj, dict) and _is_number(obj.get(key)):
    return float(obj[key])
  return None


def _opt_int(obj: Any, key: str) -> int | None:
  if isinstance(obj, dict) and _is_number(obj.get(key)):
    return int(obj[key])
  return None


def percentile_r7(sorted_values: list[float], pct: float) -> float:
  """Computes NIST R-7 linear-interpolated percentile on sorted values."""
  if not sorted_values:
    return 0.0
  n = len(sorted_values)
  if n == 1:
    return float(sorted_values[0])
  clamped = max(0.0, min(100.0, float(pct)))
  rank = (clamped / 100.0) * (n - 1)
  lo = int(math.floor(rank))
  hi = int(math.ceil(rank))
  frac = rank - lo
  return float(sorted_values[lo]) * (1.0 - frac) + float(sorted_values[hi]) * frac


def median_iqr(values: list[float]) -> tuple[float, float]:
  """Returns (median, iqr) using NIST R-7 interpolation."""
  if not values:
    return (0.0, 0.0)
  s = sorted(float(v) for v in values)
  med = percentile_r7(s, 50.0)
  q25 = percentile_r7(s, 25.0)
  q75 = percentile_r7(s, 75.0)
  return (med, q75 - q25)


def mann_whitney_min_p(n1: int, n2: int) -> float:
  """Returns the minimum achievable exact two-sided Mann-Whitney U p-value."""
  if n1 <= 0 or n2 <= 0:
    return 1.0
  total = math.comb(n1 + n2, n1)
  return min(1.0, 2.0 / float(total))


def wilcoxon_min_p(n_pairs: int) -> float:
  """Returns the minimum achievable exact two-sided Wilcoxon signed-rank p."""
  if n_pairs <= 0:
    return 1.0
  return min(1.0, 2.0 / float(1 << n_pairs))


def _compute_midranks(pooled: list[float]) -> tuple[list[float], list[int]]:
  """Returns (1-based midranks aligned with pooled, tie group sizes)."""
  n = len(pooled)
  order = sorted(range(n), key=lambda idx: pooled[idx])
  ranks = [0.0] * n
  tie_sizes: list[int] = []
  i = 0
  while i < n:
    j = i + 1
    while j < n and pooled[order[j]] == pooled[order[i]]:
      j += 1
    avg_rank = 0.5 * ((i + 1) + j)
    for k in range(i, j):
      ranks[order[k]] = avg_rank
    if j - i > 1:
      tie_sizes.append(j - i)
    i = j
  return ranks, tie_sizes


def _exact_rank_sum_two_sided_p(doubled_ranks: list[int], n1: int) -> float:
  """Computes exact two-sided permutation p-value over doubled integer ranks."""
  n_total = len(doubled_ranks)
  obs_sum = sum(doubled_ranks[:n1])
  dp: list[dict[int, int]] = [{} for _ in range(n1 + 1)]
  dp[0][0] = 1
  for idx, val in enumerate(doubled_ranks):
    upper_j = min(n1, idx + 1)
    for j in range(upper_j, 0, -1):
      prev = dp[j - 1]
      curr = dp[j]
      for s, cnt in prev.items():
        ns = s + val
        curr[ns] = curr.get(ns, 0) + cnt
  total = math.comb(n_total, n1)
  dist = dp[n1]
  lower_cnt = sum(cnt for s, cnt in dist.items() if s <= obs_sum)
  upper_cnt = sum(cnt for s, cnt in dist.items() if s >= obs_sum)
  return min(1.0, 2.0 * float(min(lower_cnt, upper_cnt)) / float(total))


def mann_whitney_u_two_sided(
    xs: list[float], ys: list[float]
) -> tuple[float, float, float]:
  """Computes (U1, two_sided_p, min_achievable_p) for independent samples."""
  n1 = len(xs)
  n2 = len(ys)
  p_min = mann_whitney_min_p(n1, n2)
  if n1 == 0 or n2 == 0:
    return (0.0, 1.0, p_min)

  pooled = [float(v) for v in xs] + [float(v) for v in ys]
  ranks, tie_sizes = _compute_midranks(pooled)
  r1 = sum(ranks[:n1])
  u1 = r1 - (n1 * (n1 + 1)) / 2.0

  n_total = n1 + n2
  if n_total <= EXACT_MWU_MAX_N:
    doubled = [int(round(2.0 * r)) for r in ranks]
    p_val = _exact_rank_sum_two_sided_p(doubled, n1)
    return (u1, p_val, p_min)

  # Large-sample tie-corrected, continuity-corrected normal approximation.
  mean_u = (n1 * n2) / 2.0
  tie_term = sum(t**3 - t for t in tie_sizes)
  denom = n_total * (n_total - 1)
  var_u = (n1 * n2 / 12.0) * ((n_total + 1.0) - (tie_term / float(denom)))
  if var_u <= 0.0:
    return (u1, 1.0, p_min)
  diff = abs(u1 - mean_u)
  z = max(0.0, diff - 0.5) / math.sqrt(var_u)
  p_val = min(1.0, math.erfc(z / math.sqrt(2.0)))
  return (u1, p_val, p_min)


def wilcoxon_signed_rank_two_sided(
    diffs: list[float],
) -> tuple[float, float, float]:
  """Computes (W_plus, two_sided_p, min_achievable_p) for paired differences.

  p_min is derived from total paired rounds (len(diffs)) so identical zero-diff
  rounds classify as NEUTRAL rather than UNDERPOWERED.
  """
  p_min = wilcoxon_min_p(len(diffs))
  nz = [float(d) for d in diffs if d != 0.0]
  n_nz = len(nz)
  if n_nz == 0:
    return (0.0, 1.0, p_min)

  ranks, tie_sizes = _compute_midranks([abs(d) for d in nz])
  w_plus = sum(r for r, d in zip(ranks, nz) if d > 0.0)

  if n_nz <= EXACT_WILCOXON_MAX_N:
    doubled = [int(round(2.0 * r)) for r in ranks]
    obs_pos = sum(dr for dr, d in zip(doubled, nz) if d > 0.0)
    dp: dict[int, int] = {0: 1}
    for dr in doubled:
      nxt = dict(dp)
      for s, cnt in dp.items():
        nxt[s + dr] = nxt.get(s + dr, 0) + cnt
      dp = nxt
    total = float(1 << n_nz)
    lower = sum(cnt for s, cnt in dp.items() if s <= obs_pos)
    upper = sum(cnt for s, cnt in dp.items() if s >= obs_pos)
    return (w_plus, min(1.0, 2.0 * float(min(lower, upper)) / total), p_min)

  mean_w = (n_nz * (n_nz + 1)) / 4.0
  tie_term = sum(t**3 - t for t in tie_sizes)
  var_w = (n_nz * (n_nz + 1) * (2 * n_nz + 1)) / 24.0 - (tie_term / 48.0)
  if var_w <= 0.0:
    return (w_plus, 1.0, p_min)
  z = max(0.0, abs(w_plus - mean_w) - 0.5) / math.sqrt(var_w)
  return (w_plus, min(1.0, math.erfc(z / math.sqrt(2.0))), p_min)


def benjamini_hochberg(p_values: list[float | None]) -> list[float | None]:
  """Returns Benjamini-Hochberg FDR-adjusted q-values preserving input order."""
  out: list[float | None] = [None] * len(p_values)
  indexed = [(i, float(p)) for i, p in enumerate(p_values) if p is not None]
  m = len(indexed)
  if m == 0:
    return out
  indexed.sort(key=lambda item: item[1])
  running = 1.0
  for rank in range(m, 0, -1):
    idx, p_val = indexed[rank - 1]
    running = min(running, (p_val * float(m)) / float(rank))
    out[idx] = max(0.0, min(1.0, running))
  return out


def _classify_delta(
    raw_delta_pct: float,
    signed_gain_pct: float,
    p_value: float,
    p_min: float,
    combined_iqr_pct: float,
    *,
    threshold_pct: float,
    alpha: float,
    iqr_mult: float,
    effect_mag: float | None = None,
    spread_mag: float | None = None,
    threshold_mag: float | None = None,
) -> str:
  if p_min >= alpha:
    return "UNDERPOWERED"
  eff = abs(raw_delta_pct) if effect_mag is None else effect_mag
  spr = combined_iqr_pct if spread_mag is None else spread_mag
  thr = threshold_pct if threshold_mag is None else threshold_mag
  if eff < thr:
    return "NEUTRAL"
  if p_value < alpha and eff > (iqr_mult * spr):
    return "IMPROVED" if signed_gain_pct > 0.0 else "REGRESSED"
  return "NOISE"


def _apply_fdr_to_rows(
    rows: list[dict[str, Any]],
    *,
    gate_fdr: bool,
    threshold_pct: float,
    alpha: float,
    iqr_mult: float,
) -> None:
  p_list = [
      r["p_value"] if r["verdict"] not in ("ERROR", "UNDERPOWERED") else None
      for r in rows
  ]
  q_list = benjamini_hochberg(p_list)
  thr_log = math.log1p(threshold_pct / 100.0)
  for row, q_val in zip(rows, q_list):
    row["q_value"] = q_val
    if gate_fdr and q_val is not None and row["verdict"] not in (
        "ERROR",
        "UNDERPOWERED",
    ):
      log_med = row.get("log_delta_median")
      log_iqr = row.get("log_delta_iqr")
      use_log = log_med is not None and log_iqr is not None
      row["verdict"] = _classify_delta(
          row["raw_delta_pct"],
          row["signed_gain_pct"],
          q_val,
          row["p_min"],
          row["combined_iqr_pct"],
          threshold_pct=threshold_pct,
          alpha=alpha,
          iqr_mult=iqr_mult,
          effect_mag=abs(log_med) if use_log else None,
          spread_mag=log_iqr if use_log else None,
          threshold_mag=thr_log if use_log else None,
      )


def load_bench_report(path: Path) -> dict[str, Any]:
  """Loads and validates a dokan_bench schema_version 1 JSON report."""
  with path.open("r", encoding="utf-8") as fh:
    data = json.load(fh)
  if not isinstance(data, dict):
    raise ValueError(f"{path}: top-level JSON value must be an object")
  version = data.get("schema_version")
  if version != SCHEMA_VERSION:
    raise ValueError(
        f"{path}: unsupported schema_version={version!r} "
        f"(expected {SCHEMA_VERSION})"
    )
  for key in ("target", "environment", "config", "benchmarks"):
    if key not in data:
      raise ValueError(f"{path}: missing required top-level field '{key}'")
  for key in ("target", "environment", "config"):
    if not isinstance(data[key], dict):
      raise ValueError(
          f"{path}: '{key}' must be an object, got {type(data[key]).__name__}"
      )
  if not isinstance(data["benchmarks"], list):
    raise ValueError(f"{path}: 'benchmarks' must be an array")
  for idx, item in enumerate(data["benchmarks"]):
    if not isinstance(item, dict):
      raise ValueError(
          f"{path}: benchmarks[{idx}] must be an object, got "
          f"{type(item).__name__}"
      )
  return data


def _require_number(obj: dict[str, Any], key: str, context: str) -> float:
  val = obj.get(key)
  if not _is_number(val):
    raise ValueError(f"{context}: field '{key}' must be a number, got {val!r}")
  return float(val)


def resolve_primary_metric(entry: dict[str, Any]) -> dict[str, Any]:
  """Resolves primary metric median, IQR, unit, and raw per-rep samples.

  Follows tests/bench/schema.md verbatim:
    - "ops_per_sec" -> summary.ops_per_sec.{median,iqr}, reps[].ops_per_sec
    - "mb_per_sec"  -> summary.mb_per_sec.{median,iqr}, reps[].mb_per_sec
    - "p50_us"      -> summary.latency_ns.{p50_median,p50_iqr} / 1000.0,
                       reps[].latency_ns.p50 / 1000.0
  """
  wid = str(entry.get("id", "<unknown>"))
  status = str(entry.get("status", "error"))
  metric = str(entry.get("primary_metric", "ops_per_sec"))
  higher_is_better = bool(entry.get("higher_is_better", True))
  if status != "ok":
    return {
        "ok": False,
        "status": status,
        "metric": metric,
        "higher_is_better": higher_is_better,
        "median": 0.0,
        "iqr": 0.0,
        "samples": [],
        "error_message": str(entry.get("error_message", "")),
    }

  summary = entry.get("summary")
  if not isinstance(summary, dict):
    raise ValueError(f"Workload '{wid}': missing or invalid 'summary' object")
  reps = entry.get("repetitions") or []
  if not isinstance(reps, list):
    raise ValueError(f"Workload '{wid}': 'repetitions' must be an array")

  if metric == "mb_per_sec":
    obj = summary.get("mb_per_sec")
    if not isinstance(obj, dict):
      raise ValueError(
          f"Workload '{wid}' declares primary_metric='mb_per_sec' "
          "but summary.mb_per_sec is missing or null"
      )
    med = _require_number(obj, "median", f"Workload '{wid}' summary.mb_per_sec")
    iqr = _require_number(obj, "iqr", f"Workload '{wid}' summary.mb_per_sec")
    samples = [
        float(r["mb_per_sec"])
        for r in reps
        if isinstance(r, dict) and _is_number(r.get("mb_per_sec"))
    ]
  elif metric == "p50_us":
    obj = summary.get("latency_ns")
    if not isinstance(obj, dict):
      raise ValueError(
          f"Workload '{wid}' declares primary_metric='p50_us' "
          "but summary.latency_ns is missing or null"
      )
    med = _require_number(
        obj, "p50_median", f"Workload '{wid}' summary.latency_ns"
    ) / 1000.0
    iqr = _require_number(
        obj, "p50_iqr", f"Workload '{wid}' summary.latency_ns"
    ) / 1000.0
    samples = [
        float(r["latency_ns"]["p50"]) / 1000.0
        for r in reps
        if isinstance(r, dict)
        and isinstance(r.get("latency_ns"), dict)
        and _is_number(r["latency_ns"].get("p50"))
    ]
  elif metric == "ops_per_sec":
    obj = summary.get("ops_per_sec")
    if not isinstance(obj, dict):
      raise ValueError(
          f"Workload '{wid}' declares primary_metric='ops_per_sec' "
          "but summary.ops_per_sec is missing or null"
      )
    med = _require_number(obj, "median", f"Workload '{wid}' summary.ops_per_sec")
    iqr = _require_number(obj, "iqr", f"Workload '{wid}' summary.ops_per_sec")
    samples = [
        float(r["ops_per_sec"])
        for r in reps
        if isinstance(r, dict) and _is_number(r.get("ops_per_sec"))
    ]
  else:
    raise ValueError(
        f"Workload '{wid}' has unsupported primary_metric={metric!r}"
    )

  return {
      "ok": True,
      "status": status,
      "metric": metric,
      "higher_is_better": higher_is_better,
      "median": med,
      "iqr": iqr,
      "samples": samples,
      "error_message": "",
  }


def _extract_p99_samples_us(entry: dict[str, Any]) -> list[float]:
  reps = entry.get("repetitions") or []
  out = [
      float(r["latency_ns"]["p99"]) / 1000.0
      for r in reps
      if isinstance(r, dict)
      and isinstance(r.get("latency_ns"), dict)
      and _is_number(r["latency_ns"].get("p99"))
  ]
  if out:
    return out
  lat = (entry.get("summary") or {}).get("latency_ns") or {}
  p99 = _opt_float(lat, "p99_median")
  return [p99 / 1000.0] if p99 is not None else []


def _record_field(
    bucket: list[tuple[str, Any]], label: str, value: Any
) -> None:
  if value is not None and value != "":
    bucket.append((label, value))


def _check_uniform(
    warnings: list[str], title: str, items: list[tuple[str, Any]]
) -> None:
  if len({v for _, v in items}) > 1:
    seen: list[tuple[str, Any]] = []
    seen_set: set[tuple[str, Any]] = set()
    for pair in items:
      if pair not in seen_set:
        seen.append(pair)
        seen_set.add(pair)
    detail = ", ".join(f"{k}={v}" for k, v in seen)
    warnings.append(f"{title} mismatch across targets: {detail}")


def _audit_verifier_entry(label: str, dv: dict[str, Any]) -> list[str]:
  warnings: list[str] = []
  if dv.get("configured"):
    drivers = ", ".join(str(d) for d in (dv.get("verify_drivers") or []))
    level_hex = str(dv.get("verify_level_hex", "0x00000000"))
    state_note = (
        ", setting_state_nonzero=True"
        if dv.get("setting_state_nonzero")
        else ""
    )
    warnings.append(
        f"Driver Verifier configured during '{label}' "
        f"(drivers=[{drivers}], level={level_hex}{state_note}); timing results "
        "may be distorted by SpecialPool/IRQL checks."
    )
  if dv.get("runtime_active") is True:
    cnt = dv.get("runtime_driver_count")
    r_hex = str(dv.get("runtime_level_hex") or "0x00000000")
    warnings.append(
        f"Driver Verifier actively running during '{label}' "
        f"(drivers={cnt}, level={r_hex}); reboot after 'verifier /reset'."
    )
  elif dv.get("runtime_active") is None and dv.get("runtime_probe_ntstatus") is not None:
    st = int(dv["runtime_probe_ntstatus"]) & 0xFFFFFFFF
    warnings.append(
        f"Live Driver Verifier probe unavailable during '{label}' "
        f"(NTSTATUS=0x{st:08x})."
    )
  return warnings


def audit_environment_hygiene(reports: list[dict[str, Any]]) -> list[str]:
  """Checks Driver Verifier state and OS/CPU/config consistency across runs."""
  warnings: list[str] = []
  buckets: dict[str, list[tuple[str, Any]]] = {
      "Tool version": [],
      "OS version": [],
      "CPU brand": [],
      "Logical CPU count": [],
      "Benchmark profile": [],
      "PRNG seed": [],
      "Target rep duration (ms)": [],
      "Warmup reps": [],
      "Measured reps": [],
      "Cold wait (ms)": [],
      "I/O file bytes": [],
      "Micro batch size": [],
      "Metadata corpus size": [],
  }
  config_fields = (
      ("profile", "Benchmark profile"),
      ("seed", "PRNG seed"),
      ("target_rep_ms", "Target rep duration (ms)"),
      ("warmup_reps", "Warmup reps"),
      ("measured_reps", "Measured reps"),
      ("cold_wait_ms", "Cold wait (ms)"),
      ("io_file_bytes", "I/O file bytes"),
      ("micro_batch_size", "Micro batch size"),
      ("meta_corpus_size", "Metadata corpus size"),
  )

  for idx, report in enumerate(reports):
    target = report.get("target") or {}
    label = str(target.get("label") or f"target_{idx}")
    env = report.get("environment") or {}
    cfg = report.get("config") or {}
    tool_ver = str((report.get("tool") or {}).get("version") or "")
    _record_field(buckets["Tool version"], label, tool_ver)
    warnings.extend(_audit_verifier_entry(label, env.get("driver_verifier") or {}))

    os_info = env.get("os") or {}
    os_ver = str(os_info.get("version_string") or os_info.get("build") or "")
    _record_field(buckets["OS version"], label, os_ver)

    cpu_info = env.get("cpu") or {}
    _record_field(buckets["CPU brand"], label, str(cpu_info.get("brand") or ""))
    lcpu = cpu_info.get("logical_processors")
    if isinstance(lcpu, int) and not isinstance(lcpu, bool):
      buckets["Logical CPU count"].append((label, lcpu))

    for cfg_key, title in config_fields:
      val = cfg.get(cfg_key)
      if val is not None and not isinstance(val, bool):
        _record_field(buckets[title], label, val)

  for title, items in buckets.items():
    _check_uniform(warnings, title, items)
  return _dedupe_strings(warnings)


def _has_implicit_v2_memfs_case_flag(
    opts: list[str], target: dict[str, Any] | None
) -> bool:
  if target is None:
    return False
  fs_impl = str(target.get("fs_impl") or "").lower()
  ver = str(target.get("dokan_version") or "").lower()
  label = str(target.get("label") or "").lower()
  is_v2 = ver.startswith("2.") or (
      ver in ("", "unknown") and label.startswith("dokan2_")
  )
  return (
      fs_impl == "memfs"
      and is_v2
      and not any(str(t).lower() in ("/b", "-b") for t in opts)
  )


def _normalize_mount_options(
    opts: list[str], *, target: dict[str, Any] | None = None
) -> list[str]:
  """Normalizes /r, /l, and Dokan 2.x memfs's implicit /b flag."""
  out: list[str] = []
  i = 0
  while i < len(opts):
    tok = str(opts[i])
    low = tok.lower()
    if low in ("/r", "-r", "/l", "-l") and i + 1 < len(opts):
      out.append(low)
      out.append("<dir>" if low.endswith("r") else "<drive>")
      i += 2
      continue
    out.append(tok)
    i += 1
  if _has_implicit_v2_memfs_case_flag(out, target):
    out.append("/b")
  return out


def _extra_ab_mount_delta(
    bt: dict[str, Any], ct: dict[str, Any]
) -> list[str] | None:
  """Returns appended flags for a dokan3_*_<extra> A/B pair, else None."""
  bl = str(bt.get("label") or "")
  cl = str(ct.get("label") or "")
  if bl not in ("dokan3_memfs", "dokan3_mirror") or not cl.startswith(f"{bl}_"):
    return None
  b_opts = _normalize_mount_options(bt.get("mount_options") or [], target=bt)
  c_opts = _normalize_mount_options(ct.get("mount_options") or [], target=ct)
  if len(c_opts) > len(b_opts) and c_opts[: len(b_opts)] == b_opts:
    return c_opts[len(b_opts) :]
  return None


def _fmt_target_mount_opts(target: dict[str, Any]) -> str:
  raw = list(target.get("mount_options") or [])
  base = " ".join(str(t) for t in raw) or "none"
  if _has_implicit_v2_memfs_case_flag(raw, target):
    return f"{base} [implicit /b]"
  return base


def audit_pair_hygiene(
    base_report: dict[str, Any],
    cand_report: dict[str, Any],
    *,
    gate_regressions: bool,
) -> list[str]:
  """Checks sector size, cluster size, and mount options on gated pairs."""
  if not gate_regressions:
    return []
  warnings: list[str] = []
  bt = base_report.get("target") or {}
  ct = cand_report.get("target") or {}
  bl = str(bt.get("label") or "base")
  cl = str(ct.get("label") or "cand")
  for key, desc in (
      ("volume_bytes_per_sector", "Volume sector size"),
      ("volume_allocation_unit_bytes", "Volume cluster size"),
  ):
    bv, cv = bt.get(key), ct.get(key)
    if bv is not None and cv is not None and bv != cv:
      warnings.append(f"{desc} mismatch: {bl}={bv} vs {cl}={cv}")
  b_opts = _normalize_mount_options(bt.get("mount_options") or [], target=bt)
  c_opts = _normalize_mount_options(ct.get("mount_options") or [], target=ct)
  if b_opts != c_opts and _extra_ab_mount_delta(bt, ct) is None:
    warnings.append(
        f"Mount options differ between '{bl}' ({_fmt_target_mount_opts(bt)}) "
        f"and '{cl}' ({_fmt_target_mount_opts(ct)})."
    )
  return warnings


def _dedupe_strings(items: list[str]) -> list[str]:
  seen: set[str] = set()
  out: list[str] = []
  for item in items:
    if item not in seen:
      seen.add(item)
      out.append(item)
  return out


def _find_param_mismatches(
    base_entry: dict[str, Any], cand_entry: dict[str, Any]
) -> list[str]:
  base_p = base_entry.get("params")
  cand_p = cand_entry.get("params")
  if not isinstance(base_p, dict):
    base_p = {}
  if not isinstance(cand_p, dict):
    cand_p = {}
  return [
      f"{key}: {base_p.get(key)!r} vs {cand_p.get(key)!r}"
      for key in sorted(set(base_p.keys()) | set(cand_p.keys()))
      if base_p.get(key) != cand_p.get(key)
  ]


def _rep_ratio_median(
    entry: dict[str, Any], proc_key: str, field: str
) -> float | None:
  vals: list[float] = []
  for r in entry.get("repetitions") or []:
    if not isinstance(r, dict):
      continue
    ops = _opt_float(r, "ops")
    proc = r.get(proc_key)
    num = _opt_float(proc, field)
    if ops and ops > 0.0 and num is not None:
      vals.append(num / ops)
  return median_iqr(vals)[0] if vals else None


def _empty_telemetry() -> dict[str, Any]:
  return {k: None for k in TELEMETRY_KEYS}


def _extract_telemetry(entry: dict[str, Any] | None) -> dict[str, Any]:
  """Extracts latency, FS process, and client CPU summary telemetry."""
  if not entry or entry.get("status") != "ok":
    return _empty_telemetry()
  summary = entry.get("summary") or {}
  lat = summary.get("latency_ns") or {}
  proc = summary.get("fs_process")
  client = summary.get("client_process")
  p50_ns = _opt_float(lat, "p50_median")
  p99_ns = _opt_float(lat, "p99_median")

  def fs_per_op(summary_key: str, rep_delta_key: str) -> float | None:
    direct = _opt_float(proc, summary_key)
    if direct is not None:
      return direct
    return _rep_ratio_median(entry, "fs_process", rep_delta_key)

  return {
      "p50_us": (p50_ns / 1000.0) if p50_ns is not None else None,
      "p99_us": (p99_ns / 1000.0) if p99_ns is not None else None,
      "cpu_us_per_op": _opt_float(proc, "cpu_us_per_op_median"),
      "cpu_cycles_per_op": _opt_float(proc, "cpu_cycles_per_op_median"),
      "client_cpu_us_per_op": _opt_float(client, "cpu_us_per_op_median"),
      "client_cpu_cycles_per_op": _opt_float(client, "cpu_cycles_per_op_median"),
      "io_read_ops": _opt_int(proc, "io_read_ops_delta_median"),
      "io_write_ops": _opt_int(proc, "io_write_ops_delta_median"),
      "io_other_ops": _opt_int(proc, "io_other_ops_delta_median"),
      "io_read_ops_per_op": fs_per_op(
          "io_read_ops_per_op_median", "io_read_ops_delta"
      ),
      "io_write_ops_per_op": fs_per_op(
          "io_write_ops_per_op_median", "io_write_ops_delta"
      ),
      "io_other_ops_per_op": fs_per_op(
          "io_other_ops_per_op_median", "io_other_ops_delta"
      ),
      "io_read_bytes_per_op": fs_per_op(
          "io_read_bytes_per_op_median", "io_read_bytes_delta"
      ),
      "io_write_bytes_per_op": fs_per_op(
          "io_write_bytes_per_op_median", "io_write_bytes_delta"
      ),
      "io_other_bytes_per_op": fs_per_op(
          "io_other_bytes_per_op_median", "io_other_bytes_delta"
      ),
      "rss_peak_bytes": _opt_int(proc, "rss_peak_bytes_max"),
      "rss_delta_bytes": _opt_int(proc, "rss_delta_bytes_median"),
      "context_switches": _opt_int(proc, "context_switches_delta_median"),
      "context_switches_per_op": fs_per_op(
          "context_switches_per_op_median", "context_switches_delta"
      ),
  }


def _aggregate_telemetries(items: list[dict[str, Any]]) -> dict[str, Any]:
  """Aggregates per-round telemetry dicts (max for rss_peak, median else)."""
  out = _empty_telemetry()
  for key in TELEMETRY_KEYS:
    vals = [float(t[key]) for t in items if t.get(key) is not None]
    if not vals:
      continue
    agg = max(vals) if key == "rss_peak_bytes" else median_iqr(vals)[0]
    out[key] = int(round(agg)) if key in INT_TELEMETRY_KEYS else agg
  return out


def _evaluate_rss(
    base_tel: dict[str, Any],
    cand_tel: dict[str, Any],
    rss_threshold_pct: float,
) -> tuple[float | None, bool]:
  b_rss = base_tel["rss_peak_bytes"]
  c_rss = cand_tel["rss_peak_bytes"]
  if b_rss is None or c_rss is None or b_rss <= 0:
    return (None, False)
  delta_pct = ((c_rss - b_rss) / float(b_rss)) * 100.0
  regressed = (
      delta_pct >= rss_threshold_pct
      and (c_rss - b_rss) >= DEFAULT_RSS_MIN_DELTA_BYTES
  )
  return (delta_pct, regressed)


def _evaluate_p99_unpaired(
    base_samples: list[float],
    cand_samples: list[float],
    *,
    threshold_pct: float,
    alpha: float,
    iqr_mult: float,
) -> tuple[float | None, float | None, bool]:
  if not base_samples or not cand_samples:
    return (None, None, False)
  b_med, b_iqr = median_iqr(base_samples)
  c_med, c_iqr = median_iqr(cand_samples)
  if b_med <= 0.0:
    return (None, None, False)
  delta_pct = ((c_med - b_med) / b_med) * 100.0
  iqr_pct = max(
      (b_iqr / b_med) * 100.0,
      (c_iqr / c_med) * 100.0 if c_med > 0.0 else 0.0,
  )
  _, p_val, p_min = mann_whitney_u_two_sided(base_samples, cand_samples)
  reg = (
      p_min < alpha
      and delta_pct >= threshold_pct
      and p_val < alpha
      and delta_pct > (iqr_mult * iqr_pct)
  )
  return (delta_pct, p_val, reg)


def _evaluate_p99_paired(
    pairs_us: list[tuple[float, float]],
    *,
    threshold_pct: float,
    alpha: float,
    iqr_mult: float,
) -> tuple[float | None, float | None, bool]:
  valid = [(b, c) for b, c in pairs_us if b > 0.0 and c > 0.0]
  if not valid:
    return (None, None, False)
  diffs = [math.log(c / b) for b, c in valid]
  log_med, log_iqr = median_iqr(diffs)
  delta_pct = math.expm1(log_med) * 100.0
  _, p_val, p_min = wilcoxon_signed_rank_two_sided(diffs)
  reg = (
      p_min < alpha
      and log_med >= math.log1p(threshold_pct / 100.0)
      and p_val < alpha
      and log_med > (iqr_mult * log_iqr)
  )
  return (delta_pct, p_val, reg)


def _make_error_row(
    wid: str,
    category: str,
    metric: str,
    higher_is_better: bool,
    *,
    base_med: float | None,
    cand_med: float | None,
    ref_med: float | None,
    base_n: int,
    cand_n: int,
    param_mismatches: list[str],
    base_tel: dict[str, Any],
    cand_tel: dict[str, Any],
    error_detail: str,
) -> dict[str, Any]:
  return {
      "id": wid,
      "category": category,
      "primary_metric": metric,
      "higher_is_better": higher_is_better,
      "verdict": "ERROR",
      "baseline_median": base_med,
      "candidate_median": cand_med,
      "reference_median": ref_med,
      "raw_delta_pct": None,
      "signed_gain_pct": None,
      "vs_reference_ratio": None,
      "p_value": None,
      "q_value": None,
      "p_min": None,
      "combined_iqr_pct": None,
      "baseline_n": base_n,
      "candidate_n": cand_n,
      "param_mismatches": param_mismatches,
      "p99_delta_pct": None,
      "p99_p_value": None,
      "p99_regressed": False,
      "rss_delta_pct": None,
      "rss_regressed": False,
      "baseline_telemetry": base_tel,
      "candidate_telemetry": cand_tel,
      "error_detail": error_detail,
  }


def compare_workload(
    base_entry: dict[str, Any],
    cand_entry: dict[str, Any],
    ref_entry: dict[str, Any] | None = None,
    *,
    threshold_pct: float = DEFAULT_THRESHOLD_PCT,
    rss_threshold_pct: float = DEFAULT_RSS_THRESHOLD_PCT,
    alpha: float = DEFAULT_ALPHA,
    iqr_mult: float = DEFAULT_IQR_MULT,
) -> dict[str, Any]:
  """Compares one workload using unpaired repetition samples (Mann-Whitney U)."""
  wid = str(cand_entry.get("id") or base_entry.get("id"))
  category = str(cand_entry.get("category") or base_entry.get("category") or "")
  base_m = resolve_primary_metric(base_entry)
  cand_m = resolve_primary_metric(cand_entry)
  ref_m = resolve_primary_metric(ref_entry) if ref_entry is not None else None
  param_mismatches = _find_param_mismatches(base_entry, cand_entry)
  base_tel = _extract_telemetry(base_entry)
  cand_tel = _extract_telemetry(cand_entry)
  higher_is_better = cand_m["higher_is_better"]
  metric = cand_m["metric"]

  ref_ok = (
      ref_m is not None
      and ref_m["ok"]
      and ref_m["metric"] == metric
      and ref_m["higher_is_better"] == higher_is_better
  )
  ref_med = ref_m["median"] if ref_ok else None

  err_parts: list[str] = []
  if not base_m["ok"]:
    err_parts.append(f"baseline={base_m['status']}: {base_m['error_message']}")
  if not cand_m["ok"]:
    err_parts.append(f"candidate={cand_m['status']}: {cand_m['error_message']}")
  if base_m["ok"] and cand_m["ok"] and (
      base_m["metric"] != cand_m["metric"]
      or base_m["higher_is_better"] != cand_m["higher_is_better"]
  ):
    err_parts.append(
        "incompatible primary_metric/direction: "
        f"baseline=({base_m['metric']}, higher={base_m['higher_is_better']}) "
        f"vs candidate=({cand_m['metric']}, higher={cand_m['higher_is_better']})"
    )
  elif base_m["ok"] and base_m["median"] <= 0.0:
    err_parts.append(f"non-positive baseline median ({base_m['median']})")

  if err_parts:
    return _make_error_row(
        wid, category, metric, higher_is_better,
        base_med=base_m["median"] if base_m["ok"] else None,
        cand_med=cand_m["median"] if cand_m["ok"] else None,
        ref_med=ref_med,
        base_n=len(base_m["samples"]),
        cand_n=len(cand_m["samples"]),
        param_mismatches=param_mismatches,
        base_tel=base_tel,
        cand_tel=cand_tel,
        error_detail="; ".join(err_parts),
    )

  base_med = base_m["median"]
  cand_med = cand_m["median"]
  raw_delta_pct = ((cand_med - base_med) / base_med) * 100.0
  signed_gain_pct = raw_delta_pct if higher_is_better else -raw_delta_pct
  base_iqr_pct = (base_m["iqr"] / base_med) * 100.0
  cand_iqr_pct = (cand_m["iqr"] / cand_med) * 100.0 if cand_med > 0.0 else 0.0
  combined_iqr_pct = max(base_iqr_pct, cand_iqr_pct)
  _, p_value, p_min = mann_whitney_u_two_sided(
      base_m["samples"], cand_m["samples"]
  )
  verdict = _classify_delta(
      raw_delta_pct, signed_gain_pct, p_value, p_min, combined_iqr_pct,
      threshold_pct=threshold_pct, alpha=alpha, iqr_mult=iqr_mult,
  )
  p99_delta, p99_p, p99_reg = _evaluate_p99_unpaired(
      _extract_p99_samples_us(base_entry),
      _extract_p99_samples_us(cand_entry),
      threshold_pct=threshold_pct, alpha=alpha, iqr_mult=iqr_mult,
  )
  rss_delta, rss_reg = _evaluate_rss(base_tel, cand_tel, rss_threshold_pct)
  vs_ref = (cand_med / ref_med) if (ref_med is not None and ref_med > 0.0) else None

  return {
      "id": wid,
      "category": category,
      "primary_metric": metric,
      "higher_is_better": higher_is_better,
      "verdict": verdict,
      "baseline_median": base_med,
      "candidate_median": cand_med,
      "reference_median": ref_med,
      "raw_delta_pct": raw_delta_pct,
      "signed_gain_pct": signed_gain_pct,
      "vs_reference_ratio": vs_ref,
      "p_value": p_value,
      "q_value": None,
      "p_min": p_min,
      "combined_iqr_pct": combined_iqr_pct,
      "baseline_n": len(base_m["samples"]),
      "candidate_n": len(cand_m["samples"]),
      "param_mismatches": param_mismatches,
      "p99_delta_pct": p99_delta,
      "p99_p_value": p99_p,
      "p99_regressed": p99_reg,
      "rss_delta_pct": rss_delta,
      "rss_regressed": rss_reg,
      "baseline_telemetry": base_tel,
      "candidate_telemetry": cand_tel,
      "error_detail": "",
  }


def compare_paired_workload(
    wid: str,
    round_entries: list[tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None]],
    *,
    threshold_pct: float = DEFAULT_THRESHOLD_PCT,
    rss_threshold_pct: float = DEFAULT_RSS_THRESHOLD_PCT,
    alpha: float = DEFAULT_ALPHA,
    iqr_mult: float = DEFAULT_IQR_MULT,
) -> dict[str, Any]:
  """Compares one workload across paired outer rounds (Wilcoxon signed-rank)."""
  first_b, first_c = round_entries[0][1], round_entries[0][2]
  category = str(first_c.get("category") or first_b.get("category") or "")
  metric = str(first_c.get("primary_metric") or "ops_per_sec")
  higher_is_better = bool(first_c.get("higher_is_better", True))

  base_vals: list[float] = []
  cand_vals: list[float] = []
  ref_vals: list[float] = []
  base_tels: list[dict[str, Any]] = []
  cand_tels: list[dict[str, Any]] = []
  p99_pairs: list[tuple[float, float]] = []
  mismatches: list[str] = []
  err_parts: list[str] = []

  for rname, b_ent, c_ent, r_ent in round_entries:
    bm = resolve_primary_metric(b_ent)
    cm = resolve_primary_metric(c_ent)
    mismatches.extend(_find_param_mismatches(b_ent, c_ent))
    if not bm["ok"]:
      err_parts.append(f"{rname} baseline={bm['status']}: {bm['error_message']}")
      continue
    if not cm["ok"]:
      err_parts.append(f"{rname} candidate={cm['status']}: {cm['error_message']}")
      continue
    if (
        bm["metric"] != metric
        or cm["metric"] != metric
        or bm["higher_is_better"] != higher_is_better
        or cm["higher_is_better"] != higher_is_better
    ):
      err_parts.append(f"{rname} incompatible primary_metric/direction")
      continue
    if bm["median"] <= 0.0 or cm["median"] <= 0.0:
      err_parts.append(
          f"{rname} non-positive median (base={bm['median']}, cand={cm['median']})"
      )
      continue
    base_vals.append(bm["median"])
    cand_vals.append(cm["median"])
    bt = _extract_telemetry(b_ent)
    ct = _extract_telemetry(c_ent)
    base_tels.append(bt)
    cand_tels.append(ct)
    if bt["p99_us"] is not None and ct["p99_us"] is not None:
      p99_pairs.append((bt["p99_us"], ct["p99_us"]))
    if r_ent is not None:
      rm = resolve_primary_metric(r_ent)
      if rm["ok"] and rm["metric"] == metric and rm["higher_is_better"] == higher_is_better:
        ref_vals.append(rm["median"])

  base_tel = _aggregate_telemetries(base_tels)
  cand_tel = _aggregate_telemetries(cand_tels)
  ref_med = median_iqr(ref_vals)[0] if ref_vals else None
  uniq_mm = _dedupe_strings(mismatches)

  if err_parts or not base_vals:
    return _make_error_row(
        wid, category, metric, higher_is_better,
        base_med=median_iqr(base_vals)[0] if base_vals else None,
        cand_med=median_iqr(cand_vals)[0] if cand_vals else None,
        ref_med=ref_med,
        base_n=len(base_vals),
        cand_n=len(cand_vals),
        param_mismatches=uniq_mm,
        base_tel=base_tel,
        cand_tel=cand_tel,
        error_detail="; ".join(err_parts) or "no valid paired rounds",
    )

  log_ratios = [math.log(c / b) for b, c in zip(base_vals, cand_vals)]
  log_med, log_iqr = median_iqr(log_ratios)
  raw_delta_pct = math.expm1(log_med) * 100.0
  ratio_iqr_pct = math.expm1(log_iqr) * 100.0
  signed_gain_pct = raw_delta_pct if higher_is_better else -raw_delta_pct
  _, p_value, p_min = wilcoxon_signed_rank_two_sided(log_ratios)
  verdict = _classify_delta(
      raw_delta_pct,
      signed_gain_pct,
      p_value,
      p_min,
      ratio_iqr_pct,
      threshold_pct=threshold_pct,
      alpha=alpha,
      iqr_mult=iqr_mult,
      effect_mag=abs(log_med),
      spread_mag=log_iqr,
      threshold_mag=math.log1p(threshold_pct / 100.0),
  )
  p99_delta, p99_p, p99_reg = _evaluate_p99_paired(
      p99_pairs, threshold_pct=threshold_pct, alpha=alpha, iqr_mult=iqr_mult
  )
  rss_delta, rss_reg = _evaluate_rss(base_tel, cand_tel, rss_threshold_pct)
  base_med = median_iqr(base_vals)[0]
  cand_med = median_iqr(cand_vals)[0]
  vs_ref = (cand_med / ref_med) if (ref_med is not None and ref_med > 0.0) else None

  return {
      "id": wid,
      "category": category,
      "primary_metric": metric,
      "higher_is_better": higher_is_better,
      "verdict": verdict,
      "baseline_median": base_med,
      "candidate_median": cand_med,
      "reference_median": ref_med,
      "raw_delta_pct": raw_delta_pct,
      "signed_gain_pct": signed_gain_pct,
      "vs_reference_ratio": vs_ref,
      "p_value": p_value,
      "q_value": None,
      "p_min": p_min,
      "combined_iqr_pct": ratio_iqr_pct,
      "log_delta_median": log_med,
      "log_delta_iqr": log_iqr,
      "baseline_n": len(base_vals),
      "candidate_n": len(cand_vals),
      "param_mismatches": uniq_mm,
      "p99_delta_pct": p99_delta,
      "p99_p_value": p99_p,
      "p99_regressed": p99_reg,
      "rss_delta_pct": rss_delta,
      "rss_regressed": rss_reg,
      "baseline_telemetry": base_tel,
      "candidate_telemetry": cand_tel,
      "error_detail": "",
  }


def _summarize_rows(rows: list[dict[str, Any]]) -> tuple[dict[str, int], int, int, int]:
  counts = {
      "IMPROVED": 0,
      "REGRESSED": 0,
      "NOISE": 0,
      "UNDERPOWERED": 0,
      "NEUTRAL": 0,
      "ERROR": 0,
  }
  rss_regs = 0
  p99_regs = 0
  mm_count = 0
  for row in rows:
    counts[row["verdict"]] = counts.get(row["verdict"], 0) + 1
    if row["rss_regressed"]:
      rss_regs += 1
    if row.get("p99_regressed"):
      p99_regs += 1
    if row["param_mismatches"]:
      mm_count += 1
  return counts, rss_regs, p99_regs, mm_count


def _index_benchmarks(report: dict[str, Any]) -> dict[str, dict[str, Any]]:
  return {str(b["id"]): b for b in report["benchmarks"] if "id" in b}


def compare_pair(
    baseline_report: dict[str, Any],
    candidate_report: dict[str, Any],
    reference_report: dict[str, Any] | None = None,
    *,
    pair_title: str = "",
    gate_regressions: bool = True,
    threshold_pct: float = DEFAULT_THRESHOLD_PCT,
    rss_threshold_pct: float = DEFAULT_RSS_THRESHOLD_PCT,
    alpha: float = DEFAULT_ALPHA,
    iqr_mult: float = DEFAULT_IQR_MULT,
    gate_fdr: bool = False,
) -> dict[str, Any]:
  """Compares a single-round baseline vs. candidate report."""
  base_map = _index_benchmarks(baseline_report)
  cand_map = _index_benchmarks(candidate_report)
  ref_map = _index_benchmarks(reference_report) if reference_report else {}

  ordered_ids: list[str] = []
  seen: set[str] = set()
  for b in candidate_report["benchmarks"]:
    wid = str(b.get("id", ""))
    if wid and wid in base_map and wid not in seen:
      ordered_ids.append(wid)
      seen.add(wid)

  rows = [
      compare_workload(
          base_map[wid], cand_map[wid], ref_map.get(wid),
          threshold_pct=threshold_pct,
          rss_threshold_pct=rss_threshold_pct,
          alpha=alpha,
          iqr_mult=iqr_mult,
      )
      for wid in ordered_ids
  ]
  _apply_fdr_to_rows(
      rows, gate_fdr=gate_fdr, threshold_pct=threshold_pct,
      alpha=alpha, iqr_mult=iqr_mult,
  )
  counts, rss_regs, p99_regs, mm_count = _summarize_rows(rows)
  base_label = str((baseline_report.get("target") or {}).get("label", "base"))
  cand_label = str((candidate_report.get("target") or {}).get("label", "cand"))
  ref_label = (
      str((reference_report.get("target") or {}).get("label", "ntfs"))
      if reference_report is not None
      else None
  )
  reports_in_pair = [baseline_report, candidate_report]
  if reference_report is not None:
    reports_in_pair.append(reference_report)
  warnings = _dedupe_strings(
      audit_environment_hygiene(reports_in_pair)
      + audit_pair_hygiene(
          baseline_report, candidate_report, gate_regressions=gate_regressions
      )
  )
  return {
      "title": pair_title or f"{cand_label} vs {base_label}",
      "mode": "unpaired_reps",
      "round_count": 1,
      "gate_regressions": gate_regressions,
      "baseline_label": base_label,
      "candidate_label": cand_label,
      "reference_label": ref_label,
      "baseline_target": baseline_report.get("target") or {},
      "candidate_target": candidate_report.get("target") or {},
      "reference_target": (
          reference_report.get("target") or {}
          if reference_report is not None
          else None
      ),
      "warnings": warnings,
      "only_in_baseline": [w for w in base_map if w not in cand_map],
      "only_in_candidate": [w for w in cand_map if w not in base_map],
      "counts": counts,
      "rss_regressions": rss_regs,
      "p99_regressions": p99_regs,
      "param_mismatch_count": mm_count,
      "workloads": rows,
  }


def compare_paired_rounds(
    rounds: list[tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None]],
    *,
    pair_title: str = "",
    gate_regressions: bool = True,
    threshold_pct: float = DEFAULT_THRESHOLD_PCT,
    rss_threshold_pct: float = DEFAULT_RSS_THRESHOLD_PCT,
    alpha: float = DEFAULT_ALPHA,
    iqr_mult: float = DEFAULT_IQR_MULT,
    gate_fdr: bool = False,
    extra_warnings: list[str] | None = None,
) -> dict[str, Any]:
  """Compares paired (round_name, base, cand, ref) reports via Wilcoxon."""
  base_maps = [_index_benchmarks(b) for _, b, _, _ in rounds]
  cand_maps = [_index_benchmarks(c) for _, _, c, _ in rounds]
  ref_maps = [_index_benchmarks(r) if r else {} for _, _, _, r in rounds]

  all_base_ids: set[str] = set().union(*base_maps)
  all_cand_ids: set[str] = set().union(*cand_maps)
  common_ids = set.intersection(*(set(m) for m in base_maps)) & set.intersection(
      *(set(m) for m in cand_maps)
  )

  ordered_ids: list[str] = []
  seen: set[str] = set()
  for b in rounds[0][2]["benchmarks"]:
    wid = str(b.get("id", ""))
    if wid and wid in common_ids and wid not in seen:
      ordered_ids.append(wid)
      seen.add(wid)

  rows: list[dict[str, Any]] = []
  for wid in ordered_ids:
    per_round = [
        (rounds[i][0], base_maps[i][wid], cand_maps[i][wid], ref_maps[i].get(wid))
        for i in range(len(rounds))
    ]
    rows.append(
        compare_paired_workload(
            wid, per_round,
            threshold_pct=threshold_pct,
            rss_threshold_pct=rss_threshold_pct,
            alpha=alpha,
            iqr_mult=iqr_mult,
        )
    )
  _apply_fdr_to_rows(
      rows, gate_fdr=gate_fdr, threshold_pct=threshold_pct,
      alpha=alpha, iqr_mult=iqr_mult,
  )
  counts, rss_regs, p99_regs, mm_count = _summarize_rows(rows)
  first_b, first_c = rounds[0][1], rounds[0][2]
  first_r = next((r for _, _, _, r in rounds if r is not None), None)
  base_label = str((first_b.get("target") or {}).get("label", "base"))
  cand_label = str((first_c.get("target") or {}).get("label", "cand"))
  ref_label = (
      str((first_r.get("target") or {}).get("label", "ntfs"))
      if first_r is not None
      else None
  )
  all_reps: list[dict[str, Any]] = []
  pair_warns: list[str] = list(extra_warnings or [])
  for _, br, cr, rr in rounds:
    all_reps.extend([br, cr])
    if rr is not None:
      all_reps.append(rr)
    pair_warns.extend(
        audit_pair_hygiene(br, cr, gate_regressions=gate_regressions)
    )
  warnings = _dedupe_strings(audit_environment_hygiene(all_reps) + pair_warns)

  return {
      "title": pair_title or f"{cand_label} vs {base_label}",
      "mode": "paired_rounds",
      "round_count": len(rounds),
      "gate_regressions": gate_regressions,
      "baseline_label": base_label,
      "candidate_label": cand_label,
      "reference_label": ref_label,
      "baseline_target": first_b.get("target") or {},
      "candidate_target": first_c.get("target") or {},
      "reference_target": (first_r.get("target") or {}) if first_r else None,
      "warnings": warnings,
      "only_in_baseline": sorted(all_base_ids - common_ids),
      "only_in_candidate": sorted(all_cand_ids - common_ids),
      "counts": counts,
      "rss_regressions": rss_regs,
      "p99_regressions": p99_regs,
      "param_mismatch_count": mm_count,
      "workloads": rows,
  }


def build_mt_scaling_table(
    reports_by_label: dict[str, dict[str, Any]],
) -> list[dict[str, Any]]:
  """Computes 1T -> NT multi-threaded speedup and scaling efficiency rows."""
  families: dict[str, set[int]] = {}
  metric_by_family: dict[str, str] = {}
  values: dict[tuple[str, str, int], float] = {}

  for label, report in reports_by_label.items():
    for entry in report.get("benchmarks") or []:
      wid = str(entry.get("id", ""))
      match = MT_ID_RE.match(wid)
      if not match or entry.get("status") != "ok":
        continue
      fam = match.group(1)
      threads = int(match.group(2))
      resolved = resolve_primary_metric(entry)
      families.setdefault(fam, set()).add(threads)
      metric_by_family[fam] = resolved["metric"]
      values[(label, fam, threads)] = resolved["median"]

  scaling_rows: list[dict[str, Any]] = []
  for fam in sorted(families):
    t_list = sorted(families[fam])
    if 1 not in t_list or len(t_list) < 2:
      continue
    per_target: dict[str, dict[str, Any]] = {}
    for label in reports_by_label:
      t1_val = values.get((label, fam, 1))
      if t1_val is None or t1_val <= 0.0:
        continue
      points: dict[str, dict[str, float]] = {}
      for t in t_list:
        tv = values.get((label, fam, t))
        if tv is None:
          continue
        speedup = tv / t1_val
        points[str(t)] = {
            "median": tv,
            "speedup": speedup,
            "efficiency_pct": (speedup / float(t)) * 100.0,
        }
      per_target[label] = points
    if per_target:
      scaling_rows.append({
          "family": fam,
          "primary_metric": metric_by_family.get(fam, "ops_per_sec"),
          "thread_counts": t_list,
          "targets": per_target,
      })
  return scaling_rows


def _pair_specs_from_maps(
    by_stem: dict[str, dict[str, Any]], by_label: dict[str, dict[str, Any]]
) -> list[tuple[str, str, str, str | None, bool]]:
  """Returns (title, base_key, cand_key, ref_key, gate_regressions)."""
  ref_key = "ntfs" if ("ntfs" in by_stem or "ntfs" in by_label) else None
  specs: list[tuple[str, str, str, str | None, bool]] = []
  paired: set[str] = set()

  def has_key(k: str) -> bool:
    return k in by_stem or k in by_label

  def label_of(k: str) -> str:
    rep = by_stem.get(k) or by_label[k]
    return str((rep.get("target") or {}).get("label") or k)

  for title, bk, ck in (
      ("Dokan v3 vs v2 (memfs)", "dokan2_memfs", "dokan3_memfs"),
      ("Dokan v3 vs v2 (mirror)", "dokan2_mirror", "dokan3_mirror"),
  ):
    if has_key(bk) and has_key(ck):
      specs.append((title, bk, ck, ref_key, True))
      paired.update((bk, ck, label_of(bk), label_of(ck)))

  for stem in sorted(by_stem):
    lbl = label_of(stem)
    if stem in paired or lbl in paired:
      continue
    if stem.startswith("dokan3_memfs_"):
      bk = "dokan3_memfs" if has_key("dokan3_memfs") else "dokan2_memfs"
    elif stem.startswith("dokan3_mirror_"):
      bk = "dokan3_mirror" if has_key("dokan3_mirror") else "dokan2_mirror"
    else:
      continue
    if has_key(bk) and bk not in (stem, lbl) and label_of(bk) != lbl:
      specs.append((f"{lbl} vs {label_of(bk)}", bk, stem, ref_key, True))
      paired.update((stem, lbl))

  if ref_key is not None:
    for stem in sorted(by_stem):
      lbl = label_of(stem)
      if stem == ref_key or lbl == ref_key or stem in paired or lbl in paired:
        continue
      specs.append(
          (f"{lbl} overhead vs ntfs (informational)", ref_key, stem, None, False)
      )
      paired.update((stem, lbl))
  return specs


def _load_flat_dir(
    suite_dir: Path,
) -> tuple[dict[str, dict[str, Any]], dict[str, dict[str, Any]]]:
  json_files = sorted(
      p
      for p in suite_dir.glob("*.json")
      if p.name != "comparison.json" and not p.name.startswith(".")
  )
  by_stem: dict[str, dict[str, Any]] = {}
  by_label: dict[str, dict[str, Any]] = {}
  for path in json_files:
    rep = load_bench_report(path)
    by_stem[path.stem] = rep
    label = str((rep.get("target") or {}).get("label") or path.stem)
    by_label[label] = rep
  return by_stem, by_label


def discover_round_dirs(suite_dir: Path) -> list[Path]:
  """Returns sorted rounds/round_* subdirectories if present under suite_dir."""
  rounds_root = suite_dir / "rounds"
  if not rounds_root.is_dir():
    return []
  return sorted(
      p for p in rounds_root.iterdir()
      if p.is_dir() and p.name.startswith("round_")
  )


def discover_suite_pairs(
    suite_dir: Path,
) -> tuple[
    list[tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None, bool]],
    dict[str, dict[str, Any]],
]:
  """Auto-discovers NTFS, Dokan 2.x, Dokan 3.x, and extra reports in a flat dir."""
  by_stem, by_label = _load_flat_dir(suite_dir)
  pairs = []
  for title, bk, ck, rk, gate in _pair_specs_from_maps(by_stem, by_label):
    base_rep = by_stem.get(bk) or by_label[bk]
    cand_rep = by_stem.get(ck) or by_label[ck]
    ref_rep = (by_stem.get(rk) or by_label.get(rk)) if rk else None
    pairs.append((title, base_rep, cand_rep, ref_rep, gate))
  return pairs, by_label


def _collapse_target_reports(
    reports: list[dict[str, Any]],
    *,
    warnings_out: list[str] | None = None,
    context: str = "",
) -> dict[str, Any]:
  """Collapses multiple round reports for one target into median entries."""
  if len(reports) == 1:
    return reports[0]
  first = reports[0]
  maps = [_index_benchmarks(r) for r in reports]
  common_ids = set.intersection(*(set(m) for m in maps))
  all_ids = set.union(*(set(m) for m in maps))
  if warnings_out is not None and all_ids != common_ids:
    missing = sorted(all_ids - common_ids)
    tag = f" ({context})" if context else ""
    warnings_out.append(
        f"Dropped workload(s) missing from some sub-rounds{tag}: "
        f"{', '.join(missing)}."
    )
  collapsed: list[dict[str, Any]] = []
  for b in first["benchmarks"]:
    wid = str(b.get("id", ""))
    if wid not in common_ids:
      continue
    entries = [m[wid] for m in maps]
    resolved = [resolve_primary_metric(e) for e in entries]
    if not all(r["ok"] for r in resolved):
      bad = next(e for e, r in zip(entries, resolved) if not r["ok"])
      collapsed.append(bad)
      continue
    metric = resolved[0]["metric"]
    higher = resolved[0]["higher_is_better"]
    if any(r["metric"] != metric or r["higher_is_better"] != higher for r in resolved[1:]):
      collapsed.append({
          "id": wid,
          "category": b.get("category", ""),
          "status": "error",
          "primary_metric": metric,
          "higher_is_better": higher,
          "params": b.get("params") or {},
          "error_message": "incompatible primary_metric/direction across sub-rounds",
          "repetitions": [],
      })
      continue
    first_params = b.get("params") or {}
    if warnings_out is not None and any(
        (e.get("params") or {}) != first_params for e in entries[1:]
    ):
      tag = f" ({context})" if context else ""
      warnings_out.append(
          f"Workload '{wid}' parameters differed across sub-rounds{tag}."
      )
    vals = [r["median"] for r in resolved]
    med, iqr = median_iqr(vals)
    tel = _aggregate_telemetries([_extract_telemetry(e) for e in entries])
    lat_sum = {
        "p50_median": (med * 1000.0) if metric == "p50_us" else (
            tel["p50_us"] * 1000.0 if tel["p50_us"] is not None else None
        ),
        "p50_iqr": (iqr * 1000.0) if metric == "p50_us" else None,
        "p99_median": (
            tel["p99_us"] * 1000.0 if tel["p99_us"] is not None else None
        ),
    }
    if metric == "ops_per_sec":
      ops_sum = {"median": med, "iqr": iqr}
    else:
      ops_vals = [
          v
          for e in entries
          if (
              v := _opt_float(
                  (e.get("summary") or {}).get("ops_per_sec"), "median"
              )
          )
          is not None
      ]
      ops_med, ops_iqr = median_iqr(ops_vals) if ops_vals else (0.0, 0.0)
      ops_sum = {"median": ops_med, "iqr": ops_iqr}
    collapsed.append({
        "id": wid,
        "category": b.get("category", ""),
        "status": "ok",
        "primary_metric": metric,
        "higher_is_better": higher,
        "params": first_params,
        "summary": {
            "ops_per_sec": ops_sum,
            "mb_per_sec": {"median": med, "iqr": iqr} if metric == "mb_per_sec" else None,
            "latency_ns": lat_sum,
            "fs_process": _telemetry_to_fs_summary(tel),
            "client_process": _telemetry_to_client_summary(tel),
        },
        "repetitions": [],
    })
  return {
      "schema_version": SCHEMA_VERSION,
      "tool": first.get("tool") or {},
      "target": first.get("target") or {},
      "environment": first.get("environment") or {},
      "config": first.get("config") or {},
      "benchmarks": collapsed,
  }


def _telemetry_to_fs_summary(tel: dict[str, Any]) -> dict[str, Any] | None:
  out = {
      "cpu_us_per_op_median": tel["cpu_us_per_op"],
      "cpu_cycles_per_op_median": tel["cpu_cycles_per_op"],
      "io_read_ops_delta_median": tel["io_read_ops"],
      "io_write_ops_delta_median": tel["io_write_ops"],
      "io_other_ops_delta_median": tel["io_other_ops"],
      "io_read_ops_per_op_median": tel["io_read_ops_per_op"],
      "io_write_ops_per_op_median": tel["io_write_ops_per_op"],
      "io_other_ops_per_op_median": tel["io_other_ops_per_op"],
      "io_read_bytes_per_op_median": tel["io_read_bytes_per_op"],
      "io_write_bytes_per_op_median": tel["io_write_bytes_per_op"],
      "io_other_bytes_per_op_median": tel["io_other_bytes_per_op"],
      "rss_peak_bytes_max": tel["rss_peak_bytes"],
      "rss_delta_bytes_median": tel["rss_delta_bytes"],
      "context_switches_delta_median": tel["context_switches"],
      "context_switches_per_op_median": tel["context_switches_per_op"],
  }
  return None if all(v is None for v in out.values()) else out


def _telemetry_to_client_summary(tel: dict[str, Any]) -> dict[str, Any] | None:
  if tel["client_cpu_us_per_op"] is None and tel["client_cpu_cycles_per_op"] is None:
    return None
  return {
      "cpu_us_per_op_median": tel["client_cpu_us_per_op"],
      "cpu_cycles_per_op_median": tel["client_cpu_cycles_per_op"],
  }


def _load_run_subrounds(
    run_dir: Path,
) -> tuple[
    bool,
    list[tuple[str, dict[str, dict[str, Any]], dict[str, dict[str, Any]]]],
]:
  """Loads a run dir as (is_nested, [(name, by_stem, by_label), ...])."""
  eff = run_dir
  has_direct_reports = any(
      p.name != "comparison.json" and not p.name.startswith(".")
      for p in eff.glob("*.json")
  )
  if not has_direct_reports and not (eff / "rounds").is_dir() and (eff / "json").is_dir():
    eff = eff / "json"
  sub_rounds = discover_round_dirs(eff)
  if sub_rounds:
    return True, [(rd.name, *_load_flat_dir(rd)) for rd in sub_rounds]
  return False, [(run_dir.name, *_load_flat_dir(eff))]


def _match_nested_run(
    rname: str,
    subs: list[tuple[str, dict[str, dict[str, Any]], dict[str, dict[str, Any]]]],
    bk: str,
    ck: str,
    rk: str | None,
    gate: bool,
    skipped: list[str],
    extra_warns: list[str],
) -> tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None] | None:
  """Pairs and collapses complete nested sub-rounds while auditing all raw reports."""
  b_subs: list[dict[str, Any]] = []
  c_subs: list[dict[str, Any]] = []
  r_subs: list[dict[str, Any]] = []
  raw_reps: list[dict[str, Any]] = []
  for sub_name, s_map, l_map in subs:
    br = s_map.get(bk) or l_map.get(bk)
    cr = s_map.get(ck) or l_map.get(ck)
    rr = (s_map.get(rk) or l_map.get(rk)) if rk else None
    if br is None or cr is None:
      skipped.append(f"{rname}/{sub_name}")
      continue
    b_subs.append(br)
    c_subs.append(cr)
    raw_reps.extend([br, cr])
    if rr is not None:
      r_subs.append(rr)
      raw_reps.append(rr)
    extra_warns.extend(audit_pair_hygiene(br, cr, gate_regressions=gate))
  if not b_subs:
    return None
  extra_warns.extend(audit_environment_hygiene(raw_reps))
  cb = _collapse_target_reports(b_subs, warnings_out=extra_warns, context=f"{rname}/{bk}")
  cc = _collapse_target_reports(c_subs, warnings_out=extra_warns, context=f"{rname}/{ck}")
  cr_rep = (
      _collapse_target_reports(r_subs, warnings_out=extra_warns, context=f"{rname}/{rk}")
      if r_subs
      else None
  )
  return (rname, cb, cc, cr_rep)


def discover_paired_suite(
    round_dirs: list[Path],
    *,
    allow_empty_rounds: bool = True,
) -> tuple[
    list[tuple[str, list[tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None]], bool, list[str]]],
    dict[str, dict[str, Any]],
    list[dict[str, Any]],
]:
  """Pairs baseline/candidate/reference reports across multiple round dirs."""
  loaded: list[
      tuple[
          str,
          bool,
          list[tuple[str, dict[str, dict[str, Any]], dict[str, dict[str, Any]]]],
      ]
  ] = []
  union_stem: dict[str, dict[str, Any]] = {}
  union_label: dict[str, dict[str, Any]] = {}
  by_label_all: dict[str, list[dict[str, Any]]] = {}
  all_reports: list[dict[str, Any]] = []

  for rd in round_dirs:
    is_nested, subs = _load_run_subrounds(rd)
    if not any(s_map for _, s_map, _ in subs) and not allow_empty_rounds:
      raise ValueError(f"Round/run directory contains no JSON reports: {rd}")
    loaded.append((rd.name, is_nested, subs))
    for _, s_map, l_map in subs:
      for s, rep in s_map.items():
        union_stem.setdefault(s, rep)
        all_reports.append(rep)
      for lbl, rep in l_map.items():
        union_label.setdefault(lbl, rep)
        by_label_all.setdefault(lbl, []).append(rep)

  if not all_reports:
    raise ValueError("Round/run directories contain no JSON reports.")

  discovered = []
  for title, bk, ck, rk, gate in _pair_specs_from_maps(union_stem, union_label):
    matched = []
    skipped: list[str] = []
    extra_warns: list[str] = []
    for rname, is_nested, subs in loaded:
      if is_nested:
        item = _match_nested_run(rname, subs, bk, ck, rk, gate, skipped, extra_warns)
        if item is not None:
          matched.append(item)
      else:
        _, s_map, l_map = subs[0]
        br = s_map.get(bk) or l_map.get(bk)
        cr = s_map.get(ck) or l_map.get(ck)
        rr = (s_map.get(rk) or l_map.get(rk)) if rk else None
        if br is not None and cr is not None:
          matched.append((rname, br, cr, rr))
        else:
          skipped.append(rname)
    warns: list[str] = []
    if skipped:
      warns.append(f"Pair '{title}' skipped incomplete round(s): {', '.join(skipped)}.")
    warns.extend(extra_warns)
    if matched:
      discovered.append((title, matched, gate, _dedupe_strings(warns)))

  collapsed_by_label = {
      lbl: _collapse_target_reports(rs) for lbl, rs in by_label_all.items()
  }
  return discovered, collapsed_by_label, all_reports


def has_comparable_suite(suite_dir: Path) -> bool:
  """Returns True if suite_dir contains at least one comparable target pair."""
  round_dirs = discover_round_dirs(suite_dir)
  if round_dirs:
    discovered, _, _ = discover_paired_suite(round_dirs)
    return bool(discovered)
  pairs, _ = discover_suite_pairs(suite_dir)
  return bool(pairs)


def _fmt_metric(value: float | None, metric: str) -> str:
  if value is None:
    return "-"
  if metric == "mb_per_sec":
    return f"{value:,.1f} MB/s"
  if metric == "p50_us":
    return f"{value:,.1f} us"
  if value >= 10000.0:
    return f"{value:,.0f} ops/s"
  return f"{value:,.1f} ops/s"


def _fmt_delta(row: dict[str, Any]) -> str:
  raw = row["raw_delta_pct"]
  verdict = row["verdict"]
  if raw is None:
    return verdict
  p_val = row["p_value"]
  q_val = row.get("q_value")
  p_str = f"p={p_val:.4f}" if p_val is not None else "p=-"
  if q_val is not None:
    return f"{raw:+.1f}% ({verdict}, {p_str}, q={q_val:.4f})"
  return f"{raw:+.1f}% ({verdict}, {p_str})"


def _fmt_vs_ref(row: dict[str, Any]) -> str:
  ratio = row["vs_reference_ratio"]
  if ratio is None:
    return "-"
  if row["higher_is_better"]:
    return f"{ratio * 100.0:.1f}%"
  return f"{ratio:.2f}x"


def _fmt_latency_pair(tel: dict[str, Any]) -> str:
  p50, p99 = tel.get("p50_us"), tel.get("p99_us")
  if p50 is None or p99 is None:
    return "-"
  return f"{p50:,.1f} / {p99:,.1f}"


def _fmt_b_to_c(b: float | None, c: float | None, scale: float = 1.0, prec: int = 1) -> str:
  if b is None and c is None:
    return "-"
  bs = f"{b / scale:,.{prec}f}" if b is not None else "-"
  cs = f"{c / scale:,.{prec}f}" if c is not None else "-"
  return f"{bs} -> {cs}"


def _fmt_cpu_cell(bt: dict[str, Any], ct: dict[str, Any]) -> str:
  if bt.get("cpu_cycles_per_op") is not None or ct.get("cpu_cycles_per_op") is not None:
    return _fmt_b_to_c(
        bt.get("cpu_cycles_per_op"), ct.get("cpu_cycles_per_op"), scale=1000.0, prec=1
    )
  if bt.get("cpu_us_per_op") is not None or ct.get("cpu_us_per_op") is not None:
    return _fmt_b_to_c(bt.get("cpu_us_per_op"), ct.get("cpu_us_per_op"), prec=1) + " us"
  return "-"


def _fmt_io_other_cell(bt: dict[str, Any], ct: dict[str, Any]) -> str:
  if bt.get("io_other_ops_per_op") is not None or ct.get("io_other_ops_per_op") is not None:
    return _fmt_b_to_c(bt.get("io_other_ops_per_op"), ct.get("io_other_ops_per_op"), prec=2)
  if ct.get("io_other_ops") is not None:
    return f"{ct['io_other_ops']:,d} tot"
  return "-"


def _fmt_io_rwo(tel: dict[str, Any]) -> str:
  r, w, o = tel.get("io_read_ops_per_op"), tel.get("io_write_ops_per_op"), tel.get("io_other_ops_per_op")
  if r is None and w is None and o is None:
    return "-"
  return "/".join(f"{v:.2f}" if v is not None else "-" for v in (r, w, o))


def _fmt_bytes_rwo(tel: dict[str, Any]) -> str:
  r, w, o = tel.get("io_read_bytes_per_op"), tel.get("io_write_bytes_per_op"), tel.get("io_other_bytes_per_op")
  if r is None and w is None and o is None:
    return "-"
  return "/".join(f"{v:,.0f}" if v is not None else "-" for v in (r, w, o))


def _fmt_rss(tel: dict[str, Any], rss_delta_pct: float | None) -> str:
  rss = tel.get("rss_peak_bytes")
  if rss is None:
    return "-"
  mb = rss / (1024.0 * 1024.0)
  if rss_delta_pct is None:
    return f"{mb:.1f} MiB"
  return f"{mb:.1f} MiB ({rss_delta_pct:+.1f}%)"


def _render_detail_telemetry(rows: list[dict[str, Any]]) -> list[str]:
  lines = [
      "<details>",
      "<summary>Detailed per-op process &amp; I/O telemetry (baseline -&gt; candidate)</summary>",
      "",
      "| Workload | FS kcyc/op | FS CPU (us/op) | Client kcyc/op | "
      "FS IO/op R/W/O (base) | FS IO/op R/W/O (cand) | "
      "FS B/op R/W/O (base) | FS B/op R/W/O (cand) | CSw/op |",
      "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
  ]
  for row in rows:
    bt = row["baseline_telemetry"]
    ct = row["candidate_telemetry"]
    lines.append(
        f"| `{row['id']}` "
        f"| {_fmt_b_to_c(bt.get('cpu_cycles_per_op'), ct.get('cpu_cycles_per_op'), 1000.0, 1)} "
        f"| {_fmt_b_to_c(bt.get('cpu_us_per_op'), ct.get('cpu_us_per_op'), 1.0, 1)} "
        f"| {_fmt_b_to_c(bt.get('client_cpu_cycles_per_op'), ct.get('client_cpu_cycles_per_op'), 1000.0, 1)} "
        f"| {_fmt_io_rwo(bt)} "
        f"| {_fmt_io_rwo(ct)} "
        f"| {_fmt_bytes_rwo(bt)} "
        f"| {_fmt_bytes_rwo(ct)} "
        f"| {_fmt_b_to_c(bt.get('context_switches_per_op'), ct.get('context_switches_per_op'), 1.0, 2)} |"
    )
  lines.extend(["", "</details>", ""])
  return lines


def _render_pair_section(pair: dict[str, Any]) -> list[str]:
  """Renders Markdown summary, per-category delta tables, and telemetry."""
  lines: list[str] = [f"## {pair['title']}", ""]
  counts = pair["counts"]
  mode = pair.get("mode", "unpaired_reps")
  mode_note = (
      f"paired rounds (`n={pair.get('round_count', 0)}`, exact two-sided Wilcoxon)"
      if mode == "paired_rounds"
      else "unpaired reps (exact two-sided Mann-Whitney U)"
  )
  lines.append(
      f"- **Summary:** `{counts['IMPROVED']}` improved, "
      f"`{counts['REGRESSED']}` regressed, `{counts['NOISE']}` noise, "
      f"`{counts['UNDERPOWERED']}` underpowered, `{counts['NEUTRAL']}` neutral, "
      f"`{counts['ERROR']}` errors, `{pair.get('p99_regressions', 0)}` p99 alerts, "
      f"`{pair['rss_regressions']}` RSS alerts ({mode_note})."
  )
  b_tgt = pair["baseline_target"]
  c_tgt = pair["candidate_target"]
  lines.append(
      f"- **Baseline:** `{pair['baseline_label']}` "
      f"(Dokan `{b_tgt.get('dokan_version') or 'n/a'}`, "
      f"opts `{(' '.join(b_tgt.get('mount_options') or [])) or 'none'}`)"
  )
  lines.append(
      f"- **Candidate:** `{pair['candidate_label']}` "
      f"(Dokan `{c_tgt.get('dokan_version') or 'n/a'}`, "
      f"opts `{(' '.join(c_tgt.get('mount_options') or [])) or 'none'}`)"
  )
  ab_delta = _extra_ab_mount_delta(b_tgt, c_tgt)
  if ab_delta:
    lines.append(f"- **A/B mount option delta:** `{' '.join(ab_delta)}`")
  lines.append("")

  if pair["only_in_baseline"] or pair["only_in_candidate"]:
    lines.extend([
        "> **WARNING:** Unmatched workload IDs omitted from comparison: "
        f"only_in_baseline={len(pair['only_in_baseline'])}, "
        f"only_in_candidate={len(pair['only_in_candidate'])}.",
        "",
    ])
  if counts["UNDERPOWERED"] > 0:
    hint = (
        "use `-Rounds >= 6` for paired Wilcoxon at alpha=0.05"
        if mode == "paired_rounds"
        else "use `--reps >= 5` for Mann-Whitney U at alpha=0.05"
    )
    lines.extend([
        "> **WARNING (UNDERPOWERED):** One or more workloads have too few "
        f"samples for significance at the configured alpha ({hint}).",
        "",
    ])
  if pair["param_mismatch_count"] > 0:
    lines.extend([
        f"> **WARNING (PARAM MISMATCH):** {pair['param_mismatch_count']} "
        "workload(s) differed in benchmark parameters between baseline and "
        "candidate.",
        "",
    ])

  improved = sorted(
      (r for r in pair["workloads"] if r["verdict"] == "IMPROVED"),
      key=lambda r: -(r["signed_gain_pct"] or 0.0),
  )
  regressed = sorted(
      (r for r in pair["workloads"] if r["verdict"] == "REGRESSED"),
      key=lambda r: (r["signed_gain_pct"] or 0.0),
  )
  if improved:
    top_wins = ", ".join(f"`{r['id']}` ({r['raw_delta_pct']:+.1f}%)" for r in improved[:5])
    lines.append(f"- **Top improvements:** {top_wins}")
  if regressed:
    top_regs = ", ".join(f"`{r['id']}` ({r['raw_delta_pct']:+.1f}%)" for r in regressed[:5])
    lines.append(f"- **Top regressions:** {top_regs}")
  errored = [r for r in pair["workloads"] if r["verdict"] == "ERROR"]
  if errored:
    lines.append("- **Errors:**")
    for r in errored:
      lines.append(f"  - `{r['id']}`: {r.get('error_detail') or 'unknown error'}")
  if improved or regressed or errored:
    lines.append("")

  by_cat: dict[str, list[dict[str, Any]]] = {}
  for row in pair["workloads"]:
    by_cat.setdefault(row["category"], []).append(row)
  ordered_cats = [c for c in CATEGORY_ORDER if c in by_cat] + [
      c for c in sorted(by_cat) if c not in CATEGORY_ORDER
  ]
  has_ref = pair["reference_label"] is not None

  for cat in ordered_cats:
    lines.extend([f"### {CATEGORY_TITLES.get(cat, cat)}", ""])
    if has_ref:
      lines.append(
          "| Workload | NTFS | Baseline | Candidate | Cand vs Base | "
          "Cand vs NTFS | p50 / p99 (us) | p99 vs Base | "
          "FS kcyc/op (b->c) | FS IO Other/op (b->c) | FS Peak RSS |"
      )
      lines.append(
          "| :--- | ---: | ---: | ---: | :--- | ---: | ---: | ---: | "
          "---: | ---: | ---: |"
      )
    else:
      lines.append(
          "| Workload | Baseline | Candidate | Cand vs Base | "
          "p50 / p99 (us) | p99 vs Base | "
          "FS kcyc/op (b->c) | FS IO Other/op (b->c) | FS Peak RSS |"
      )
      lines.append(
          "| :--- | ---: | ---: | :--- | ---: | ---: | ---: | ---: | ---: |"
      )
    for row in by_cat[cat]:
      wid_cell = f"`{row['id']}`"
      if row["param_mismatches"]:
        wid_cell += " [MISMATCH]"
      if row.get("p99_regressed"):
        wid_cell += " [p99!]"
      if row["rss_regressed"]:
        wid_cell += " [RSS!]"
      metric = row["primary_metric"]
      bt, ct = row["baseline_telemetry"], row["candidate_telemetry"]
      p99_d = row.get("p99_delta_pct")
      p99_str = f"{p99_d:+.1f}%" if p99_d is not None else "-"
      base_str = _fmt_metric(row["baseline_median"], metric)
      cand_str = _fmt_metric(row["candidate_median"], metric)
      delta_str = _fmt_delta(row)
      tail = (
          f"{_fmt_latency_pair(ct)} | {p99_str} | {_fmt_cpu_cell(bt, ct)} | "
          f"{_fmt_io_other_cell(bt, ct)} | {_fmt_rss(ct, row['rss_delta_pct'])}"
      )
      if has_ref:
        ref_str = _fmt_metric(row["reference_median"], metric)
        lines.append(
            f"| {wid_cell} | {ref_str} | {base_str} | {cand_str} | "
            f"{delta_str} | {_fmt_vs_ref(row)} | {tail} |"
        )
      else:
        lines.append(
            f"| {wid_cell} | {base_str} | {cand_str} | {delta_str} | {tail} |"
        )
    lines.append("")

  if pair["workloads"]:
    lines.extend(_render_detail_telemetry(pair["workloads"]))
  return lines


def _render_mt_scaling_section(
    scaling_rows: list[dict[str, Any]], target_labels: list[str]
) -> list[str]:
  if not scaling_rows:
    return []
  lines: list[str] = ["## Multi-Threaded Scaling Efficiency", ""]
  header_cols = ["Workload Family", "Threads"] + target_labels
  lines.append("| " + " | ".join(header_cols) + " |")
  lines.append("| :--- | ---: |" + " ---: |" * len(target_labels))
  for row in scaling_rows:
    fam = row["family"]
    for t in row["thread_counts"]:
      if t == 1:
        continue
      cells = [f"`{fam}`", f"1T -> {t}T"]
      for label in target_labels:
        pt = row["targets"].get(label, {}).get(str(t))
        cells.append("-" if pt is None else f"{pt['speedup']:.2f}x ({pt['efficiency_pct']:.0f}%)")
      lines.append("| " + " | ".join(cells) + " |")
  lines.append("")
  return lines


def render_markdown_report(result: dict[str, Any]) -> str:
  """Renders a complete pure-ASCII Markdown comparison report."""
  lines: list[str] = ["# Dokan Benchmark Comparison Report", ""]
  meta = result.get("metadata") or {}
  sig_metric = "BH FDR `q" if meta.get("gate_fdr") else "raw two-sided `p"
  thr_pct = meta.get("threshold_pct", DEFAULT_THRESHOLD_PCT)
  has_paired = any(p.get("mode") == "paired_rounds" for p in (result.get("pairs") or []))
  thr_note = f" (symmetric {1.0 + thr_pct / 100.0:.2f}x ratio in paired mode)" if has_paired else ""
  lines.append(
      f"- **Statistical gate:** practical threshold `>= {thr_pct:.1f}%`{thr_note}, "
      f"{sig_metric} < {meta.get('alpha', DEFAULT_ALPHA)}` (BH `q` always reported), "
      f"IQR noise floor `> {meta.get('iqr_mult', DEFAULT_IQR_MULT):.1f}x`, "
      f"RSS alert `>= {meta.get('rss_threshold_pct', DEFAULT_RSS_THRESHOLD_PCT):.1f}%`."
  )
  lines.append("")

  raw_warns = list(result.get("warnings") or [])
  for pair in result.get("pairs") or []:
    raw_warns.extend(pair.get("warnings") or [])
  all_warnings = _dedupe_strings(raw_warns)
  if all_warnings:
    lines.extend(["## Environment & Hygiene Warnings", ""])
    for w in all_warnings:
      lines.append(f"- **WARNING:** {w}")
    lines.append("")

  for pair in result.get("pairs") or []:
    lines.extend(_render_pair_section(pair))
  lines.extend(
      _render_mt_scaling_section(
          result.get("mt_scaling") or [], result.get("target_labels") or []
      )
  )
  return "\n".join(lines).rstrip() + "\n"


def evaluate_exit_code(result: dict[str, Any], fail_on_regression: bool) -> int:
  """Returns CLI exit code (0=ok, 1=regression/error, 2=underpowered/mismatch/empty)."""
  if not fail_on_regression:
    return 0
  pairs = result.get("pairs") or []
  if not pairs:
    return 2
  has_regressed_or_err = False
  has_invalid_or_underpowered = False
  for pair in pairs:
    counts = pair.get("counts") or {}
    gate_reg = bool(pair.get("gate_regressions", True))
    if counts.get("ERROR", 0) > 0:
      has_regressed_or_err = True
    if gate_reg and counts.get("REGRESSED", 0) > 0:
      has_regressed_or_err = True
    if counts.get("UNDERPOWERED", 0) > 0 or not (pair.get("workloads") or []):
      has_invalid_or_underpowered = True
    if gate_reg and pair.get("param_mismatch_count", 0) > 0:
      has_invalid_or_underpowered = True
  if has_regressed_or_err:
    return 1
  if has_invalid_or_underpowered:
    return 2
  return 0


def build_arg_parser() -> argparse.ArgumentParser:
  parser = argparse.ArgumentParser(
      description=(
          "Compare dokan_bench schema_version 1 JSON reports and emit a "
          "noise-aware Markdown delta table + JSON summary."
      )
  )
  parser.add_argument("--baseline", type=Path, help="Baseline JSON report.")
  parser.add_argument("--candidate", type=Path, help="Candidate JSON report.")
  parser.add_argument("--reference", type=Path, help="Optional reference (NTFS) JSON report.")
  parser.add_argument(
      "--suite-dir",
      type=Path,
      help="Directory of per-target JSON reports (or rounds/round_* subdirs) to auto-pair.",
  )
  parser.add_argument(
      "--runs-dir",
      type=Path,
      help="Parent directory containing multiple independent run directories to pair and aggregate.",
  )
  parser.add_argument(
      "--round-dirs",
      type=Path,
      nargs="+",
      help="Explicit list of per-round or per-run directories to pair and aggregate.",
  )
  parser.add_argument("--markdown-out", type=Path, help="Markdown output path (stdout if omitted).")
  parser.add_argument("--json-out", type=Path, help="Optional machine-readable comparison JSON path.")
  parser.add_argument(
      "--threshold-pct",
      type=float,
      default=DEFAULT_THRESHOLD_PCT,
      help="Practical effect threshold in percent (default: 5.0).",
  )
  parser.add_argument(
      "--rss-threshold-pct",
      type=float,
      default=DEFAULT_RSS_THRESHOLD_PCT,
      help="Peak FS RSS regression threshold in percent (default: 15.0).",
  )
  parser.add_argument(
      "--alpha",
      type=float,
      default=DEFAULT_ALPHA,
      help="Two-sided significance level for Mann-Whitney U / Wilcoxon (default: 0.05).",
  )
  parser.add_argument(
      "--iqr-mult",
      type=float,
      default=DEFAULT_IQR_MULT,
      help="Noise-floor multiplier on max relative IQR (default: 1.5).",
  )
  parser.add_argument(
      "--gate-fdr",
      action="store_true",
      help="Classify IMPROVED/REGRESSED using Benjamini-Hochberg q < alpha instead of raw p < alpha.",
  )
  parser.add_argument(
      "--fail-on-regression",
      action="store_true",
      help="Exit 1 on REGRESSED/ERROR workloads, or exit 2 on UNDERPOWERED, param mismatch, or empty pair.",
  )
  return parser


def _run_paired_dirs(
    round_dirs: list[Path],
    args: argparse.Namespace,
    *,
    allow_empty_rounds: bool = True,
) -> tuple[list[dict[str, Any]], dict[str, dict[str, Any]], list[dict[str, Any]]]:
  discovered, collapsed_by_label, all_reports = discover_paired_suite(
      round_dirs, allow_empty_rounds=allow_empty_rounds
  )
  if not discovered:
    raise ValueError("No comparable dokan_bench JSON report pairs found across round directories.")
  pairs_results = [
      compare_paired_rounds(
          matched,
          pair_title=title,
          gate_regressions=gate_reg,
          threshold_pct=args.threshold_pct,
          rss_threshold_pct=args.rss_threshold_pct,
          alpha=args.alpha,
          iqr_mult=args.iqr_mult,
          gate_fdr=args.gate_fdr,
          extra_warnings=warns,
      )
      for title, matched, gate_reg, warns in discovered
  ]
  return pairs_results, collapsed_by_label, all_reports


def _run_explicit_pair(
    args: argparse.Namespace,
) -> tuple[list[dict[str, Any]], dict[str, dict[str, Any]], list[dict[str, Any]]]:
  base_rep = load_bench_report(args.baseline)
  cand_rep = load_bench_report(args.candidate)
  ref_rep = load_bench_report(args.reference) if args.reference is not None else None
  named = [("reference", ref_rep), ("baseline", base_rep), ("candidate", cand_rep)]
  label_counts: dict[str, int] = {}
  for role, rep in named:
    if rep is not None:
      lbl = str((rep.get("target") or {}).get("label", role))
      label_counts[lbl] = label_counts.get(lbl, 0) + 1
  all_reports: list[dict[str, Any]] = []
  by_label: dict[str, dict[str, Any]] = {}
  for role, rep in named:
    if rep is not None:
      all_reports.append(rep)
      lbl = str((rep.get("target") or {}).get("label", role))
      key = f"{lbl} ({role})" if label_counts[lbl] > 1 else lbl
      by_label[key] = rep
  pair = compare_pair(
      base_rep, cand_rep, ref_rep,
      threshold_pct=args.threshold_pct,
      rss_threshold_pct=args.rss_threshold_pct,
      alpha=args.alpha,
      iqr_mult=args.iqr_mult,
      gate_fdr=args.gate_fdr,
  )
  return [pair], by_label, all_reports


def _validate_cli_modes(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
  using_suite = args.suite_dir is not None
  using_runs = args.runs_dir is not None
  using_round_dirs = args.round_dirs is not None
  using_pair = (
      args.baseline is not None
      or args.candidate is not None
      or args.reference is not None
  )
  if sum((using_suite, using_runs, using_round_dirs, using_pair)) != 1:
    parser.error(
        "Specify exactly one mode: --suite-dir, --runs-dir, --round-dirs, "
        "or --baseline with --candidate."
    )
  if using_pair and (args.baseline is None or args.candidate is None):
    parser.error("Provide both --baseline and --candidate.")
  if args.threshold_pct < 0.0 or args.rss_threshold_pct < 0.0:
    parser.error("Threshold percentages must be non-negative.")
  if not (0.0 < args.alpha < 1.0):
    parser.error("--alpha must be in (0, 1).")


def main(argv: list[str] | None = None) -> int:
  parser = build_arg_parser()
  args = parser.parse_args(argv)
  _validate_cli_modes(parser, args)

  try:
    if args.suite_dir is not None:
      if not args.suite_dir.is_dir():
        raise ValueError(f"--suite-dir does not exist: {args.suite_dir}")
      rounds_root = args.suite_dir / "rounds"
      if rounds_root.is_dir():
        round_dirs = discover_round_dirs(args.suite_dir)
        if not round_dirs:
          raise ValueError(f"rounds/ directory contains no round_* subdirectories: {rounds_root}")
        pairs_results, reports_by_label, hygiene_reports = _run_paired_dirs(round_dirs, args)
      else:
        discovered, reports_by_label = discover_suite_pairs(args.suite_dir)
        if not discovered:
          raise ValueError(f"No comparable dokan_bench JSON report pairs found in {args.suite_dir}")
        pairs_results = [
            compare_pair(
                base_rep, cand_rep, ref_rep,
                pair_title=title,
                gate_regressions=gate_reg,
                threshold_pct=args.threshold_pct,
                rss_threshold_pct=args.rss_threshold_pct,
                alpha=args.alpha,
                iqr_mult=args.iqr_mult,
                gate_fdr=args.gate_fdr,
            )
            for title, base_rep, cand_rep, ref_rep, gate_reg in discovered
        ]
        hygiene_reports = list(reports_by_label.values())
    elif args.runs_dir is not None:
      if not args.runs_dir.is_dir():
        raise ValueError(f"--runs-dir does not exist: {args.runs_dir}")
      round_dirs = sorted(
          p for p in args.runs_dir.iterdir() if p.is_dir() and not p.name.startswith(".")
      )
      if not round_dirs:
        raise ValueError(f"--runs-dir contains no run subdirectories: {args.runs_dir}")
      pairs_results, reports_by_label, hygiene_reports = _run_paired_dirs(round_dirs, args)
    elif args.round_dirs is not None:
      for rd in args.round_dirs:
        if not rd.is_dir():
          raise ValueError(f"Round directory does not exist: {rd}")
      pairs_results, reports_by_label, hygiene_reports = _run_paired_dirs(
          args.round_dirs, args, allow_empty_rounds=False
      )
    else:
      pairs_results, reports_by_label, hygiene_reports = _run_explicit_pair(args)

    result = {
        "schema_version": SCHEMA_VERSION,
        "metadata": {
            "threshold_pct": args.threshold_pct,
            "rss_threshold_pct": args.rss_threshold_pct,
            "alpha": args.alpha,
            "iqr_mult": args.iqr_mult,
            "gate_fdr": args.gate_fdr,
        },
        "warnings": audit_environment_hygiene(hygiene_reports),
        "target_labels": list(reports_by_label.keys()),
        "pairs": pairs_results,
        "mt_scaling": build_mt_scaling_table(reports_by_label),
    }

    markdown = render_markdown_report(result)
    if args.markdown_out is not None:
      args.markdown_out.parent.mkdir(parents=True, exist_ok=True)
      args.markdown_out.write_text(markdown, encoding="utf-8")
    else:
      sys.stdout.write(markdown)
    if args.json_out is not None:
      args.json_out.parent.mkdir(parents=True, exist_ok=True)
      args.json_out.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
  except (OSError, ValueError, json.JSONDecodeError) as exc:
    print(f"Error: {exc}", file=sys.stderr)
    return 2

  return evaluate_exit_code(result, args.fail_on_regression)


if __name__ == "__main__":
  sys.exit(main())
