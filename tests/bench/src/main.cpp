// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "cli_args.h"
#include "env_info.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "json_report.h"
#include "process_metrics.h"
#include "workload.h"

#include <cstdio>
#include <iostream>

namespace {

void PrintWorkloadSummaryLine(const dokan_bench::WorkloadResult &res) {
  if (res.status != "ok") {
    std::printf("  %-40s ERROR: %s\n", res.id.c_str(),
                res.error_message.c_str());
    std::fflush(stdout);
    return;
  }
  if (res.mb_per_sec.has_value()) {
    std::printf("  %-40s %10.2f MB/s   p50=%8.1f us   p99=%8.1f us\n",
                res.id.c_str(), res.mb_per_sec->median,
                res.latency_ns.p50_median / 1000.0,
                res.latency_ns.p99_median / 1000.0);
  } else {
    std::printf("  %-40s %10.1f ops/s  p50=%8.1f us   p99=%8.1f us\n",
                res.id.c_str(), res.ops_per_sec.median,
                res.latency_ns.p50_median / 1000.0,
                res.latency_ns.p99_median / 1000.0);
  }
  std::fflush(stdout);
}

bool CheckDriverVerifierGate(const dokan_bench::EnvironmentInfo &env,
                             bool fail_on_verifier) {
  for (const std::string &warn : env.driver_verifier.warnings) {
    std::cerr << "[WARN] " << warn << "\n";
  }
  if (!env.driver_verifier.IsActiveOrConfigured()) {
    return true;
  }
  if (fail_on_verifier) {
    std::cerr << "Aborting due to --fail-on-verifier.\n";
    return false;
  }
  return true;
}

bool RunWorkloadSuite(
    std::vector<std::unique_ptr<dokan_bench::Workload>> &catalog,
    const dokan_bench::BenchConfig &config, std::wstring_view scratch_root,
    dokan_bench::TargetProcessSampler *sampler,
    dokan_bench::BenchReport *report) {
  const dokan_bench::QpcClock clock;
  if (!config.quiet) {
    std::printf("dokan_bench: label=%s root=%s fs=%s workloads=%zu reps=%u\n",
                config.label.c_str(), report->normalized_root_utf8.c_str(),
                report->volume.filesystem_name.c_str(), catalog.size(),
                config.measured_reps);
    std::fflush(stdout);
  }

  bool all_ok = true;
  report->benchmarks.reserve(catalog.size());
  for (auto &w : catalog) {
    dokan_bench::WorkloadResult res = dokan_bench::ExecuteWorkload(
        *w, config, report->volume, clock, scratch_root, sampler);
    if (res.status != "ok") {
      all_ok = false;
    }
    if (!config.quiet) {
      PrintWorkloadSummaryLine(res);
    }
    report->benchmarks.push_back(std::move(res));
  }
  return all_ok;
}

}  // namespace

int __cdecl wmain(int argc, wchar_t *argv[]) {
  const uint32_t logical_cpus = dokan_bench::QueryLogicalProcessorCount();
  const dokan_bench::CliParseResult parsed =
      dokan_bench::ParseCliArgs(argc, argv, logical_cpus);
  if (!parsed.ok) {
    std::cerr << "Error: " << parsed.error << "\n\n"
              << dokan_bench::FormatCliUsage();
    return 2;
  }
  if (parsed.config.show_help) {
    std::cout << dokan_bench::FormatCliUsage();
    return 0;
  }

  if (parsed.config.check_verifier) {
    const dokan_bench::EnvironmentInfo env =
        dokan_bench::ProbeEnvironmentInfo();
    for (const std::string &warn : env.driver_verifier.warnings) {
      std::cerr << "[WARN] " << warn << "\n";
    }
    if (env.driver_verifier.IsActiveOrConfigured()) {
      return 1;
    }
    if (env.driver_verifier.runtime_active.has_value()) {
      std::cout << "Driver Verifier check: clean (no drivers configured or "
                   "active).\n";
    } else {
      std::cout << "Driver Verifier check: registry clean (live runtime state "
                   "unavailable).\n";
    }
    return 0;
  }

  auto catalog = dokan_bench::BuildWorkloadCatalog(parsed.config);
  if (parsed.config.list_only) {
    for (const auto &w : catalog) {
      std::cout << w->Id() << "\n";
    }
    return 0;
  }
  if (catalog.empty()) {
    std::cerr << "Error: --filter '" << parsed.config.filter
              << "' matched zero workloads.\n";
    return 2;
  }

  const dokan_bench::EnvironmentInfo env = dokan_bench::ProbeEnvironmentInfo();
  if (!CheckDriverVerifierGate(env, parsed.config.fail_on_verifier)) {
    return 2;
  }

  auto norm_res = fstest::core::NormalizeRootPath(parsed.config.root_path);
  if (!norm_res.ok()) {
    std::cerr << "Error: invalid --root path: "
              << fstest::core::FormatWin32Error(norm_res.error) << "\n";
    return 2;
  }
  const DWORD probe_err = fstest::core::ProbeRootDirectory(*norm_res.value);
  if (probe_err != ERROR_SUCCESS) {
    std::cerr << "Error: --root directory is not accessible: "
              << fstest::core::FormatWin32Error(probe_err) << "\n";
    return 2;
  }

  dokan_bench::TargetProcessSampler sampler;
  if (parsed.config.target_pid.has_value()) {
    std::string attach_err;
    if (!sampler.Attach(*parsed.config.target_pid, &attach_err)) {
      std::cerr << "Error: " << attach_err << "\n";
      return 2;
    }
  }

  auto scratch = fstest::core::ScopedTempDir::Create(norm_res.value->win32_root,
                                                     L"dbench");
  if (!scratch.ok()) {
    std::cerr << "Error: failed to create scratch directory under --root: "
              << fstest::core::FormatWin32Error(scratch.error) << "\n";
    return 2;
  }

  const dokan_bench::UtcTimestampPair stamps =
      dokan_bench::CurrentUtcTimestamps();
  dokan_bench::BenchReport report{};
  report.timestamp_utc = stamps.iso8601;
  report.run_id = stamps.compact + "-" + parsed.config.label;
  report.normalized_root_utf8 =
      fstest::core::WideToUtf8(norm_res.value->win32_root);
  report.volume = dokan_bench::ProbeVolumeInfo(norm_res.value->win32_root);
  report.target_process_name = sampler.ProcessName();
  report.environment = env;
  report.config = parsed.config;

  const bool all_ok =
      RunWorkloadSuite(catalog, parsed.config, scratch.value->Path(),
                       sampler.IsAttached() ? &sampler : nullptr, &report);

  catalog.clear();
  std::string cleanup_err;
  if (!scratch.value->Cleanup(&cleanup_err)) {
    std::cerr << "[WARN] Scratch cleanup warning: " << cleanup_err << "\n";
  }

  if (!parsed.config.json_out_path.empty()) {
    std::string write_err;
    if (!dokan_bench::WriteBenchReportFile(parsed.config.json_out_path, report,
                                           &write_err)) {
      std::cerr << "Error: " << write_err << "\n";
      return 2;
    }
  }

  return all_ok ? 0 : 1;
}
