#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Dokan Project Contributors
"""Hermetic unit tests for tests/bench/scripts/compare_bench.py."""

from __future__ import annotations

import json
import math
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compare_bench  # noqa: E402


def _make_workload(
    wid: str,
    category: str,
    primary_metric: str,
    higher_is_better: bool,
    rep_values: list[float],
    *,
    status: str = "ok",
    error_message: str = "",
    params: dict | None = None,
    rss_peak_bytes: int | None = 16 * 1024 * 1024,
    cpu_us_per_op: float | None = 12.5,
    io_other_ops: int | None = 200,
) -> dict:
  med, iqr = compare_bench.median_iqr(rep_values) if rep_values else (0.0, 0.0)
  scalar = {
      "median": med,
      "iqr": iqr,
      "q25": med - iqr / 2.0,
      "q75": med + iqr / 2.0,
      "min": min(rep_values) if rep_values else 0.0,
      "max": max(rep_values) if rep_values else 0.0,
      "mean": sum(rep_values) / len(rep_values) if rep_values else 0.0,
      "stddev": 0.0,
      "cv_pct": 0.0,
  }
  if primary_metric == "p50_us":
    lat_summary = {
        "p50_median": med * 1000.0,
        "p95_median": med * 1200.0,
        "p99_median": med * 1500.0,
        "p50_iqr": iqr * 1000.0,
        "p95_iqr": iqr * 1200.0,
        "p99_iqr": iqr * 1500.0,
        "pooled_min": (min(rep_values) if rep_values else 0.0) * 1000.0,
        "pooled_p50": med * 1000.0,
        "pooled_p95": med * 1200.0,
        "pooled_p99": med * 1500.0,
        "pooled_max": (max(rep_values) if rep_values else 0.0) * 1000.0,
    }
    ops_summary = dict(scalar, median=1000.0, iqr=10.0)
    mb_summary = None
  elif primary_metric == "mb_per_sec":
    lat_summary = {
        "p50_median": 500000.0,
        "p95_median": 600000.0,
        "p99_median": 700000.0,
        "p50_iqr": 10000.0,
        "p95_iqr": 10000.0,
        "p99_iqr": 10000.0,
        "pooled_min": 450000.0,
        "pooled_p50": 500000.0,
        "pooled_p95": 600000.0,
        "pooled_p99": 700000.0,
        "pooled_max": 800000.0,
    }
    ops_summary = dict(scalar)
    mb_summary = dict(scalar)
  else:
    lat_summary = {
        "p50_median": 50000.0,
        "p95_median": 75000.0,
        "p99_median": 90000.0,
        "p50_iqr": 2000.0,
        "p95_iqr": 3000.0,
        "p99_iqr": 4000.0,
        "pooled_min": 40000.0,
        "pooled_p50": 50000.0,
        "pooled_p95": 75000.0,
        "pooled_p99": 90000.0,
        "pooled_max": 120000.0,
    }
    ops_summary = dict(scalar)
    mb_summary = None

  fs_proc = None
  if rss_peak_bytes is not None:
    fs_proc = {
        "cpu_total_ms_median": 25.0,
        "cpu_user_ms_median": 10.0,
        "cpu_kernel_ms_median": 15.0,
        "cpu_us_per_op_median": cpu_us_per_op,
        "rss_steady_bytes_median": rss_peak_bytes,
        "rss_peak_bytes_max": rss_peak_bytes,
        "private_peak_bytes_max": rss_peak_bytes,
        "rss_delta_bytes_median": 1048576,
        "page_faults_delta_median": 10,
        "context_switches_delta_median": 50,
        "io_other_ops_delta_median": io_other_ops,
    }

  reps = []
  for idx, val in enumerate(rep_values):
    rec = {
        "rep_index": idx,
        "elapsed_ns": 100000000,
        "ops": 1000,
        "bytes": 1048576 if primary_metric == "mb_per_sec" else 0,
        "ops_per_sec": val if primary_metric == "ops_per_sec" else 1000.0,
        "mb_per_sec": val if primary_metric == "mb_per_sec" else None,
        "latency_ns": {
            "min": val * 900.0 if primary_metric == "p50_us" else 40000.0,
            "p50": val * 1000.0 if primary_metric == "p50_us" else 50000.0,
            "p95": val * 1200.0 if primary_metric == "p50_us" else 75000.0,
            "p99": val * 1500.0 if primary_metric == "p50_us" else 90000.0,
            "max": val * 1600.0 if primary_metric == "p50_us" else 120000.0,
            "mean": val * 1000.0 if primary_metric == "p50_us" else 50000.0,
        },
        "fs_process": None,
    }
    reps.append(rec)

  entry = {
      "id": wid,
      "category": category,
      "status": status,
      "primary_metric": primary_metric,
      "higher_is_better": higher_is_better,
      "params": params if params is not None else {"threads": 1},
      "summary": {
          "ops_per_sec": ops_summary,
          "mb_per_sec": mb_summary,
          "latency_ns": lat_summary,
          "fs_process": fs_proc,
      },
      "repetitions": reps,
  }
  if status != "ok":
    entry["error_message"] = error_message or "simulated failure"
    entry["win32_error"] = 5
    entry["ntstatus"] = 0
  return entry


def _make_report(
    label: str,
    benchmarks: list[dict],
    *,
    dokan_version: str | None = "3.0.0",
    mount_options: list[str] | None = None,
    os_version: str = "10.0.20348.2582 (Server, x64)",
    cpu_brand: str = "Test CPU",
    logical_cpus: int = 8,
    verifier_configured: bool = False,
    profile: str = "quick",
    seed: str = "0x444f4b414e330001",
) -> dict:
  return {
      "schema_version": 1,
      "tool": {"name": "dokan_bench", "version": "1.0.0"},
      "run_id": f"20261211T220000Z-{label}",
      "timestamp_utc": "2026-12-11T22:00:00Z",
      "target": {
          "label": label,
          "root_path": "M:\\",
          "filesystem_name": "NTFS",
          "volume_bytes_per_sector": 512,
          "volume_allocation_unit_bytes": 4096,
          "fs_impl": "memfs",
          "dokan_version": dokan_version,
          "mount_options": mount_options or [],
          "target_pid": 1234 if dokan_version else None,
          "target_process_name": "memfs.exe" if dokan_version else None,
      },
      "environment": {
          "os": {
              "major": 10,
              "minor": 0,
              "build": 20348,
              "ubr": 2582,
              "is_server": True,
              "host_arch": "x64",
              "process_arch": "x64",
              "is_elevated": True,
              "version_string": os_version,
          },
          "cpu": {
              "brand": cpu_brand,
              "logical_processors": logical_cpus,
              "physical_cores": 4,
          },
          "total_ram_bytes": 16 * 1024**3,
          "driver_verifier": {
              "configured": verifier_configured,
              "verify_drivers": ["dokan3.sys"] if verifier_configured else [],
              "verify_level_hex": (
                  "0x000009bb" if verifier_configured else "0x00000000"
              ),
              "warnings": [],
          },
      },
      "config": {
          "profile": profile,
          "seed": seed,
          "warmup_reps": 1,
          "measured_reps": 5,
          "io_file_bytes": 16 * 1024 * 1024,
          "thread_counts": [1, 4],
          "filter": "",
      },
      "benchmarks": benchmarks,
  }


