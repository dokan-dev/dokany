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

}  // namespace

bool ParseTestConfig(int *argc, char **argv, TestConfig *config,
                     std::string *error_out) {
  error_out->clear();
  int write_idx = 1;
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
    const bool matched =
        ParseWideFlag(arg, "--dokan-dll=", &config->dokan_dll_path,
                      error_out) ||
        ParseDwordFlag(arg, "--timeout-ms=", 1000, 300000, &config->timeout_ms,
                       error_out) ||
        ParseWideFlag(arg, "--helper=", &config->helper_mode, error_out);
    if (!error_out->empty()) {
      return false;
    }
    if (matched) {
      if (!config->helper_mode.empty()) {
        in_helper_mode = true;
      }
      continue;
    }
    argv[write_idx++] = argv[i];
  }
  argv[write_idx] = nullptr;
  *argc = write_idx;
  return true;
}

void SetTestConfig(TestConfig config) { g_config = std::move(config); }

const TestConfig &GetTestConfig() noexcept { return g_config; }

}  // namespace dokan_driver_test
