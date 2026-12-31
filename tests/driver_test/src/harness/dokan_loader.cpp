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

#include "harness/test_config.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/suite/test_metadata.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

namespace dokan_driver_test {
namespace {

const DokanApi *g_dokan_api = nullptr;
std::atomic<bool> g_has_abandoned_mounts{false};
std::atomic<bool> g_has_harness_leaks{false};

void RecordFatalProperty(const char *key) noexcept {
  if (!IsRunningGtestCase()) {
    return;
  }
  try {
    ::testing::Test::RecordProperty(key, "1");
  } catch (...) {
  }
}

template <typename Fn>
bool LoadExport(HMODULE module, const char *name, Fn *out,
                std::string *error_out) {
  const FARPROC proc = ::GetProcAddress(module, name);
  if (proc == nullptr) {
    *error_out = std::string("Missing export '") + name + "' in dokan3.dll: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  static_assert(sizeof(Fn) == sizeof(FARPROC));
  std::memcpy(out, &proc, sizeof(Fn));
  return true;
}

std::wstring GetEnvWide(const wchar_t *name) {
  const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) {
    return {};
  }
  std::wstring value(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, value.data(), needed);
  if (written == 0 || written >= needed) {
    return {};
  }
  value.resize(written);
  return value;
}

std::wstring GetExecutableDir() {
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(),
                                           static_cast<DWORD>(buf.size()));
    if (len == 0) {
      return {};
    }
    if (len < buf.size()) {
      buf.resize(len);
      const size_t slash = buf.find_last_of(L"\\/");
      return (slash == std::wstring::npos) ? std::wstring()
                                           : buf.substr(0, slash);
    }
    buf.resize(buf.size() * 2);
  }
}

std::wstring ResolveFullPath(const std::wstring &path) {
  const DWORD needed = ::GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  if (needed == 0) {
    return path;
  }
  std::wstring resolved(needed, L'\0');
  const DWORD written =
      ::GetFullPathNameW(path.c_str(), needed, resolved.data(), nullptr);
  if (written == 0 || written >= needed) {
    return path;
  }
  resolved.resize(written);
  return resolved;
}

std::vector<std::wstring> BuildCandidatePaths(
    const std::wstring &override_path) {
  std::vector<std::wstring> candidates;
  if (!override_path.empty()) {
    candidates.push_back(ResolveFullPath(override_path));
    return candidates;
  }
  const std::wstring env_root = GetEnvWide(L"DokanLibrary3");
  if (!env_root.empty()) {
    candidates.push_back(fstest::core::JoinPath(env_root, L"dokan3.dll"));
  }
  const std::wstring exe_dir = GetExecutableDir();
  if (!exe_dir.empty()) {
    candidates.push_back(fstest::core::JoinPath(exe_dir, L"dokan3.dll"));
  }
  return candidates;
}

bool BindExports(HMODULE module, DokanApi *api, std::string *error_out) {
  return LoadExport(module, "DokanInit", &api->Init, error_out) &&
         LoadExport(module, "DokanShutdown", &api->Shutdown, error_out) &&
         LoadExport(module, "DokanCreateFileSystem", &api->CreateFileSystem,
                    error_out) &&
         LoadExport(module, "DokanGetActiveFeatures", &api->GetActiveFeatures,
                    error_out) &&
         LoadExport(module, "DokanIsFileSystemRunning",
                    &api->IsFileSystemRunning, error_out) &&
         LoadExport(module, "DokanWaitForFileSystemClosed",
                    &api->WaitForFileSystemClosed, error_out) &&
         LoadExport(module, "DokanCloseHandle", &api->CloseHandle, error_out) &&
         LoadExport(module, "DokanRemoveMountPoint", &api->RemoveMountPoint,
                    error_out) &&
         LoadExport(module, "DokanGetMountPointList", &api->GetMountPointList,
                    error_out) &&
         LoadExport(module, "DokanReleaseMountPointList",
                    &api->ReleaseMountPointList, error_out) &&
         LoadExport(module, "DokanResetTimeout", &api->ResetTimeout,
                    error_out) &&
         LoadExport(module, "DokanOpenRequestorToken", &api->OpenRequestorToken,
                    error_out) &&
         LoadExport(module, "DokanNotifyCreate", &api->NotifyCreate,
                    error_out) &&
         LoadExport(module, "DokanNotifyDelete", &api->NotifyDelete,
                    error_out) &&
         LoadExport(module, "DokanNotifyUpdate", &api->NotifyUpdate,
                    error_out) &&
         LoadExport(module, "DokanNotifyXAttrUpdate", &api->NotifyXAttrUpdate,
                    error_out) &&
         LoadExport(module, "DokanNotifyRename", &api->NotifyRename,
                    error_out) &&
         LoadExport(module, "DokanVersion", &api->Version, error_out) &&
         LoadExport(module, "DokanDriverVersion", &api->DriverVersion,
                    error_out) &&
         LoadExport(module, "DokanMapKernelToUserCreateFileFlags",
                    &api->MapKernelToUserCreateFileFlags, error_out) &&
         LoadExport(module, "DokanNtStatusFromWin32", &api->NtStatusFromWin32,
                    error_out) &&
         LoadExport(module, "DokanDriverUnload", &api->DriverUnload, error_out);
}

}  // namespace

