// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "prng.h"
#include "stats.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace dokan_bench {
namespace {

TEST(StatsTest, EmptyAndSingletonInputs) {
  const ScalarStats empty = ComputeScalarStats({});
  EXPECT_DOUBLE_EQ(empty.median, 0.0);
  EXPECT_DOUBLE_EQ(empty.iqr, 0.0);
  EXPECT_DOUBLE_EQ(empty.cv_pct, 0.0);

  const std::vector<double> one = {42.5};
  const ScalarStats single = ComputeScalarStats(one);
  EXPECT_DOUBLE_EQ(single.min, 42.5);
  EXPECT_DOUBLE_EQ(single.max, 42.5);
  EXPECT_DOUBLE_EQ(single.median, 42.5);
  EXPECT_DOUBLE_EQ(single.q25, 42.5);
  EXPECT_DOUBLE_EQ(single.q75, 42.5);
  EXPECT_DOUBLE_EQ(single.iqr, 0.0);
  EXPECT_DOUBLE_EQ(single.mean, 42.5);
  EXPECT_DOUBLE_EQ(single.stddev, 0.0);
  EXPECT_DOUBLE_EQ(single.cv_pct, 0.0);
}

TEST(StatsTest, R7PercentilesMatchNumpyExactValues) {
  // For [10, 20, 30, 40, 50] (N=5), rank = (p/100) * 4:
  // p25 -> rank 1.0 -> 20; p50 -> rank 2.0 -> 30; p75 -> rank 3.0 -> 40;
  // p95 -> rank 3.8 -> 48; p99 -> rank 3.96 -> 49.6.
  const std::vector<double> vals = {50.0, 10.0, 40.0, 20.0, 30.0};
  const ScalarStats s = ComputeScalarStats(vals);
  EXPECT_DOUBLE_EQ(s.min, 10.0);
  EXPECT_DOUBLE_EQ(s.q25, 20.0);
  EXPECT_DOUBLE_EQ(s.median, 30.0);
  EXPECT_DOUBLE_EQ(s.q75, 40.0);
  EXPECT_DOUBLE_EQ(s.iqr, 20.0);
  EXPECT_DOUBLE_EQ(s.max, 50.0);
  EXPECT_DOUBLE_EQ(s.mean, 30.0);
  EXPECT_NEAR(s.stddev, std::sqrt(250.0), 1e-9);
  EXPECT_NEAR(s.cv_pct, (std::sqrt(250.0) / 30.0) * 100.0, 1e-9);

  const std::vector<double> sorted = {10.0, 20.0, 30.0, 40.0, 50.0};
  EXPECT_NEAR(SortedPercentileR7(sorted, 95.0), 48.0, 1e-9);
  EXPECT_NEAR(SortedPercentileR7(sorted, 99.0), 49.6, 1e-9);
  EXPECT_DOUBLE_EQ(SortedPercentileR7(sorted, -5.0), 10.0);
  EXPECT_DOUBLE_EQ(SortedPercentileR7(sorted, 150.0), 50.0);
}

TEST(StatsTest, EvenCountLinearInterpolation) {
  // For [10, 20, 30, 40] (N=4), rank = (p/100) * 3:
  // p25 -> 0.75 -> 17.5; p50 -> 1.5 -> 25.0; p75 -> 2.25 -> 32.5.
  const std::vector<double> vals = {40.0, 10.0, 30.0, 20.0};
  const ScalarStats s = ComputeScalarStats(vals);
  EXPECT_NEAR(s.q25, 17.5, 1e-9);
  EXPECT_NEAR(s.median, 25.0, 1e-9);
  EXPECT_NEAR(s.q75, 32.5, 1e-9);
  EXPECT_NEAR(s.iqr, 15.0, 1e-9);
}

TEST(StatsTest, LatencyAndAggregatePercentiles) {
  std::vector<uint64_t> rep0 = {100, 200, 300, 400, 500};
  std::vector<uint64_t> rep1 = {120, 220, 320, 420, 520};
  std::vector<uint64_t> rep2 = {140, 240, 340, 440, 540};
  std::vector<uint64_t> pooled;
  pooled.insert(pooled.end(), rep0.begin(), rep0.end());
  pooled.insert(pooled.end(), rep1.begin(), rep1.end());
  pooled.insert(pooled.end(), rep2.begin(), rep2.end());

  const std::vector<LatencyStats> reps = {
      ComputeLatencyStats(rep0),
      ComputeLatencyStats(rep1),
      ComputeLatencyStats(rep2),
  };
  EXPECT_DOUBLE_EQ(reps[0].min, 100.0);
  EXPECT_DOUBLE_EQ(reps[0].p50, 300.0);
  EXPECT_NEAR(reps[0].p95, 480.0, 1e-9);
  EXPECT_NEAR(reps[0].p99, 496.0, 1e-9);
  EXPECT_DOUBLE_EQ(reps[0].max, 500.0);
  EXPECT_DOUBLE_EQ(reps[0].mean, 300.0);

  const AggregateLatencyStats agg =
      ComputeAggregateLatencyStats(reps, std::move(pooled));
  EXPECT_DOUBLE_EQ(agg.p50_median, 320.0);
  EXPECT_DOUBLE_EQ(agg.p50_iqr, 20.0);
  EXPECT_DOUBLE_EQ(agg.pooled_min, 100.0);
  EXPECT_DOUBLE_EQ(agg.pooled_p50, 320.0);
  EXPECT_DOUBLE_EQ(agg.pooled_max, 540.0);
}

TEST(PrngTest, SplitMix64DeterministicAndBounded) {
  SplitMix64 a(0x444F4B414E330001ULL);
  SplitMix64 b(0x444F4B414E330001ULL);
  for (int i = 0; i < 64; ++i) {
    EXPECT_EQ(a.Next(), b.Next());
  }

  SplitMix64 c(12345ULL);
  for (int i = 0; i < 1000; ++i) {
    const uint64_t idx = c.NextBounded(17U);
    EXPECT_LT(idx, 17U);
  }
  EXPECT_EQ(c.NextBounded(0U), 0U);
  EXPECT_EQ(c.NextBounded(1U), 0U);

  uint8_t buf1[37] = {};
  uint8_t buf2[37] = {};
  SplitMix64 f1(999ULL);
  SplitMix64 f2(999ULL);
  f1.FillBytes(buf1, sizeof(buf1));
  f2.FillBytes(buf2, sizeof(buf2));
  EXPECT_EQ(std::vector<uint8_t>(buf1, buf1 + sizeof(buf1)),
            std::vector<uint8_t>(buf2, buf2 + sizeof(buf2)));
}

}  // namespace
}  // namespace dokan_bench
