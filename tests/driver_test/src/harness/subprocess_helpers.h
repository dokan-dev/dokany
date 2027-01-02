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
#include "fstest/core/handle.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {

using SubprocessHelperFn =
    std::function<int(const std::vector<std::wstring> &args)>;

// Registers a named --helper=<name> entrypoint invoked when dokan_driver_test
// re-executes itself as an isolated child process.
void RegisterSubprocessHelper(std::wstring name, SubprocessHelperFn fn);

struct ScopedHelperRegistration {
  ScopedHelperRegistration(std::wstring name, SubprocessHelperFn fn) {
    RegisterSubprocessHelper(std::move(name), std::move(fn));
  }
};

// Dispatches --helper=<mode>. Returns exit code 2 if mode is unknown.
int RunSubprocessHelper(const std::wstring &mode,
                        const std::vector<std::wstring> &args);

// Builds a unique process-scoped kernel object name ("Local\dokan_dt_...").
std::wstring MakeUniqueKernelObjectName(std::wstring_view tag);

// Returns the full path of the current executable, or empty on failure.
std::wstring GetSelfExecutablePath();

// Quotes a single argument for Windows CommandLineToArgvW / MSVC CRT parsing.
std::wstring QuoteWindowsArg(std::wstring_view arg);

// Owns a child instance of dokan_driver_test.exe bound to a kill-on-close Job
// Object so test failures or aborts cannot orphan helper processes.
class ChildHelperProcess {
 public:
  ChildHelperProcess() = default;
  ~ChildHelperProcess();

  ChildHelperProcess(const ChildHelperProcess &) = delete;
  ChildHelperProcess &operator=(const ChildHelperProcess &) = delete;

  // When `inherit_handles` is non-empty, each handle must be a valid, distinct,
  // non-console handle with HANDLE_FLAG_INHERIT set; only those handles are
  // inherited (via PROC_THREAD_ATTRIBUTE_HANDLE_LIST) and child std handles are
  // cleared. When `initial_thread_token` is non-null, the child is started with
  // DETACHED_PROCESS and that impersonation token (TOKEN_IMPERSONATE, readable
  // with TOKEN_QUERY via OpenAsSelf=TRUE) is assigned to the suspended main
  // thread before ResumeThread and verified to stay >= SecurityImpersonation,
  // letting early loader initialization complete under heavily restricted
  // primary tokens without changing the child's primary token.
  bool Launch(std::wstring_view mode, const std::vector<std::wstring> &args,
              std::string *error_out, HANDLE token = nullptr,
              const std::vector<HANDLE> &inherit_handles = {},
              HANDLE initial_thread_token = nullptr);
  bool Wait(DWORD timeout_ms, DWORD *exit_code_out) const;
  bool Terminate(UINT exit_code, DWORD wait_timeout_ms);
  void Close() noexcept;

  HANDLE process_handle() const noexcept { return process_.get(); }
  DWORD pid() const noexcept { return pid_; }

 private:
  fstest::core::UniqueHandle job_;
  fstest::core::UniqueHandle process_;
  DWORD pid_ = 0;
};

// Reads the value of "--key=value" from helper argv; returns false if absent.
bool GetHelperArgValue(const std::vector<std::wstring> &args,
                       std::wstring_view key, std::wstring *value_out);

// Parses "--timeout-ms=<N>" from helper argv, clamped to [1000, 300000] ms.
DWORD ParseHelperTimeoutMs(const std::vector<std::wstring> &args,
                           DWORD fallback_ms) noexcept;

// Runs a console executable with combined stdout/stderr captured into
// `output_out`, enforcing a bounded wait of `timeout_ms`.
bool RunConsoleCommand(const std::wstring &exe, const std::wstring &cmdline,
                       DWORD timeout_ms, DWORD *exit_code_out,
                       std::string *output_out, std::string *error_out);

}  // namespace dokan_driver_test
