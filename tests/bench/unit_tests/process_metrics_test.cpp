// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "env_info.h"
#include "fstest/core/win_headers.h"
#include "process_metrics.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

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
  ASSERT_TRUE(sample.cpu_cycles_delta.has_value());
  EXPECT_GT(*sample.cpu_cycles_delta, 0U);
  ASSERT_TRUE(sample.cpu_cycles_per_op.has_value());
  EXPECT_GT(*sample.cpu_cycles_per_op, 0.0);

  ClientCpuSampler client;
  client.StartRepetition();
  volatile uint64_t sink = 0;
  for (uint64_t i = 0; i < 100000U; ++i) {
    sink = sink + i;
  }
  (void)sink;
  const ClientCpuSample csample = client.StopRepetition(/*ops_completed=*/50U);
  ASSERT_TRUE(csample.cpu_cycles_delta.has_value());
  EXPECT_GT(*csample.cpu_cycles_delta, 0U);
  ASSERT_TRUE(csample.cpu_cycles_per_op.has_value());
  EXPECT_GT(*csample.cpu_cycles_per_op, 0.0);
}

TEST(ProcessMetricsTest, ContextSwitchDeltaRejectsThreadChurn) {
  ContextSwitchSnapshot start{};
  start.total_switches = 100;
  start.thread_count = 2;
  start.threads = {{10, 1000}, {20, 2000}};

  ContextSwitchSnapshot grown = start;
  grown.total_switches = 145;
  grown.thread_count = 3;
  grown.threads.push_back({30, 3000});
  const auto ok_delta = ComputeContextSwitchDelta(start, grown);
  ASSERT_TRUE(ok_delta.has_value());
  EXPECT_EQ(*ok_delta, 45U);

  // Equal thread count where thread 20 exited and thread 30 replaced it.
  ContextSwitchSnapshot churned{};
  churned.total_switches = 130;
  churned.thread_count = 2;
  churned.threads = {{10, 1000}, {30, 3000}};
  EXPECT_FALSE(ComputeContextSwitchDelta(start, churned).has_value());

  // Recycled TID with newer create_time.
  ContextSwitchSnapshot recycled{};
  recycled.total_switches = 130;
  recycled.thread_count = 2;
  recycled.threads = {{10, 1000}, {20, 4000}};
  EXPECT_FALSE(ComputeContextSwitchDelta(start, recycled).has_value());

  // Unsorted snapshots fail closed instead of violating std::includes.
  ContextSwitchSnapshot unsorted = grown;
  unsorted.threads = {{30, 3000}, {10, 1000}, {20, 2000}};
  EXPECT_FALSE(ComputeContextSwitchDelta(start, unsorted).has_value());
}

TEST(ProcessMetricsTest, AggregatesIoAndCycleMedians) {
  ProcessMetricsSample s1{};
  s1.cpu_cycles_delta = 1000;
  s1.cpu_cycles_per_op = 10.0;
  s1.io_read_ops_delta = 20;
  s1.io_write_ops_delta = 40;
  s1.io_other_ops_delta = 60;
  s1.io_read_ops_per_op = 0.2;
  s1.io_write_ops_per_op = 0.4;
  s1.io_other_ops_per_op = 0.6;
  s1.io_read_bytes_delta = 8192;
  s1.io_write_bytes_delta = 16384;
  s1.io_other_bytes_delta = 256;
  s1.io_read_bytes_per_op = 81.92;
  s1.io_write_bytes_per_op = 163.84;
  s1.io_other_bytes_per_op = 2.56;
  ProcessMetricsSample s2 = s1;
  s2.cpu_cycles_delta = 3000;
  s2.cpu_cycles_per_op = 30.0;
  s2.io_read_ops_delta = 40;
  s2.io_read_bytes_per_op = 163.84;
  const std::array<ProcessMetricsSample, 2> arr = {s1, s2};
  const AggregateProcessMetrics agg = AggregateProcessSamples(arr);
  ASSERT_TRUE(agg.cpu_cycles_delta_median.has_value());
  EXPECT_EQ(*agg.cpu_cycles_delta_median, 2000U);
  ASSERT_TRUE(agg.cpu_cycles_per_op_median.has_value());
  EXPECT_DOUBLE_EQ(*agg.cpu_cycles_per_op_median, 20.0);
  EXPECT_EQ(agg.io_read_ops_delta_median, 30U);
  EXPECT_EQ(agg.io_write_ops_delta_median, 40U);
  EXPECT_EQ(agg.io_other_ops_delta_median, 60U);
  EXPECT_DOUBLE_EQ(agg.io_other_ops_per_op_median, 0.6);
  EXPECT_DOUBLE_EQ(agg.io_read_bytes_per_op_median, 122.88);
}

TEST(ProcessMetricsTest, ParsesRuntimeVerifierBufferSafely) {
  EXPECT_EQ(ParseRuntimeVerifierBuffer(nullptr, 0U).driver_count, 0U);
  std::vector<uint8_t> buf(32U, 0U);
  const uint32_t next0 = 16U;
  const uint32_t level0 = 0x00000001U;
  const uint32_t next1 = 0U;
  const uint32_t level1 = 0x00000010U;
  std::memcpy(buf.data(), &next0, 4U);
  std::memcpy(buf.data() + 4U, &level0, 4U);
  std::memcpy(buf.data() + 16U, &next1, 4U);
  std::memcpy(buf.data() + 20U, &level1, 4U);
  const RuntimeVerifierSummary sum =
      ParseRuntimeVerifierBuffer(buf.data(), buf.size());
  EXPECT_EQ(sum.driver_count, 2U);
  EXPECT_EQ(sum.level, 0x00000011U);

  // Self-referential offset (< 8) terminates after counting the single header.
  const uint32_t bad_next = 4U;
  std::memcpy(buf.data(), &bad_next, 4U);
  EXPECT_EQ(ParseRuntimeVerifierBuffer(buf.data(), buf.size()).driver_count,
            1U);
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
