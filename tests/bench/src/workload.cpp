// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "workload.h"

#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "fstest/core/win_headers.h"

#include <algorithm>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
#endif

namespace dokan_bench {
namespace {

constexpr double kBytesPerMiB = 1024.0 * 1024.0;
constexpr double kNsPerSecond = 1e9;

void AppendPooledSamples(const std::vector<uint64_t> &rep_samples,
                         uint32_t measured_reps,
                         std::vector<uint64_t> *pooled) {
  const size_t per_rep_cap = std::max<size_t>(
      1U, kMaxPooledLatencySamples / std::max<uint32_t>(1U, measured_reps));
  AppendStridedLatencySamples(rep_samples, per_rep_cap,
                              kMaxPooledLatencySamples, pooled);
}

void FinalizeSummary(const std::vector<RepetitionRecord> &reps,
                     std::vector<uint64_t> pooled_latencies,
                     WorkloadResult *result) {
  std::vector<double> ops_rates;
  std::vector<double> mb_rates;
  std::vector<LatencyStats> rep_latencies;
  std::vector<ProcessMetricsSample> proc_samples;
  std::vector<ClientCpuSample> client_samples;

  ops_rates.reserve(reps.size());
  rep_latencies.reserve(reps.size());
  client_samples.reserve(reps.size());
  for (const RepetitionRecord &rec : reps) {
    ops_rates.push_back(rec.ops_per_sec);
    if (rec.mb_per_sec.has_value()) {
      mb_rates.push_back(*rec.mb_per_sec);
    }
    rep_latencies.push_back(rec.latency_ns);
    if (rec.fs_process.has_value()) {
      proc_samples.push_back(*rec.fs_process);
    }
    client_samples.push_back(rec.client_process);
  }

  result->ops_per_sec = ComputeScalarStats(ops_rates);
  if (result->reports_bandwidth && !mb_rates.empty()) {
    result->mb_per_sec = ComputeScalarStats(mb_rates);
  }
  result->latency_ns =
      ComputeAggregateLatencyStats(rep_latencies, std::move(pooled_latencies));
  if (!proc_samples.empty()) {
    result->fs_process = AggregateProcessSamples(proc_samples);
  }
  if (!client_samples.empty()) {
    result->client_process = AggregateClientCpuSamples(client_samples);
  }
}

void RecordFailure(const RepetitionOutcome &outcome,
                   std::string_view fallback_msg, WorkloadResult *result) {
  result->status = "error";
  result->error_message = outcome.error_message.empty()
                              ? std::string(fallback_msg)
                              : outcome.error_message;
  result->win32_error = outcome.win32_error;
  result->ntstatus = outcome.ntstatus;
}

bool RunWarmupPhase(Workload &workload, const WorkloadRunContext &ctx,
                    WorkloadResult *result) {
  for (uint32_t w = 0; w < ctx.config.warmup_reps; ++w) {
    std::string prep_err;
    if (!workload.PrepareRepetition(ctx, w, /*is_warmup=*/true, &prep_err)) {
      result->status = "error";
      result->error_message =
          prep_err.empty() ? "Warmup prepare failed" : prep_err;
      return false;
    }
    const RepetitionOutcome warm =
        workload.RunRepetition(ctx, w, /*is_warmup=*/true);
    workload.CleanupRepetition(ctx, w, /*is_warmup=*/true);
    if (!warm.ok) {
      RecordFailure(warm, "Warmup repetition failed", result);
      return false;
    }
  }
  return true;
}

bool RunMeasuredPhase(Workload &workload, const WorkloadRunContext &ctx,
                      TargetProcessSampler *sampler,
                      std::vector<uint64_t> *pooled_latencies,
                      WorkloadResult *result) {
  const bool sample_proc = sampler != nullptr && sampler->IsAttached();
  result->repetitions.reserve(ctx.config.measured_reps);

  for (uint32_t r = 0; r < ctx.config.measured_reps; ++r) {
    std::string prep_err;
    if (!workload.PrepareRepetition(ctx, r, /*is_warmup=*/false, &prep_err)) {
      result->status = "error";
      result->error_message =
          prep_err.empty() ? "Repetition prepare failed" : prep_err;
      return false;
    }

    ClientCpuSampler client_sampler;
    if (sample_proc) {
      sampler->StartRepetition();
    }
    client_sampler.StartRepetition();
    RepetitionOutcome outcome =
        workload.RunRepetition(ctx, r, /*is_warmup=*/false);
    const ClientCpuSample client_sample =
        client_sampler.StopRepetition(outcome.ops);
    std::optional<ProcessMetricsSample> proc_sample;
    if (sample_proc) {
      proc_sample = sampler->StopRepetition(outcome.ops);
    }
    workload.CleanupRepetition(ctx, r, /*is_warmup=*/false);

    if (!outcome.ok) {
      RecordFailure(outcome, "Measured repetition failed", result);
      return false;
    }

    RepetitionRecord rec{};
    rec.rep_index = r;
    rec.elapsed_ns = std::max<uint64_t>(outcome.elapsed_ns, 1ULL);
    rec.ops = outcome.ops;
    rec.bytes = outcome.bytes;
    const double elapsed_sec =
        static_cast<double>(rec.elapsed_ns) / kNsPerSecond;
    rec.ops_per_sec = static_cast<double>(rec.ops) / elapsed_sec;
    if (result->reports_bandwidth) {
      rec.mb_per_sec =
          (static_cast<double>(rec.bytes) / kBytesPerMiB) / elapsed_sec;
    }
    AppendPooledSamples(outcome.latencies_ns, ctx.config.measured_reps,
                        pooled_latencies);
    rec.latency_ns = ComputeLatencyStats(std::move(outcome.latencies_ns));
    rec.fs_process = proc_sample;
    rec.client_process = client_sample;
    result->repetitions.push_back(std::move(rec));
  }
  return true;
}

}  // namespace

QpcClock::QpcClock() noexcept {
  LARGE_INTEGER freq{};
  if (::QueryPerformanceFrequency(&freq) != FALSE && freq.QuadPart > 0) {
    frequency_ = static_cast<uint64_t>(freq.QuadPart);
  }
}

uint64_t QpcClock::NowTicks() const noexcept {
  LARGE_INTEGER counter{};
  ::QueryPerformanceCounter(&counter);
  return static_cast<uint64_t>(counter.QuadPart);
}

uint64_t QpcClock::TicksToNs(uint64_t delta_ticks) const noexcept {
  // Split into whole seconds + remainder ticks to prevent uint64_t overflow.
  const uint64_t whole_sec = delta_ticks / frequency_;
  const uint64_t rem_ticks = delta_ticks % frequency_;
  return whole_sec * 1000000000ULL + (rem_ticks * 1000000000ULL) / frequency_;
}

void AppendStridedLatencySamples(std::span<const uint64_t> src, size_t budget,
                                 size_t max_total, std::vector<uint64_t> *dst) {
  if (src.empty() || budget == 0U || dst->size() >= max_total) {
    return;
  }
  const size_t limit = std::min(budget, max_total - dst->size());
  if (src.size() <= limit) {
    dst->insert(dst->end(), src.begin(), src.end());
    return;
  }
  const size_t stride = std::max<size_t>(1U, (src.size() + limit - 1U) / limit);
  size_t added = 0;
  for (size_t i = 0; i < src.size() && added < limit && dst->size() < max_total;
       i += stride, ++added) {
    dst->push_back(src[i]);
  }
}

void RecordLatencySample(std::vector<uint64_t> *samples, uint64_t sample_ns,
                         uint64_t op_index, SplitMix64 *rng) {
  if (samples->size() < kMaxLatencySamplesPerRep) {
    samples->push_back(sample_ns);
    return;
  }
  // Algorithm R reservoir sampling preserves uniform inclusion across the
  // entire repetition instead of keeping only the trailing window.
  // Division-free multiply-high mapping into [0, op_index + 1) avoids 64-bit
  // division inside fast timed loops (bias < bound / 2^64).
  const uint64_t r = rng->Next();
  const uint64_t bound = op_index + 1ULL;
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
  const uint64_t slot = __umulh(r, bound);
#else
  const uint64_t a_lo = r & 0xFFFFFFFFULL;
  const uint64_t a_hi = r >> 32U;
  const uint64_t b_lo = bound & 0xFFFFFFFFULL;
  const uint64_t b_hi = bound >> 32U;
  const uint64_t p0 = a_lo * b_lo;
  const uint64_t p1 = a_lo * b_hi;
  const uint64_t p2 = a_hi * b_lo;
  const uint64_t p3 = a_hi * b_hi;
  const uint64_t carry =
      ((p0 >> 32U) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL)) >> 32U;
  const uint64_t slot = p3 + (p1 >> 32U) + (p2 >> 32U) + carry;
#endif
  if (slot < kMaxLatencySamplesPerRep) {
    (*samples)[static_cast<size_t>(slot)] = sample_ns;
  }
}

