/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "harness/baseline_runner.h"

#include "harness/dokan_loader.h"
#include "baseline.h"
#include "cli_args.h"
#include "fstest/core/os_info.h"
#include "fstest/core/status.h"
#include "gtest_filter.h"
#include "json_util.h"
#include "scorecard.h"
#include "xfail_listener.h"

#include <gtest/gtest.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dokan_driver_test {

struct PreparedBaseline::Impl {
  fstest::core::OsInfo os_info;
  std::string target_arch;
  fstest::cli::BaselineManifest manifest;
  fstest::cli::ResolvedBaseline resolved;
  bool has_baseline = false;
};

PreparedBaseline::PreparedBaseline() = default;
PreparedBaseline::~PreparedBaseline() = default;
PreparedBaseline::PreparedBaseline(PreparedBaseline &&) noexcept = default;
PreparedBaseline &PreparedBaseline::operator=(PreparedBaseline &&) noexcept =
    default;

namespace {

std::string ReadEnvVarUtf8(const wchar_t *name) {
  const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) {
    return {};
  }
  std::wstring buf(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, buf.data(), needed);
  if (written == 0 || written >= needed) {
    return {};
  }
  buf.resize(written);
  return fstest::core::WideToUtf8(buf);
}

int32_t ReadShardEnvVar(const wchar_t *name) {
  const std::string text = ReadEnvVarUtf8(name);
  if (text.empty()) {
    return -1;
  }
  int32_t value = -1;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size()) {
    return -1;
  }
  return value;
}

bool ValidateSingleTarget(const fstest::cli::BaselineManifest &manifest,
                          const std::string &manifest_path,
                          const std::string &target_name,
                          const std::unordered_set<std::string> &registered_ids,
                          std::size_t *concrete_targets,
                          std::size_t *total_entries,
                          std::set<std::string> *unique_ids) {
  const auto it = manifest.targets.find(target_name);
  if (it == manifest.targets.end()) {
    return true;
  }
  const fstest::cli::TargetDefinition &def = it->second;
  if (def.is_abstract) {
    for (const auto &[id, _] : def.xfails) {
      if (!registered_ids.contains(id)) {
        std::cerr << "Error: Abstract baseline target \"" << target_name
                  << "\" references unknown test ID: " << id << "\n";
        return false;
      }
    }
    return true;
  }

  ++(*concrete_targets);
  fstest::cli::ResolvedBaseline resolved;
  std::string err;
  if (!fstest::cli::ResolveBaselineFromLoadedManifest(
          manifest, manifest_path, target_name, /*os_build=*/0,
          /*target_arch=*/"x64", &resolved, &err)) {
    std::cerr << "Error: " << err << "\n";
    return false;
  }
  std::vector<std::string> unknown_ids;
  if (!fstest::cli::ValidateBaselineTestIds(resolved, registered_ids,
                                            /*allow_unknown=*/false,
                                            &unknown_ids, &err)) {
    std::cerr << "Error: " << err << "\n";
    return false;
  }
  *total_entries += resolved.all_entries.size();
  for (const auto &[id, _] : resolved.all_entries) {
    unique_ids->insert(id);
  }
  return true;
}

void PreRecordAndExcludeSkipCrash(const fstest::cli::ResolvedBaseline &resolved,
                                  fstest::cli::Scorecard *scorecard) {
  const std::string active_filter = ::testing::GTEST_FLAG(filter);
  std::set<std::string> skip_crash_ids;
  for (const auto &[test_id, entry] : resolved.active_entries) {
    if (entry.skip_crash) {
      skip_crash_ids.insert(test_id);
    }
  }
  if (skip_crash_ids.empty()) {
    return;
  }
  fstest::cli::ShardSpec shard;
  shard.total_shards = ReadShardEnvVar(L"GTEST_TOTAL_SHARDS");
  shard.shard_index = ReadShardEnvVar(L"GTEST_SHARD_INDEX");
  const int32_t repeat_count = ::testing::GTEST_FLAG(repeat);

  const std::vector<std::string> pre_record_ids =
      fstest::cli::SelectSkipCrashPreRecords(
          fstest::cli::CollectRegisteredTestIdsInOrder(
              ::testing::UnitTest::GetInstance()),
          skip_crash_ids, active_filter,
          GTEST_FLAG_GET(also_run_disabled_tests), shard);
  for (const std::string &test_id : pre_record_ids) {
    const fstest::cli::XfailEntry &entry = resolved.active_entries.at(test_id);
    const std::size_t dot = test_id.find('.');
    const std::string suite_name =
        (dot == std::string::npos) ? test_id : test_id.substr(0, dot);
    std::cout << "[  XFAIL ] " << test_id << " (0 ms) - [skip_crash] "
              << entry.reason << "\n";
    fstest::cli::TestRecord rec;
    rec.id = test_id;
    rec.domain = suite_name;
    rec.outcome = fstest::cli::TestOutcome::kXFail;
    rec.skip_crash = true;
    rec.xfail_reason = entry.reason;
    if (repeat_count > 1) {
      rec.iterations = static_cast<uint32_t>(repeat_count);
    }
    scorecard->RecordTest(std::move(rec));
  }
  std::cout.flush();
  const std::vector<std::string> exclude_ids(skip_crash_ids.begin(),
                                             skip_crash_ids.end());
  ::testing::GTEST_FLAG(filter) =
      fstest::cli::AppendNegativeGtestFilter(active_filter, exclude_ids);
}

