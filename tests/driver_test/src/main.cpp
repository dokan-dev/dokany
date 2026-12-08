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

#include "harness/dokan_loader.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/status.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

int wmain(int argc, wchar_t **argv) {
  // Keep output unbuffered so remote VM runners observe live test progress.
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::setvbuf(stderr, nullptr, _IONBF, 0);

  std::vector<std::string> utf8_storage;
  utf8_storage.reserve(static_cast<size_t>(argc));
  for (int i = 0; i < argc; ++i) {
    const std::wstring_view wide(argv[i] != nullptr ? argv[i] : L"");
    std::string utf8 = fstest::core::WideToUtf8(wide);
    if (!wide.empty() && utf8.empty()) {
      std::fprintf(stderr, "Argument error: argument %d is not valid UTF-16.\n",
                   i);
      return 2;
    }
    utf8_storage.push_back(std::move(utf8));
  }
  std::vector<char *> utf8_argv;
  utf8_argv.reserve(utf8_storage.size() + 1);
  for (std::string &arg : utf8_storage) {
    utf8_argv.push_back(arg.data());
  }
  utf8_argv.push_back(nullptr);
  int utf8_argc = argc;

  dokan_driver_test::TestConfig config;
  std::string error;
  if (!dokan_driver_test::ParseTestConfig(&utf8_argc, utf8_argv.data(), &config,
                                          &error)) {
    std::fprintf(stderr, "Argument error: %s\n", error.c_str());
    return 2;
  }

  if (!config.helper_mode.empty()) {
    const std::wstring mode = config.helper_mode;
    const auto helper_args = config.helper_args;
    dokan_driver_test::SetTestConfig(std::move(config));
    return dokan_driver_test::RunSubprocessHelper(mode, helper_args);
  }

  ::testing::InitGoogleTest(&utf8_argc, utf8_argv.data());
  if (utf8_argc > 1) {
    std::fprintf(stderr, "Argument error: unrecognized argument '%s'.\n",
                 utf8_argv[1]);
    return 2;
  }
  dokan_driver_test::SetTestConfig(std::move(config));
  if (::testing::GTEST_FLAG(list_tests)) {
    return RUN_ALL_TESTS();
  }

  dokan_driver_test::DokanRuntime runtime;
  if (!runtime.Initialize(dokan_driver_test::GetTestConfig().dokan_dll_path,
                          &error)) {
    std::fprintf(stderr, "Initialization error: %s\n", error.c_str());
    return 1;
  }
  std::printf("Loaded dokan3.dll from %s (lib=%lu, driver=%lu)\n",
              fstest::core::WideToUtf8(runtime.api().loaded_path).c_str(),
              runtime.api().Version(), runtime.api().DriverVersion());

  dokan_driver_test::SetDokanApi(&runtime.api());
  int rc = RUN_ALL_TESTS();
  dokan_driver_test::SetDokanApi(nullptr);
  if (rc == 0 && dokan_driver_test::HasAbandonedMounts()) {
    std::fprintf(stderr,
                 "Failing run because one or more mounts were abandoned after "
                 "unmount timeout.\n");
    rc = 1;
  }
  return rc;
}
