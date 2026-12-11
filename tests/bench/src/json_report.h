// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include "cli_args.h"
#include "env_info.h"
#include "workload.h"

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_bench {

inline constexpr int kBenchSchemaVersion = 1;
inline constexpr std::string_view kBenchToolName = "dokan_bench";
inline constexpr std::string_view kBenchToolVersion = "1.0.0";

struct BenchReport {
  std::string run_id;
  std::string timestamp_utc;
  std::string normalized_root_utf8;
  VolumeInfo volume;
  std::string target_process_name;
  EnvironmentInfo environment;
  BenchConfig config;
  std::vector<WorkloadResult> benchmarks;
};

// Serializes a BenchReport into schema_version 1 JSON.
nlohmann::json SerializeBenchReport(const BenchReport &report);

// Writes a BenchReport to json_out_path (pretty-printed UTF-8 JSON with
// trailing newline). Returns false and sets error_out on I/O failure.
bool WriteBenchReportFile(std::wstring_view json_out_path,
                          const BenchReport &report,
                          std::string *error_out = nullptr);

}  // namespace dokan_bench