fstest::cli::ScorecardMetadata BuildMetadata(
    const TestConfig &config, const fstest::core::OsInfo &os_info,
    const std::string &target_name, const std::string &target_arch,
    int exit_code, int64_t duration_ms) {
  fstest::cli::ScorecardMetadata meta;
  meta.mode = config.baseline_path.empty() ? "strict" : "baseline";
  meta.baseline_path = config.baseline_path;
  meta.target = target_name.empty() ? "dokan_driver" : target_name;
  meta.target_arch = target_arch;
  meta.xpass_policy = config.xpass_warn ? fstest::cli::XpassPolicy::kWarn
                                        : fstest::cli::XpassPolicy::kFail;
  meta.exit_code = exit_code;
  meta.duration_ms = duration_ms;
  meta.os.major = os_info.major;
  meta.os.minor = os_info.minor;
  meta.os.build = os_info.build;
  meta.os.ubr = os_info.ubr;
  meta.os.is_server = os_info.is_server;
  meta.os.host_arch =
      std::string(fstest::core::ArchToString(os_info.host_arch));
  meta.os.process_arch = target_arch;
  meta.os.is_elevated = os_info.is_elevated;
  meta.os.can_create_symlinks = os_info.can_create_symlinks;
  return meta;
}

bool WriteDriverScorecardJson(const std::string &file_path,
                              const fstest::cli::ScorecardMetadata &meta,
                              const fstest::cli::Scorecard &scorecard,
                              std::string *error_out) {
  try {
    const nlohmann::ordered_json base =
        fstest::cli::BuildScorecardJson(meta, scorecard);
    nlohmann::ordered_json report = nlohmann::ordered_json::object();
    report["schema_version"] = 1;
    report["suite"] = "dokan_driver_test";
    for (const auto &[key, value] : base.items()) {
      if (key != "schema_version") {
        report[key] = value;
      }
    }
    const std::string serialized = fstest::cli::SerializeJsonDeterministic(
        report, nlohmann::ordered_json::error_handler_t::replace);
    return fstest::cli::WriteTextFileUtf8(file_path, serialized, error_out);
  } catch (const std::exception &ex) {
    if (error_out != nullptr) {
      *error_out = ex.what();
    }
    return false;
  }
}

std::string FormatDriverScorecardTable(
    const fstest::cli::ScorecardMetadata &meta,
    const fstest::cli::Scorecard &scorecard) {
  std::string table = fstest::cli::FormatScorecardTable(meta, scorecard);
  constexpr std::string_view kOldTitle = "NTFS Conformance Scorecard";
  const std::size_t pos = table.find(kOldTitle);
  if (pos != std::string::npos) {
    table.replace(pos, kOldTitle.size(), "Dokan Driver Test Scorecard");
  }
  return table;
}

struct ListenerRestoreGuard {
  ::testing::TestEventListeners *listeners = nullptr;
  ::testing::TestEventListener *default_printer = nullptr;
  ::testing::TestEventListener *custom_listener = nullptr;

  ~ListenerRestoreGuard() {
    if (listeners == nullptr) {
      return;
    }
    if (custom_listener != nullptr) {
      delete listeners->Release(custom_listener);
    }
    if (default_printer != nullptr) {
      listeners->Append(default_printer);
    }
  }
};

}  // namespace

int RunValidateBaselineMode(const std::string &manifest_path) {
  fstest::cli::BaselineManifest manifest;
  std::string err;
  if (!fstest::cli::LoadBaselineManifestFile(manifest_path, &manifest, &err)) {
    std::cerr << "Error: " << err << "\n";
    return 2;
  }

  const std::unordered_set<std::string> registered_ids =
      fstest::cli::CollectRegisteredTestIds(::testing::UnitTest::GetInstance());
  std::size_t concrete_targets = 0;
  std::size_t total_entries = 0;
  std::set<std::string> unique_ids;
  for (const std::string &target_name : manifest.target_order) {
    if (!ValidateSingleTarget(manifest, manifest_path, target_name,
                              registered_ids, &concrete_targets, &total_entries,
                              &unique_ids)) {
      return 2;
    }
  }
  if (concrete_targets == 0) {
    std::cerr << "Error: Baseline manifest \"" << manifest_path
              << "\" contains no non-abstract targets\n";
    return 2;
  }
  std::cout << "Baseline valid: \"" << manifest_path << "\" ("
            << concrete_targets << " concrete target(s), " << total_entries
            << " total entries, " << unique_ids.size()
            << " unique test IDs verified against " << registered_ids.size()
            << " registered tests)\n";
  return 0;
}

