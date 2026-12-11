// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "fstest/core/win_headers.h"
#include "process_metrics.h"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

namespace dokan_bench {
namespace {

TEST(ProcessMetricsTest, SamplesCurrentProcessSuccessfully) {
  const uint32_t self_pid = static_cast<uint32_t>(::GetCurrentProcessId());
  const std::string name = QueryProcessLeafName(self_pid);
  EXPECT_FALSE(name.empty());

  const auto ctx_snap = QueryProcessContextSwitches(self_pid);
  ASSERT_TRUE(ctx_snap.has_value());
  EXPECT_GE(ctx_snap->thread_count, 1U);
  EXPECT_GT(ctx_snap->total_switches, 0U);

  TargetProcessSampler sampler;
  std::string err;
  ASSERT_TRUE(sampler.Attach(self_pid, &err)) << err;
  EXPECT_TRUE(sampler.IsAttached());
  EXPECT_EQ(sampler.Pid(), self_pid);

  sampler.StartRepetition();
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  const ProcessMetricsSample sample =
      sampler.StopRepetition(/*ops_completed=*/100U);

  EXPECT_GT(sample.rss_start_bytes, 0U);
  EXPECT_GE(sample.rss_peak_bytes, sample.rss_start_bytes);
  EXPECT_GT(sample.rss_steady_bytes, 0U);
  EXPECT_GT(sample.private_peak_bytes, 0U);
  EXPECT_GE(sample.cpu_total_ms, 0.0);
}

TEST(ProcessMetricsTest, RejectsInvalidPidGracefully) {
  const uint32_t self_pid = static_cast<uint32_t>(::GetCurrentProcessId());
  TargetProcessSampler sampler;
  ASSERT_TRUE(sampler.Attach(self_pid));
  // Double StartRepetition must cleanly stop the prior sampler thread.
  sampler.StartRepetition();
  sampler.StartRepetition();
  (void)sampler.StopRepetition(/*ops_completed=*/1U);

  // Failed re-Attach must clear stale PID and process name.
  std::string err;
  EXPECT_FALSE(sampler.Attach(/*pid=*/0U, &err));
  EXPECT_FALSE(sampler.IsAttached());
  EXPECT_EQ(sampler.Pid(), 0U);
  EXPECT_TRUE(sampler.ProcessName().empty());
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(QueryProcessContextSwitches(0xFFFFFFFCU).has_value());
}

}  // namespace
}  // namespace dokan_bench
