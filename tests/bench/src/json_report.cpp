// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "json_report.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/os_info.h"
#include "fstest/core/status.h"

namespace dokan_bench {
namespace {

nlohmann::json SerializeScalarStats(const ScalarStats &s) {
  return nlohmann::json{
      {"median", s.median}, {"iqr", s.iqr},       {"q25", s.q25},
      {"q75", s.q75},       {"min", s.min},       {"max", s.max},
      {"mean", s.mean},     {"stddev", s.stddev}, {"cv_pct", s.cv_pct},
  };
}

nlohmann::json SerializeLatencyStats(const LatencyStats &l) {
  return nlohmann::json{
      {"min", l.min}, {"p50", l.p50}, {"p95", l.p95},
      {"p99", l.p99}, {"max", l.max}, {"mean", l.mean},
  };
}

nlohmann::json SerializeAggregateLatency(const AggregateLatencyStats &a) {
  return nlohmann::json{
      {"p50_median", a.p50_median}, {"p95_median", a.p95_median},
      {"p99_median", a.p99_median}, {"p50_iqr", a.p50_iqr},
      {"p95_iqr", a.p95_iqr},       {"p99_iqr", a.p99_iqr},
      {"pooled_min", a.pooled_min}, {"pooled_p50", a.pooled_p50},
      {"pooled_p95", a.pooled_p95}, {"pooled_p99", a.pooled_p99},
      {"pooled_max", a.pooled_max},
  };
}

nlohmann::json SerializeProcessSample(const ProcessMetricsSample &p) {
  nlohmann::json j = {
      {"cpu_user_ms", p.cpu_user_ms},
      {"cpu_kernel_ms", p.cpu_kernel_ms},
      {"cpu_total_ms", p.cpu_total_ms},
      {"cpu_us_per_op", p.cpu_us_per_op},
      {"rss_start_bytes", p.rss_start_bytes},
      {"rss_steady_bytes", p.rss_steady_bytes},
      {"rss_peak_bytes", p.rss_peak_bytes},
      {"private_peak_bytes", p.private_peak_bytes},
      {"rss_delta_bytes", p.rss_delta_bytes},
      {"page_faults_delta", p.page_faults_delta},
      {"io_read_ops_delta", p.io_read_ops_delta},
      {"io_write_ops_delta", p.io_write_ops_delta},
      {"io_other_ops_delta", p.io_other_ops_delta},
  };
  if (p.context_switches_delta.has_value()) {
    j["context_switches_delta"] = *p.context_switches_delta;
  } else {
    j["context_switches_delta"] = nullptr;
  }
  return j;
}

nlohmann::json SerializeAggregateProcess(const AggregateProcessMetrics &p) {
  nlohmann::json j = {
      {"cpu_total_ms_median", p.cpu_total_ms_median},
      {"cpu_user_ms_median", p.cpu_user_ms_median},
      {"cpu_kernel_ms_median", p.cpu_kernel_ms_median},
      {"cpu_us_per_op_median", p.cpu_us_per_op_median},
      {"rss_steady_bytes_median", p.rss_steady_bytes_median},
      {"rss_peak_bytes_max", p.rss_peak_bytes_max},
      {"private_peak_bytes_max", p.private_peak_bytes_max},
      {"rss_delta_bytes_median", p.rss_delta_bytes_median},
      {"page_faults_delta_median", p.page_faults_delta_median},
      {"io_other_ops_delta_median", p.io_other_ops_delta_median},
  };
  if (p.context_switches_delta_median.has_value()) {
    j["context_switches_delta_median"] = *p.context_switches_delta_median;
  } else {
    j["context_switches_delta_median"] = nullptr;
  }
  return j;
}

nlohmann::json SerializeRepetition(const RepetitionRecord &rec) {
  nlohmann::json j = {
      {"rep_index", rec.rep_index},
      {"elapsed_ns", rec.elapsed_ns},
      {"ops", rec.ops},
      {"bytes", rec.bytes},
      {"ops_per_sec", rec.ops_per_sec},
      {"latency_ns", SerializeLatencyStats(rec.latency_ns)},
  };
  if (rec.mb_per_sec.has_value()) {
    j["mb_per_sec"] = *rec.mb_per_sec;
  } else {
    j["mb_per_sec"] = nullptr;
  }
  if (rec.fs_process.has_value()) {
    j["fs_process"] = SerializeProcessSample(*rec.fs_process);
  } else {
    j["fs_process"] = nullptr;
  }
  return j;
}

nlohmann::json SerializeWorkloadResult(const WorkloadResult &w) {
  nlohmann::json reps = nlohmann::json::array();
  for (const RepetitionRecord &rec : w.repetitions) {
    reps.push_back(SerializeRepetition(rec));
  }

  nlohmann::json summary = {
      {"ops_per_sec", SerializeScalarStats(w.ops_per_sec)},
      {"latency_ns", SerializeAggregateLatency(w.latency_ns)},
  };
  if (w.mb_per_sec.has_value()) {
    summary["mb_per_sec"] = SerializeScalarStats(*w.mb_per_sec);
  } else {
    summary["mb_per_sec"] = nullptr;
  }
  if (w.fs_process.has_value()) {
    summary["fs_process"] = SerializeAggregateProcess(*w.fs_process);
  } else {
    summary["fs_process"] = nullptr;
  }

  nlohmann::json j = {
      {"id", w.id},
      {"category", w.category},
      {"status", w.status},
      {"primary_metric", w.primary_metric},
      {"higher_is_better", w.higher_is_better},
      {"params", w.params},
      {"summary", std::move(summary)},
      {"repetitions", std::move(reps)},
  };
  if (w.status != "ok") {
    j["error_message"] = w.error_message;
    j["win32_error"] = w.win32_error;
    j["ntstatus"] = w.ntstatus;
  }
  return j;
}

nlohmann::json SerializeTarget(const BenchReport &report) {
  nlohmann::json j = {
      {"label", report.config.label},
      {"root_path", report.normalized_root_utf8},
      {"filesystem_name", report.volume.filesystem_name},
      {"volume_bytes_per_sector", report.volume.bytes_per_sector},
      {"volume_allocation_unit_bytes", report.volume.allocation_unit_bytes},
      {"mount_options", report.config.mount_options},
  };
  j["fs_impl"] = report.config.fs_impl.empty()
                     ? nlohmann::json(nullptr)
                     : nlohmann::json(report.config.fs_impl);
  j["dokan_version"] = report.config.dokan_version.empty()
                           ? nlohmann::json(nullptr)
                           : nlohmann::json(report.config.dokan_version);
  if (report.config.target_pid.has_value()) {
    j["target_pid"] = *report.config.target_pid;
  } else {
    j["target_pid"] = nullptr;
  }
  j["target_process_name"] = report.target_process_name.empty()
                                 ? nlohmann::json(nullptr)
                                 : nlohmann::json(report.target_process_name);
  return j;
}

nlohmann::json SerializeEnvironment(const EnvironmentInfo &env) {
  return nlohmann::json{
      {"os",
       {
           {"major", env.os.major},
           {"minor", env.os.minor},
           {"build", env.os.build},
           {"ubr", env.os.ubr},
           {"is_server", env.os.is_server},
           {"host_arch",
            std::string(fstest::core::ArchToString(env.os.host_arch))},
           {"process_arch",
            std::string(fstest::core::ArchToString(env.os.process_arch))},
           {"is_elevated", env.os.is_elevated},
           {"version_string", env.os.version_string},
       }},
      {"cpu",
       {
           {"brand", env.cpu.brand},
           {"logical_processors", env.cpu.logical_processors},
           {"physical_cores", env.cpu.physical_cores},
       }},
      {"total_ram_bytes", env.total_ram_bytes},
      {"driver_verifier",
       {
           {"configured", env.driver_verifier.configured},
           {"verify_drivers", env.driver_verifier.verify_drivers},
           {"verify_level_hex", env.driver_verifier.verify_level_hex},
           {"warnings", env.driver_verifier.warnings},
       }},
  };
}

}  // namespace

nlohmann::json SerializeBenchReport(const BenchReport &report) {
  nlohmann::json benchmarks = nlohmann::json::array();
  for (const WorkloadResult &w : report.benchmarks) {
    benchmarks.push_back(SerializeWorkloadResult(w));
  }

  return nlohmann::json{
      {"schema_version", kBenchSchemaVersion},
      {"tool",
       {
           {"name", std::string(kBenchToolName)},
           {"version", std::string(kBenchToolVersion)},
       }},
      {"run_id", report.run_id},
      {"timestamp_utc", report.timestamp_utc},
      {"target", SerializeTarget(report)},
      {"environment", SerializeEnvironment(report.environment)},
      {"config",
       {
           {"profile", std::string(ProfileToString(report.config.profile))},
           {"seed", FormatHexU64(report.config.seed)},
           {"warmup_reps", report.config.warmup_reps},
           {"measured_reps", report.config.measured_reps},
           {"target_rep_ms", report.config.target_rep_ms},
           {"io_file_bytes", static_cast<uint64_t>(report.config.io_file_mb) *
                                 1024ULL * 1024ULL},
           {"cold_wait_ms", report.config.cold_wait_ms},
           {"micro_batch_size", report.config.micro_batch_size},
           {"meta_corpus_size", report.config.meta_corpus_size},
           {"dir_sizes", report.config.dir_sizes},
           {"io_block_sizes", report.config.io_block_sizes},
           {"thread_counts", report.config.thread_counts},
           {"filter", report.config.filter},
       }},
      {"benchmarks", std::move(benchmarks)},
  };
}

bool WriteBenchReportFile(std::wstring_view json_out_path,
                          const BenchReport &report, std::string *error_out) {
  const std::string payload = SerializeBenchReport(report).dump(2) + "\n";
  const auto res = fstest::core::WriteFileContents(json_out_path, payload);
  if (!res.ok()) {
    if (error_out != nullptr) {
      *error_out = "Failed to write JSON output: " +
                   fstest::core::FormatWin32Error(res.error);
    }
    return false;
  }
  return true;
}

}  // namespace dokan_bench