std::vector<std::unique_ptr<Workload>> BuildWorkloadCatalog(
    const BenchConfig &config) {
  std::vector<std::unique_ptr<Workload>> catalog;
  RegisterMetadataWorkloads(config, &catalog);
  RegisterDirEnumWorkloads(config, &catalog);
  RegisterDataIoWorkloads(config, &catalog);
  RegisterMicroOpsWorkloads(config, &catalog);
  RegisterConcurrencyWorkloads(config, &catalog);

  if (config.filter_patterns.empty()) {
    return catalog;
  }
  std::vector<std::unique_ptr<Workload>> filtered;
  filtered.reserve(catalog.size());
  for (auto &item : catalog) {
    if (MatchesFilter(item->Id(), config.filter_patterns)) {
      filtered.push_back(std::move(item));
    }
  }
  return filtered;
}

WorkloadResult ExecuteWorkload(Workload &workload, const BenchConfig &config,
                               const VolumeInfo &volume, const QpcClock &clock,
                               std::wstring_view run_scratch_root,
                               TargetProcessSampler *sampler) {
  WorkloadResult result{};
  result.id = workload.Id();
  result.category = workload.Category();
  result.primary_metric = workload.PrimaryMetric();
  result.higher_is_better = workload.HigherIsBetter();
  result.reports_bandwidth = workload.ReportsBandwidth();
  result.params = workload.Params();

  auto temp_dir_res =
      fstest::core::ScopedTempDir::Create(run_scratch_root, L"w");
  if (!temp_dir_res.ok()) {
    result.status = "error";
    result.win32_error = static_cast<uint32_t>(temp_dir_res.error);
    result.error_message = "Failed to create workload scratch directory: " +
                           fstest::core::FormatWin32Error(temp_dir_res.error);
    return result;
  }

  WorkloadRunContext ctx{config, volume, clock, temp_dir_res.value->Path(),
                         std::wstring(run_scratch_root)};
  std::string setup_err;
  std::vector<uint64_t> pooled_latencies;
  if (!workload.Setup(ctx, &setup_err)) {
    result.status = "error";
    result.error_message =
        setup_err.empty() ? "Workload setup failed" : setup_err;
  } else if (RunWarmupPhase(workload, ctx, &result)) {
    RunMeasuredPhase(workload, ctx, sampler, &pooled_latencies, &result);
  }

  workload.Teardown(ctx);
  std::string cleanup_err;
  if (!temp_dir_res.value->Cleanup(&cleanup_err) && result.status == "ok") {
    result.status = "error";
    result.error_message =
        cleanup_err.empty()
            ? "Workload scratch cleanup failed"
            : ("Workload scratch cleanup failed: " + cleanup_err);
  }

  if (result.status == "ok" && !result.repetitions.empty()) {
    FinalizeSummary(result.repetitions, std::move(pooled_latencies), &result);
  }
  return result;
}

}  // namespace dokan_bench
