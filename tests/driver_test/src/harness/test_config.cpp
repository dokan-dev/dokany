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

#include "harness/test_config.h"

#include "fstest/core/status.h"

#include <charconv>
#include <cstdlib>
#include <string_view>

namespace dokan_driver_test {
namespace {

TestConfig g_config;

bool ParsePositiveInt(std::string_view text, int min_value, int max_value,
                      int *out) {
  int value = 0;
  const char *begin = text.data();
  const char *end = begin + text.size();
  const auto res = std::from_chars(begin, end, value);
  if (res.ec != std::errc{} || res.ptr != end || value < min_value ||
      value > max_value) {
    return false;
  }
  *out = value;
  return true;
}

bool TryStripPrefix(std::string_view arg, std::string_view prefix,
                    std::string_view *value_out) {
  if (!arg.starts_with(prefix)) {
    return false;
  }
  *value_out = arg.substr(prefix.size());
  return true;
}

bool ParseIntFlag(std::string_view arg, std::string_view prefix, int min_value,
                  int max_value, int *target, std::string *error_out) {
  std::string_view raw;
  if (!TryStripPrefix(arg, prefix, &raw)) {
    return false;
  }
  if (!ParsePositiveInt(raw, min_value, max_value, target)) {
    *error_out = "Invalid value for " + std::string(prefix) + std::string(raw);
  }
  return true;
}

bool ParseDwordFlag(std::string_view arg, std::string_view prefix,
                    int min_value, int max_value, DWORD *target,
                    std::string *error_out) {
  int parsed = 0;
  if (!ParseIntFlag(arg, prefix, min_value, max_value, &parsed, error_out)) {
    return false;
  }
  if (error_out->empty()) {
    *target = static_cast<DWORD>(parsed);
  }
  return true;
}

bool ParseWideFlag(std::string_view arg, std::string_view prefix,
                   std::wstring *target, std::string *error_out) {
  std::string_view raw;
  if (!TryStripPrefix(arg, prefix, &raw)) {
    return false;
  }
  if (!raw.empty()) {
    std::wstring wide = fstest::core::Utf8ToWide(raw);
    if (wide.empty()) {
      *error_out = "Invalid UTF-8 for " + std::string(prefix);
      return true;
    }
    *target = std::move(wide);
  } else {
    target->clear();
  }
  return true;
}

bool ParseNonEmptyUtf8Flag(std::string_view arg, std::string_view prefix,
                           std::string *target, std::string *error_out) {
  std::string_view raw;
  if (!TryStripPrefix(arg, prefix, &raw)) {
    return false;
  }
  if (raw.empty()) {
    *error_out = "Empty value for " + std::string(prefix);
    return true;
  }
  *target = std::string(raw);
  return true;
}

bool ParseXpassPolicyFlag(std::string_view arg, bool *xpass_warn,
                          std::string *error_out) {
  std::string_view raw;
  if (!TryStripPrefix(arg, "--xpass-policy=", &raw)) {
    return false;
  }
  if (raw == "fail") {
    *xpass_warn = false;
  } else if (raw == "warn") {
    *xpass_warn = true;
  } else {
    *error_out = "Invalid value for --xpass-policy=: '" + std::string(raw) +
                 "' (expected 'fail' or 'warn').";
  }
  return true;
}

bool ParseFlagValue(std::string_view arg, TestConfig *config,
                    std::string *error_out) {
  if (arg == "--verbose") {
    config->verbose = true;
    return true;
  }
  return ParseWideFlag(arg, "--dokan-dll=", &config->dokan_dll_path,
                       error_out) ||
         ParseIntFlag(arg, "--iterations=", 1, 100000, &config->iterations,
                      error_out) ||
         ParseIntFlag(arg, "--churn-mounts=", 1, 8, &config->churn_mounts,
                      error_out) ||
         ParseIntFlag(arg, "--churn-rounds=", 1, 1000, &config->churn_rounds,
                      error_out) ||
         ParseDwordFlag(arg, "--timeout-ms=", 1000, 300000, &config->timeout_ms,
                        error_out) ||
         ParseDwordFlag(arg, "--negative-wait-ms=", 10, 10000,
                        &config->negative_wait_ms, error_out) ||
         ParseWideFlag(arg, "--unprivileged-user=", &config->unprivileged_user,
                       error_out) ||
         ParseWideFlag(arg, "--unprivileged-password-env=",
                       &config->unprivileged_password_env, error_out) ||
         ParseIntFlag(arg, "--rename-iters=", 1, 10000, &config->rename_iters,
                      error_out) ||
         ParseNonEmptyUtf8Flag(arg, "--baseline=", &config->baseline_path,
                               error_out) ||
         ParseNonEmptyUtf8Flag(arg, "--target=", &config->target, error_out) ||
         ParseNonEmptyUtf8Flag(arg, "--validate-baseline=",
                               &config->validate_baseline_path, error_out) ||
         ParseNonEmptyUtf8Flag(arg, "--json-out=", &config->json_out_path,
                               error_out) ||
         ParseXpassPolicyFlag(arg, &config->xpass_warn, error_out) ||
         ParseWideFlag(arg, "--helper=", &config->helper_mode, error_out);
}

bool ValidateConfigCombinations(const TestConfig &config,
                                int non_validate_flag_count,
                                std::string *error_out) {
  if (!config.validate_baseline_path.empty()) {
    if (non_validate_flag_count > 0) {
      *error_out =
          "--validate-baseline cannot be combined with execution flags.";
      return false;
    }
    return true;
  }
  if (!config.target.empty() && config.baseline_path.empty()) {
    *error_out = "--target requires --baseline.";
    return false;
  }
  if (config.unprivileged_user.empty() !=
      config.unprivileged_password_env.empty()) {
    *error_out =
        "--unprivileged-user and --unprivileged-password-env must be provided "
        "together.";
    return false;
  }
  return true;
}

}  // namespace

bool ParseTestConfig(int *argc, char **argv, TestConfig *config,
                     std::string *error_out) {
  error_out->clear();
  int write_idx = 1;
  int non_validate_flag_count = 0;
  bool in_helper_mode = false;
  for (int i = 1; i < *argc; ++i) {
    const std::string_view arg(argv[i]);
    if (in_helper_mode) {
      std::wstring wide = fstest::core::Utf8ToWide(arg);
      if (!arg.empty() && wide.empty()) {
        *error_out = "Invalid UTF-8 in helper argument.";
        return false;
      }
      config->helper_args.push_back(std::move(wide));
      continue;
    }

    if (arg == "--helper=") {
      *error_out = "Empty value for --helper=.";
      return false;
    }
    const bool is_validate_flag = arg.starts_with("--validate-baseline=");
    const bool matched = ParseFlagValue(arg, config, error_out);
    if (!error_out->empty()) {
      return false;
    }
    if (matched) {
      if (!is_validate_flag) {
        ++non_validate_flag_count;
      }
      if (!config->helper_mode.empty()) {
        in_helper_mode = true;
      }
      continue;
    }
    ++non_validate_flag_count;
    argv[write_idx++] = argv[i];
  }
  argv[write_idx] = nullptr;
  *argc = write_idx;
  return ValidateConfigCombinations(*config, non_validate_flag_count,
                                    error_out);
}

bool ReadUnprivilegedPassword(const TestConfig &config,
                              std::wstring *password_out) {
  password_out->clear();
  if (config.unprivileged_password_env.empty()) {
    return false;
  }
  const DWORD needed = ::GetEnvironmentVariableW(
      config.unprivileged_password_env.c_str(), nullptr, 0);
  if (needed <= 1) {
    return false;
  }
  password_out->assign(needed, L'\0');
  const DWORD copied = ::GetEnvironmentVariableW(
      config.unprivileged_password_env.c_str(), password_out->data(), needed);
  if (copied == 0 || copied >= needed) {
    ::SecureZeroMemory(password_out->data(),
                       password_out->size() * sizeof(wchar_t));
    password_out->clear();
    return false;
  }
  password_out->resize(copied);
  return true;
}

void SetTestConfig(TestConfig config) { g_config = std::move(config); }

const TestConfig &GetTestConfig() noexcept { return g_config; }

}  // namespace dokan_driver_test