class CompareBenchMathTest(unittest.TestCase):
  def test_percentile_r7_matches_cpp_vectors(self) -> None:
    vals = [10.0, 20.0, 30.0, 40.0, 50.0]
    self.assertAlmostEqual(compare_bench.percentile_r7(vals, 25.0), 20.0)
    self.assertAlmostEqual(compare_bench.percentile_r7(vals, 50.0), 30.0)
    self.assertAlmostEqual(compare_bench.percentile_r7(vals, 75.0), 40.0)
    self.assertAlmostEqual(compare_bench.percentile_r7(vals, 95.0), 48.0)
    self.assertAlmostEqual(compare_bench.percentile_r7(vals, 99.0), 49.6)

    even = [10.0, 20.0, 30.0, 40.0]
    med, iqr = compare_bench.median_iqr(even)
    self.assertAlmostEqual(med, 25.0)
    self.assertAlmostEqual(iqr, 15.0)

  def test_mann_whitney_exact_values_and_power(self) -> None:
    # n=3 vs n=3 separated: exact min two-sided p = 2 / C(6,3) = 0.10.
    _, p3, p3_min = compare_bench.mann_whitney_u_two_sided(
        [1.0, 2.0, 3.0], [10.0, 11.0, 12.0]
    )
    self.assertAlmostEqual(p3_min, 0.10, places=9)
    self.assertAlmostEqual(p3, 0.10, places=9)

    # n=5 vs n=5 separated: exact min two-sided p = 2 / C(10,5) = 2/252.
    _, p5, p5_min = compare_bench.mann_whitney_u_two_sided(
        [1.0, 2.0, 3.0, 4.0, 5.0], [10.0, 11.0, 12.0, 13.0, 14.0]
    )
    self.assertAlmostEqual(p5_min, 2.0 / 252.0, places=9)
    self.assertAlmostEqual(p5, 2.0 / 252.0, places=9)

    # n=7 vs n=7 separated: 2 / C(14,7) = 2 / 3432.
    _, p7, p7_min = compare_bench.mann_whitney_u_two_sided(
        [1, 2, 3, 4, 5, 6, 7], [20, 21, 22, 23, 24, 25, 26]
    )
    self.assertAlmostEqual(p7_min, 2.0 / 3432.0, places=9)
    self.assertAlmostEqual(p7, 2.0 / 3432.0, places=9)

    # Identical samples with full ties: p = 1.0.
    _, p_tie, _ = compare_bench.mann_whitney_u_two_sided(
        [5.0] * 5, [5.0] * 5
    )
    self.assertAlmostEqual(p_tie, 1.0, places=9)

    # Large-n normal approximation fallback (N = 40 > 30).
    _, p_big, _ = compare_bench.mann_whitney_u_two_sided(
        [float(i) for i in range(20)], [float(i + 100) for i in range(20)]
    )
    self.assertLess(p_big, 1e-6)


class CompareBenchClassificationTest(unittest.TestCase):
  def test_throughput_improved_regressed_neutral_noise_underpowered(self) -> None:
    # IMPROVED (+25%, clean separation, n=5).
    b_imp = _make_workload(
        "io.seq_read.unbuffered.1m", "data_io", "mb_per_sec", True,
        [100.0, 101.0, 102.0, 103.0, 104.0],
    )
    c_imp = _make_workload(
        "io.seq_read.unbuffered.1m", "data_io", "mb_per_sec", True,
        [125.0, 126.0, 127.0, 128.0, 129.0],
    )
    r_imp = compare_bench.compare_workload(b_imp, c_imp)
    self.assertEqual(r_imp["verdict"], "IMPROVED")
    self.assertGreater(r_imp["signed_gain_pct"], 20.0)

    # REGRESSED (-25%, clean separation, n=5).
    r_reg = compare_bench.compare_workload(c_imp, b_imp)
    self.assertEqual(r_reg["verdict"], "REGRESSED")
    self.assertLess(r_reg["signed_gain_pct"], -15.0)

    # NEUTRAL (+2%, below 5% practical threshold).
    c_neu = _make_workload(
        "io.seq_read.unbuffered.1m", "data_io", "mb_per_sec", True,
        [102.0, 103.0, 104.0, 105.0, 106.0],
    )
    self.assertEqual(
        compare_bench.compare_workload(b_imp, c_neu)["verdict"], "NEUTRAL"
    )

    # NOISE (+10% median shift, but overlapping/noisy IQR).
    b_noisy = _make_workload(
        "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
        [80.0, 95.0, 100.0, 115.0, 130.0],
    )
    c_noisy = _make_workload(
        "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
        [85.0, 100.0, 110.0, 125.0, 140.0],
    )
    self.assertEqual(
        compare_bench.compare_workload(b_noisy, c_noisy)["verdict"], "NOISE"
    )

    # UNDERPOWERED (n=3 vs n=3 -> p_min=0.10 >= 0.05 even with huge regression).
    b_low = _make_workload(
        "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
        [1000.0, 1001.0, 1002.0],
    )
    c_low = _make_workload(
        "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
        [100.0, 101.0, 102.0],
    )
    r_low = compare_bench.compare_workload(b_low, c_low)
    self.assertEqual(r_low["verdict"], "UNDERPOWERED")
    self.assertAlmostEqual(r_low["p_min"], 0.10, places=9)

  def test_p50_us_lower_is_better_direction_and_resolution(self) -> None:
    base_ttfe = _make_workload(
        "dir_enum.ttfe.1k", "dir_enum", "p50_us", False,
        [400.0, 405.0, 410.0, 415.0, 420.0],
    )
    faster_ttfe = _make_workload(
        "dir_enum.ttfe.1k", "dir_enum", "p50_us", False,
        [200.0, 202.0, 205.0, 208.0, 210.0],
    )
    ref_ttfe = _make_workload(
        "dir_enum.ttfe.1k", "dir_enum", "p50_us", False,
        [100.0, 101.0, 102.0, 103.0, 104.0],
    )
    # Lower latency is IMPROVED.
    r_fast = compare_bench.compare_workload(base_ttfe, faster_ttfe, ref_ttfe)
    self.assertEqual(r_fast["verdict"], "IMPROVED")
    self.assertAlmostEqual(r_fast["candidate_median"], 205.0)
    self.assertAlmostEqual(r_fast["vs_reference_ratio"], 205.0 / 102.0)

    # Higher latency is REGRESSED.
    r_slow = compare_bench.compare_workload(faster_ttfe, base_ttfe, ref_ttfe)
    self.assertEqual(r_slow["verdict"], "REGRESSED")

  def test_error_status_and_rss_regression_and_param_mismatch(self) -> None:
    b_ok = _make_workload(
        "dir_enum.full.10k", "dir_enum", "ops_per_sec", True,
        [100.0, 101.0, 102.0, 103.0, 104.0],
        params={"entries": 10000},
        rss_peak_bytes=20 * 1024 * 1024,
    )
    c_rss = _make_workload(
        "dir_enum.full.10k", "dir_enum", "ops_per_sec", True,
        [101.0, 102.0, 103.0, 104.0, 105.0],
        params={"entries": 50000},
        rss_peak_bytes=40 * 1024 * 1024,
    )
    r = compare_bench.compare_workload(b_ok, c_rss)
    self.assertTrue(r["rss_regressed"])
    self.assertAlmostEqual(r["rss_delta_pct"], 100.0)
    self.assertTrue(r["param_mismatches"])

    c_err = _make_workload(
        "dir_enum.full.10k", "dir_enum", "ops_per_sec", True,
        [], status="error", error_message="access denied",
    )
    r_err = compare_bench.compare_workload(b_ok, c_err)
    self.assertEqual(r_err["verdict"], "ERROR")
    self.assertIsNotNone(r_err["baseline_median"])
    self.assertIsNone(r_err["candidate_median"])
    self.assertIn("access denied", r_err["error_detail"])

    c_wrong_metric = _make_workload(
        "dir_enum.full.10k", "dir_enum", "p50_us", False,
        [100.0, 101.0, 102.0, 103.0, 104.0],
    )
    r_mm = compare_bench.compare_workload(b_ok, c_wrong_metric)
    self.assertEqual(r_mm["verdict"], "ERROR")
    self.assertIn("incompatible primary_metric", r_mm["error_detail"])


