// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include "fstest/core/handle.h"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace dokan_bench {

// Queries ntdll!NtQuerySystemInformation into buffer, growing up to 64 MiB on
// STATUS_INFO_LENGTH_MISMATCH. Returns the final NTSTATUS (or
// STATUS_PROCEDURE_NOT_FOUND if unavailable).
int32_t QueryNtSystemInformation(uint32_t info_class,
                                 std::vector<uint8_t> *buffer,
                                 uint32_t *returned_len,
                                 size_t initial_bytes = 256U * 1024U);

// Client process (dokan_bench.exe) CPU delta measured over a single repetition.
struct ClientCpuSample {
  double cpu_user_ms = 0.0;
  double cpu_kernel_ms = 0.0;
  double cpu_total_ms = 0.0;
  double cpu_us_per_op = 0.0;
  std::optional<uint64_t> cpu_cycles_delta;
  std::optional<double> cpu_cycles_per_op;
};

// Aggregated client process CPU metrics across measured repetitions.
struct AggregateClientCpuMetrics {
  double cpu_total_ms_median = 0.0;
  double cpu_user_ms_median = 0.0;
  double cpu_kernel_ms_median = 0.0;
  double cpu_us_per_op_median = 0.0;
  std::optional<uint64_t> cpu_cycles_delta_median;
  std::optional<double> cpu_cycles_per_op_median;
};

// Target FS process resource delta measured over a single benchmark repetition.
struct ProcessMetricsSample {
  double cpu_user_ms = 0.0;
  double cpu_kernel_ms = 0.0;
  double cpu_total_ms = 0.0;
  double cpu_us_per_op = 0.0;
  std::optional<uint64_t> cpu_cycles_delta;
  std::optional<double> cpu_cycles_per_op;
  uint64_t rss_start_bytes = 0;
  uint64_t rss_steady_bytes = 0;
  uint64_t rss_peak_bytes = 0;
  uint64_t private_peak_bytes = 0;
  int64_t rss_delta_bytes = 0;
  uint64_t page_faults_delta = 0;
  std::optional<uint64_t> context_switches_delta;
  uint64_t io_read_ops_delta = 0;
  uint64_t io_write_ops_delta = 0;
  uint64_t io_other_ops_delta = 0;
  double io_read_ops_per_op = 0.0;
  double io_write_ops_per_op = 0.0;
  double io_other_ops_per_op = 0.0;
  uint64_t io_read_bytes_delta = 0;
  uint64_t io_write_bytes_delta = 0;
  uint64_t io_other_bytes_delta = 0;
  double io_read_bytes_per_op = 0.0;
  double io_write_bytes_per_op = 0.0;
  double io_other_bytes_per_op = 0.0;
};

// Aggregated target FS process metrics across measured repetitions.
struct AggregateProcessMetrics {
  double cpu_total_ms_median = 0.0;
  double cpu_user_ms_median = 0.0;
  double cpu_kernel_ms_median = 0.0;
  double cpu_us_per_op_median = 0.0;
  std::optional<uint64_t> cpu_cycles_delta_median;
  std::optional<double> cpu_cycles_per_op_median;
  uint64_t rss_steady_bytes_median = 0;
  uint64_t rss_peak_bytes_max = 0;
  uint64_t private_peak_bytes_max = 0;
  int64_t rss_delta_bytes_median = 0;
  uint64_t page_faults_delta_median = 0;
  std::optional<uint64_t> context_switches_delta_median;
  uint64_t io_read_ops_delta_median = 0;
  uint64_t io_write_ops_delta_median = 0;
  uint64_t io_other_ops_delta_median = 0;
  double io_read_ops_per_op_median = 0.0;
  double io_write_ops_per_op_median = 0.0;
  double io_other_ops_per_op_median = 0.0;
  uint64_t io_read_bytes_delta_median = 0;
  uint64_t io_write_bytes_delta_median = 0;
  uint64_t io_other_bytes_delta_median = 0;
  double io_read_bytes_per_op_median = 0.0;
  double io_write_bytes_per_op_median = 0.0;
  double io_other_bytes_per_op_median = 0.0;
};

// Queries the leaf executable name for pid (empty if unavailable).
std::string QueryProcessLeafName(uint32_t pid);

