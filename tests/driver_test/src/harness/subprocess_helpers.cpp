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

#include "harness/subprocess_helpers.h"

#include "harness/gate.h"
#include "harness/test_config.h"
#include "fstest/core/status.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <unordered_map>
#include <utility>

namespace dokan_driver_test {
namespace {

std::unordered_map<std::wstring, SubprocessHelperFn> &HelperRegistry() {
  static auto *registry =
      new std::unordered_map<std::wstring, SubprocessHelperFn>();
  return *registry;
}

fstest::core::UniqueHandle CreateKillOnCloseJob(std::string *error_out) {
  fstest::core::UniqueHandle job(::CreateJobObjectW(nullptr, nullptr));
  if (!job.valid()) {
    *error_out = "CreateJobObjectW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return {};
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
  info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (::SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                &info, sizeof(info)) == FALSE) {
    *error_out = "SetInformationJobObject failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return {};
  }
  return job;
}

struct EnvStringsDeleter {
  void operator()(wchar_t *block) const noexcept {
    if (block != nullptr) {
      ::FreeEnvironmentStringsW(block);
    }
  }
};

class ScopedHandleListAttr {
 public:
  ScopedHandleListAttr() = default;
  ~ScopedHandleListAttr() {
    if (initialized_) {
      ::DeleteProcThreadAttributeList(get());
    }
  }

  ScopedHandleListAttr(const ScopedHandleListAttr &) = delete;
  ScopedHandleListAttr &operator=(const ScopedHandleListAttr &) = delete;