class CompareBenchEndToEndTest(unittest.TestCase):
  def test_partial_suite_extra_target_and_corrupt_json_rejection(self) -> None:
    with tempfile.TemporaryDirectory() as tmp:
      tmp_dir = Path(tmp)
      w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [1000.0, 1010.0, 1020.0, 1030.0, 1040.0],
          )
      ]
      (tmp_dir / "ntfs.json").write_text(
          json.dumps(_make_report("ntfs", w, dokan_version=None)),
          encoding="utf-8",
      )
      (tmp_dir / "dokan3_memfs.json").write_text(
          json.dumps(_make_report("dokan3_memfs", w)), encoding="utf-8"
      )
      (tmp_dir / "dokan3_memfs_fastio.json").write_text(
          json.dumps(_make_report("dokan3_memfs_fastio", w)), encoding="utf-8"
      )
      (tmp_dir / "dokan3_mirror.json").write_text(
          json.dumps(_make_report("dokan3_mirror", w)), encoding="utf-8"
      )
      pairs, _ = compare_bench.discover_suite_pairs(tmp_dir)
      titles = [t for t, _, _, _, _ in pairs]
      # Extra target pairs against dokan3_memfs, and both dokan3_memfs and
      # dokan3_mirror still fall back against ntfs instead of being dropped.
      self.assertIn("dokan3_memfs_fastio vs dokan3_memfs", titles)
      self.assertIn("dokan3_memfs overhead vs ntfs (informational)", titles)
      self.assertIn("dokan3_mirror overhead vs ntfs (informational)", titles)

      # Malformed JSON file fails loudly rather than silently disappearing.
      (tmp_dir / "dokan2_memfs.json").write_text("{truncated", encoding="utf-8")
      rc = compare_bench.main([
          "--suite-dir", str(tmp_dir),
          "--markdown-out", str(tmp_dir / "bad.md"),
      ])
      self.assertEqual(rc, 2)

  def test_suite_dir_cli_markdown_json_and_exit_codes(self) -> None:
    with tempfile.TemporaryDirectory() as tmp:
      tmp_dir = Path(tmp)
      ntfs_w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [5000.0, 5020.0, 5050.0, 5070.0, 5100.0], rss_peak_bytes=None,
          ),
          _make_workload(
              "mt.meta_stat_shared.t1", "concurrency", "ops_per_sec", True,
              [1000.0, 1005.0, 1010.0, 1015.0, 1020.0], rss_peak_bytes=None,
          ),
          _make_workload(
              "mt.meta_stat_shared.t4", "concurrency", "ops_per_sec", True,
              [3500.0, 3510.0, 3520.0, 3530.0, 3540.0], rss_peak_bytes=None,
          ),
      ]
      v2_w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [1000.0, 1010.0, 1020.0, 1030.0, 1040.0],
          ),
          _make_workload(
              "mt.meta_stat_shared.t1", "concurrency", "ops_per_sec", True,
              [500.0, 505.0, 510.0, 515.0, 520.0],
          ),
          _make_workload(
              "mt.meta_stat_shared.t4", "concurrency", "ops_per_sec", True,
              [1500.0, 1510.0, 1520.0, 1530.0, 1540.0],
          ),
      ]
      v3_w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [1400.0, 1410.0, 1420.0, 1430.0, 1440.0],
          ),
          _make_workload(
              "mt.meta_stat_shared.t1", "concurrency", "ops_per_sec", True,
              [600.0, 605.0, 610.0, 615.0, 620.0],
          ),
          _make_workload(
              "mt.meta_stat_shared.t4", "concurrency", "ops_per_sec", True,
              [2100.0, 2110.0, 2120.0, 2130.0, 2140.0],
          ),
      ]
      (tmp_dir / "ntfs.json").write_text(
          json.dumps(_make_report("ntfs", ntfs_w, dokan_version=None)),
          encoding="utf-8",
      )
      (tmp_dir / "dokan2_memfs.json").write_text(
          json.dumps(
              _make_report(
                  "dokan2_memfs", v2_w, dokan_version="2.3.1.1000",
                  verifier_configured=True,
              )
          ),
          encoding="utf-8",
      )
      (tmp_dir / "dokan3_memfs.json").write_text(
          json.dumps(
              _make_report(
                  "dokan3_memfs", v3_w, dokan_version="3.0.0",
                  mount_options=["/b"],
              )
          ),
          encoding="utf-8",
      )

      md_out = tmp_dir / "report.md"
      json_out = tmp_dir / "comparison.json"
      rc = compare_bench.main([
          "--suite-dir", str(tmp_dir),
          "--markdown-out", str(md_out),
          "--json-out", str(json_out),
          "--fail-on-regression",
      ])
      self.assertEqual(rc, 0)
      md_text = md_out.read_text(encoding="utf-8")
      self.assertIn("Dokan v3 vs v2 (memfs)", md_text)
      self.assertIn("Driver Verifier configured during 'dokan2_memfs'", md_text)
      self.assertIn("Multi-Threaded Scaling Efficiency", md_text)
      self.assertIn("1T -> 4T", md_text)
      self.assertTrue(all(ord(ch) < 128 for ch in md_text))

      comp = json.loads(json_out.read_text(encoding="utf-8"))
      self.assertEqual(comp["schema_version"], 1)
      self.assertEqual(comp["pairs"][0]["counts"]["IMPROVED"], 3)
      self.assertEqual(len(comp["mt_scaling"]), 1)

      # Reversed pair (v2 vs v3) under --fail-on-regression exits 1.
      rc_reg = compare_bench.main([
          "--baseline", str(tmp_dir / "dokan3_memfs.json"),
          "--candidate", str(tmp_dir / "dokan2_memfs.json"),
          "--markdown-out", str(tmp_dir / "rev.md"),
          "--fail-on-regression",
      ])
      self.assertEqual(rc_reg, 1)

  def test_underpowered_fail_on_regression_exits_2(self) -> None:
    with tempfile.TemporaryDirectory() as tmp:
      tmp_dir = Path(tmp)
      b = _make_report(
          "base",
          [_make_workload("m1", "metadata", "ops_per_sec", True, [100, 101, 102])],
      )
      c = _make_report(
          "cand",
          [_make_workload("m1", "metadata", "ops_per_sec", True, [50, 51, 52])],
      )
      b_path = tmp_dir / "b.json"
      c_path = tmp_dir / "c.json"
      b_path.write_text(json.dumps(b), encoding="utf-8")
      c_path.write_text(json.dumps(c), encoding="utf-8")
      rc = compare_bench.main([
          "--baseline", str(b_path),
          "--candidate", str(c_path),
          "--markdown-out", str(tmp_dir / "out.md"),
          "--fail-on-regression",
      ])
      self.assertEqual(rc, 2)
      self.assertIn(
          "UNDERPOWERED", (tmp_dir / "out.md").read_text(encoding="utf-8")
      )

  def test_duplicate_label_pair_mode_and_null_metric_validation(self) -> None:
    with tempfile.TemporaryDirectory() as tmp:
      tmp_dir = Path(tmp)
      w1 = [
          _make_workload(
              "mt.meta_stat_shared.t1", "concurrency", "ops_per_sec", True,
              [500.0, 505.0, 510.0, 515.0, 520.0],
          ),
          _make_workload(
              "mt.meta_stat_shared.t4", "concurrency", "ops_per_sec", True,
              [1500.0, 1510.0, 1520.0, 1530.0, 1540.0],
          ),
      ]
      w2 = [
          _make_workload(
              "mt.meta_stat_shared.t1", "concurrency", "ops_per_sec", True,
              [600.0, 605.0, 610.0, 615.0, 620.0],
          ),
          _make_workload(
              "mt.meta_stat_shared.t4", "concurrency", "ops_per_sec", True,
              [2100.0, 2110.0, 2120.0, 2130.0, 2140.0],
          ),
      ]
      b_path = tmp_dir / "run1.json"
      c_path = tmp_dir / "run2.json"
      b_path.write_text(
          json.dumps(
              _make_report("dokan3_memfs", w1, os_version="10.0.19045")
          ),
          encoding="utf-8",
      )
      c_path.write_text(
          json.dumps(
              _make_report("dokan3_memfs", w2, os_version="10.0.26200")
          ),
          encoding="utf-8",
      )
      json_out = tmp_dir / "cmp.json"
      rc = compare_bench.main([
          "--baseline", str(b_path),
          "--candidate", str(c_path),
          "--markdown-out", str(tmp_dir / "cmp.md"),
          "--json-out", str(json_out),
      ])
      self.assertEqual(rc, 0)
      comp = json.loads(json_out.read_text(encoding="utf-8"))
      self.assertEqual(
          comp["target_labels"],
          ["dokan3_memfs (baseline)", "dokan3_memfs (candidate)"],
      )
      self.assertTrue(
          any("OS version mismatch" in w for w in comp["warnings"])
      )
      self.assertEqual(len(comp["mt_scaling"][0]["targets"]), 2)

      # Null numeric field raises ValueError -> exit code 2 cleanly (no TypeError).
      bad = _make_report("dokan3_memfs", w2)
      bad["benchmarks"][0]["summary"]["ops_per_sec"]["median"] = None
      bad_path = tmp_dir / "bad_null.json"
      bad_path.write_text(json.dumps(bad), encoding="utf-8")
      rc_bad = compare_bench.main([
          "--baseline", str(b_path),
          "--candidate", str(bad_path),
          "--markdown-out", str(tmp_dir / "bad.md"),
      ])
      self.assertEqual(rc_bad, 2)

  def test_informational_ntfs_fallback_disjoint_ids_and_error_md(self) -> None:
    with tempfile.TemporaryDirectory() as tmp:
      tmp_dir = Path(tmp)
      # Partial A/B suite: Dokan 3 is slower than NTFS (normal overhead),
      # while fastio beats dokan3_memfs. --fail-on-regression must exit 0.
      ntfs_w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [5000.0, 5010.0, 5020.0, 5030.0, 5040.0], rss_peak_bytes=None,
          )
      ]
      v3_w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [1000.0, 1005.0, 1010.0, 1015.0, 1020.0],
          )
      ]
      v3_fast_w = [
          _make_workload(
              "meta.get_file_attributes.warm", "metadata", "ops_per_sec", True,
              [1600.0, 1605.0, 1610.0, 1615.0, 1620.0],
          )
      ]
      (tmp_dir / "ntfs.json").write_text(
          json.dumps(_make_report("ntfs", ntfs_w, dokan_version=None)),
          encoding="utf-8",
      )
      (tmp_dir / "dokan3_memfs.json").write_text(
          json.dumps(_make_report("dokan3_memfs", v3_w)), encoding="utf-8"
      )
      (tmp_dir / "dokan3_memfs_fastio.json").write_text(
          json.dumps(_make_report("dokan3_memfs_fastio", v3_fast_w)),
          encoding="utf-8",
      )
      rc = compare_bench.main([
          "--suite-dir", str(tmp_dir),
          "--markdown-out", str(tmp_dir / "ab.md"),
          "--fail-on-regression",
      ])
      self.assertEqual(rc, 0)

      # Disjoint workload IDs under --fail-on-regression must exit 2 (not 0).
      d1 = tmp_dir / "disjoint1.json"
      d2 = tmp_dir / "disjoint2.json"
      d1.write_text(
          json.dumps(_make_report("a", v3_w)), encoding="utf-8"
      )
      d2.write_text(
          json.dumps(
              _make_report(
                  "b",
                  [
                      _make_workload(
                          "other.id", "metadata", "ops_per_sec", True,
                          [100, 101, 102, 103, 104],
                      )
                  ],
              )
          ),
          encoding="utf-8",
      )
      rc_disjoint = compare_bench.main([
          "--baseline", str(d1),
          "--candidate", str(d2),
          "--markdown-out", str(tmp_dir / "disjoint.md"),
          "--fail-on-regression",
      ])
      self.assertEqual(rc_disjoint, 2)

      # Non-dict top-level 'target' and ERROR markdown detail rendering.
      bad_top = tmp_dir / "bad_top.json"
      bad_obj = _make_report("a", v3_w)
      bad_obj["target"] = ["not-a-dict"]
      bad_top.write_text(json.dumps(bad_obj), encoding="utf-8")
      self.assertEqual(
          compare_bench.main([
              "--baseline", str(d1),
              "--candidate", str(bad_top),
              "--markdown-out", str(tmp_dir / "bad_top.md"),
          ]),
          2,
      )

      err_cand = tmp_dir / "err_cand.json"
      err_cand.write_text(
          json.dumps(
              _make_report(
                  "dokan3_memfs",
                  [
                      _make_workload(
                          "meta.get_file_attributes.warm", "metadata",
                          "ops_per_sec", True, [],
                          status="error", error_message="sharing violation",
                      )
                  ],
              )
          ),
          encoding="utf-8",
      )
      err_md = tmp_dir / "err.md"
      self.assertEqual(
          compare_bench.main([
              "--baseline", str(d1),
              "--candidate", str(err_cand),
              "--markdown-out", str(err_md),
              "--fail-on-regression",
          ]),
          1,
      )
      md_text = err_md.read_text(encoding="utf-8")
      self.assertIn("**Errors:**", md_text)
      self.assertIn("sharing violation", md_text)
      self.assertIn("| 1,010.0 ops/s | - | ERROR |", md_text)
      self.assertNotIn("| 0.0 ops/s |", md_text)