// Uniquely identifies a live thread instance to detect exit-and-spawn churn.
struct ThreadIdentity {
  uint64_t thread_id = 0;
  int64_t create_time = 0;

  bool operator<(const ThreadIdentity &other) const noexcept {
    if (thread_id != other.thread_id) {
      return thread_id < other.thread_id;
    }
    return create_time < other.create_time;
  }
  bool operator==(const ThreadIdentity &other) const noexcept = default;
};

// Queries cumulative thread context switches for pid via ntdll
// NtQuerySystemInformation(SystemProcessInformation). Returns nullopt if
// inaccessible or if structure validation fails.
struct ContextSwitchSnapshot {
  uint64_t total_switches = 0;
  uint32_t thread_count = 0;
  std::vector<ThreadIdentity> threads;
};
std::optional<ContextSwitchSnapshot> QueryProcessContextSwitches(uint32_t pid);

// Computes context switch delta between start and end snapshots, returning
// nullopt if either threads vector is unsorted, any thread present in start
// exited, or counters moved backwards.
std::optional<uint64_t> ComputeContextSwitchDelta(
    const std::optional<ContextSwitchSnapshot> &start,
    const std::optional<ContextSwitchSnapshot> &end) noexcept;

// Aggregates per-repetition client CPU samples.
AggregateClientCpuMetrics AggregateClientCpuSamples(
    std::span<const ClientCpuSample> samples);

// Aggregates per-repetition target FS process samples.
AggregateProcessMetrics AggregateProcessSamples(
    std::span<const ProcessMetricsSample> samples);

// Lightweight CPU/cycle sampler for the current benchmark client process.
class ClientCpuSampler {
 public:
  void StartRepetition() noexcept;
  ClientCpuSample StopRepetition(uint64_t ops_completed) const noexcept;

 private:
  uint64_t start_user_100ns_ = 0;
  uint64_t start_kernel_100ns_ = 0;
  std::optional<uint64_t> start_cycles_;
};

// Opens a target FS process handle once and samples CPU, I/O counters,
// context switches, and 25 ms per-repetition Working Set / Private Usage.
class TargetProcessSampler {
 public:
  TargetProcessSampler() = default;
  ~TargetProcessSampler();

  TargetProcessSampler(const TargetProcessSampler &) = delete;
  TargetProcessSampler &operator=(const TargetProcessSampler &) = delete;

  // Opens pid with PROCESS_QUERY_LIMITED_INFORMATION. Returns false on failure.
  bool Attach(uint32_t pid, std::string *error_out = nullptr);

  bool IsAttached() const noexcept { return process_.valid(); }
  uint32_t Pid() const noexcept { return pid_; }
  const std::string &ProcessName() const noexcept { return process_name_; }

  // Begins sampling a measured repetition.
  void StartRepetition();

  // Ends sampling a measured repetition and computes deltas.
  ProcessMetricsSample StopRepetition(uint64_t ops_completed);

 private:
  struct EndpointSnapshot {
    uint64_t user_100ns = 0;
    uint64_t kernel_100ns = 0;
    std::optional<uint64_t> cycles;
    uint64_t rss_bytes = 0;
    uint64_t private_bytes = 0;
    uint64_t page_faults = 0;
    uint64_t io_read_ops = 0;
    uint64_t io_write_ops = 0;
    uint64_t io_other_ops = 0;
    uint64_t io_read_bytes = 0;
    uint64_t io_write_bytes = 0;
    uint64_t io_other_bytes = 0;
    std::optional<ContextSwitchSnapshot> ctx_switches;
  };

  EndpointSnapshot CaptureEndpoint() const;
  void StopSamplingThread() noexcept;
  void SamplerLoop();

  uint32_t pid_ = 0;
  std::string process_name_;
  fstest::core::UniqueHandle process_;

  EndpointSnapshot start_{};
  std::mutex stop_mutex_;
  std::condition_variable stop_cv_;
  bool running_ = false;
  std::thread sampler_thread_;
  std::vector<uint64_t> rss_samples_;
  uint64_t rss_peak_ = 0;
  uint64_t private_peak_ = 0;
};

}  // namespace dokan_bench