bool PrepareBaselineRun(const TestConfig &config, PreparedBaseline *out,
                        std::string *error_out) {
  if (!config.baseline_path.empty() && GTEST_FLAG_GET(fail_fast)) {
    *error_out =
        "--gtest_fail_fast cannot be combined with --baseline (expected XFAIL "
        "results would abort remaining tests).";
    return false;
  }
  auto impl = std::make_unique<PreparedBaseline::Impl>();
  impl->os_info = fstest::core::GetOsInfo();
  impl->target_arch =
      std::string(fstest::core::ArchToString(impl->os_info.process_arch));
  if (!config.baseline_path.empty()) {
    if (!fstest::cli::LoadBaselineManifestFile(config.baseline_path,
                                               &impl->manifest, error_out) ||
        !fstest::cli::ResolveBaselineFromLoadedManifest(
            impl->manifest, config.baseline_path, config.target,
            impl->os_info.build, impl->target_arch, &impl->resolved,
            error_out)) {
      return false;
    }
    const std::unordered_set<std::string> registered_ids =
        fstest::cli::CollectRegisteredTestIds(
            ::testing::UnitTest::GetInstance());
    std::vector<std::string> unknown_ids;
    if (!fstest::cli::ValidateBaselineTestIds(impl->resolved, registered_ids,
                                              /*allow_unknown=*/false,
                                              &unknown_ids, error_out)) {
      return false;
    }
    impl->has_baseline = true;
  }
  PreparedBaseline result;
  result.impl_ = std::move(impl);
  *out = std::move(result);
  return true;
}

int RunWithBaselineAndScorecard(const TestConfig &config,
                                const PreparedBaseline &prepared) {
  const PreparedBaseline::Impl *state = prepared.impl();
  if (state == nullptr) {
    std::cerr << "Error: Baseline state was not initialized.\n";
    return 2;
  }
  const std::map<std::string, fstest::cli::XfailEntry> *active_xfails =
      state->has_baseline ? &state->resolved.active_entries : nullptr;

  fstest::cli::Scorecard scorecard;
  if (active_xfails != nullptr && ::testing::GTEST_FLAG(repeat) != 0) {
    PreRecordAndExcludeSkipCrash(state->resolved, &scorecard);
  }

  auto &listeners = ::testing::UnitTest::GetInstance()->listeners();
  auto *default_printer = listeners.Release(listeners.default_result_printer());
  auto *xfail_listener = new fstest::cli::XfailEventListener(
      &scorecard, active_xfails, config.verbose, &std::cout);
  listeners.Append(xfail_listener);

  const auto start_tp = std::chrono::steady_clock::now();
  int gtest_rc = 0;
  {
    ListenerRestoreGuard restore_guard{&listeners, default_printer,
                                       xfail_listener};
    gtest_rc = RUN_ALL_TESTS();
  }
  const int64_t elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start_tp)
          .count();

  const fstest::cli::XpassPolicy policy = config.xpass_warn
                                              ? fstest::cli::XpassPolicy::kWarn
                                              : fstest::cli::XpassPolicy::kFail;
  const fstest::cli::DomainCounts summary = scorecard.Summary();
  int exit_code = fstest::cli::ComputeExitCode(summary, policy);
  if (HasAbandonedMounts()) {
    std::fprintf(stderr,
                 "Failing run because one or more mounts were abandoned after "
                 "unmount timeout.\n");
    exit_code = 1;
  }
  if (HasHarnessLeaks()) {
    std::fprintf(stderr,
                 "Failing run because one or more workers, mount slots, or "
                 "async requests failed to drain and were abandoned.\n");
    exit_code = 1;
  }
  if (exit_code == 0 && gtest_rc != 0 && summary.xfail == 0) {
    exit_code = 1;
  }

  fstest::cli::ScorecardMetadata meta =
      BuildMetadata(config, state->os_info, state->resolved.target_name,
                    state->target_arch, exit_code, elapsed_ms);
  bool json_write_failed = false;
  if (!config.json_out_path.empty()) {
    std::string write_err;
    if (!WriteDriverScorecardJson(config.json_out_path, meta, scorecard,
                                  &write_err)) {
      std::cerr << "Error: Failed to write JSON scorecard to \""
                << config.json_out_path << "\": " << write_err << "\n";
      exit_code = 2;
      meta.exit_code = 2;
      json_write_failed = true;
    }
  }
  std::cout << FormatDriverScorecardTable(meta, scorecard);
  std::cout.flush();
  if (!json_write_failed && exit_code == 2 &&
      (summary.total == 0 || summary.skip == summary.total)) {
    std::cerr << "Error: Zero tests executed (total=" << summary.total
              << ", skip=" << summary.skip << "). Check --gtest_filter.\n";
  }
  return exit_code;
}

}  // namespace dokan_driver_test