class CompareBenchPairedAndHygieneTest(unittest.TestCase):
  def test_wilcoxon_exact_symmetry_zeros_and_large_n(self) -> None:
    _, p5, p5_min = compare_bench.wilcoxon_signed_rank_two_sided([1, 2, 3, 4, 5])
    self.assertAlmostEqual(p5_min, 2.0 / 32.0, places=9)
    self.assertAlmostEqual(p5, 2.0 / 32.0, places=9)

    _, p6, p6_min = compare_bench.wilcoxon_signed_rank_two_sided(
        [0.1, 0.2, 0.3, 0.4, 0.5, 0.6]
    )
    self.assertAlmostEqual(p6_min, 2.0 / 64.0, places=9)
    self.assertAlmostEqual(p6, 2.0 / 64.0, places=9)

    _, p6_neg, _ = compare_bench.wilcoxon_signed_rank_two_sided(
        [-0.1, -0.2, -0.3, -0.4, -0.5, -0.6]
    )
    self.assertAlmostEqual(p6, p6_neg, places=9)

    # All-zero diffs stay powered (p_min from n_pairs=6) with p=1.0.
    _, p_zero, p_zero_min = compare_bench.wilcoxon_signed_rank_two_sided([0.0] * 6)
    self.assertAlmostEqual(p_zero, 1.0, places=9)
    self.assertAlmostEqual(p_zero_min, 2.0 / 64.0, places=9)

    # Normal approximation path (n > 20).
    _, p_big, _ = compare_bench.wilcoxon_signed_rank_two_sided([1.0] * 25)
    self.assertLess(p_big, 1e-5)

  def test_benjamini_hochberg_monotonic_and_preserves_none(self) -> None:
    qs = compare_bench.benjamini_hochberg([0.04, None, 0.01, 0.03, 0.50])
    self.assertIsNone(qs[1])
    self.assertAlmostEqual(qs[2], 0.04, places=9)
    self.assertAlmostEqual(qs[3], 0.05333333333333334, places=9)
    self.assertAlmostEqual(qs[0], 0.05333333333333334, places=9)
    self.assertAlmostEqual(qs[4], 0.50, places=9)

  def test_paired_rounds_suite_cancels_host_drift_and_supports_fdr(self) -> None:
    with tempfile.TemporaryDirectory() as tmp:
      suite = Path(tmp)
      rounds_dir = suite / "rounds"
      # Host speed drifts 3x across 6 rounds, while candidate is steadily +20%.
      drifts = [1.0, 1.5, 2.2, 0.8, 3.0, 1.2]
      for idx, scale in enumerate(drifts, start=1):
        rdir = rounds_dir / f"round_{idx:02d}"
        rdir.mkdir(parents=True)
        b_val = 1000.0 * scale
        c_val = b_val * 1.20
        ntfs_val = b_val * 4.0
        bw = _make_workload("m.fast", "metadata", "ops_per_sec", True, [b_val])
        cw = _make_workload("m.fast", "metadata", "ops_per_sec", True, [c_val])
        bw["summary"]["fs_process"]["cpu_cycles_per_op_median"] = 50000.0
        cw["summary"]["fs_process"]["cpu_cycles_per_op_median"] = 40000.0
        bw["summary"]["fs_process"]["io_other_ops_per_op_median"] = 54.0
        cw["summary"]["fs_process"]["io_other_ops_per_op_median"] = 16.0
        bw["summary"]["client_process"] = {"cpu_us_per_op_median": 5.0, "cpu_cycles_per_op_median": 12000.0}
        cw["summary"]["client_process"] = {"cpu_us_per_op_median": 4.0, "cpu_cycles_per_op_median": 10000.0}
        b_same = _make_workload("m.same", "metadata", "ops_per_sec", True, [b_val])
        c_same = _make_workload("m.same", "metadata", "ops_per_sec", True, [b_val])
        nw = [
            _make_workload("m.fast", "metadata", "ops_per_sec", True, [ntfs_val], rss_peak_bytes=None),
            _make_workload("m.same", "metadata", "ops_per_sec", True, [ntfs_val], rss_peak_bytes=None),
        ]
        (rdir / "ntfs.json").write_text(json.dumps(_make_report("ntfs", nw, dokan_version=None)), encoding="utf-8")
        (rdir / "dokan2_mirror.json").write_text(
            json.dumps(_make_report("dokan2_mirror", [bw, b_same], mount_options=["/r", "C:\\v2", "/l", "M"])),
            encoding="utf-8",
        )
        (rdir / "dokan3_mirror.json").write_text(
            json.dumps(_make_report("dokan3_mirror", [cw, c_same], mount_options=["/r", "C:\\v3", "/l", "N"])),
            encoding="utf-8",
        )
      # manifest.json in rounds/ must be ignored.
      (rounds_dir / "manifest.json").write_text('{"schema_version":1,"rounds":6}\n', encoding="utf-8")

      self.assertTrue(compare_bench.has_comparable_suite(suite))
      md_out = suite / "report.md"
      json_out = suite / "comparison.json"
      rc = compare_bench.main([
          "--suite-dir", str(suite),
          "--markdown-out", str(md_out),
          "--json-out", str(json_out),
          "--fail-on-regression",
      ])
      self.assertEqual(rc, 0)
      comp = json.loads(json_out.read_text(encoding="utf-8"))
      pair = comp["pairs"][0]
      self.assertEqual(pair["mode"], "paired_rounds")
      self.assertEqual(pair["round_count"], 6)
      by_id = {w["id"]: w for w in pair["workloads"]}
      self.assertEqual(by_id["m.fast"]["verdict"], "IMPROVED")
      self.assertAlmostEqual(by_id["m.fast"]["raw_delta_pct"], 20.0, places=5)
      self.assertAlmostEqual(by_id["m.fast"]["p_value"], 2.0 / 64.0, places=9)
      self.assertAlmostEqual(by_id["m.fast"]["q_value"], 4.0 / 64.0, places=9)
      self.assertEqual(by_id["m.same"]["verdict"], "NEUTRAL")
      # Normalized /r and /l must not trigger false mount-option warnings.
      self.assertFalse(any("Mount options differ" in w for w in pair["warnings"]))
      md = md_out.read_text(encoding="utf-8")
      self.assertIn("54.00 -> 16.00", md)
      self.assertIn("50.0 -> 40.0", md)
      self.assertIn("q=0.0625", md)

      # With --gate-fdr, q=0.0625 >= 0.05 demotes m.fast to NOISE.
      fdr_json = suite / "fdr.json"
      rc_fdr = compare_bench.main([
          "--suite-dir", str(suite),
          "--json-out", str(fdr_json),
          "--markdown-out", str(suite / "fdr.md"),
          "--gate-fdr",
      ])
      self.assertEqual(rc_fdr, 0)
      fdr_pair = json.loads(fdr_json.read_text(encoding="utf-8"))["pairs"][0]
      self.assertEqual(fdr_pair["workloads"][0]["verdict"], "NOISE")

      # --runs-dir descends into json/ even alongside top-level comparison.json.
      runs_root = Path(tmp) / "runs"
      for r_idx in range(1, 7):
        dst = runs_root / f"run_{r_idx:02d}" / "json"
        dst.mkdir(parents=True)
        # Top-level comparison.json alongside json/ (as in CI artifacts) must
        # not prevent descending into json/.
        (runs_root / f"run_{r_idx:02d}" / "comparison.json").write_text("{}", encoding="utf-8")
        src_r = rounds_dir / f"round_{r_idx:02d}"
        for f in src_r.glob("*.json"):
          (dst / f.name).write_text(f.read_text(encoding="utf-8"), encoding="utf-8")
      runs_json = Path(tmp) / "runs_cmp.json"
      self.assertEqual(
          compare_bench.main([
              "--runs-dir", str(runs_root),
              "--json-out", str(runs_json),
              "--markdown-out", str(Path(tmp) / "runs_cmp.md"),
          ]),
          0,
      )
      self.assertEqual(
          json.loads(runs_json.read_text(encoding="utf-8"))["pairs"][0]["round_count"],
          6,
      )

  def test_zero_baseline_p99_alert_hygiene_and_param_mismatch_gate(self) -> None:
    b_zero = _make_workload("m.zero", "metadata", "ops_per_sec", True, [0.0] * 5)
    c_pos = _make_workload("m.zero", "metadata", "ops_per_sec", True, [100.0] * 5)
    self.assertEqual(compare_bench.compare_workload(b_zero, c_pos)["verdict"], "ERROR")

    # Median throughput flat, p99 jumps 2x -> p99_regressed flagged.
    b_lat = _make_workload("m.tail", "metadata", "ops_per_sec", True, [100.0, 101.0, 102.0, 103.0, 104.0])
    c_lat = _make_workload("m.tail", "metadata", "ops_per_sec", True, [100.0, 101.0, 102.0, 103.0, 104.0])
    for i, rep in enumerate(b_lat["repetitions"]):
      rep["latency_ns"]["p99"] = (100.0 + i) * 1000.0
    for i, rep in enumerate(c_lat["repetitions"]):
      rep["latency_ns"]["p99"] = (250.0 + i) * 1000.0
    row = compare_bench.compare_workload(b_lat, c_lat)
    self.assertEqual(row["verdict"], "NEUTRAL")
    self.assertTrue(row["p99_regressed"])
    self.assertGreater(row["p99_delta_pct"], 100.0)

    # Hygiene catches target_rep_ms, cluster size, mount options, tool.version,
    # setting_state_nonzero, and runtime_active; v2 memfs implies /b parity.
    r1 = _make_report("dokan2_memfs", [b_lat], dokan_version="2.3.1.1000", mount_options=["/l", "M"])
    r2_ok = _make_report("dokan3_memfs", [c_lat], dokan_version="3.0.0", mount_options=["/l", "M", "/b"])
    r1["target"]["fs_impl"] = "memfs"
    r2_ok["target"]["fs_impl"] = "memfs"
    self.assertFalse(
        any("Mount options differ" in w for w in compare_bench.compare_pair(r1, r2_ok)["warnings"])
    )
    r2 = _make_report("dokan3_memfs", [c_lat], dokan_version="3.0.0", mount_options=["/l", "M"])
    r2["target"]["fs_impl"] = "memfs"
    r2["tool"]["version"] = "1.1.0"
    r1["config"]["target_rep_ms"] = 200
    r2["config"]["target_rep_ms"] = 500
    r2["target"]["volume_allocation_unit_bytes"] = 8192
    r1["environment"]["driver_verifier"]["configured"] = True
    r1["environment"]["driver_verifier"]["setting_state_nonzero"] = True
    r2["environment"]["driver_verifier"]["runtime_active"] = True
    r2["environment"]["driver_verifier"]["runtime_driver_count"] = 2
    pair = compare_bench.compare_pair(r1, r2)
    joined = "\n".join(pair["warnings"])
    self.assertIn("Tool version mismatch", joined)
    self.assertIn("setting_state_nonzero=True", joined)
    self.assertIn("Target rep duration (ms) mismatch", joined)
    self.assertIn("Volume cluster size mismatch", joined)
    self.assertIn("Mount options differ", joined)
    self.assertIn("implicit /b", joined)
    self.assertIn("actively running", joined)

    # Additive dokan3_*_<extra> A/B flags do not warn and render as a note.
    r_extra = _make_report("dokan3_memfs_exp", [c_lat], dokan_version="3.0.0", mount_options=["/l", "M", "/b", "/c"])
    r_extra["target"]["fs_impl"] = "memfs"
    ab_pair = compare_bench.compare_pair(r2_ok, r_extra)
    self.assertFalse(any("Mount options differ" in w for w in ab_pair["warnings"]))
    ab_md = compare_bench.render_markdown_report({"pairs": [ab_pair], "warnings": []})
    self.assertIn("A/B mount option delta", ab_md)
    self.assertIn("`/c`", ab_md)

    # param_mismatch_count exits 2 under --fail-on-regression.
    b_mm = _make_workload("m.mm", "metadata", "ops_per_sec", True, [100, 101, 102, 103, 104], params={"x": 1})
    c_mm = _make_workload("m.mm", "metadata", "ops_per_sec", True, [100, 101, 102, 103, 104], params={"x": 2})
    res = {"pairs": [compare_bench.compare_pair(_make_report("a", [b_mm]), _make_report("b", [c_mm]))]}
    self.assertEqual(compare_bench.evaluate_exit_code(res, True), 2)

  def test_legacy_rep_io_per_op_fallback_and_incomplete_round_warning(self) -> None:
    b = _make_workload("m.io", "metadata", "ops_per_sec", True, [100.0] * 5, io_other_ops=5400)
    c = _make_workload("m.io", "metadata", "ops_per_sec", True, [100.0] * 5, io_other_ops=1600)
    for rep in b["repetitions"]:
      rep["ops"] = 100
      rep["fs_process"] = {"io_other_ops_delta": 5400}
    for rep in c["repetitions"]:
      rep["ops"] = 100
      rep["fs_process"] = {"io_other_ops_delta": 1600}
    row = compare_bench.compare_workload(b, c)
    self.assertAlmostEqual(row["baseline_telemetry"]["io_other_ops_per_op"], 54.0)
    self.assertAlmostEqual(row["candidate_telemetry"]["io_other_ops_per_op"], 16.0)

    with tempfile.TemporaryDirectory() as tmp:
      r1 = Path(tmp) / "round_01"
      r2 = Path(tmp) / "round_02"
      r1.mkdir()
      r2.mkdir()
      (r1 / "dokan2_memfs.json").write_text(json.dumps(_make_report("dokan2_memfs", [b])), encoding="utf-8")
      (r1 / "dokan3_memfs.json").write_text(json.dumps(_make_report("dokan3_memfs", [c])), encoding="utf-8")
      (r2 / "dokan2_memfs.json").write_text(json.dumps(_make_report("dokan2_memfs", [b])), encoding="utf-8")
      disc, _, _ = compare_bench.discover_paired_suite([r1, r2])
      self.assertEqual(len(disc), 1)
      self.assertEqual(len(disc[0][1]), 1)
      self.assertTrue(any("round_02" in w for w in disc[0][3]))

  def test_paired_rounds_missing_first_ref_and_collapse_preserves_ops_units(self) -> None:
    b = _make_workload("io.r", "data_io", "mb_per_sec", True, [200.0])
    c = _make_workload("io.r", "data_io", "mb_per_sec", True, [240.0])
    r = _make_workload("io.r", "data_io", "mb_per_sec", True, [500.0])
    b["summary"]["ops_per_sec"] = {"median": 51200.0, "iqr": 100.0}
    b2 = _make_workload("io.r", "data_io", "mb_per_sec", True, [220.0])
    b2["summary"]["ops_per_sec"] = {"median": 56320.0, "iqr": 120.0}
    rb1 = _make_report("dokan2_memfs", [b])
    rb2 = _make_report("dokan2_memfs", [b2])
    rc = _make_report("dokan3_memfs", [c])
    rr = _make_report("ntfs", [r], dokan_version=None)
    pair = compare_bench.compare_paired_rounds(
        [("round_01", rb1, rc, None), ("round_02", rb2, rc, rr)]
    )
    self.assertEqual(pair["reference_label"], "ntfs")
    self.assertEqual(pair["reference_target"]["label"], "ntfs")
    collapsed = compare_bench._collapse_target_reports([rb1, rb2])
    bw = collapsed["benchmarks"][0]
    self.assertAlmostEqual(bw["summary"]["mb_per_sec"]["median"], 210.0)
    self.assertAlmostEqual(bw["summary"]["ops_per_sec"]["median"], 53760.0)

  def test_nested_runs_hygiene_empty_round_stems_and_log_symmetry(self) -> None:
    # Nested rounds inside --runs-dir retain round_02 hygiene and drop unpaired sub-rounds.
    with tempfile.TemporaryDirectory() as tmp:
      runs_root = Path(tmp) / "runs"
      for run_idx in (1, 2):
        r1 = runs_root / f"run_{run_idx:02d}" / "rounds" / "round_01"
        r2 = runs_root / f"run_{run_idx:02d}" / "rounds" / "round_02"
        r1.mkdir(parents=True)
        r2.mkdir(parents=True)
        b1 = _make_report("dokan2_memfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [100.0])])
        c1 = _make_report("dokan3_memfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [120.0])])
        b2 = _make_report("dokan2_memfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [100.0])])
        c2 = _make_report("dokan3_memfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [120.0])])
        if run_idx == 2:
          c2["environment"]["driver_verifier"]["runtime_active"] = True
          c2["environment"]["driver_verifier"]["runtime_driver_count"] = 1
        (r1 / "dokan2_memfs.json").write_text(json.dumps(b1), encoding="utf-8")
        (r1 / "dokan3_memfs.json").write_text(json.dumps(c1), encoding="utf-8")
        (r2 / "dokan2_memfs.json").write_text(json.dumps(b2), encoding="utf-8")
        (r2 / "dokan3_memfs.json").write_text(json.dumps(c2), encoding="utf-8")
      # Incomplete nested sub-round must be skipped instead of skewing baseline.
      r3 = runs_root / "run_01" / "rounds" / "round_03"
      r3.mkdir(parents=True)
      b3 = _make_report("dokan2_memfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [9999.0])])
      (r3 / "dokan2_memfs.json").write_text(json.dumps(b3), encoding="utf-8")

      out_json = Path(tmp) / "out.json"
      rc = compare_bench.main([
          "--runs-dir", str(runs_root),
          "--json-out", str(out_json),
          "--markdown-out", str(Path(tmp) / "out.md"),
      ])
      self.assertEqual(rc, 0)
      comp = json.loads(out_json.read_text(encoding="utf-8"))
      self.assertTrue(any("actively running" in w for w in comp["warnings"]))
      pair = comp["pairs"][0]
      self.assertTrue(any("run_01/round_03" in w for w in pair["warnings"]))
      self.assertAlmostEqual(pair["workloads"][0]["baseline_median"], 100.0)

      # Empty trailing round dir is skipped under --suite-dir, rejected under --round-dirs.
      suite = Path(tmp) / "suite"
      sr1 = suite / "rounds" / "round_01"
      sr2 = suite / "rounds" / "round_02"
      sr1.mkdir(parents=True)
      sr2.mkdir(parents=True)
      (sr1 / "dokan2_memfs.json").write_text(json.dumps(b1), encoding="utf-8")
      (sr1 / "dokan3_memfs.json").write_text(json.dumps(c1), encoding="utf-8")
      self.assertTrue(compare_bench.has_comparable_suite(suite))
      s_json = Path(tmp) / "s.json"
      self.assertEqual(
          compare_bench.main(["--suite-dir", str(suite), "--json-out", str(s_json), "--markdown-out", str(Path(tmp) / "s.md")]),
          0,
      )
      self.assertTrue(any("round_02" in w for w in json.loads(s_json.read_text(encoding="utf-8"))["pairs"][0]["warnings"]))
      self.assertEqual(
          compare_bench.main(["--round-dirs", str(sr1), str(sr2), "--markdown-out", str(Path(tmp) / "e.md")]),
          2,
      )

      # Custom stems matching canonical labels must neither duplicate nor self-pair.
      custom = Path(tmp) / "custom"
      custom.mkdir()
      (custom / "v2.json").write_text(json.dumps(b1), encoding="utf-8")
      (custom / "v3.json").write_text(json.dumps(c1), encoding="utf-8")
      (custom / "ntfs.json").write_text(json.dumps(_make_report("ntfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [500.0])])), encoding="utf-8")
      pairs, _ = compare_bench.discover_suite_pairs(custom)
      self.assertEqual(len(pairs), 1)

      self_dir = Path(tmp) / "selfpair"
      self_dir.mkdir()
      (self_dir / "dokan3_memfs_alt.json").write_text(json.dumps(c1), encoding="utf-8")
      (self_dir / "ntfs.json").write_text(json.dumps(_make_report("ntfs", [_make_workload("m.x", "metadata", "ops_per_sec", True, [500.0])])), encoding="utf-8")
      spairs, _ = compare_bench.discover_suite_pairs(self_dir)
      self.assertEqual(len(spairs), 1)
      self.assertFalse(spairs[0][4])

    # Collapsed absent latency stays None; partial fs_process is preserved.
    w_min = _make_workload("m.min", "metadata", "ops_per_sec", True, [100.0], rss_peak_bytes=None)
    w_min["summary"]["latency_ns"] = {}
    w_min["summary"]["fs_process"] = {"cpu_us_per_op_median": 12.5}
    for rep in w_min["repetitions"]:
      rep["latency_ns"] = {}
      rep["fs_process"] = {"cpu_us_per_op_median": 12.5}
    col = compare_bench._collapse_target_reports([_make_report("a", [w_min]), _make_report("a", [w_min])])
    cs = col["benchmarks"][0]["summary"]
    self.assertIsNone(cs["latency_ns"]["p50_median"])
    self.assertIsNone(cs["latency_ns"]["p99_median"])
    self.assertAlmostEqual(cs["fs_process"]["cpu_us_per_op_median"], 12.5)

    # Swap-symmetric geometric median ratio on even round counts.
    ratios = [0.5, 0.5, 0.5, 2.0, 2.0, 2.0]
    rounds_fwd = [
        (f"r{i}", _make_workload("m.s", "metadata", "ops_per_sec", True, [100.0]),
         _make_workload("m.s", "metadata", "ops_per_sec", True, [100.0 * r]), None)
        for i, r in enumerate(ratios)
    ]
    self.assertAlmostEqual(compare_bench.compare_paired_workload("m.s", rounds_fwd)["raw_delta_pct"], 0.0, places=9)

    # Paired classification (and --gate-fdr) is swap-symmetric in log space.
    logs_slow = [-0.34, -0.28, -0.22, -0.18, -0.12, -0.06]
    slow = [
        (f"r{i}", _make_workload("m.sym", "metadata", "ops_per_sec", True, [100.0]),
         _make_workload("m.sym", "metadata", "ops_per_sec", True, [100.0 * math.exp(x)]), None)
        for i, x in enumerate(logs_slow)
    ]
    fast = [(rn, c, b, r) for rn, b, c, r in slow]
    row_slow = compare_bench.compare_paired_workload("m.sym", slow)
    row_fast = compare_bench.compare_paired_workload("m.sym", fast)
    self.assertEqual(row_slow["verdict"], "REGRESSED")
    self.assertEqual(row_fast["verdict"], "IMPROVED")
    compare_bench._apply_fdr_to_rows([row_slow], gate_fdr=True, threshold_pct=5.0, alpha=0.05, iqr_mult=1.5)
    compare_bench._apply_fdr_to_rows([row_fast], gate_fdr=True, threshold_pct=5.0, alpha=0.05, iqr_mult=1.5)
    self.assertEqual(row_slow["verdict"], "REGRESSED")
    self.assertEqual(row_fast["verdict"], "IMPROVED")

    logs_neutral = [-0.048, -0.048, -0.048, -0.048, -0.048, -0.048]
    neu_a = [
        (f"r{i}", _make_workload("m.n", "metadata", "ops_per_sec", True, [100.0]),
         _make_workload("m.n", "metadata", "ops_per_sec", True, [100.0 * math.exp(x)]), None)
        for i, x in enumerate(logs_neutral)
    ]
    neu_b = [(rn, c, b, r) for rn, b, c, r in neu_a]
    self.assertEqual(compare_bench.compare_paired_workload("m.n", neu_a)["verdict"], "NEUTRAL")
    self.assertEqual(compare_bench.compare_paired_workload("m.n", neu_b)["verdict"], "NEUTRAL")

    logs_noise = [-0.36, -0.34, -0.32, -0.08, -0.06, -0.04]
    noi_a = [
        (f"r{i}", _make_workload("m.no", "metadata", "ops_per_sec", True, [100.0]),
         _make_workload("m.no", "metadata", "ops_per_sec", True, [100.0 * math.exp(x)]), None)
        for i, x in enumerate(logs_noise)
    ]
    noi_b = [(rn, c, b, r) for rn, b, c, r in noi_a]
    self.assertEqual(compare_bench.compare_paired_workload("m.no", noi_a)["verdict"], "NOISE")
    self.assertEqual(compare_bench.compare_paired_workload("m.no", noi_b)["verdict"], "NOISE")

    # dokan2_ label with 'unknown' DLL version still gets implicit /b parity.
    r_unk = _make_report("dokan2_memfs", [w_min], dokan_version="unknown", mount_options=["/l", "M"])
    r_v3 = _make_report("dokan3_memfs", [w_min], dokan_version="3.0.0", mount_options=["/l", "M", "/b"])
    r_unk["target"]["fs_impl"] = "memfs"
    r_v3["target"]["fs_impl"] = "memfs"
    self.assertFalse(any("Mount options differ" in w for w in compare_bench.compare_pair(r_unk, r_v3)["warnings"]))


if __name__ == "__main__":
  unittest.main()
