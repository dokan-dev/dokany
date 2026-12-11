// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace dokan_bench {

// Summary statistics for a series of scalar measurements (for example,
// repetition throughput or latency quantiles).
struct ScalarStats {
  double median = 0.0;
  double iqr = 0.0;
  double q25 = 0.0;
  double q75 = 0.0;
  double min = 0.0;
  double max = 0.0;
  double mean = 0.0;
  double stddev = 0.0;
  double cv_pct = 0.0;
};

// Per-repetition latency distribution in nanoseconds.
struct LatencyStats {
  double min = 0.0;
  double p50 = 0.0;
  double p95 = 0.0;
  double p99 = 0.0;
  double max = 0.0;
  double mean = 0.0;
};

// Cross-repetition latency summary in nanoseconds.
struct AggregateLatencyStats {
  double p50_median = 0.0;
  double p95_median = 0.0;
  double p99_median = 0.0;
  double p50_iqr = 0.0;
  double p95_iqr = 0.0;
  double p99_iqr = 0.0;
  double pooled_min = 0.0;
  double pooled_p50 = 0.0;
  double pooled_p95 = 0.0;
  double pooled_p99 = 0.0;
  double pooled_max = 0.0;
};

// Computes percentile p in [0.0, 100.0] on a pre-sorted non-empty vector using
// NIST R-7 linear interpolation (identical to NumPy/R default percentile).
// Returns 0.0 on empty input.
double SortedPercentileR7(std::span<const double> sorted_values,
                          double p) noexcept;
double SortedPercentileR7U64(std::span<const uint64_t> sorted_values,
                             double p) noexcept;

// Computes full descriptive statistics over an arbitrary (unsorted) series.
// Returns zeroed stats if values is empty.
ScalarStats ComputeScalarStats(std::span<const double> values);

// Computes per-repetition latency percentiles from raw nanosecond samples.
// Takes samples by value so callers may move a pre-allocated buffer cleanly.
LatencyStats ComputeLatencyStats(std::vector<uint64_t> samples_ns);

// Aggregates per-repetition latency summaries and pooled raw samples.
AggregateLatencyStats ComputeAggregateLatencyStats(
    std::span<const LatencyStats> rep_latencies,
    std::vector<uint64_t> pooled_samples_ns);

}  // namespace dokan_bench
