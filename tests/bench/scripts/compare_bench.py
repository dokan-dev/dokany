#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Dokan Project Contributors
"""Noise-aware benchmark comparator and Markdown report generator for dokan_bench.

Compares schema_version 1 JSON reports produced by dokan_bench.exe across
baseline (e.g., Dokan 2.x), candidate (e.g., Dokan 3.x), and optional reference
(raw NTFS) targets using exact two-sided Mann-Whitney U tests, IQR noise-floor
gating, small-n power checks, and environment/parameter hygiene validation.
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
          f"{path}: benchmarks[{idx}] must be an object, got {type(item).__name__}"
      )
  return data


def _require_number(obj: dict[str, Any], key: str, context: str) -> float:
  val = obj.get(key)
  if isinstance(val, bool) or not isinstance(val, (int, float)):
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
    mb_obj = summary.get("mb_per_sec")
    if not isinstance(mb_obj, dict):
      raise ValueError(
          f"Workload '{wid}' declares primary_metric='mb_per_sec' "
          "but summary.mb_per_sec is missing or null"
      )
    med = _require_number(mb_obj, "median", f"Workload '{wid}' summary.mb_per_sec")
    iqr = _require_number(mb_obj, "iqr", f"Workload '{wid}' summary.mb_per_sec")
    samples = [
        float(r["mb_per_sec"])
        for r in reps
        if isinstance(r, dict)
        and isinstance(r.get("mb_per_sec"), (int, float))
        and not isinstance(r.get("mb_per_sec"), bool)
    ]
  elif metric == "p50_us":
    lat_obj = summary.get("latency_ns")
    if not isinstance(lat_obj, dict):
      raise ValueError(
          f"Workload '{wid}' declares primary_metric='p50_us' "
          "but summary.latency_ns is missing or null"
      )
    med = (
        _require_number(lat_obj, "p50_median", f"Workload '{wid}' summary.latency_ns")
        / 1000.0
    )
    iqr = (
        _require_number(lat_obj, "p50_iqr", f"Workload '{wid}' summary.latency_ns")
        / 1000.0
    )
    samples = [
        float(r["latency_ns"]["p50"]) / 1000.0
        for r in reps
        if isinstance(r, dict)
        and isinstance(r.get("latency_ns"), dict)
        and isinstance(r["latency_ns"].get("p50"), (int, float))
        and not isinstance(r["latency_ns"].get("p50"), bool)
    ]
  elif metric == "ops_per_sec":
    ops_obj = summary.get("ops_per_sec")
    if not isinstance(ops_obj, dict):
      raise ValueError(
          f"Workload '{wid}' declares primary_metric='ops_per_sec' "
          "but summary.ops_per_sec is missing or null"
      )
    med = _require_number(ops_obj, "median", f"Workload '{wid}' summary.ops_per_sec")
    iqr = _require_number(ops_obj, "iqr", f"Workload '{wid}' summary.ops_per_sec")
    samples = [
        float(r["ops_per_sec"])
        for r in reps
        if isinstance(r, dict)
        and isinstance(r.get("ops_per_sec"), (int, float))
        and not isinstance(r.get("ops_per_sec"), bool)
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


def audit_environment_hygiene(reports: list[dict[str, Any]]) -> list[str]:
  """Checks Driver Verifier state and OS/CPU/config consistency across runs."""
  warnings: list[str] = []
  os_versions: list[tuple[str, str]] = []
  cpu_brands: list[tuple[str, str]] = []
  logical_cpus: list[tuple[str, int]] = []
  profiles: list[tuple[str, str]] = []
  seeds: list[tuple[str, str]] = []

  for idx, report in enumerate(reports):
    target = report.get("target") or {}
    label = str(target.get("label") or f"target_{idx}")
    env = report.get("environment") or {}
    cfg = report.get("config") or {}

    dv = env.get("driver_verifier") or {}
    if dv.get("configured"):
      drivers = ", ".join(str(d) for d in (dv.get("verify_drivers") or []))
      level_hex = str(dv.get("verify_level_hex", "0x00000000"))
      warnings.append(
          f"Driver Verifier configured during '{label}' "
          f"(drivers=[{drivers}], level={level_hex}); timing results may be "
          "distorted by SpecialPool/IRQL checks."
      )

    os_info = env.get("os") or {}
    os_ver = str(os_info.get("version_string") or os_info.get("build") or "")
    if os_ver:
      os_versions.append((label, os_ver))

    cpu_info = env.get("cpu") or {}
    brand = str(cpu_info.get("brand") or "")
    if brand:
      cpu_brands.append((label, brand))
    lcpu = cpu_info.get("logical_processors")
    if isinstance(lcpu, int) and not isinstance(lcpu, bool):
      logical_cpus.append((label, lcpu))

    prof = str(cfg.get("profile") or "")
    if prof:
      profiles.append((label, prof))
    seed = str(cfg.get("seed") or "")
    if seed:
      seeds.append((label, seed))

  if len({v for _, v in os_versions}) > 1:
    detail = ", ".join(f"{k}={v}" for k, v in os_versions)
    warnings.append(f"OS version mismatch across targets: {detail}")
  if len({v for _, v in cpu_brands}) > 1:
    detail = ", ".join(f"{k}={v}" for k, v in cpu_brands)
    warnings.append(f"CPU brand mismatch across targets: {detail}")
  if len({v for _, v in logical_cpus}) > 1:
    detail = ", ".join(f"{k}={v}" for k, v in logical_cpus)
    warnings.append(f"Logical CPU count mismatch across targets: {detail}")
  if len({v for _, v in profiles}) > 1:
    detail = ", ".join(f"{k}={v}" for k, v in profiles)
    warnings.append(f"Benchmark profile mismatch across targets: {detail}")
  if len({v for _, v in seeds}) > 1:
    detail = ", ".join(f"{k}={v}" for k, v in seeds)
    warnings.append(f"PRNG seed mismatch across targets: {detail}")
  return warnings


def _find_param_mismatches(
    base_entry: dict[str, Any], cand_entry: dict[str, Any]
) -> list[str]:
  """Returns list of workload parameter mismatches between baseline/candidate."""
  base_p = base_entry.get("params")
  cand_p = cand_entry.get("params")
  if not isinstance(base_p, dict):
    base_p = {}
  if not isinstance(cand_p, dict):
    cand_p = {}
  mismatches: list[str] = []
  for key in sorted(set(base_p.keys()) | set(cand_p.keys())):
    if base_p.get(key) != cand_p.get(key):
      mismatches.append(f"{key}: {base_p.get(key)!r} vs {cand_p.get(key)!r}")
  return mismatches


def _extract_telemetry(entry: dict[str, Any] | None) -> dict[str, Any]:
  """Extracts latency and target FS process summary telemetry from an entry."""
  if not entry or entry.get("status") != "ok":
    return {
        "p50_us": None,
        "p99_us": None,
        "cpu_us_per_op": None,
        "io_other_ops": None,
        "rss_peak_bytes": None,
        "rss_delta_bytes": None,
        "context_switches": None,
    }
  summary = entry.get("summary") or {}
  lat = summary.get("latency_ns") or {}
  proc = summary.get("fs_process")
  p50_ns = lat.get("p50_median")
  p99_ns = lat.get("p99_median")
  return {
      "p50_us": (float(p50_ns) / 1000.0) if p50_ns is not None else None,
      "p99_us": (float(p99_ns) / 1000.0) if p99_ns is not None else None,
      "cpu_us_per_op": (
          float(proc["cpu_us_per_op_median"])
          if isinstance(proc, dict) and proc.get("cpu_us_per_op_median") is not None
          else None
      ),
      "io_other_ops": (
          int(proc["io_other_ops_delta_median"])
          if isinstance(proc, dict)
          and proc.get("io_other_ops_delta_median") is not None
          else None
      ),
      "rss_peak_bytes": (
          int(proc["rss_peak_bytes_max"])
          if isinstance(proc, dict) and proc.get("rss_peak_bytes_max") is not None
          else None
      ),
      "rss_delta_bytes": (
          int(proc["rss_delta_bytes_median"])
          if isinstance(proc, dict)
          and proc.get("rss_delta_bytes_median") is not None
          else None
      ),
      "context_switches": (
          int(proc["context_switches_delta_median"])
          if isinstance(proc, dict)
          and proc.get("context_switches_delta_median") is not None
          else None
      ),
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
  """Compares one workload across baseline, candidate, and optional NTFS ref."""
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

  metric_mismatch = (
      base_m["ok"]
      and cand_m["ok"]
      and (
          base_m["metric"] != cand_m["metric"]
          or base_m["higher_is_better"] != cand_m["higher_is_better"]
      )
  )

  if not base_m["ok"] or not cand_m["ok"] or metric_mismatch:
    err_parts = []
    if not base_m["ok"]:
      err_parts.append(f"baseline={base_m['status']}: {base_m['error_message']}")
    if not cand_m["ok"]:
      err_parts.append(
          f"candidate={cand_m['status']}: {cand_m['error_message']}"
      )
    if metric_mismatch:
      err_parts.append(
          "incompatible primary_metric/direction: "
          f"baseline=({base_m['metric']}, higher={base_m['higher_is_better']}) "
          f"vs candidate=({cand_m['metric']}, higher={cand_m['higher_is_better']})"
      )
    ref_ok_err = (
        ref_m is not None
        and ref_m["ok"]
        and ref_m["metric"] == metric
        and ref_m["higher_is_better"] == higher_is_better
    )
    return {
        "id": wid,
        "category": category,
        "primary_metric": metric,
        "higher_is_better": higher_is_better,
        "verdict": "ERROR",
        "baseline_median": base_m["median"] if base_m["ok"] else None,
        "candidate_median": cand_m["median"] if cand_m["ok"] else None,
        "reference_median": ref_m["median"] if ref_ok_err else None,
        "raw_delta_pct": None,
        "signed_gain_pct": None,
        "vs_reference_ratio": None,
        "p_value": None,
        "p_min": None,
        "combined_iqr_pct": None,
        "baseline_n": len(base_m["samples"]),
        "candidate_n": len(cand_m["samples"]),
        "param_mismatches": param_mismatches,
        "rss_delta_pct": None,
        "rss_regressed": False,
        "baseline_telemetry": base_tel,
        "candidate_telemetry": cand_tel,
        "error_detail": "; ".join(err_parts),
    }

  base_med = base_m["median"]
  cand_med = cand_m["median"]
  raw_delta_pct = (
      ((cand_med - base_med) / base_med) * 100.0 if base_med > 0.0 else 0.0
  )
  signed_gain_pct = raw_delta_pct if higher_is_better else -raw_delta_pct

  base_iqr_pct = (base_m["iqr"] / base_med) * 100.0 if base_med > 0.0 else 0.0
  cand_iqr_pct = (cand_m["iqr"] / cand_med) * 100.0 if cand_med > 0.0 else 0.0
  combined_iqr_pct = max(base_iqr_pct, cand_iqr_pct)

  _, p_value, p_min = mann_whitney_u_two_sided(
      base_m["samples"], cand_m["samples"]
  )

  if p_min >= alpha:
    verdict = "UNDERPOWERED"
  elif abs(raw_delta_pct) < threshold_pct:
    verdict = "NEUTRAL"
  elif p_value < alpha and abs(raw_delta_pct) > (iqr_mult * combined_iqr_pct):
    verdict = "IMPROVED" if signed_gain_pct > 0.0 else "REGRESSED"
  else:
    verdict = "NOISE"

  ref_compatible = (
      ref_m is not None
      and ref_m["ok"]
      and ref_m["metric"] == metric
      and ref_m["higher_is_better"] == higher_is_better
  )
  ref_med = ref_m["median"] if ref_compatible else None
  vs_ref_ratio = None
  if ref_med is not None and ref_med > 0.0:
    vs_ref_ratio = cand_med / ref_med

  rss_delta_pct = None
  rss_regressed = False
  b_rss = base_tel["rss_peak_bytes"]
  c_rss = cand_tel["rss_peak_bytes"]
  if b_rss is not None and c_rss is not None and b_rss > 0:
    rss_delta_pct = ((c_rss - b_rss) / float(b_rss)) * 100.0
    if (
        rss_delta_pct >= rss_threshold_pct
        and (c_rss - b_rss) >= DEFAULT_RSS_MIN_DELTA_BYTES
    ):
      rss_regressed = True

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
      "vs_reference_ratio": vs_ref_ratio,
      "p_value": p_value,
      "p_min": p_min,
      "combined_iqr_pct": combined_iqr_pct,
      "baseline_n": len(base_m["samples"]),
      "candidate_n": len(cand_m["samples"]),
      "param_mismatches": param_mismatches,
      "rss_delta_pct": rss_delta_pct,
      "rss_regressed": rss_regressed,
      "baseline_telemetry": base_tel,
      "candidate_telemetry": cand_tel,
      "error_detail": "",
  }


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
) -> dict[str, Any]:
  """Compares a full baseline vs. candidate report (with optional NTFS ref)."""
  base_map = {
      str(b["id"]): b for b in baseline_report["benchmarks"] if "id" in b
  }
  cand_map = {
      str(b["id"]): b for b in candidate_report["benchmarks"] if "id" in b
  }
  ref_map = (
      {str(b["id"]): b for b in reference_report["benchmarks"] if "id" in b}
      if reference_report is not None
      else {}
  )

  ordered_ids: list[str] = []
  seen: set[str] = set()
  for b in candidate_report["benchmarks"]:
    wid = str(b.get("id", ""))
    if wid and wid in base_map and wid not in seen:
      ordered_ids.append(wid)
      seen.add(wid)

  only_in_baseline = [wid for wid in base_map if wid not in cand_map]
  only_in_candidate = [wid for wid in cand_map if wid not in base_map]

  rows: list[dict[str, Any]] = []
  for wid in ordered_ids:
    rows.append(
        compare_workload(
            base_map[wid],
            cand_map[wid],
            ref_map.get(wid),
            threshold_pct=threshold_pct,
            rss_threshold_pct=rss_threshold_pct,
            alpha=alpha,
            iqr_mult=iqr_mult,
        )
    )

  counts = {
      "IMPROVED": 0,
      "REGRESSED": 0,
      "NOISE": 0,
      "UNDERPOWERED": 0,
      "NEUTRAL": 0,
      "ERROR": 0,
  }
  rss_regressions = 0
  param_mismatch_count = 0
  for row in rows:
    counts[row["verdict"]] = counts.get(row["verdict"], 0) + 1
    if row["rss_regressed"]:
      rss_regressions += 1
    if row["param_mismatches"]:
      param_mismatch_count += 1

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

  return {
      "title": pair_title or f"{cand_label} vs {base_label}",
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
      "warnings": audit_environment_hygiene(reports_in_pair),
      "only_in_baseline": only_in_baseline,
      "only_in_candidate": only_in_candidate,
      "counts": counts,
      "rss_regressions": rss_regressions,
      "param_mismatch_count": param_mismatch_count,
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
        efficiency_pct = (speedup / float(t)) * 100.0
        points[str(t)] = {
            "median": tv,
            "speedup": speedup,
            "efficiency_pct": efficiency_pct,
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


def discover_suite_pairs(
    suite_dir: Path,
) -> tuple[
    list[tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None, bool]],
    dict[str, dict[str, Any]],
]:
  """Auto-discovers NTFS, Dokan 2.x, Dokan 3.x, and extra reports in a dir.

  Returns tuples of (title, baseline, candidate, reference, gate_regressions).
  """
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

  ref = by_stem.get("ntfs") or by_label.get("ntfs")
  pairs: list[
      tuple[str, dict[str, Any], dict[str, Any], dict[str, Any] | None, bool]
  ] = []

  canonical_pairs = (
      ("Dokan v3 vs v2 (memfs)", "dokan2_memfs", "dokan3_memfs"),
      ("Dokan v3 vs v2 (mirror)", "dokan2_mirror", "dokan3_mirror"),
  )
  paired_ids: set[int] = set()
  for title, base_key, cand_key in canonical_pairs:
    base_rep = by_stem.get(base_key) or by_label.get(base_key)
    cand_rep = by_stem.get(cand_key) or by_label.get(cand_key)
    if base_rep is not None and cand_rep is not None:
      pairs.append((title, base_rep, cand_rep, ref, True))
      paired_ids.add(id(base_rep))
      paired_ids.add(id(cand_rep))

  # Pair any extra dokan3_{memfs,mirror}_* target (e.g. cache ON vs OFF)
  # against its matching dokan3 baseline if present, else dokan2 baseline.
  for stem, cand_rep in sorted(by_stem.items()):
    if id(cand_rep) in paired_ids:
      continue
    if stem.startswith("dokan3_memfs_"):
      base_rep = (
          by_stem.get("dokan3_memfs")
          or by_label.get("dokan3_memfs")
          or by_stem.get("dokan2_memfs")
          or by_label.get("dokan2_memfs")
      )
    elif stem.startswith("dokan3_mirror_"):
      base_rep = (
          by_stem.get("dokan3_mirror")
          or by_label.get("dokan3_mirror")
          or by_stem.get("dokan2_mirror")
          or by_label.get("dokan2_mirror")
      )
    else:
      continue
    if base_rep is not None and base_rep is not cand_rep:
      base_lbl = str((base_rep.get("target") or {}).get("label", "base"))
      cand_lbl = str((cand_rep.get("target") or {}).get("label", stem))
      pairs.append((f"{cand_lbl} vs {base_lbl}", base_rep, cand_rep, ref, True))
      paired_ids.add(id(cand_rep))

  # Pair any remaining unpaired non-reference target against NTFS reference
  # as informational overhead (non-gating for --fail-on-regression, since
  # user-mode FSDs inherently have overhead relative to kernel NTFS).
  if ref is not None:
    for stem, cand_rep in sorted(by_stem.items()):
      if cand_rep is ref or id(cand_rep) in paired_ids:
        continue
      cand_lbl = str((cand_rep.get("target") or {}).get("label", stem))
      pairs.append(
          (f"{cand_lbl} overhead vs ntfs (informational)", ref, cand_rep, None, False)
      )
      paired_ids.add(id(cand_rep))

  return pairs, by_label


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
  p_str = f"p={p_val:.4f}" if p_val is not None else "p=-"
  return f"{raw:+.1f}% ({verdict}, {p_str})"


def _fmt_vs_ref(row: dict[str, Any]) -> str:
  ratio = row["vs_reference_ratio"]
  if ratio is None:
    return "-"
  if row["higher_is_better"]:
    return f"{ratio * 100.0:.1f}%"
  return f"{ratio:.2f}x"


def _fmt_latency_pair(tel: dict[str, Any]) -> str:
  p50 = tel.get("p50_us")
  p99 = tel.get("p99_us")
  if p50 is None or p99 is None:
    return "-"
  return f"{p50:,.1f} / {p99:,.1f}"


def _fmt_rss(tel: dict[str, Any], rss_delta_pct: float | None) -> str:
  rss = tel.get("rss_peak_bytes")
  if rss is None:
    return "-"
  mb = rss / (1024.0 * 1024.0)
  if rss_delta_pct is None:
    return f"{mb:.1f} MiB"
  return f"{mb:.1f} MiB ({rss_delta_pct:+.1f}%)"


def _render_pair_section(pair: dict[str, Any]) -> list[str]:
  """Renders Markdown summary and per-category delta tables for one pair."""
  lines: list[str] = []
  lines.append(f"## {pair['title']}")
  lines.append("")

  counts = pair["counts"]
  lines.append(
      f"- **Summary:** `{counts['IMPROVED']}` improved, "
      f"`{counts['REGRESSED']}` regressed, `{counts['NOISE']}` noise, "
      f"`{counts['UNDERPOWERED']}` underpowered, `{counts['NEUTRAL']}` neutral, "
      f"`{counts['ERROR']}` errors, `{pair['rss_regressions']}` RSS alerts."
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
  lines.append("")

  if pair["only_in_baseline"] or pair["only_in_candidate"]:
    lines.append(
        "> **WARNING:** Unmatched workload IDs omitted from comparison: "
        f"only_in_baseline={len(pair['only_in_baseline'])}, "
        f"only_in_candidate={len(pair['only_in_candidate'])}."
    )
    lines.append("")

  if counts["UNDERPOWERED"] > 0:
    lines.append(
        "> **WARNING (UNDERPOWERED):** One or more workloads have too few "
        "repetitions for exact two-sided Mann-Whitney U significance at the "
        "configured alpha (use `--reps >= 5`, e.g., `--profile=quick` or "
        "`--profile=standard`)."
    )
    lines.append("")

  if pair["param_mismatch_count"] > 0:
    lines.append(
        f"> **WARNING (PARAM MISMATCH):** {pair['param_mismatch_count']} "
        "workload(s) differed in benchmark parameters between baseline and "
        "candidate."
    )
    lines.append("")

  improved = sorted(
      (r for r in pair["workloads"] if r["verdict"] == "IMPROVED"),
      key=lambda r: -(r["signed_gain_pct"] or 0.0),
  )
  regressed = sorted(
      (r for r in pair["workloads"] if r["verdict"] == "REGRESSED"),
      key=lambda r: (r["signed_gain_pct"] or 0.0),
  )
  if improved:
    top_wins = ", ".join(
        f"`{r['id']}` ({r['raw_delta_pct']:+.1f}%)" for r in improved[:5]
    )
    lines.append(f"- **Top improvements:** {top_wins}")
  if regressed:
    top_regs = ", ".join(
        f"`{r['id']}` ({r['raw_delta_pct']:+.1f}%)" for r in regressed[:5]
    )
    lines.append(f"- **Top regressions:** {top_regs}")
  errored = [r for r in pair["workloads"] if r["verdict"] == "ERROR"]
  if errored:
    lines.append("- **Errors:**")
    for r in errored:
      detail = r.get("error_detail") or "unknown error"
      lines.append(f"  - `{r['id']}`: {detail}")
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
    title = CATEGORY_TITLES.get(cat, cat)
    lines.append(f"### {title}")
    lines.append("")
    if has_ref:
      lines.append(
          "| Workload | NTFS | Baseline | Candidate | Cand vs Base | "
          "Cand vs NTFS | p50 / p99 (us) | FS CPU (us/op) | FS IO Other | "
          "FS Peak RSS |"
      )
      lines.append(
          "| :--- | ---: | ---: | ---: | :--- | ---: | ---: | ---: | ---: | "
          "---: |"
      )
    else:
      lines.append(
          "| Workload | Baseline | Candidate | Cand vs Base | "
          "p50 / p99 (us) | FS CPU (us/op) | FS IO Other | FS Peak RSS |"
      )
      lines.append(
          "| :--- | ---: | ---: | :--- | ---: | ---: | ---: | ---: |"
      )

    for row in by_cat[cat]:
      wid_cell = f"`{row['id']}`"
      if row["param_mismatches"]:
        wid_cell += " [MISMATCH]"
      if row["rss_regressed"]:
        wid_cell += " [RSS!]"
      metric = row["primary_metric"]
      tel = row["candidate_telemetry"]
      cpu_str = (
          f"{tel['cpu_us_per_op']:,.1f}"
          if tel["cpu_us_per_op"] is not None
          else "-"
      )
      io_str = (
          f"{tel['io_other_ops']:,d}" if tel["io_other_ops"] is not None else "-"
      )
      rss_str = _fmt_rss(tel, row["rss_delta_pct"])
      lat_str = _fmt_latency_pair(tel)
      base_str = _fmt_metric(row["baseline_median"], metric)
      cand_str = _fmt_metric(row["candidate_median"], metric)
      delta_str = _fmt_delta(row)
      if has_ref:
        ref_str = _fmt_metric(row["reference_median"], metric)
        vs_ref_str = _fmt_vs_ref(row)
        lines.append(
            f"| {wid_cell} | {ref_str} | {base_str} | {cand_str} | "
            f"{delta_str} | {vs_ref_str} | {lat_str} | {cpu_str} | "
            f"{io_str} | {rss_str} |"
        )
      else:
        lines.append(
            f"| {wid_cell} | {base_str} | {cand_str} | {delta_str} | "
            f"{lat_str} | {cpu_str} | {io_str} | {rss_str} |"
        )
    lines.append("")
  return lines


def _render_mt_scaling_section(
    scaling_rows: list[dict[str, Any]], target_labels: list[str]
) -> list[str]:
  """Renders the multi-threaded scaling efficiency table."""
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
        pts = row["targets"].get(label, {})
        pt = pts.get(str(t))
        if pt is None:
          cells.append("-")
        else:
          cells.append(f"{pt['speedup']:.2f}x ({pt['efficiency_pct']:.0f}%)")
      lines.append("| " + " | ".join(cells) + " |")
  lines.append("")
  return lines


def render_markdown_report(result: dict[str, Any]) -> str:
  """Renders a complete pure-ASCII Markdown comparison report."""
  lines: list[str] = ["# Dokan Benchmark Comparison Report", ""]
  meta = result.get("metadata") or {}
  lines.append(
      f"- **Statistical gate:** practical threshold `>= {meta.get('threshold_pct', DEFAULT_THRESHOLD_PCT):.1f}%`, "
      f"exact two-sided Mann-Whitney U `p < {meta.get('alpha', DEFAULT_ALPHA)}`, "
      f"IQR noise floor `> {meta.get('iqr_mult', DEFAULT_IQR_MULT):.1f}x` max relative IQR, "
      f"RSS alert `>= {meta.get('rss_threshold_pct', DEFAULT_RSS_THRESHOLD_PCT):.1f}%`."
  )
  lines.append("")

  all_warnings: list[str] = []
  seen_warn: set[str] = set()
  for w in result.get("warnings") or []:
    if w not in seen_warn:
      all_warnings.append(w)
      seen_warn.add(w)
  for pair in result.get("pairs") or []:
    for w in pair.get("warnings") or []:
      if w not in seen_warn:
        all_warnings.append(w)
        seen_warn.add(w)

  if all_warnings:
    lines.append("## Environment & Hygiene Warnings")
    lines.append("")
    for w in all_warnings:
      lines.append(f"- **WARNING:** {w}")
    lines.append("")

  for pair in result.get("pairs") or []:
    lines.extend(_render_pair_section(pair))

  scaling = result.get("mt_scaling") or []
  target_labels = result.get("target_labels") or []
  lines.extend(_render_mt_scaling_section(scaling, target_labels))

  return "\n".join(lines).rstrip() + "\n"


def evaluate_exit_code(result: dict[str, Any], fail_on_regression: bool) -> int:
  """Returns CLI exit code (0=ok, 1=regression/error, 2=underpowered/empty)."""
  if not fail_on_regression:
    return 0
  pairs = result.get("pairs") or []
  if not pairs:
    return 2
  has_regressed_or_err = False
  has_underpowered_or_empty = False
  for pair in pairs:
    counts = pair.get("counts") or {}
    gate_reg = bool(pair.get("gate_regressions", True))
    if counts.get("ERROR", 0) > 0:
      has_regressed_or_err = True
    if gate_reg and counts.get("REGRESSED", 0) > 0:
      has_regressed_or_err = True
    if counts.get("UNDERPOWERED", 0) > 0 or not (pair.get("workloads") or []):
      has_underpowered_or_empty = True
  if has_regressed_or_err:
    return 1
  if has_underpowered_or_empty:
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
  parser.add_argument(
      "--reference", type=Path, help="Optional reference (NTFS) JSON report."
  )
  parser.add_argument(
      "--suite-dir",
      type=Path,
      help="Directory of per-target JSON reports to auto-pair.",
  )
  parser.add_argument(
      "--markdown-out",
      type=Path,
      help="Path to write Markdown comparison report (stdout if omitted).",
  )
  parser.add_argument(
      "--json-out",
      type=Path,
      help="Optional path to write machine-readable comparison JSON.",
  )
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
      help="Two-sided Mann-Whitney U significance level (default: 0.05).",
  )
  parser.add_argument(
      "--iqr-mult",
      type=float,
      default=DEFAULT_IQR_MULT,
      help="Noise-floor multiplier on max relative IQR (default: 1.5).",
  )
  parser.add_argument(
      "--fail-on-regression",
      action="store_true",
      help=(
          "Exit 1 on verified REGRESSED/ERROR workloads, or exit 2 if any "
          "comparison is UNDERPOWERED."
      ),
  )
  return parser


def main(argv: list[str] | None = None) -> int:
  parser = build_arg_parser()
  args = parser.parse_args(argv)

  using_suite = args.suite_dir is not None
  using_pair = (
      args.baseline is not None
      or args.candidate is not None
      or args.reference is not None
  )
  if using_suite and using_pair:
    parser.error(
        "Cannot combine --suite-dir with --baseline/--candidate/--reference."
    )
  if not using_suite and (args.baseline is None or args.candidate is None):
    parser.error("Provide either --suite-dir or both --baseline and --candidate.")
  if args.threshold_pct < 0.0 or args.rss_threshold_pct < 0.0:
    parser.error("Threshold percentages must be non-negative.")
  if not (0.0 < args.alpha < 1.0):
    parser.error("--alpha must be in (0, 1).")

  try:
    pairs_results: list[dict[str, Any]] = []
    reports_by_label: dict[str, dict[str, Any]] = {}
    if using_suite:
      if not args.suite_dir.is_dir():
        raise ValueError(f"--suite-dir does not exist: {args.suite_dir}")
      discovered, reports_by_label = discover_suite_pairs(args.suite_dir)
      if not discovered:
        raise ValueError(
            f"No comparable dokan_bench JSON report pairs found in {args.suite_dir}"
        )
      for title, base_rep, cand_rep, ref_rep, gate_reg in discovered:
        pairs_results.append(
            compare_pair(
                base_rep,
                cand_rep,
                ref_rep,
                pair_title=title,
                gate_regressions=gate_reg,
                threshold_pct=args.threshold_pct,
                rss_threshold_pct=args.rss_threshold_pct,
                alpha=args.alpha,
                iqr_mult=args.iqr_mult,
            )
        )
    else:
      base_rep = load_bench_report(args.baseline)
      cand_rep = load_bench_report(args.candidate)
      ref_rep = (
          load_bench_report(args.reference)
          if args.reference is not None
          else None
      )
      all_loaded_reports: list[dict[str, Any]] = []
      named_reports = [
          ("reference", ref_rep),
          ("baseline", base_rep),
          ("candidate", cand_rep),
      ]
      raw_labels = [
          str((rep.get("target") or {}).get("label", role))
          for role, rep in named_reports
          if rep is not None
      ]
      label_counts: dict[str, int] = {}
      for lbl in raw_labels:
        label_counts[lbl] = label_counts.get(lbl, 0) + 1
      for role, rep in named_reports:
        if rep is not None:
          all_loaded_reports.append(rep)
          lbl = str((rep.get("target") or {}).get("label", role))
          key = f"{lbl} ({role})" if label_counts.get(lbl, 0) > 1 else lbl
          reports_by_label[key] = rep
      pairs_results.append(
          compare_pair(
              base_rep,
              cand_rep,
              ref_rep,
              threshold_pct=args.threshold_pct,
              rss_threshold_pct=args.rss_threshold_pct,
              alpha=args.alpha,
              iqr_mult=args.iqr_mult,
          )
      )

    target_labels = list(reports_by_label.keys())
    hygiene_reports = (
        list(reports_by_label.values()) if using_suite else all_loaded_reports
    )
    result = {
        "schema_version": SCHEMA_VERSION,
        "metadata": {
            "threshold_pct": args.threshold_pct,
            "rss_threshold_pct": args.rss_threshold_pct,
            "alpha": args.alpha,
            "iqr_mult": args.iqr_mult,
        },
        "warnings": audit_environment_hygiene(hygiene_reports),
        "target_labels": target_labels,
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
      args.json_out.write_text(
          json.dumps(result, indent=2) + "\n", encoding="utf-8"
      )
  except (OSError, ValueError, json.JSONDecodeError) as exc:
    print(f"Error: {exc}", file=sys.stderr)
    return 2

  return evaluate_exit_code(result, args.fail_on_regression)


if __name__ == "__main__":
  sys.exit(main())
