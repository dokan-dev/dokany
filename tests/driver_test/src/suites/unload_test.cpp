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

#include "harness/controllable_fs.h"
#include "harness/dokan_headers.h"
#include "harness/dokan_loader.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "harness/token_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>
#include <winsvc.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {
namespace {

constexpr wchar_t kDokanDriverServiceName[] = L"Dokan" DOKAN_MAJOR_API_VERSION;
constexpr DWORD kServiceStopTimeoutMs = 5000;
constexpr DWORD kServicePollIntervalMs = 50;

class ScopedScHandle {
 public:
  explicit ScopedScHandle(SC_HANDLE handle = nullptr) noexcept
      : handle_(handle) {}
  ~ScopedScHandle() { Reset(); }

  ScopedScHandle(const ScopedScHandle &) = delete;
  ScopedScHandle &operator=(const ScopedScHandle &) = delete;

  void Reset(SC_HANDLE next = nullptr) noexcept {
    if (handle_ != nullptr) {
      ::CloseServiceHandle(handle_);
    }
    handle_ = next;
  }

  SC_HANDLE get() const noexcept { return handle_; }
  bool valid() const noexcept { return handle_ != nullptr; }

 private:
  SC_HANDLE handle_ = nullptr;
};

bool OpenDokanDriverService(DWORD desired_access, ScopedScHandle *scm_out,
                            ScopedScHandle *svc_out, std::string *error_out) {
  error_out->clear();
  scm_out->Reset(::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm_out->valid()) {
    *error_out = "OpenSCManagerW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  svc_out->Reset(
      ::OpenServiceW(scm_out->get(), kDokanDriverServiceName, desired_access));
  if (!svc_out->valid()) {
    *error_out = "OpenServiceW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    scm_out->Reset();
    return false;
  }
  return true;
}

bool QueryDriverServiceState(DWORD *state_out, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(SERVICE_QUERY_STATUS, &scm, &svc, error_out)) {
    return false;
  }
  SERVICE_STATUS status{};
  if (::QueryServiceStatus(svc.get(), &status) == FALSE) {
    *error_out = "QueryServiceStatus failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *state_out = status.dwCurrentState;
  return true;
}

bool WaitForDriverServiceState(DWORD target_state, DWORD timeout_ms,
                               DWORD *last_state_out, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(SERVICE_QUERY_STATUS, &scm, &svc, error_out)) {
    return false;
  }
  const ULONGLONG start = ::GetTickCount64();
  DWORD last_state = 0;
  for (;;) {
    SERVICE_STATUS status{};
    if (::QueryServiceStatus(svc.get(), &status) == FALSE) {
      *error_out = "QueryServiceStatus failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    last_state = status.dwCurrentState;
    if (last_state_out != nullptr) {
      *last_state_out = last_state;
    }
    if (last_state == target_state) {
      return true;
    }
    if (::GetTickCount64() - start >= timeout_ms) {
      *error_out = "Timed out waiting for driver service state " +
                   std::to_string(target_state) + " (last state " +
                   std::to_string(last_state) + ")";
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

bool EnsureDriverServiceRunning(DWORD timeout_ms, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(SERVICE_QUERY_STATUS | SERVICE_START, &scm, &svc,
                              error_out)) {
    return false;
  }
  const ULONGLONG start = ::GetTickCount64();
  DWORD last_state = 0;
  for (;;) {
    SERVICE_STATUS status{};
    if (::QueryServiceStatus(svc.get(), &status) == FALSE) {
      *error_out = "QueryServiceStatus failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    last_state = status.dwCurrentState;
    if (last_state == SERVICE_RUNNING) {
      // ZwUnloadDriver leaves SCM reporting SERVICE_RUNNING until DokanUnload
      // returns, even after the global symbolic link is deleted or marked
      // delete-pending. Probe the control device so a draining driver is not
      // mistaken for a healthy running instance.
      auto probe = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
      if (probe.ok()) {
        return true;
      }
      if (probe.error != static_cast<DWORD>(ERROR_FILE_NOT_FOUND) &&
          probe.error != static_cast<DWORD>(ERROR_ACCESS_DENIED)) {
        *error_out = "OpenGlobalControlDevice probe failed: " +
                     fstest::core::FormatWin32Error(probe.error);
        return false;
      }
    }
    if (last_state == SERVICE_STOPPED &&
        ::StartServiceW(svc.get(), /*dwNumServiceArgs=*/0, nullptr) == FALSE) {
      const DWORD err = ::GetLastError();
      if (err != ERROR_SERVICE_ALREADY_RUNNING &&
          err != ERROR_SERVICE_START_HANG) {
        *error_out =
            "StartServiceW failed: " + fstest::core::FormatWin32Error(err);
        return false;
      }
    }
    if (::GetTickCount64() - start >= timeout_ms) {
      *error_out =
          "Timed out waiting for Dokan driver service to restart "
          "(last state " +
          std::to_string(last_state) + ")";
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

// Ensures the Dokan driver service is restarted on scope exit so an assertion
// failure while the driver is stopped cannot break subsequent tests. Declare
// before any raw global control handle so the handle closes before reload.
class ScopedDriverReloadGuard {
 public:
  explicit ScopedDriverReloadGuard(DWORD timeout_ms) noexcept
      : timeout_ms_(timeout_ms) {}

  ~ScopedDriverReloadGuard() {
    std::string error;
    if (!EnsureDriverServiceRunning(timeout_ms_, &error)) {
      std::fprintf(stderr, "[unload-test] failed to reload driver: %s\n",
                   error.c_str());
      ADD_FAILURE() << "Failed to reload Dokan driver during teardown: "
                    << error;
      RecordFatalTeardownFailure();
    }
  }

  ScopedDriverReloadGuard(const ScopedDriverReloadGuard &) = delete;
  ScopedDriverReloadGuard &operator=(const ScopedDriverReloadGuard &) = delete;

  bool ReloadNow(DWORD timeout_ms, std::string *error_out) const {
    return EnsureDriverServiceRunning(timeout_ms, error_out);
  }

 private:
  DWORD timeout_ms_ = 15000;
};

bool VerifyUnloadDeniedOnHandle(HANDLE global_handle, DWORD timeout_ms,
                                std::string *detail_out) {
  const FsctlOutcome outcome = SendFsctlBounded(
      global_handle, FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  if (outcome.timed_out) {
    *detail_out = "FSCTL_UNLOAD timed out";
    return false;
  }
  if (outcome.status != STATUS_ACCESS_DENIED) {
    *detail_out = "Expected STATUS_ACCESS_DENIED, got " +
                  fstest::core::FormatNtStatus(outcome.status);
    return false;
  }
  return true;
}

bool RunFltmcInstances(DWORD timeout_ms, DWORD *exit_code_out,
                       std::string *error_out) {
  error_out->clear();
  wchar_t sys_dir[MAX_PATH] = {};
  const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    *error_out = "GetSystemDirectoryW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::wstring cmd = L"\"";
  cmd.append(sys_dir, len);
  cmd.append(L"\\fltmc.exe\" instances");

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr,
                       /*bInheritHandles=*/FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi) == FALSE) {
    *error_out = "CreateProcessW(fltmc.exe instances) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle proc(pi.hProcess);
  fstest::core::UniqueHandle thread(pi.hThread);
  const DWORD wait_rc = ::WaitForSingleObject(proc.get(), timeout_ms);
  if (wait_rc != WAIT_OBJECT_0) {
    ::TerminateProcess(proc.get(), 1);
    *error_out = "Timed out waiting for fltmc.exe instances (wait_rc=" +
                 std::to_string(wait_rc) + ")";
    return false;
  }
  DWORD exit_code = 0;
  if (::GetExitCodeProcess(proc.get(), &exit_code) == FALSE) {
    *error_out = "GetExitCodeProcess(fltmc.exe) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *exit_code_out = exit_code;
  return true;
}

MountConfig MakeMountManagerJunctionConfig() {
  MountConfig cfg;
  cfg.kind = MountKind::kJunction;
  cfg.extra_options = DOKAN_OPTION_MOUNT_MANAGER;
  return cfg;
}

FsctlOutcome SendUnloadWithBusyRetry(HANDLE global_handle, DWORD timeout_ms) {
  const ULONGLONG start = ::GetTickCount64();
  for (;;) {
    const FsctlOutcome out = SendFsctlBounded(
        global_handle, FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
    if (out.timed_out || out.status != STATUS_DEVICE_BUSY ||
        ::GetTickCount64() - start >= timeout_ms) {
      return out;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

bool CallDriverUnloadWithBusyRetry(DWORD timeout_ms, DWORD *last_error_out) {
  const ULONGLONG start = ::GetTickCount64();
  for (;;) {
    ::SetLastError(ERROR_SUCCESS);
    if (GetDokanApi().DriverUnload() != FALSE) {
      *last_error_out = ERROR_SUCCESS;
      return true;
    }
    const DWORD err = ::GetLastError();
    if (err != static_cast<DWORD>(ERROR_BUSY) ||
        ::GetTickCount64() - start >= timeout_ms) {
      *last_error_out = err;
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

void VerifyFreshMountRoundTrip(DWORD timeout_ms,
                               const MountConfig &cfg = MountConfig{}) {
  auto fs = ControllableFs::Create(L"UnloadReload");
  fs->SeedFile(L"\\probe.txt", {'o', 'k'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  if (!WaitForDispatchReady(fs, mount, timeout_ms, &error)) {
    const DWORD attrs = ::GetFileAttributesW(mount.mount_point().c_str());
    const DWORD attrs_err =
        (attrs == INVALID_FILE_ATTRIBUTES) ? ::GetLastError() : ERROR_SUCCESS;
    const std::wstring diag_probe = mount.Path(L"probe.txt");
    fstest::core::UniqueHandle ph(::CreateFileW(
        diag_probe.c_str(), FILE_READ_ATTRIBUTES, fstest::core::kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    const DWORD probe_err = ph.valid() ? ERROR_SUCCESS : ::GetLastError();
    char attr_buf[128];
    std::snprintf(attr_buf, sizeof(attr_buf),
                  "attrs=0x%08lX(err=%lu) probe_err=%lu",
                  static_cast<unsigned long>(attrs),
                  static_cast<unsigned long>(attrs_err),
                  static_cast<unsigned long>(probe_err));
    FAIL() << error << " (vol_dev='"
           << fstest::core::WideToUtf8(mount.VolumeDevicePath()) << "' "
           << attr_buf << ")";
  }

  const std::wstring probe_path = mount.Path(L"probe.txt");
  fstest::core::UniqueHandle h(
      ::CreateFileW(probe_path.c_str(), GENERIC_READ, fstest::core::kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  char buf[8] = {};
  DWORD read_bytes = 0;
  ASSERT_NE(::ReadFile(h.get(), buf, sizeof(buf), &read_bytes, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(std::string_view(buf, read_bytes), "ok");
  h.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
}

TEST(UnloadSuite, UnprivilegedCallerDenied) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const HANDLE global_handle = global.value->get();

  fstest::core::UniqueHandle filtered;
  std::string error;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;
  RunImpersonatedCheck("filtered-admin", filtered.get(), /*is_primary=*/true,
                       timeout_ms,
                       [global_handle, timeout_ms](std::string *detail_out) {
                         return VerifyUnloadDeniedOnHandle(
                             global_handle, timeout_ms, detail_out);
                       });

  fstest::core::UniqueHandle low_il;
  ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
  RunImpersonatedCheck("low-integrity", low_il.get(), /*is_primary=*/true,
                       timeout_ms,
                       [global_handle, timeout_ms](std::string *detail_out) {
                         return VerifyUnloadDeniedOnHandle(
                             global_handle, timeout_ms, detail_out);
                       });

  global.value->reset();
  ULONG version = 0;
  ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
  EXPECT_EQ(version, kDefaultDriverVersion);
}

TEST(UnloadSuite, ActiveMountReturnsDeviceBusy) {
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto fs = ControllableFs::Create(L"UnloadBusyMount");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const FsctlOutcome outcome = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(outcome.timed_out);
  EXPECT_EQ(outcome.status, STATUS_DEVICE_BUSY)
      << fstest::core::FormatNtStatus(outcome.status);
  global.value->reset();

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().DriverUnload(), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_BUSY));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
}

TEST(UnloadSuite, ExtraControlHandleReturnsDeviceBusy) {
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto h1 = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(h1.ok()) << fstest::core::FormatWin32Error(h1.error);
  auto h2 = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(h2.ok()) << fstest::core::FormatWin32Error(h2.error);

  const FsctlOutcome outcome = SendFsctlBounded(
      h1.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(outcome.timed_out);
  EXPECT_EQ(outcome.status, STATUS_DEVICE_BUSY)
      << fstest::core::FormatNtStatus(outcome.status);

  h2.value->reset();
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().DriverUnload(), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_BUSY));

  h1.value->reset();
  ULONG version = 0;
  std::string error;
  ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
  EXPECT_EQ(version, kDefaultDriverVersion);
}

TEST(UnloadSuite, DoubleUnloadIdempotentAndRejectsEventStartThenReloads) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;

  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  const FsctlOutcome first =
      SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
  ASSERT_TRUE(first.succeeded_strict())
      << "timed_out=" << first.timed_out
      << " status=" << fstest::core::FormatNtStatus(first.status);

  const FsctlOutcome second = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(second.succeeded_strict())
      << "timed_out=" << second.timed_out
      << " status=" << fstest::core::FormatNtStatus(second.status);

  RawEventStartParams start_params;
  start_params.device_type = DOKAN_DISK_FILE_SYSTEM;
  start_params.mount_point = slot.mount_point();
  const std::vector<uint8_t> start_in = PackEventStart(start_params);
  EVENT_DRIVER_INFO start_reply{};
  const FsctlOutcome start_out =
      SendFsctlBounded(global.value->get(), FSCTL_EVENT_START, start_in.data(),
                       static_cast<ULONG>(start_in.size()), &start_reply,
                       sizeof(start_reply), timeout_ms);
  EXPECT_FALSE(start_out.timed_out);
  EXPECT_EQ(start_out.status, STATUS_DELETE_PENDING)
      << fstest::core::FormatNtStatus(start_out.status);

  auto reopen = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  EXPECT_FALSE(reopen.ok()) << "Global control device reopened after unload";
  if (!reopen.ok()) {
    const bool expected_err =
        reopen.error == static_cast<DWORD>(ERROR_FILE_NOT_FOUND) ||
        reopen.error == static_cast<DWORD>(ERROR_ACCESS_DENIED);
    EXPECT_TRUE(expected_err) << fstest::core::FormatWin32Error(reopen.error);
  }

  global.value->reset();

  DWORD last_state = 0;
  EXPECT_TRUE(WaitForDriverServiceState(SERVICE_STOPPED, kServiceStopTimeoutMs,
                                        &last_state, &error))
      << error;

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().DriverUnload(), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));

  DWORD fltmc_exit = 0;
  ASSERT_TRUE(RunFltmcInstances(timeout_ms, &fltmc_exit, &error)) << error;
  EXPECT_EQ(fltmc_exit, 0u);

  ASSERT_TRUE(reload_guard.ReloadNow(timeout_ms, &error)) << error;
  ULONG version = 0;
  ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
  EXPECT_EQ(version, kDefaultDriverVersion);

  slot.Release();
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshMountRoundTrip(timeout_ms, MakeMountManagerJunctionConfig()));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

TEST(UnloadSuite, DokanDriverUnloadStopsIdleDriverAndReloads) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  ScopedDriverReloadGuard reload_guard(timeout_ms);
  // Exercise a Mount Manager junction both before and immediately after reload
  // so the seeded MountId and Mount Manager removal path are verified even when
  // this test runs standalone.
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshMountRoundTrip(timeout_ms, MakeMountManagerJunctionConfig()));
  DWORD unload_error = ERROR_SUCCESS;
  ASSERT_TRUE(CallDriverUnloadWithBusyRetry(timeout_ms, &unload_error))
      << fstest::core::FormatWin32Error(unload_error);

  DWORD state = 0;
  std::string error;
  ASSERT_TRUE(QueryDriverServiceState(&state, &error)) << error;
  EXPECT_EQ(state, static_cast<DWORD>(SERVICE_STOPPED));

  ASSERT_TRUE(reload_guard.ReloadNow(timeout_ms, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshMountRoundTrip(timeout_ms, MakeMountManagerJunctionConfig()));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

}  // namespace
}  // namespace dokan_driver_test
