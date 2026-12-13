// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "cli_args.h"

#include "fstest/core/status.h"

#include <algorithm>
#include <charconv>
#include <sstream>

namespace dokan_bench {
namespace {

struct Overrides {
  std::optional<uint32_t> warmup_reps;
  std::optional<uint32_t> measured_reps;
  std::optional<uint32_t> target_rep_ms;
  std::optional<uint32_t> io_file_mb;
  std::optional<uint32_t> cold_wait_ms;
  std::optional<uint32_t> micro_batch_size;
  std::optional<uint32_t> meta_corpus_size;
  std::optional<std::vector<uint32_t>> thread_counts;
  std::optional<uint64_t> seed;
};

bool ParseUint32(std::string_view text, uint32_t *out) noexcept {
  if (text.empty()) {
    return false;
  }
  uint32_t value = 0;
  const char *begin = text.data();
  const char *end = begin + text.size();
  const auto res = std::from_chars(begin, end, value, 10);
  if (res.ec != std::errc{} || res.ptr != end) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseUint64(std::string_view text, uint64_t *out) noexcept {
  if (text.empty()) {
    return false;
  }
  int base = 10;
  if (text.size() > 2U && text[0] == '0' &&
      (text[1] == 'x' || text[1] == 'X')) {
    base = 16;
    text.remove_prefix(2U);
  }
  if (text.empty()) {
    return false;
  }
  uint64_t value = 0;
  const char *begin = text.data();
  const char *end = begin + text.size();
  const auto res = std::from_chars(begin, end, value, base);
  if (res.ec != std::errc{} || res.ptr != end) {
    return false;
  }
  *out = value;
  return true;
}

std::vector<std::string> SplitCsv(std::string_view csv) {
  std::vector<std::string> items;
  size_t pos = 0;
  while (pos <= csv.size()) {
    const size_t comma = csv.find(',', pos);
    const std::string_view token = (comma == std::string_view::npos)
                                       ? csv.substr(pos)
                                       : csv.substr(pos, comma - pos);
    if (!token.empty()) {
      items.emplace_back(token);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1U;
  }
  return items;
}

bool ParseThreadList(std::string_view csv, uint32_t logical_cpus,
                     std::vector<uint32_t> *out, std::string *error) {
  if (csv.empty()) {
    *error = "--threads must specify at least one thread count";
    return false;
  }
  std::vector<uint32_t> counts;
  size_t pos = 0;
  while (pos <= csv.size()) {
    const size_t comma = csv.find(',', pos);
    const std::string_view token = (comma == std::string_view::npos)
                                       ? csv.substr(pos)
                                       : csv.substr(pos, comma - pos);
    if (token.empty()) {
      *error = "Empty thread count in --threads: '" + std::string(csv) + "'";
      return false;
    }
    uint32_t count = 0;
    if (token == "auto") {
      count = ResolveAutoThreadCount(logical_cpus);
    } else if (!ParseUint32(token, &count) || count == 0U || count > 64U) {
      *error = "Invalid thread count in --threads: '" + std::string(token) +
               "' (expected 1..64 or 'auto')";
      return false;
    }
    if (std::find(counts.begin(), counts.end(), count) == counts.end()) {
      counts.push_back(count);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1U;
  }
  *out = std::move(counts);
  return true;
}

bool ParseKeyValueArg(std::wstring_view raw_arg, std::string *key,
                      std::wstring *wide_val) {
  const size_t eq = raw_arg.find(L'=');
  if (eq == std::wstring_view::npos) {
    return false;
  }
  *key = fstest::core::WideToUtf8(raw_arg.substr(0, eq));
  *wide_val = std::wstring(raw_arg.substr(eq + 1U));
  return true;
}

bool ApplyUint32Option(std::string_view key, std::string_view val,
                       uint32_t min_val, uint32_t max_val,
                       std::optional<uint32_t> *slot, std::string *error) {
  uint32_t parsed = 0;
  if (!ParseUint32(val, &parsed) || parsed < min_val || parsed > max_val) {
    *error = "Invalid value for " + std::string(key) + ": '" +
             std::string(val) + "' (expected " + std::to_string(min_val) +
             ".." + std::to_string(max_val) + ")";
    return false;
  }
  *slot = parsed;
  return true;
}

bool ApplyStringOption(std::string_view key, const std::wstring &wide_val,
                       std::string_view val, BenchConfig *config, bool *handled,
                       std::string *error) {
  *handled = true;
  if (key == "--root") {
    if (wide_val.empty()) {
      *error = "--root must not be empty";
      return false;
    }
    config->root_path = wide_val;
    return true;
  }
  if (key == "--json-out") {
    if (wide_val.empty()) {
      *error = "--json-out must not be empty";
      return false;
    }
    config->json_out_path = wide_val;
    return true;
  }
  if (key == "--label") {
    if (val.empty()) {
      *error = "--label must not be empty";
      return false;
    }
    config->label = std::string(val);
    return true;
  }
  if (key == "--fs-impl") {
    config->fs_impl = std::string(val);
    return true;
  }
  if (key == "--dokan-version") {
    config->dokan_version = std::string(val);
    return true;
  }
  if (key == "--mount-opt") {
    config->mount_options.emplace_back(val);
    return true;
  }
  if (key == "--filter") {
    config->filter = std::string(val);
    config->filter_patterns = SplitCsv(val);
    return true;
  }
  if (key == "--profile") {
    const auto parsed = ParseProfile(val);
    if (!parsed.has_value()) {
      *error = "Unknown --profile: '" + std::string(val) +
               "' (expected quick, standard, or full)";
      return false;
    }
    config->profile = *parsed;
    return true;
  }
  *handled = false;
  return true;
}

bool ApplyNumericOption(std::string_view key, std::string_view val,
                        uint32_t logical_cpus, BenchConfig *config,
                        Overrides *overrides, std::string *error) {
  if (key == "--target-pid") {
    std::optional<uint32_t> pid;
    if (!ApplyUint32Option(key, val, 1U, 0xFFFFFFFFU, &pid, error)) {
      return false;
    }
    config->target_pid = pid;
    return true;
  }
  if (key == "--warmup-reps") {
    return ApplyUint32Option(key, val, 0U, 100U, &overrides->warmup_reps,
                             error);
  }
  if (key == "--reps") {
    return ApplyUint32Option(key, val, 1U, 100U, &overrides->measured_reps,
                             error);
  }
  if (key == "--target-rep-ms") {
    return ApplyUint32Option(key, val, 10U, 60000U, &overrides->target_rep_ms,
                             error);
  }
  if (key == "--io-file-mb") {
    return ApplyUint32Option(key, val, 4U, 4096U, &overrides->io_file_mb,
                             error);
  }
  if (key == "--cold-wait-ms") {
    return ApplyUint32Option(key, val, 0U, 60000U, &overrides->cold_wait_ms,
                             error);
  }
  if (key == "--micro-batch") {
    return ApplyUint32Option(key, val, 4U, 10000U, &overrides->micro_batch_size,
                             error);
  }
  if (key == "--meta-corpus") {
    return ApplyUint32Option(key, val, 4U, 10000U, &overrides->meta_corpus_size,
                             error);
  }
  if (key == "--threads") {
    std::vector<uint32_t> counts;
    if (!ParseThreadList(val, logical_cpus, &counts, error)) {
      return false;
    }
    overrides->thread_counts = std::move(counts);
    return true;
  }
  if (key == "--seed") {
    uint64_t seed = 0;
    if (!ParseUint64(val, &seed)) {
      *error = "Invalid --seed value: '" + std::string(val) + "'";
      return false;
    }
    overrides->seed = seed;
    return true;
  }
  *error = "Unknown argument: '" + std::string(key) + "'";
  return false;
}

bool IsBooleanFlagKey(std::string_view key) noexcept {
  return key == "--help" || key == "-h" || key == "/?" || key == "--list" ||
         key == "--fail-on-verifier" || key == "--check-verifier" ||
         key == "--quiet";
}

bool ApplyKeyValueOption(std::string_view key, const std::wstring &wide_val,
                         uint32_t logical_cpus, BenchConfig *config,
                         Overrides *overrides, std::string *error) {
  if (IsBooleanFlagKey(key)) {
    *error = "Flag " + std::string(key) + " does not accept a value";
    return false;
  }
  const std::string val = fstest::core::WideToUtf8(wide_val);
  if (!wide_val.empty() && val.empty()) {
    *error = "Invalid UTF-16 value for " + std::string(key);
    return false;
  }
  bool handled = false;
  if (!ApplyStringOption(key, wide_val, val, config, &handled, error)) {
    return false;
  }
  if (handled) {
    return true;
  }
  return ApplyNumericOption(key, val, logical_cpus, config, overrides, error);
}

}  // namespace

std::string_view ProfileToString(BenchProfile profile) noexcept {
  switch (profile) {
    case BenchProfile::kQuick:
      return "quick";
    case BenchProfile::kStandard:
      return "standard";
    case BenchProfile::kFull:
      return "full";
  }
  return "standard";
}

std::optional<BenchProfile> ParseProfile(std::string_view text) noexcept {
  if (text == "quick") {
    return BenchProfile::kQuick;
  }
  if (text == "standard") {
    return BenchProfile::kStandard;
  }
  if (text == "full") {
    return BenchProfile::kFull;
  }
  return std::nullopt;
}

uint32_t ResolveAutoThreadCount(uint32_t logical_cpus) noexcept {
  const uint32_t bounded = std::clamp(logical_cpus, 2U, 16U);
  return bounded;
}

void ApplyProfileDefaults(BenchProfile profile, uint32_t logical_cpus,
                          BenchConfig *config) {
  config->profile = profile;
  const uint32_t auto_threads = ResolveAutoThreadCount(logical_cpus);
  auto build_threads = [](uint32_t max_t) {
    std::vector<uint32_t> v = {1U};
    if (max_t >= 4U) {
      v.push_back(4U);
    }
    if (max_t != 1U && max_t != 4U) {
      v.push_back(max_t);
    }
    return v;
  };

  switch (profile) {
    case BenchProfile::kQuick:
      config->warmup_reps = 1;
      config->measured_reps = 5;
      config->target_rep_ms = 200;
      config->io_file_mb = 16;
      config->micro_batch_size = 128;
      config->meta_corpus_size = 128;
      config->dir_sizes = {1000};
      config->io_block_sizes = {4096, 65536, 1048576};
      config->thread_counts = {1, 4};
      break;
    case BenchProfile::kStandard:
      config->warmup_reps = 2;
      config->measured_reps = 7;
      config->target_rep_ms = 500;
      config->io_file_mb = 64;
      config->micro_batch_size = 512;
      config->meta_corpus_size = 256;
      config->dir_sizes = {1000, 10000, 50000};
      config->io_block_sizes = {4096, 65536, 262144, 1048576, 4194304};
      config->thread_counts = build_threads(auto_threads);
      break;
    case BenchProfile::kFull:
      config->warmup_reps = 2;
      config->measured_reps = 9;
      config->target_rep_ms = 1000;
      config->io_file_mb = 128;
      config->micro_batch_size = 1024;
      config->meta_corpus_size = 512;
      config->dir_sizes = {1000, 10000, 50000};
      config->io_block_sizes = {4096, 65536, 262144, 1048576, 4194304};
      config->thread_counts = build_threads(auto_threads);
      break;
  }
}

CliParseResult ParseCliArgs(int argc, const wchar_t *const *argv,
                            uint32_t logical_cpus) {
  CliParseResult result{};
  Overrides overrides{};

  for (int i = 1; i < argc; ++i) {
    const std::wstring_view raw_arg(argv[i]);
    if (raw_arg == L"--help" || raw_arg == L"-h" || raw_arg == L"/?") {
      result.config.show_help = true;
      result.ok = true;
      return result;
    }
    if (raw_arg == L"--list") {
      result.config.list_only = true;
      continue;
    }
    if (raw_arg == L"--fail-on-verifier") {
      result.config.fail_on_verifier = true;
      continue;
    }
    if (raw_arg == L"--check-verifier") {
      result.config.check_verifier = true;
      continue;
    }
    if (raw_arg == L"--quiet") {
      result.config.quiet = true;
      continue;
    }

    std::string key;
    std::wstring wide_val;
    if (!ParseKeyValueArg(raw_arg, &key, &wide_val)) {
      result.error = "Expected --key=value flag, got: '" +
                     fstest::core::WideToUtf8(raw_arg) + "'";
      return result;
    }
    if (!ApplyKeyValueOption(key, wide_val, logical_cpus, &result.config,
                             &overrides, &result.error)) {
      return result;
    }
  }

  // Re-apply profile defaults first so --profile works regardless of arg order,
  // then re-apply explicit overrides.
  ApplyProfileDefaults(result.config.profile, logical_cpus, &result.config);
  if (overrides.warmup_reps.has_value()) {
    result.config.warmup_reps = *overrides.warmup_reps;
  }
  if (overrides.measured_reps.has_value()) {
    result.config.measured_reps = *overrides.measured_reps;
  }
  if (overrides.target_rep_ms.has_value()) {
    result.config.target_rep_ms = *overrides.target_rep_ms;
  }
  if (overrides.io_file_mb.has_value()) {
    result.config.io_file_mb = *overrides.io_file_mb;
  }
  if (overrides.cold_wait_ms.has_value()) {
    result.config.cold_wait_ms = *overrides.cold_wait_ms;
  }
  if (overrides.micro_batch_size.has_value()) {
    result.config.micro_batch_size = *overrides.micro_batch_size;
  }
  if (overrides.meta_corpus_size.has_value()) {
    result.config.meta_corpus_size = *overrides.meta_corpus_size;
  }
  if (overrides.thread_counts.has_value()) {
    result.config.thread_counts = *overrides.thread_counts;
  }
  if (overrides.seed.has_value()) {
    result.config.seed = *overrides.seed;
  }

  if (!result.config.list_only && !result.config.check_verifier &&
      result.config.root_path.empty()) {
    result.error = "Missing required argument: --root=<path>";
    return result;
  }

  result.ok = true;
  return result;
}

bool MatchGlob(std::string_view pattern, std::string_view text) noexcept {
  size_t p = 0;
  size_t t = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;

  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star_p = p++;
      star_t = t;
    } else if (star_p != std::string_view::npos) {
      p = star_p + 1U;
      t = ++star_t;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') {
    ++p;
  }
  return p == pattern.size();
}

bool MatchesFilter(std::string_view id,
                   const std::vector<std::string> &patterns) noexcept {
  if (patterns.empty()) {
    return true;
  }
  for (const std::string &pat : patterns) {
    if (MatchGlob(pat, id)) {
      return true;
    }
  }
  return false;
}

std::string FormatCliUsage() {
  std::ostringstream oss;
  oss << "dokan_bench.exe - Standalone Win32/NT filesystem benchmark suite\n"
      << "Usage:\n"
      << "  dokan_bench.exe --root=<path> [options]\n"
      << "  dokan_bench.exe --list [--profile=quick|standard|full]\n\n"
      << "Options:\n"
      << "  --root=<path>                 Target mount or NTFS directory\n"
      << "  --json-out=<path>             Write schema v1 JSON report\n"
      << "  --label=<name>                Target label (default: default)\n"
      << "  --fs-impl=<name>              FS tag (ntfs|memfs|mirror|custom)\n"
      << "  --dokan-version=<ver>         Dokan version string metadata\n"
      << "  --mount-opt=<opt>             Repeatable mount option metadata\n"
      << "  --target-pid=<pid>            Target FS process PID to sample\n"
      << "  --profile=quick|standard|full Scale preset (default: standard)\n"
      << "  --filter=<glob[,glob...]>     Filter workload IDs by glob\n"
      << "  --warmup-reps=<n>             Warmup repetitions (0..100)\n"
      << "  --reps=<n>                    Measured repetitions (1..100)\n"
      << "  --target-rep-ms=<ms>          Target timed-loop duration\n"
      << "  --io-file-mb=<mib>            Data I/O file size in MiB (4..4096)\n"
      << "  --cold-wait-ms=<ms>           Wait before cold metadata phases\n"
      << "  --micro-batch=<n>             Files per micro-op batch\n"
      << "  --meta-corpus=<n>             Files per metadata corpus\n"
      << "  --threads=<csv>               Thread counts (e.g. 1,4,auto)\n"
      << "  --seed=<hex|u64>              Deterministic PRNG seed\n"
      << "  --fail-on-verifier            Fail if Driver Verifier is "
         "configured or active\n"
      << "  --check-verifier              Check Driver Verifier state and exit "
         "(0=clean, 1=configured or active)\n"
      << "  --quiet                       Suppress progress output\n"
      << "  --list                        List selected workload IDs\n"
      << "  --help                        Show this help text\n";
  return oss.str();
}

}  // namespace dokan_bench
