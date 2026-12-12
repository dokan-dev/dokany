// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include "cli_args.h"
#include "env_info.h"
#include "prng.h"
#include "process_metrics.h"
#include "stats.h"

#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_bench {

inline constexpr size_t kMaxLatencySamplesPerRep = 65536U;
inline constexpr size_t kMaxPooledLatencySamples = 262144U;

// High-resolution monotonic clock backed by QueryPerformanceCounter.
class QpcClock {
 public:
  QpcClock() noexcept;

  uint64_t NowTicks() const noexcept;
  uint64_t TicksToNs(uint64_t delta_ticks) const noexcept;
  uint64_t NowNs() const noexcept { return TicksToNs(NowTicks()); }

 private:
  uint64_t frequency_ = 1;
};

struct RepetitionOutcome {
  bool ok = true;
  uint64_t elapsed_ns = 0;
  uint64_t ops = 0;
  uint64_t bytes = 0;
  std::vector<uint64_t> latencies_ns;
  std::string error_message;
  uint32_t win32_error = 0;
  int32_t ntstatus = 0;
};

struct RepetitionRecord {
  uint32_t rep_index = 0;
  uint64_t elapsed_ns = 0;
  uint64_t ops = 0;
  uint64_t bytes = 0;
  double ops_per_sec = 0.0;
  std::optional<double> mb_per_sec;
  LatencyStats latency_ns;
  std::optional<ProcessMetricsSample> fs_process;
  ClientCpuSample client_process;
};

struct WorkloadResult {
  std::string id;
  std::string category;
  std::string status = "ok";  // "ok", "skipped", or "error"
  std::string primary_metric = "ops_per_sec";
  bool higher_is_better = true;
  bool reports_bandwidth = false;
  nlohmann::json params = nlohmann::json::object();

  ScalarStats ops_per_sec;
  std::optional<ScalarStats> mb_per_sec;
  AggregateLatencyStats latency_ns;
  std::optional<AggregateProcessMetrics> fs_process;
  std::optional<AggregateClientCpuMetrics> client_process;
  std::vector<RepetitionRecord> repetitions;

  std::string error_message;
  uint32_t win32_error = 0;
  int32_t ntstatus = 0;
};

// Shared execution context passed into workload Setup / RunRepetition /
// Teardown methods.
struct WorkloadRunContext {
  const BenchConfig &config;
  const VolumeInfo &volume;
  const QpcClock &clock;
  std::wstring scratch_dir;
  std::wstring shared_scratch_dir;
};

// Interface implemented by each benchmark workload.
class Workload {
 public:
  virtual ~Workload() = default;

  virtual std::string Id() const = 0;
  virtual std::string Category() const = 0;
  virtual std::string PrimaryMetric() const = 0;
  virtual bool HigherIsBetter() const = 0;
  virtual bool ReportsBandwidth() const = 0;
  virtual nlohmann::json Params() const = 0;

  // One-time setup outside measurement timing. Returns false on setup error.
  virtual bool Setup(const WorkloadRunContext &ctx, std::string *error_out) {
    (void)ctx;
    (void)error_out;
    return true;
  }

  // Optional per-repetition preparation executed before the timed window and
  // before the FS process sampler starts.
  virtual bool PrepareRepetition(const WorkloadRunContext &ctx,
                                 uint32_t rep_index, bool is_warmup,
                                 std::string *error_out) {
    (void)ctx;
    (void)rep_index;
    (void)is_warmup;
    (void)error_out;
    return true;
  }

  // Executes one timed repetition (warmup or measured).
  virtual RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                          uint32_t rep_index,
                                          bool is_warmup) = 0;

  // Optional per-repetition cleanup executed outside the timed window.
  virtual void CleanupRepetition(const WorkloadRunContext &ctx,
                                 uint32_t rep_index, bool is_warmup) {
    (void)ctx;
    (void)rep_index;
    (void)is_warmup;
  }

  // One-time teardown outside measurement timing.
  virtual void Teardown(const WorkloadRunContext &ctx) { (void)ctx; }
};

// Records a latency sample into a bounded buffer using deterministic Algorithm
// R reservoir sampling once kMaxLatencySamplesPerRep is reached, giving every
// operation in the repetition equal inclusion probability.
void RecordLatencySample(std::vector<uint64_t> *samples, uint64_t sample_ns,
                         uint64_t op_index, SplitMix64 *rng);

// Appends up to min(budget, max_total - dst->size()) evenly strided samples
// from src into dst using ceiling-division stride downsampling.
void AppendStridedLatencySamples(std::span<const uint64_t> src, size_t budget,
                                 size_t max_total, std::vector<uint64_t> *dst);

// Builds the full ordered list of workloads for the given configuration.
std::vector<std::unique_ptr<Workload>> BuildWorkloadCatalog(
    const BenchConfig &config);

// Executes a single workload (setup, warmups, measured repetitions, teardown).
WorkloadResult ExecuteWorkload(Workload &workload, const BenchConfig &config,
                               const VolumeInfo &volume, const QpcClock &clock,
                               std::wstring_view run_scratch_root,
                               TargetProcessSampler *sampler);

// Category registration entry points implemented under src/workloads/.
void RegisterMetadataWorkloads(const BenchConfig &config,
                               std::vector<std::unique_ptr<Workload>> *out);
void RegisterDirEnumWorkloads(const BenchConfig &config,
                              std::vector<std::unique_ptr<Workload>> *out);
void RegisterDataIoWorkloads(const BenchConfig &config,
                             std::vector<std::unique_ptr<Workload>> *out);
void RegisterMicroOpsWorkloads(const BenchConfig &config,
                               std::vector<std::unique_ptr<Workload>> *out);
void RegisterConcurrencyWorkloads(const BenchConfig &config,
                                  std::vector<std::unique_ptr<Workload>> *out);

}  // namespace dokan_bench