DokanRuntime::~DokanRuntime() { Shutdown(); }

bool DokanRuntime::Initialize(const std::wstring &override_path,
                              std::string *error_out) {
  Shutdown();
  const auto candidates = BuildCandidatePaths(override_path);
  HMODULE module = nullptr;
  std::wstring loaded_path;
  std::string attempts;
  for (const auto &raw_path : candidates) {
    const std::wstring path = ResolveFullPath(raw_path);
    module =
        ::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (module != nullptr) {
      loaded_path = path;
      break;
    }
    const DWORD err = ::GetLastError();
    if (!attempts.empty()) {
      attempts += "; ";
    }
    attempts += fstest::core::WideToUtf8(path) + " (" +
                fstest::core::FormatWin32Error(err) + ")";
  }
  if (module == nullptr) {
    *error_out = "Failed to load dokan3.dll. Tried: " +
                 (attempts.empty() ? std::string("<none>") : attempts);
    return false;
  }

  DokanApi loaded{};
  loaded.module = module;
  loaded.loaded_path = std::move(loaded_path);
  if (!BindExports(module, &loaded, error_out)) {
    ::FreeLibrary(module);
    return false;
  }
  const int init_rc = loaded.Init(nullptr);
  if (init_rc != DOKAN_SUCCESS) {
    const DWORD err = ::GetLastError();
    *error_out = "DokanInit(nullptr) failed with status " +
                 std::to_string(init_rc) + ": " +
                 fstest::core::FormatWin32Error(err);
    ::FreeLibrary(module);
    return false;
  }
  api_ = std::move(loaded);
  initialized_ = true;
  return true;
}

void DokanRuntime::Shutdown() noexcept {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    std::fprintf(stderr,
                 "[DokanRuntime] Skipping DokanShutdown() and FreeLibrary() "
                 "because a mount, worker, or async request was abandoned.\n");
    initialized_ = false;
    api_ = DokanApi{};
    return;
  }
  if (initialized_ && api_.Shutdown != nullptr) {
    const int shutdown_rc = api_.Shutdown();
    if (shutdown_rc != DOKAN_SUCCESS) {
      std::fprintf(stderr,
                   "[DokanRuntime] DokanShutdown() failed with status %d "
                   "(error %lu).\n",
                   shutdown_rc, ::GetLastError());
    }
  }
  initialized_ = false;
  if (api_.module != nullptr) {
    ::FreeLibrary(api_.module);
  }
  api_ = DokanApi{};
}

const DokanApi &GetDokanApi() noexcept {
  static const DokanApi kEmpty{};
  return g_dokan_api != nullptr ? *g_dokan_api : kEmpty;
}

void SetDokanApi(const DokanApi *api) noexcept { g_dokan_api = api; }

void MarkMountAbandoned() noexcept {
  g_has_abandoned_mounts.store(true, std::memory_order_release);
}

bool HasAbandonedMounts() noexcept {
  return g_has_abandoned_mounts.load(std::memory_order_acquire);
}

void MarkHarnessLeaked() noexcept {
  g_has_harness_leaks.store(true, std::memory_order_release);
}

bool HasHarnessLeaks() noexcept {
  return g_has_harness_leaks.load(std::memory_order_acquire);
}

bool IsRunningGtestCase() noexcept {
  if (!GetTestConfig().helper_mode.empty()) {
    return false;
  }
  try {
    const ::testing::UnitTest *ut = ::testing::UnitTest::GetInstance();
    return ut != nullptr && ut->current_test_info() != nullptr;
  } catch (...) {
    return false;
  }
}

void RecordFatalSetupFailure() noexcept {
  RecordFatalProperty(fstest::kFatalSetupProperty);
}

void RecordFatalTeardownFailure() noexcept {
  RecordFatalProperty(fstest::kFatalTeardownProperty);
}

}  // namespace dokan_driver_test