  bool Init(const std::vector<HANDLE> &handles, std::string *error_out) {
    handles_ = handles;
    SIZE_T size = 0;
    if (::InitializeProcThreadAttributeList(nullptr, 1, 0, &size) == FALSE &&
        ::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
      *error_out = "InitializeProcThreadAttributeList(size) failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    if (size == 0) {
      *error_out = "InitializeProcThreadAttributeList returned size 0";
      return false;
    }
    storage_.assign(size, 0u);
    if (::InitializeProcThreadAttributeList(get(), 1, 0, &size) == FALSE) {
      *error_out = "InitializeProcThreadAttributeList failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    initialized_ = true;
    if (::UpdateProcThreadAttribute(
            get(), 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles_.data(),
            handles_.size() * sizeof(HANDLE), nullptr, nullptr) == FALSE) {
      *error_out = "UpdateProcThreadAttribute(HANDLE_LIST) failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    return true;
  }

  LPPROC_THREAD_ATTRIBUTE_LIST get() noexcept {
    return storage_.empty() ? nullptr
                            : reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
                                  storage_.data());
  }

 private:
  std::vector<HANDLE> handles_;
  std::vector<uint8_t> storage_;
  bool initialized_ = false;
};

bool AssignInitialThreadToken(HANDLE thread, HANDLE impersonation_token,
                              std::string *error_out) {
  HANDLE thread_handle = thread;
  if (::SetThreadToken(&thread_handle, impersonation_token) == FALSE) {
    *error_out = "SetThreadToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  HANDLE applied_raw = nullptr;
  if (::OpenThreadToken(thread, TOKEN_QUERY, /*OpenAsSelf=*/TRUE,
                        &applied_raw) == FALSE) {
    *error_out = "OpenThreadToken(initial) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle applied(applied_raw);
  SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
  DWORD returned = 0;
  if (::GetTokenInformation(applied.get(), TokenImpersonationLevel, &level,
                            sizeof(level), &returned) == FALSE) {
    *error_out = "GetTokenInformation(TokenImpersonationLevel) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (level < SecurityImpersonation) {
    *error_out = "SetThreadToken downgraded initial thread token to level " +
                 std::to_string(static_cast<DWORD>(level));
    return false;
  }
  return true;
}

// Copies the current Unicode environment block while omitting `excluded_name`
// (case-insensitive ordinal match), avoiding USERENV.dll imports.
bool BuildFilteredEnvironmentBlock(std::wstring_view excluded_name,
                                   std::vector<wchar_t> *block_out,
                                   std::string *error_out) {
  block_out->clear();
  std::unique_ptr<wchar_t, EnvStringsDeleter> raw(::GetEnvironmentStringsW());
  if (raw == nullptr) {
    *error_out = "GetEnvironmentStringsW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const wchar_t *cursor = raw.get();
  while (*cursor != L'\0') {
    const size_t len = std::wcslen(cursor);
    const std::wstring_view entry(cursor, len);
    const size_t search_from = entry.starts_with(L'=') ? 1u : 0u;
    const size_t eq = entry.find(L'=', search_from);
    const bool skip =
        (eq != std::wstring_view::npos && eq == excluded_name.size() &&
         ::CompareStringOrdinal(entry.data(), static_cast<int>(eq),
                                excluded_name.data(),
                                static_cast<int>(excluded_name.size()),
                                /*bIgnoreCase=*/TRUE) == CSTR_EQUAL);
    if (!skip) {
      block_out->insert(block_out->end(), cursor, cursor + len + 1);
    }
    cursor += len + 1;
  }
  if (block_out->empty()) {
    block_out->push_back(L'\0');
  }
  block_out->push_back(L'\0');
  return true;
}

}  // namespace

void RegisterSubprocessHelper(std::wstring name, SubprocessHelperFn fn) {
  HelperRegistry()[std::move(name)] = std::move(fn);
}

int RunSubprocessHelper(const std::wstring &mode,
                        const std::vector<std::wstring> &args) {
  const auto &registry = HelperRegistry();
  const auto it = registry.find(mode);
  if (it == registry.end()) {
    std::fprintf(stderr, "Unknown --helper mode: %s\n",
                 fstest::core::WideToUtf8(mode).c_str());
    return 2;
  }
  return it->second(args);
}

std::wstring MakeUniqueKernelObjectName(std::wstring_view tag) {
  static std::atomic<uint64_t> counter{0};
  const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return L"Local\\dokan_dt_" + std::to_wstring(::GetCurrentProcessId()) + L"_" +
         std::to_wstring(seq) + L"_" + std::wstring(tag);
}

std::wstring GetSelfExecutablePath() {
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(),
                                           static_cast<DWORD>(buf.size()));
    if (len == 0) {
      return {};
    }
    if (len < buf.size()) {
      buf.resize(len);
      return buf;
    }
    buf.resize(buf.size() * 2);
  }
}

std::wstring QuoteWindowsArg(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring_view::npos) {
    return std::wstring(arg);
  }
  std::wstring out(1, L'"');
  size_t backslashes = 0;
  for (wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      out.append(backslashes, L'\\');
      out.push_back(ch);
      backslashes = 0;
    }
  }
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

ChildHelperProcess::~ChildHelperProcess() { Close(); }

bool ChildHelperProcess::Launch(std::wstring_view mode,
                                const std::vector<std::wstring> &args,
                                std::string *error_out, HANDLE token,
                                const std::vector<HANDLE> &inherit_handles,
                                HANDLE initial_thread_token) {
  Close();
  const std::wstring exe = GetSelfExecutablePath();
  if (exe.empty()) {
    *error_out = "GetModuleFileNameW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle job = CreateKillOnCloseJob(error_out);
  if (!job.valid()) {
    return false;
  }

  std::wstring cmdline = QuoteWindowsArg(exe);
  cmdline += L" ";
  cmdline += QuoteWindowsArg(L"--helper=" + std::wstring(mode));
  for (const auto &arg : args) {
    cmdline += L" ";
    cmdline += QuoteWindowsArg(arg);
  }
  std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
  mutable_cmd.push_back(L'\0');

  std::vector<wchar_t> filtered_env;
  LPVOID env_ptr = nullptr;
  const std::wstring &secret_env = GetTestConfig().unprivileged_password_env;
  if (token != nullptr && !secret_env.empty()) {
    if (!BuildFilteredEnvironmentBlock(secret_env, &filtered_env, error_out)) {
      return false;
    }
    env_ptr = filtered_env.data();
  }

  STARTUPINFOEXW si_ex{};
  si_ex.StartupInfo.cb = sizeof(STARTUPINFOW);
  DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
  BOOL inherit = FALSE;
  ScopedHandleListAttr handle_attr;
  if (!inherit_handles.empty()) {
    if (!handle_attr.Init(inherit_handles, error_out)) {
      return false;
    }
    si_ex.StartupInfo.cb = sizeof(si_ex);
    si_ex.lpAttributeList = handle_attr.get();
    // Avoid propagating uninherited parent redirected std handle values into
    // the child's process parameters when restricting handle inheritance.
    si_ex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si_ex.StartupInfo.hStdInput = nullptr;
    si_ex.StartupInfo.hStdOutput = nullptr;
    si_ex.StartupInfo.hStdError = nullptr;
    flags |= EXTENDED_STARTUPINFO_PRESENT;
    inherit = TRUE;
  }
  if (initial_thread_token != nullptr) {
    // Skip console attachment during early loader startup for restricted
    // primary tokens (such as WRITE_RESTRICTED with empty SidsToRestrict on
    // Windows Server 2016/2019).
    flags |= DETACHED_PROCESS;
  }
  PROCESS_INFORMATION pi{};
  const BOOL ok =
      (token != nullptr)
          ? ::CreateProcessAsUserW(token, exe.c_str(), mutable_cmd.data(),
                                   nullptr, nullptr, inherit, flags, env_ptr,
                                   nullptr, &si_ex.StartupInfo, &pi)
          : ::CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr, nullptr,
                             inherit, flags, nullptr, nullptr,
                             &si_ex.StartupInfo, &pi);
  if (ok == FALSE) {
    *error_out = "Failed to spawn helper process: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }

  fstest::core::UniqueHandle proc(pi.hProcess);
  fstest::core::UniqueHandle thread(pi.hThread);
  if (::AssignProcessToJobObject(job.get(), proc.get()) == FALSE) {
    const DWORD err = ::GetLastError();
    ::TerminateProcess(proc.get(), 1);
    *error_out = "AssignProcessToJobObject failed: " +
                 fstest::core::FormatWin32Error(err);
    return false;
  }
  if (initial_thread_token != nullptr &&
      !AssignInitialThreadToken(thread.get(), initial_thread_token,
                                error_out)) {
    ::TerminateProcess(proc.get(), 1);
    return false;
  }
  if (::ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
    const DWORD err = ::GetLastError();
    ::TerminateProcess(proc.get(), 1);
    *error_out = "ResumeThread failed: " + fstest::core::FormatWin32Error(err);
    return false;
  }

  job_ = std::move(job);
  process_ = std::move(proc);
  pid_ = pi.dwProcessId;
  return true;
}

bool ChildHelperProcess::Wait(DWORD timeout_ms, DWORD *exit_code_out) const {
  if (!process_.valid()) {
    return false;
  }
  if (::WaitForSingleObject(process_.get(), timeout_ms) != WAIT_OBJECT_0) {
    return false;
  }
  if (exit_code_out != nullptr &&
      ::GetExitCodeProcess(process_.get(), exit_code_out) == FALSE) {
    return false;
  }
  return true;
}

bool ChildHelperProcess::Terminate(UINT exit_code, DWORD wait_timeout_ms) {
  if (!process_.valid()) {
    return true;
  }
  ::SetLastError(ERROR_SUCCESS);
  if (::TerminateProcess(process_.get(), exit_code) == FALSE) {
    return false;
  }
  return ::WaitForSingleObject(process_.get(), wait_timeout_ms) ==
         WAIT_OBJECT_0;
}

void ChildHelperProcess::Close() noexcept {
  if (process_.valid()) {
    if (::WaitForSingleObject(process_.get(), 0) != WAIT_OBJECT_0) {
      ::TerminateProcess(process_.get(), 1);
      ::WaitForSingleObject(process_.get(), 5000);
    }
    process_.reset();
  }
  job_.reset();
  pid_ = 0;
}

bool GetHelperArgValue(const std::vector<std::wstring> &args,
                       std::wstring_view key, std::wstring *value_out) {
  const std::wstring prefix = L"--" + std::wstring(key) + L"=";
  for (const auto &arg : args) {
    if (arg.starts_with(prefix)) {
      *value_out = arg.substr(prefix.size());
      return true;
    }
  }
  return false;
}

DWORD ParseHelperTimeoutMs(const std::vector<std::wstring> &args,
                           DWORD fallback_ms) noexcept {
  constexpr std::wstring_view kPrefix = L"--timeout-ms=";
  std::wstring_view raw;
  for (const auto &arg : args) {
    const std::wstring_view view(arg);
    if (view.starts_with(kPrefix)) {
      raw = view.substr(kPrefix.size());
      break;
    }
  }
  if (raw.empty()) {
    return fallback_ms;
  }
  uint64_t val = 0;
  for (const wchar_t ch : raw) {
    if (ch < L'0' || ch > L'9') {
      return fallback_ms;
    }
    val = val * 10u + static_cast<uint64_t>(ch - L'0');
    if (val > 300000u) {
      return 300000u;
    }
  }
  return static_cast<DWORD>(std::max<uint64_t>(val, 1000u));
}

bool RunConsoleCommand(const std::wstring &exe, const std::wstring &cmdline,
                       DWORD timeout_ms, DWORD *exit_code_out,
                       std::string *output_out, std::string *error_out) {
  error_out->clear();
  output_out->clear();
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE raw_read = INVALID_HANDLE_VALUE;
  HANDLE raw_write = INVALID_HANDLE_VALUE;
  if (::CreatePipe(&raw_read, &raw_write, &sa, 0) == FALSE) {
    *error_out = "CreatePipe failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  auto pipe_read = std::make_shared<fstest::core::UniqueHandle>(raw_read);
  fstest::core::UniqueHandle pipe_write(raw_write);
  if (::SetHandleInformation(pipe_read->get(), HANDLE_FLAG_INHERIT, 0) ==
      FALSE) {
    *error_out = "SetHandleInformation failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = pipe_write.get();
  si.hStdError = pipe_write.get();
  si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);

  std::wstring mutable_cmd = cmdline;
  PROCESS_INFORMATION pi{};
  if (::CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr, nullptr,
                       /*bInheritHandles=*/TRUE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi) == FALSE) {
    *error_out = "CreateProcessW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle proc(pi.hProcess);
  fstest::core::UniqueHandle thread(pi.hThread);
  pipe_write.reset();

  auto buf = std::make_shared<std::string>();
  constexpr DWORD kPipeDrainTimeoutMs = 5000;
  ScopedWorker reader(kPipeDrainTimeoutMs);
  if (!reader.Start([pipe_read, buf] {
        char chunk[1024];
        DWORD got = 0;
        while (::ReadFile(pipe_read->get(), chunk, sizeof(chunk), &got,
                          nullptr) != FALSE &&
               got > 0) {
          buf->append(chunk, chunk + got);
        }
      })) {
    ::TerminateProcess(proc.get(), 1u);
    static_cast<void>(::WaitForSingleObject(proc.get(), kPipeDrainTimeoutMs));
    *error_out = "Failed to start pipe reader";
    return false;
  }

  const DWORD wait_rc = ::WaitForSingleObject(proc.get(), timeout_ms);
  if (wait_rc != WAIT_OBJECT_0) {
    const DWORD wait_err = (wait_rc == WAIT_FAILED) ? ::GetLastError() : 0u;
    ::TerminateProcess(proc.get(), 1u);
    static_cast<void>(::WaitForSingleObject(proc.get(), kPipeDrainTimeoutMs));
    if (wait_rc == WAIT_TIMEOUT) {
      *error_out = "Command timed out";
    } else if (wait_rc == WAIT_FAILED) {
      *error_out = "WaitForSingleObject failed: " +
                   fstest::core::FormatWin32Error(wait_err);
    } else {
      *error_out = "WaitForSingleObject returned unexpected result " +
                   std::to_string(wait_rc);
    }
    return false;
  }
  DWORD code = 0;
  if (::GetExitCodeProcess(proc.get(), &code) == FALSE) {
    *error_out = "GetExitCodeProcess failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (!reader.Join(kPipeDrainTimeoutMs)) {
    *error_out = "Pipe reader timed out";
    return false;
  }
  *exit_code_out = code;
  *output_out = *buf;
  return true;
}

}  // namespace dokan_driver_test
