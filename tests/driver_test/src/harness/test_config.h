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

#pragma once

#include "harness/dokan_headers.h"

#include <string>
#include <vector>

namespace dokan_driver_test {

// Process-wide configuration populated from CLI flags prior to GTest init.
struct TestConfig {
  std::wstring dokan_dll_path;
  int iterations = 200;
  int churn_mounts = 3;
  int churn_rounds = 5;
  DWORD timeout_ms = 15000;
  DWORD negative_wait_ms = 250;
  std::wstring unprivileged_user;
  std::wstring unprivileged_password_env;
  int rename_iters = 50;
  std::string baseline_path;
  std::string target;
  std::string validate_baseline_path;
  std::string json_out_path;
  bool xpass_warn = false;
  bool verbose = false;
  std::wstring helper_mode;
  std::vector<std::wstring> helper_args;
};

// Reads the password referenced by config.unprivileged_password_env (never
// passed on the command line). Returns false if unset or empty.
bool ReadUnprivilegedPassword(const TestConfig &config,
                              std::wstring *password_out);

// Strips dokan_driver_test flags in place from argc/argv, leaving unrecognized
// arguments (such as --gtest_*) for GoogleTest. Returns false on invalid input.
bool ParseTestConfig(int *argc, char **argv, TestConfig *config,
                     std::string *error_out);

void SetTestConfig(TestConfig config);
const TestConfig &GetTestConfig() noexcept;

}  // namespace dokan_driver_test
