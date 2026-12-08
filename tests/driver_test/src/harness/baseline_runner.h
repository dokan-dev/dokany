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

#include "harness/test_config.h"

#include <memory>
#include <string>

namespace dokan_driver_test {

// Pre-validated baseline manifest and resolved target state, loaded prior to
// initializing dokan3.dll so CLI/baseline errors consistently return exit 2.
class PreparedBaseline {
 public:
  PreparedBaseline();
  ~PreparedBaseline();
  PreparedBaseline(PreparedBaseline &&) noexcept;
  PreparedBaseline &operator=(PreparedBaseline &&) noexcept;

  PreparedBaseline(const PreparedBaseline &) = delete;
  PreparedBaseline &operator=(const PreparedBaseline &) = delete;

  struct Impl;
  const Impl *impl() const noexcept { return impl_.get(); }
  Impl *impl() noexcept { return impl_.get(); }

 private:
  friend bool PrepareBaselineRun(const TestConfig &config,
                                 PreparedBaseline *out, std::string *error_out);
  std::unique_ptr<Impl> impl_;
};

// Validates a schema_version 1 driver-test baseline manifest against every
// compiled GoogleTest test ID. Returns 0 when valid, 2 on error.
int RunValidateBaselineMode(const std::string &manifest_path);

// Loads, resolves, and validates any configured --baseline manifest and checks
// incompatible GTest flags (such as --gtest_fail_fast with --baseline).
// Returns false on error with a human-readable message in *error_out.
bool PrepareBaselineRun(const TestConfig &config, PreparedBaseline *out,
                        std::string *error_out);

// Runs GoogleTest with optional JSON baseline classification, skip_crash
// exclusion, XPASS exit-3 enforcement, and structured JSON scorecard output.
// Returns 0 (pass), 1 (regression or abandoned mount), 2 (configuration,
// write, or zero-executed error), or 3 (disallowed XPASS under
// --xpass-policy=fail).
int RunWithBaselineAndScorecard(const TestConfig &config,
                                const PreparedBaseline &prepared);

}  // namespace dokan_driver_test
