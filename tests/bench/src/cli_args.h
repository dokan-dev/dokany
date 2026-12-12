// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_bench {

inline constexpr uint64_t kDefaultBenchSeed = 0x444F4B414E330001ULL;

enum class BenchProfile {
  kQuick,
  kStandard,
  kFull,
};

std::string_view ProfileToString(BenchProfile profile) noexcept;
std::optional<BenchProfile> ParseProfile(std::string_view text) noexcept;

struct BenchConfig {
  std::wstring root_path;
  std::wstring json_out_path;
  std::string label = "default";
  std::string fs_impl;
  std::string dokan_version;
  std::vector<std::string> mount_options;
  std::optional<uint32_t> target_pid;

  BenchProfile profile = BenchProfile::kStandard;
  std::string filter;
  std::vector<std::string> filter_patterns;

  uint32_t warmup_reps = 2;
  uint32_t measured_reps = 7;
  uint32_t target_rep_ms = 500;
  uint32_t io_file_mb = 64;
  uint32_t cold_wait_ms = 0;
  uint32_t micro_batch_size = 512;
  uint32_t meta_corpus_size = 256;
  std::vector<uint32_t> dir_sizes = {1000, 10000, 50000};
  std::vector<uint32_t> io_block_sizes = {4096, 65536, 262144, 1048576,
                                          4194304};
  std::vector<uint32_t> thread_counts = {1, 4, 8};

  uint64_t seed = kDefaultBenchSeed;
  bool fail_on_verifier = false;
  bool check_verifier = false;
  bool list_only = false;
  bool show_help = false;
  bool quiet = false;
};

struct CliParseResult {
  bool ok = false;
  BenchConfig config;
  std::string error;
};

// Resolves default auto thread count (min(logical_cpus, 16), at least 2).
uint32_t ResolveAutoThreadCount(uint32_t logical_cpus) noexcept;

// Applies profile defaults to config before explicit CLI overrides.
void ApplyProfileDefaults(BenchProfile profile, uint32_t logical_cpus,
                          BenchConfig *config);

// Parses argv (UTF-16 wide arguments from wmain) into a validated BenchConfig.
CliParseResult ParseCliArgs(int argc, const wchar_t *const *argv,
                            uint32_t logical_cpus);

// Matches a workload ID against a wildcard glob pattern ('*' and '?').
bool MatchGlob(std::string_view pattern, std::string_view text) noexcept;

// Returns true if id matches at least one pattern, or if patterns is empty.
bool MatchesFilter(std::string_view id,
                   const std::vector<std::string> &patterns) noexcept;

std::string FormatCliUsage();

}  // namespace dokan_bench
