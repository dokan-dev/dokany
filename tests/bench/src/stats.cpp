// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "stats.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace dokan_bench {
namespace {

template <typename T>
double SortedPercentileR7Impl(std::span<const T> sorted_values,
                              double p) noexcept {
  if (sorted_values.empty()) {
    return 0.0;
  }
  if (sorted_values.size() == 1U) {
    return static_cast<double>(sorted_values.front());
  }
  const double clamped_p = std::clamp(p, 0.0, 100.0);
  const double rank =
      (clamped_p / 100.0) * static_cast<double>(sorted_values.size() - 1U);
  const size_t lo = static_cast<size_t>(std::floor(rank));
  const size_t hi = static_cast<size_t>(std::ceil(rank));
  const double lo_val = static_cast<double>(sorted_values[lo]);
  if (lo == hi) {
    return lo_val;
  }
  const double hi_val = static_cast<double>(sorted_values[hi]);
  const double frac = rank - static_cast<double>(lo);
  return lo_val + frac * (hi_val - lo_val);
}

}  // namespace

double SortedPercentileR7(std::span<const double> sorted_values,
                          double p) noexcept {
  return SortedPercentileR7Impl(sorted_values, p);
}

double SortedPercentileR7U64(std::span<const uint64_t> sorted_values,
                             double p) noexcept {
  return SortedPercentileR7Impl(sorted_values, p);
}

ScalarStats ComputeScalarStats(std::span<const double> values) {
  ScalarStats stats{};
  if (values.empty()) {
    return stats;
  }

  std::vector<double> sorted(values.begin(), values.end());
  std::sort(sorted.begin(), sorted.end());

  stats.min = sorted.front();
  stats.max = sorted.back();
  stats.q25 = SortedPercentileR7(sorted, 25.0);
  stats.median = SortedPercentileR7(sorted, 50.0);
  stats.q75 = SortedPercentileR7(sorted, 75.0);
  stats.iqr = stats.q75 - stats.q25;

  const double sum = std::accumulate(sorted.begin(), sorted.end(), 0.0);
  stats.mean = sum / static_cast<double>(sorted.size());

  if (sorted.size() > 1U) {
    double sq_diff_sum = 0.0;
    for (double v : sorted) {
      const double diff = v - stats.mean;
      sq_diff_sum += diff * diff;
    }
    stats.stddev =
        std::sqrt(sq_diff_sum / static_cast<double>(sorted.size() - 1U));
  }
  if (std::abs(stats.mean) > 1e-12) {
    stats.cv_pct = (stats.stddev / std::abs(stats.mean)) * 100.0;
  }
  return stats;
}

LatencyStats ComputeLatencyStats(std::vector<uint64_t> samples_ns) {
  LatencyStats stats{};
  if (samples_ns.empty()) {
    return stats;
  }

  std::sort(samples_ns.begin(), samples_ns.end());
  stats.min = static_cast<double>(samples_ns.front());
  stats.p50 = SortedPercentileR7U64(samples_ns, 50.0);
  stats.p95 = SortedPercentileR7U64(samples_ns, 95.0);
  stats.p99 = SortedPercentileR7U64(samples_ns, 99.0);
  stats.max = static_cast<double>(samples_ns.back());

  double sum = 0.0;
  for (uint64_t sample : samples_ns) {
    sum += static_cast<double>(sample);
  }
  stats.mean = sum / static_cast<double>(samples_ns.size());
  return stats;
}

AggregateLatencyStats ComputeAggregateLatencyStats(
    std::span<const LatencyStats> rep_latencies,
    std::vector<uint64_t> pooled_samples_ns) {
  AggregateLatencyStats out{};
  if (!rep_latencies.empty()) {
    std::vector<double> p50s;
    std::vector<double> p95s;
    std::vector<double> p99s;
    p50s.reserve(rep_latencies.size());
    p95s.reserve(rep_latencies.size());
    p99s.reserve(rep_latencies.size());
    for (const LatencyStats &rep : rep_latencies) {
      p50s.push_back(rep.p50);
      p95s.push_back(rep.p95);
      p99s.push_back(rep.p99);
    }
    const ScalarStats s50 = ComputeScalarStats(p50s);
    const ScalarStats s95 = ComputeScalarStats(p95s);
    const ScalarStats s99 = ComputeScalarStats(p99s);
    out.p50_median = s50.median;
    out.p95_median = s95.median;
    out.p99_median = s99.median;
    out.p50_iqr = s50.iqr;
    out.p95_iqr = s95.iqr;
    out.p99_iqr = s99.iqr;
  }

  if (!pooled_samples_ns.empty()) {
    std::sort(pooled_samples_ns.begin(), pooled_samples_ns.end());
    out.pooled_min = static_cast<double>(pooled_samples_ns.front());
    out.pooled_p50 = SortedPercentileR7U64(pooled_samples_ns, 50.0);
    out.pooled_p95 = SortedPercentileR7U64(pooled_samples_ns, 95.0);
    out.pooled_p99 = SortedPercentileR7U64(pooled_samples_ns, 99.0);
    out.pooled_max = static_cast<double>(pooled_samples_ns.back());
  }
  return out;
}

}  // namespace dokan_bench
