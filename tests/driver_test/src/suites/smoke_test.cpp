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
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/path.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "sys/core/path_rules.h"
#include "sys/public.h"

#include "dokan/dokanc.h"

#include <winsock2.h>
#include <mswsock.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace dokan_driver_test {
namespace {

int RunSignalEventHelper(const std::vector<std::wstring> &args) {
  std::wstring event_name;
  if (!GetHelperArgValue(args, L"ready-event", &event_name)) {
    return 10;
  }
  fstest::core::UniqueHandle event(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, event_name.c_str()));
  if (!event.valid()) {
    return 11;
  }
  return (::SetEvent(event.get()) != FALSE) ? 0 : 12;
}

const ScopedHelperRegistration kRegisterSignalEvent(L"signal-event",
                                                    &RunSignalEventHelper);

TEST(HarnessSmokeTest, MountGateRoundTripAndMetrics) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ULONG raw_version = 0;
  std::string error;
  ASSERT_TRUE(QueryDriverVersionRaw(&raw_version, timeout_ms, &error)) << error;
  EXPECT_EQ(raw_version, static_cast<ULONG>(DOKAN_DRIVER_VERSION));
  EXPECT_EQ(raw_version, GetDokanApi().DriverVersion());

  auto fs = ControllableFs::Create();
  const std::vector<uint8_t> payload = {'d', 'o', 'k', 'a', 'n', '3'};
  fs->SeedFile(L"\\hello.txt", payload);

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  ASSERT_FALSE(device_name.empty());

  auto read_gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(read_gate->valid());
  fs->TrackGate(read_gate);
  fs->SetHook(FsOp::kRead, [read_gate](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\HELLO.TXT") {
      read_gate->Enter();
    }
    return false;
  });

  struct ReadState {
    std::wstring file_path;
    std::vector<uint8_t> observed;
    DWORD bytes_read = 0;
    DWORD read_err = ERROR_SUCCESS;
  };
  auto state = std::make_shared<ReadState>();
  state->file_path = mount.Path(L"hello.txt");
  state->observed.assign(payload.size(), 0);

  ScopedWorker reader(timeout_ms);
  ASSERT_TRUE(reader.Start([state] {
    fstest::core::UniqueHandle h(
        ::CreateFileW(state->file_path.c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      state->read_err = ::GetLastError();
      return;
    }
    if (::ReadFile(h.get(), state->observed.data(),
                   static_cast<DWORD>(state->observed.size()),
                   &state->bytes_read, nullptr) == FALSE) {
      state->read_err = ::GetLastError();
    }
  })) << fstest::core::FormatWin32Error(reader.last_error());

  const bool entered = read_gate->WaitForEntries(1, timeout_ms);
  read_gate->ReleaseAll();
  ASSERT_TRUE(reader.Join(timeout_ms))
      << fstest::core::FormatWin32Error(reader.last_error());
  ASSERT_TRUE(entered);

  EXPECT_EQ(state->read_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(state->read_err);
  EXPECT_EQ(state->bytes_read, payload.size());
  EXPECT_EQ(state->observed, payload);

  VolumeMetricsSnapshot metrics{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(device_name, &metrics, timeout_ms, &error))
      << error;
  EXPECT_GT(metrics.fcb_allocations, 0u);
  EXPECT_LE(metrics.fcb_deletions, metrics.fcb_allocations);
  EXPECT_EQ(metrics.large_irp_canceled, 0u);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_EQ(fs->MountedCount(), 1);
  EXPECT_EQ(fs->UnmountedCount(), 1);
}

TEST(HarnessSmokeTest, SubprocessHelperSignalsEvent) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring event_name = MakeUniqueKernelObjectName(L"smoke");
  fstest::core::UniqueHandle ready(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     event_name.c_str()));
  ASSERT_TRUE(ready.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  ChildHelperProcess child;
  std::string error;
  ASSERT_TRUE(
      child.Launch(L"signal-event", {L"--ready-event=" + event_name}, &error))
      << error;
  EXPECT_EQ(::WaitForSingleObject(ready.get(), timeout_ms), WAIT_OBJECT_0);

  DWORD exit_code = 1;
  ASSERT_TRUE(child.Wait(timeout_ms, &exit_code));
  EXPECT_EQ(exit_code, 0u);
}

TEST(HarnessSmokeTest, JunctionVolumePathAndRawSession) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  auto fs = ControllableFs::Create();
  ScopedMount junction_mount;
  MountConfig cfg;
  cfg.kind = MountKind::kJunction;
  ASSERT_TRUE(junction_mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, junction_mount, timeout_ms, &error))
      << error;
  const std::wstring vol_path = junction_mount.VolumeDevicePath();
  EXPECT_TRUE(vol_path.starts_with(L"\\\\?\\GLOBALROOT\\"))
      << fstest::core::WideToUtf8(vol_path);
  {
    fstest::core::UniqueHandle vol(
        ::CreateFileW(vol_path.c_str(), FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(vol.valid())
        << "Failed to open resolved junction volume path '"
        << fstest::core::WideToUtf8(vol_path)
        << "': " << fstest::core::FormatWin32Error(::GetLastError());
  }
  ASSERT_TRUE(junction_mount.Unmount(timeout_ms, &error)) << error;

  MountSlot raw_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&raw_slot, &error)) << error;
  SlotAbandonGuard slot_guard(&raw_slot);
  RawDriverSession session;
  ASSERT_TRUE(session.Start(raw_slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const IoctlOutcome writable =
      SendIoctlBounded(session.disk_handle(), IOCTL_DISK_IS_WRITABLE, nullptr,
                       0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(writable.succeeded)
      << fstest::core::FormatWin32Error(writable.win32_error);
  EXPECT_EQ(writable.bytes_returned, 0u);
  bool primary_release = false;
  EXPECT_TRUE(session.Release(timeout_ms, &primary_release));
  EXPECT_TRUE(primary_release);
  ASSERT_TRUE(WaitUntilMountAbsent(raw_slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

#define DOKAN_SMOKE_STR_IMPL(x) #x
#define DOKAN_SMOKE_STR(x) DOKAN_SMOKE_STR_IMPL(x)
// dokan_headers.h defines DOKAN_EXPORTING to drop __declspec(dllimport).
static_assert(std::string_view(DOKAN_SMOKE_STR(DOKANAPI)) == "__stdcall");
#undef DOKAN_SMOKE_STR
#undef DOKAN_SMOKE_STR_IMPL

TEST(HarnessSmokeTest, WaitForFileSystemClosedNullReturnsWaitFailed) {
  const auto &api = GetDokanApi();
  ASSERT_NE(api.WaitForFileSystemClosed, nullptr);

  ::SetLastError(ERROR_SUCCESS);
  const DWORD rc_zero = api.WaitForFileSystemClosed(nullptr, 0);
  const DWORD err_zero = ::GetLastError();
  EXPECT_EQ(rc_zero, WAIT_FAILED);
  EXPECT_EQ(err_zero, static_cast<DWORD>(ERROR_INVALID_HANDLE));

  ::SetLastError(ERROR_SUCCESS);
  const DWORD rc_inf = api.WaitForFileSystemClosed(nullptr, INFINITE);
  const DWORD err_inf = ::GetLastError();
  EXPECT_EQ(rc_inf, WAIT_FAILED);
  EXPECT_EQ(err_inf, static_cast<DWORD>(ERROR_INVALID_HANDLE));
}

TEST(HarnessSmokeTest, NtStatusFromWin32FallbackAndRoundTrip) {
  const auto &api = GetDokanApi();
  ASSERT_NE(api.NtStatusFromWin32, nullptr);
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.RtlNtStatusToDosError, nullptr);

  // Mapped codes (including 0 and a mapped HRESULT > 0xFFFF) keep table output.
  EXPECT_EQ(api.NtStatusFromWin32(ERROR_SUCCESS), STATUS_SUCCESS);
  EXPECT_EQ(api.NtStatusFromWin32(ERROR_INVALID_FUNCTION),
            STATUS_NOT_IMPLEMENTED);
  EXPECT_EQ(api.NtStatusFromWin32(ERROR_FILE_NOT_FOUND),
            STATUS_OBJECT_NAME_NOT_FOUND);
  EXPECT_EQ(api.NtStatusFromWin32(ERROR_ACCESS_DENIED), STATUS_ACCESS_DENIED);
  EXPECT_EQ(api.NtStatusFromWin32(
                static_cast<DWORD>(STG_E_STATUS_COPY_PROTECTION_FAILURE)),
            STATUS_COPY_PROTECTION_FAILURE);

  // Unmapped codes in 1..0xFFFF use NTSTATUS_FROM_WIN32 and round-trip cleanly.
  const DWORD kUnmappedWin32[] = {
      ERROR_ARENA_TRASHED,
      ERROR_INVALID_DATA,
      ERROR_OPEN_FAILED,
      ERROR_CALL_NOT_IMPLEMENTED,
      ERROR_CANCELLED,
      ERROR_TIMEOUT,
      ERROR_SUCCESS_REBOOT_REQUIRED,
      0x7FFFu,
      0x8000u,
      0xFFFFu,
  };
  for (const DWORD code : kUnmappedWin32) {
    SCOPED_TRACE(code);
    const NTSTATUS status = api.NtStatusFromWin32(code);
    const NTSTATUS expected = static_cast<NTSTATUS>(0xC0070000u | code);
    EXPECT_EQ(status, expected);
    EXPECT_LT(status, 0);
    EXPECT_NE(status, STATUS_ACCESS_DENIED);
    EXPECT_EQ(ntdll.RtlNtStatusToDosError(status), code);
  }

  // Unmapped codes above 0xFFFF fall back to STATUS_UNSUCCESSFUL.
  const DWORD kUnmappedHigh[] = {
      0x10000u,
      0x10001u,
      0x80070005u,
      0xFFFFFFFFu,
  };
  for (const DWORD code : kUnmappedHigh) {
    SCOPED_TRACE(code);
    EXPECT_EQ(api.NtStatusFromWin32(code), STATUS_UNSUCCESSFUL);
  }
}

TEST(HarnessSmokeTest, MapKernelToUserCreateFileFlagsAndInternalNotify) {
  const auto &api = GetDokanApi();
  ASSERT_NE(api.MapKernelToUserCreateFileFlags, nullptr);

  ACCESS_MASK out_access = 0;
  DWORD out_flags = 0;
  DWORD out_disp = 0;
  api.MapKernelToUserCreateFileFlags(
      FILE_GENERIC_READ, FILE_ATTRIBUTE_ARCHIVE,
      FILE_OPEN_NO_RECALL | FILE_OPEN_REPARSE_POINT |
          FILE_OPEN_FOR_BACKUP_INTENT | FILE_SESSION_AWARE,
      FILE_SUPERSEDE, &out_access, &out_flags, &out_disp);
  EXPECT_EQ(out_access, static_cast<ACCESS_MASK>(GENERIC_READ));
  EXPECT_EQ(
      out_flags,
      static_cast<DWORD>(FILE_ATTRIBUTE_ARCHIVE | FILE_FLAG_OPEN_NO_RECALL |
                         FILE_FLAG_OPEN_REPARSE_POINT |
                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_SESSION_AWARE));
  EXPECT_EQ(out_disp, static_cast<DWORD>(CREATE_ALWAYS));

  out_flags = 0;
  out_disp = 0;
  api.MapKernelToUserCreateFileFlags(
      0, FILE_ATTRIBUTE_NORMAL, FILE_OPEN_FOR_BACKUP_INTENT, FILE_OVERWRITE_IF,
      nullptr, &out_flags, &out_disp);
  EXPECT_EQ(out_flags, static_cast<DWORD>(FILE_ATTRIBUTE_NORMAL |
                                          FILE_FLAG_BACKUP_SEMANTICS));
  EXPECT_EQ(out_flags & FILE_FLAG_OPEN_NO_RECALL, 0u);
  EXPECT_EQ(out_disp, static_cast<DWORD>(CREATE_ALWAYS));

  // Optional out-parameters may all be null.
  api.MapKernelToUserCreateFileFlags(0, 0, FILE_OPEN_NO_RECALL, FILE_OPEN,
                                     nullptr, nullptr, nullptr);

  // DokanNotifyPath remains internal until an additive 3.x export.
  ASSERT_NE(api.module, nullptr);
  EXPECT_EQ(::GetProcAddress(api.module, "DokanNotifyPath"), nullptr);
}

// Backslash is invalid in SCM lpServiceName (CreateServiceW/OpenServiceW fail
// with ERROR_INVALID_NAME), so DokanServiceDelete always takes the
// DokanServiceExists error-log path without ever matching a real service.
constexpr const wchar_t *kInvalidServiceName =
    L"DokanTestInvalidSvc_9f3a7c1d\\invalid";
constexpr const char *kInvalidServiceNameAscii =
    "DokanTestInvalidSvc_9f3a7c1d\\invalid";

struct ModuleCloser {
  void operator()(HMODULE module) const noexcept {
    if (module != nullptr) {
      ::FreeLibrary(module);
    }
  }
};
using UniqueModule =
    std::unique_ptr<std::remove_pointer_t<HMODULE>, ModuleCloser>;

template <typename Fn>
bool ResolveExport(HMODULE module, const char *name, Fn *out) {
  const FARPROC proc = ::GetProcAddress(module, name);
  if (proc == nullptr) {
    std::fprintf(stderr, "Missing export %s (error=%lu)\n", name,
                 ::GetLastError());
    return false;
  }
  static_assert(sizeof(Fn) == sizeof(FARPROC));
  std::memcpy(out, &proc, sizeof(Fn));
  return true;
}

struct LifecycleExports {
  using FnMain = int(DOKANAPI *)(const DOKAN_OPTIONS *,
                                 const DOKAN_OPERATIONS *);
  using FnSetDebugMode = DOKAN_SET_DEBUG_MODE_FN;
  using FnServiceDelete = DOKAN_SERVICE_DELETE_FN;

  DokanApi::FnInit init = nullptr;
  DokanApi::FnShutdown shutdown = nullptr;
  DokanApi::FnCreateFileSystem create_fs = nullptr;
  FnMain main = nullptr;
  FnSetDebugMode set_debug_mode = nullptr;
  FnServiceDelete service_delete = nullptr;
};

bool LoadLifecycleExports(const std::wstring &dll_path, UniqueModule *module,
                          LifecycleExports *out) {
  module->reset(::LoadLibraryExW(dll_path.c_str(), nullptr,
                                 LOAD_WITH_ALTERED_SEARCH_PATH));
  if (*module == nullptr) {
    std::fprintf(stderr, "LoadLibraryExW failed (error=%lu)\n",
                 ::GetLastError());
    return false;
  }
  HMODULE raw = module->get();
  return ResolveExport(raw, "DokanInit", &out->init) &&
         ResolveExport(raw, "DokanShutdown", &out->shutdown) &&
         ResolveExport(raw, "DokanCreateFileSystem", &out->create_fs) &&
         ResolveExport(raw, "DokanMain", &out->main) &&
         ResolveExport(raw, "DokanSetDebugMode", &out->set_debug_mode) &&
         ResolveExport(raw, "DokanServiceDelete", &out->service_delete);
}

struct LogEntry {
  ULONG level = 0;
  std::wstring message;
};

struct LogCapture {
  std::mutex mu;
  std::vector<LogEntry> entries;
  std::atomic<bool> clobber_last_error{false};
  std::atomic<bool> trigger_reentrant_log{false};
  std::atomic<int> active_calls{0};
  std::atomic<bool> saw_reentrant_entry{false};
  LifecycleExports::FnServiceDelete reentrant_service_delete = nullptr;
  HANDLE entered_event = nullptr;
  HANDLE release_event = nullptr;
  std::atomic<bool> block_next{false};
  std::atomic<bool> release_wait_ok{false};
  std::atomic<bool> blocked_call_exited{false};
};

VOID DOKAN_CALLBACK CaptureLogCallback(ULONG level, LPCWSTR message,
                                       PVOID context) {
  auto *capture = static_cast<LogCapture *>(context);
  if (capture == nullptr) {
    return;
  }
  const int depth = capture->active_calls.fetch_add(1) + 1;
  if (depth > 1 && capture->reentrant_service_delete != nullptr) {
    capture->saw_reentrant_entry.store(true);
  }
  {
    std::lock_guard<std::mutex> lock(capture->mu);
    capture->entries.push_back(
        LogEntry{level, message != nullptr ? message : L""});
  }
  if (capture->trigger_reentrant_log.exchange(false) &&
      capture->reentrant_service_delete != nullptr) {
    // Emits an unconditional DokanDbgPrintW on the same thread; the sink must
    // suppress it instead of recursively acquiring its SRWLOCK or recursing.
    static_cast<void>(capture->reentrant_service_delete(kInvalidServiceName));
  }
  if (capture->block_next.exchange(false) &&
      capture->entered_event != nullptr && capture->release_event != nullptr) {
    ::SetEvent(capture->entered_event);
    const DWORD wait_rc = ::WaitForSingleObject(capture->release_event, 10000);
    capture->release_wait_ok.store(wait_rc == WAIT_OBJECT_0,
                                   std::memory_order_release);
    capture->blocked_call_exited.store(true, std::memory_order_release);
  }
  if (capture->clobber_last_error.load()) {
    ::SetLastError(ERROR_BAD_COMMAND);
  }
  capture->active_calls.fetch_sub(1);
}

bool HasLogContaining(LogCapture *capture, ULONG level,
                      std::wstring_view needle) {
  std::lock_guard<std::mutex> lock(capture->mu);
  return std::any_of(capture->entries.begin(), capture->entries.end(),
                     [&](const LogEntry &entry) {
                       return entry.level == level &&
                              entry.message.find(needle) != std::wstring::npos;
                     });
}

size_t LogCount(LogCapture *capture) {
  std::lock_guard<std::mutex> lock(capture->mu);
  return capture->entries.size();
}

size_t LogCountAtLevel(LogCapture *capture, ULONG level) {
  std::lock_guard<std::mutex> lock(capture->mu);
  return static_cast<size_t>(
      std::count_if(capture->entries.begin(), capture->entries.end(),
                    [level](const LogEntry &e) { return e.level == level; }));
}

bool ExpectInvalidInit(const LifecycleExports &fn,
                       const DOKAN_INIT_OPTIONS *opts, const char *label) {
  ::SetLastError(ERROR_SUCCESS);
  const int rc = fn.init(opts);
  const DWORD err = ::GetLastError();
  if (rc != DOKAN_INVALID_PARAMETER_ERROR || err != ERROR_INVALID_PARAMETER) {
    std::fprintf(stderr, "Expected invalid-param for %s, got rc=%d err=%lu\n",
                 label, rc, err);
    return false;
  }
  return true;
}

bool CheckInvalidInitOptions(const LifecycleExports &fn) {
  constexpr size_t kExtSize = sizeof(DOKAN_INIT_OPTIONS) + 2 * sizeof(PVOID);
  alignas(DOKAN_INIT_OPTIONS) std::array<uint8_t, kExtSize> buf{};
  auto *opts = reinterpret_cast<DOKAN_INIT_OPTIONS *>(buf.data());

  const ULONG bad_sizes[] = {
      0u,
      DOKAN_INIT_OPTIONS_V3_0_SIZE - 1u,
      DOKAN_INIT_OPTIONS_V3_0_SIZE - static_cast<ULONG>(sizeof(PVOID)),
      static_cast<ULONG>(sizeof(DOKAN_INIT_OPTIONS)) + 1u,
      static_cast<ULONG>(sizeof(DOKAN_INIT_OPTIONS)) + 2u,
      static_cast<ULONG>(sizeof(DOKAN_INIT_OPTIONS)) +
          static_cast<ULONG>(sizeof(PVOID)) - 1u,
#if defined(_WIN64)
      static_cast<ULONG>(sizeof(DOKAN_INIT_OPTIONS)) + 4u,
#endif
  };
  for (const ULONG sz : bad_sizes) {
    buf.fill(0);
    opts->StructSize = sz;
    if (!ExpectInvalidInit(fn, opts, "bad StructSize")) {
      return false;
    }
  }

  const ULONG bad_flags[] = {
      (1u << 2),
      0x80000000u,
      DOKAN_INIT_FLAG_DEBUG | (1u << 3),
      ~0u,
  };
  for (const ULONG flags : bad_flags) {
    buf.fill(0);
    opts->StructSize = static_cast<ULONG>(sizeof(DOKAN_INIT_OPTIONS));
    opts->Flags = flags;
    if (!ExpectInvalidInit(fn, opts, "bad Flags")) {
      return false;
    }
  }

  // Non-zero byte at the start and end of an extended 3.x tail.
  for (const size_t tail_idx : {sizeof(DOKAN_INIT_OPTIONS), kExtSize - 1u}) {
    buf.fill(0);
    opts->StructSize = static_cast<ULONG>(kExtSize);
    buf[tail_idx] = 0x01u;
    if (!ExpectInvalidInit(fn, opts, "non-zero tail")) {
      return false;
    }
  }
  return true;
}

bool ExpectNotInitialized(int rc, DWORD err, const char *label) {
  if (rc != DOKAN_NOT_INITIALIZED_ERROR || err != ERROR_NOT_READY) {
    std::fprintf(stderr, "Expected not-initialized for %s, got rc=%d err=%lu\n",
                 label, rc, err);
    return false;
  }
  return true;
}

bool CheckPreInitErrors(const LifecycleExports &fn) {
  ::SetLastError(ERROR_SUCCESS);
  int rc = fn.shutdown();
  if (!ExpectNotInitialized(rc, ::GetLastError(), "pre-init DokanShutdown")) {
    return false;
  }

  auto opts = std::make_unique<DOKAN_OPTIONS>();
  opts->StructSize = static_cast<ULONG>(sizeof(*opts));
  opts->Version = DOKAN_VERSION;
  opts->MountPoint = L"";
  DOKAN_OPERATIONS ops{};
  ops.StructSize = static_cast<ULONG>(sizeof(ops));
  DOKAN_HANDLE handle =
      reinterpret_cast<DOKAN_HANDLE>(static_cast<uintptr_t>(1));
  ::SetLastError(ERROR_SUCCESS);
  rc = fn.create_fs(opts.get(), &ops, &handle);
  if (!ExpectNotInitialized(rc, ::GetLastError(),
                            "pre-init DokanCreateFileSystem") ||
      handle != nullptr) {
    std::fprintf(stderr, "pre-init handle was not cleared: %p\n",
                 static_cast<void *>(handle));
    return false;
  }

  ::SetLastError(ERROR_SUCCESS);
  rc = fn.main(opts.get(), &ops);
  return ExpectNotInitialized(rc, ::GetLastError(), "pre-init DokanMain");
}

bool CheckRefcountUnwindAndReinit(const LifecycleExports &fn, int refcount,
                                  LogCapture *prior_cap) {
  for (int i = 0; i < refcount; ++i) {
    if (fn.shutdown() != DOKAN_SUCCESS) {
      std::fprintf(stderr, "DokanShutdown step %d failed\n", i);
      return false;
    }
  }
  ::SetLastError(ERROR_SUCCESS);
  const int extra_shutdown_rc = fn.shutdown();
  if (!ExpectNotInitialized(extra_shutdown_rc, ::GetLastError(),
                            "post-shutdown extra DokanShutdown")) {
    return false;
  }

  // Re-initializing with nullptr must not retain the prior LogCallback.
  const size_t count_before = LogCount(prior_cap);
  if (fn.init(nullptr) != DOKAN_SUCCESS) {
    std::fprintf(stderr, "Re-init DokanInit(nullptr) failed\n");
    return false;
  }
  auto mount_opts = std::make_unique<DOKAN_OPTIONS>();
  mount_opts->StructSize = static_cast<ULONG>(sizeof(*mount_opts));
  mount_opts->Version = DOKAN_VERSION;
  mount_opts->MountPoint = L"";
  DOKAN_OPERATIONS mount_ops{};
  mount_ops.StructSize = static_cast<ULONG>(sizeof(mount_ops));
  DOKAN_HANDLE handle = nullptr;
  static_cast<void>(fn.create_fs(mount_opts.get(), &mount_ops, &handle));
  const int shutdown_rc = fn.shutdown();
  if (shutdown_rc != DOKAN_SUCCESS || LogCount(prior_cap) != count_before) {
    std::fprintf(stderr, "Prior LogCallback remained active after shutdown\n");
    return false;
  }
  return true;
}

bool CheckLogCallbackAndRefcount(const LifecycleExports &fn) {
  constexpr size_t kExtSize = sizeof(DOKAN_INIT_OPTIONS) + 2 * sizeof(PVOID);
  alignas(DOKAN_INIT_OPTIONS) std::array<uint8_t, kExtSize> ext{};
  auto *init1 = reinterpret_cast<DOKAN_INIT_OPTIONS *>(ext.data());
  LogCapture cap1;
  LogCapture cap2;
  cap1.clobber_last_error.store(true);
  cap1.reentrant_service_delete = fn.service_delete;

  init1->StructSize = static_cast<ULONG>(kExtSize);
  init1->Flags = DOKAN_INIT_FLAG_DEBUG;
  init1->LogCallback = &CaptureLogCallback;
  init1->LogContext = &cap1;
  if (fn.init(init1) != DOKAN_SUCCESS) {
    std::fprintf(stderr, "Extended-tail DokanInit failed (err=%lu)\n",
                 ::GetLastError());
    return false;
  }

  // Invalid nested calls must still fail without bumping the refcount.
  if (!CheckInvalidInitOptions(fn)) {
    return false;
  }

  // Valid nested calls increment the refcount without replacing the 0 -> 1
  // sink.
  DOKAN_INIT_OPTIONS init2{};
  init2.StructSize = static_cast<ULONG>(sizeof(init2));
  init2.Flags = 0;
  init2.LogCallback = &CaptureLogCallback;
  init2.LogContext = &cap2;
  if (fn.init(&init2) != DOKAN_SUCCESS || fn.init(nullptr) != DOKAN_SUCCESS) {
    std::fprintf(stderr, "Nested DokanInit failed\n");
    return false;
  }

  // Trigger a formatted narrow DbgPrint (and re-entrant log suppression) via
  // the PRIVATE DokanSetDebugMode export with an invalid mode mask. Note that
  // SendToDevice restores LastError itself after DbgPrint; the Version=0
  // DokanCreateFileSystem call below verifies sink LastError preservation.
  cap1.trigger_reentrant_log.store(true);
  ::SetLastError(ERROR_SUCCESS);
  const BOOL dbg_ok = fn.set_debug_mode(0xFFFFFFFFu);
  const DWORD dbg_err = ::GetLastError();
  if (dbg_ok != FALSE ||
      (dbg_err != ERROR_INVALID_PARAMETER && dbg_err != ERROR_ACCESS_DENIED)) {
    std::fprintf(stderr, "DokanSetDebugMode(0xFFFFFFFF) ok=%d err=%lu\n",
                 dbg_ok, dbg_err);
    return false;
  }
  if (cap1.trigger_reentrant_log.load() || cap1.saw_reentrant_entry.load() ||
      HasLogContaining(&cap1, DOKAN_LOG_LEVEL_ERROR, kInvalidServiceName)) {
    std::fprintf(stderr,
                 "Re-entrant LogCallback check failed (pending=%d saw=%d)\n",
                 cap1.trigger_reentrant_log.load() ? 1 : 0,
                 cap1.saw_reentrant_entry.load() ? 1 : 0);
    return false;
  }

  // Trigger formatted wide DokanDbgPrintW without mounting, and confirm the log
  // sink preserves LastError across a clobbering callback (the Version=0 path
  // returns DOKAN_VERSION_ERROR without calling SetLastError and runs before
  // activating any per-instance LogCallback).
  auto mount_opts = std::make_unique<DOKAN_OPTIONS>();
  mount_opts->StructSize = static_cast<ULONG>(sizeof(*mount_opts));
  mount_opts->Version = 0;
  mount_opts->MountPoint = L"M:\\";
  mount_opts->Options = DOKAN_OPTION_DEBUG;
  DOKAN_OPERATIONS mount_ops{};
  mount_ops.StructSize = static_cast<ULONG>(sizeof(mount_ops));
  DOKAN_HANDLE handle = nullptr;
  ::SetLastError(ERROR_CRC);
  const int ver_rc = fn.create_fs(mount_opts.get(), &mount_ops, &handle);
  const DWORD ver_err = ::GetLastError();
  if (ver_rc != DOKAN_VERSION_ERROR || ver_err != ERROR_CRC) {
    std::fprintf(stderr,
                 "Expected DOKAN_VERSION_ERROR with ERROR_CRC, got rc=%d "
                 "err=%lu\n",
                 ver_rc, ver_err);
    return false;
  }

  // Trigger a formatted wide DbgPrintW through the per-instance scope falling
  // back to the DokanInit callback when DOKAN_OPTIONS.LogCallback is NULL.
  mount_opts->Version = DOKAN_VERSION;
  mount_opts->MountPoint = L"";
  const int mp_rc = fn.create_fs(mount_opts.get(), &mount_ops, &handle);
  if (mp_rc != DOKAN_MOUNT_POINT_ERROR) {
    std::fprintf(stderr, "Expected DOKAN_MOUNT_POINT_ERROR, got rc=%d\n",
                 mp_rc);
    return false;
  }

  wchar_t expected_ver[128]{};
  std::swprintf(expected_ver, std::size(expected_ver),
                L"Incompatible version (0x00000000), expected major 3 and "
                L"minimum (0x%08lx)",
                static_cast<unsigned long>(DOKAN_MINIMUM_COMPATIBLE_VERSION));
  if (!HasLogContaining(&cap1, DOKAN_LOG_LEVEL_DEBUG, L"0x92004") ||
      !HasLogContaining(&cap1, DOKAN_LOG_LEVEL_DEBUG,
                        L"Dokan: debug mode on") ||
      !HasLogContaining(&cap1, DOKAN_LOG_LEVEL_ERROR, expected_ver) ||
      LogCount(&cap2) != 0u) {
    std::fprintf(stderr, "LogCallback mismatch: cap1=%zu cap2=%zu\n",
                 LogCount(&cap1), LogCount(&cap2));
    return false;
  }

  // Unwind exact refcount 3 -> 2 -> 1 -> 0, verify 4th fails, and verify
  // re-init with nullptr does not retain cap1.
  return CheckRefcountUnwindAndReinit(fn, /*refcount=*/3, &cap1);
}

bool CheckShutdownWaitsForInFlightLogCallback(const LifecycleExports &fn) {
  fstest::core::UniqueHandle entered(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  fstest::core::UniqueHandle release(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  fstest::core::UniqueHandle stopper_started(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  fstest::core::UniqueHandle stopper_done(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!entered.valid() || !release.valid() || !stopper_started.valid() ||
      !stopper_done.valid()) {
    return false;
  }
  LogCapture cap;
  cap.entered_event = entered.get();
  cap.release_event = release.get();
  cap.block_next.store(true);

  DOKAN_INIT_OPTIONS init_opts{};
  init_opts.StructSize = static_cast<ULONG>(sizeof(init_opts));
  init_opts.LogCallback = &CaptureLogCallback;
  init_opts.LogContext = &cap;
  if (fn.init(&init_opts) != DOKAN_SUCCESS) {
    return false;
  }

  std::thread logger(
      [&] { static_cast<void>(fn.service_delete(kInvalidServiceName)); });
  const bool did_enter =
      ::WaitForSingleObject(entered.get(), 5000) == WAIT_OBJECT_0;
  if (!did_enter) {
    ::SetEvent(release.get());
    logger.join();
    static_cast<void>(fn.shutdown());
    std::fprintf(stderr, "Logger thread did not enter LogCallback\n");
    return false;
  }

  std::atomic<bool> saw_exited_before_return{false};
  std::atomic<int> shutdown_rc{DOKAN_ERROR};
  std::thread stopper([&] {
    ::SetEvent(stopper_started.get());
    const int rc = fn.shutdown();
    saw_exited_before_return.store(
        cap.blocked_call_exited.load(std::memory_order_acquire));
    shutdown_rc.store(rc);
    ::SetEvent(stopper_done.get());
  });

  const bool did_start =
      ::WaitForSingleObject(stopper_started.get(), 5000) == WAIT_OBJECT_0;
  const bool returned_early =
      did_start &&
      ::WaitForSingleObject(stopper_done.get(), 100) != WAIT_TIMEOUT;
  ::SetEvent(release.get());
  logger.join();
  stopper.join();

  const bool release_ok = cap.release_wait_ok.load(std::memory_order_acquire);
  if (!did_start || returned_early || !release_ok ||
      shutdown_rc.load() != DOKAN_SUCCESS || !saw_exited_before_return.load()) {
    std::fprintf(stderr,
                 "Shutdown drain failed: started=%d early=%d release_ok=%d "
                 "rc=%d exited_first=%d\n",
                 did_start ? 1 : 0, returned_early ? 1 : 0, release_ok ? 1 : 0,
                 shutdown_rc.load(), saw_exited_before_return.load() ? 1 : 0);
    return false;
  }
  return true;
}

int RunStdErrCase(const LifecycleExports &fn, ULONG flags, bool use_callback) {
  LogCapture cap;
  DOKAN_INIT_OPTIONS opts{};
  opts.StructSize = static_cast<ULONG>(sizeof(opts));
  opts.Flags = flags;
  if (use_callback) {
    opts.LogCallback = &CaptureLogCallback;
    opts.LogContext = &cap;
  }
  if (fn.init(&opts) != DOKAN_SUCCESS) {
    return 20;
  }
  // Unconditional DokanDbgPrintW (ERROR) via invalid service name lookup.
  if (fn.service_delete(kInvalidServiceName) == FALSE) {
    static_cast<void>(fn.shutdown());
    return 21;
  }
  // Debug-gated narrow DbgPrint via invalid debug mode mask.
  static_cast<void>(fn.set_debug_mode(0xFFFFFFFFu));
  if (fn.shutdown() != DOKAN_SUCCESS) {
    return 22;
  }
  if (use_callback) {
    if (!HasLogContaining(&cap, DOKAN_LOG_LEVEL_ERROR, kInvalidServiceName) ||
        !HasLogContaining(&cap, DOKAN_LOG_LEVEL_DEBUG, L"0x92004")) {
      return 23;
    }
  }
  return 0;
}

int RunMountOptionStdErrCase(const LifecycleExports &fn,
                             ULONG64 mount_options) {
  if (fn.init(nullptr) != DOKAN_SUCCESS) {
    return 40;
  }
  DOKAN_OPTIONS opts{};
  opts.StructSize = static_cast<ULONG>(sizeof(opts));
  opts.Version = DOKAN_VERSION;
  opts.Options = mount_options;
  opts.MountPoint = L"";
  DOKAN_OPERATIONS ops{};
  ops.StructSize = static_cast<ULONG>(sizeof(ops));
  DOKAN_HANDLE handle = nullptr;
  const int rc = fn.create_fs(&opts, &ops, &handle);
  if (rc != DOKAN_MOUNT_POINT_ERROR) {
    static_cast<void>(fn.shutdown());
    return 41;
  }
  // Subsequent process-global log calls must NOT inherit DOKAN_OPTION_STDERR or
  // DOKAN_OPTION_DEBUG from the preceding DokanCreateFileSystem call.
  static_cast<void>(fn.service_delete(kInvalidServiceName));
  static_cast<void>(fn.set_debug_mode(0xFFFFFFFFu));
  return (fn.shutdown() == DOKAN_SUCCESS) ? 0 : 42;
}

int CallEmptyMountWithLog(const LifecycleExports &fn, ULONG version,
                          ULONG64 options, ULONG log_level, bool single_thread,
                          LogCapture *cap) {
  DOKAN_OPTIONS opts{};
  opts.StructSize = static_cast<ULONG>(sizeof(opts));
  opts.Version = version;
  opts.Options = options;
  opts.LogLevel = log_level;
  opts.SingleThread = static_cast<BOOLEAN>(single_thread);
  opts.MountPoint = (version == DOKAN_VERSION) ? L"" : L"M:\\";
  if (cap != nullptr) {
    opts.LogCallback = &CaptureLogCallback;
    opts.LogContext = cap;
  }
  DOKAN_OPERATIONS ops{};
  ops.StructSize = static_cast<ULONG>(sizeof(ops));
  DOKAN_HANDLE handle = nullptr;
  return fn.create_fs(&opts, &ops, &handle);
}

bool CheckMountLogFallbackWithoutGlobalDebug(const LifecycleExports &fn) {
  LogCapture init_cap;
  DOKAN_INIT_OPTIONS init_opts{};
  init_opts.StructSize = static_cast<ULONG>(sizeof(init_opts));
  init_opts.LogCallback = &CaptureLogCallback;
  init_opts.LogContext = &init_cap;
  if (fn.init(&init_opts) != DOKAN_SUCCESS) {
    return false;
  }

  // LogCallback == NULL falls back to DokanInit sink with per-mount DEBUG, and
  // leaves process-default DEBUG off afterward.
  bool ok = CallEmptyMountWithLog(fn, DOKAN_VERSION, DOKAN_OPTION_DEBUG,
                                  DOKAN_LOG_LEVEL_DEFAULT, false,
                                  nullptr) == DOKAN_MOUNT_POINT_ERROR;
  static_cast<void>(fn.set_debug_mode(0xFFFFFFFFu));
  ok = ok &&
       HasLogContaining(&init_cap, DOKAN_LOG_LEVEL_DEBUG,
                        L"Dokan: debug mode on") &&
       HasLogContaining(&init_cap, DOKAN_LOG_LEVEL_ERROR,
                        L"MountPoint cannot be empty") &&
       !HasLogContaining(&init_cap, DOKAN_LOG_LEVEL_DEBUG, L"0x92004");

  const size_t init_before = LogCount(&init_cap);
  // Explicit LogLevel = ERROR suppresses DEBUG even with DOKAN_OPTION_DEBUG.
  LogCapture err_cap;
  ok = ok &&
       CallEmptyMountWithLog(fn, DOKAN_VERSION, DOKAN_OPTION_DEBUG,
                             DOKAN_LOG_LEVEL_ERROR, true,
                             &err_cap) == DOKAN_MOUNT_POINT_ERROR &&
       LogCountAtLevel(&err_cap, DOKAN_LOG_LEVEL_DEBUG) == 0u &&
       HasLogContaining(&err_cap, DOKAN_LOG_LEVEL_ERROR,
                        L"MountPoint cannot be empty");

  // Explicit LogLevel = DEBUG enables DEBUG without DOKAN_OPTION_DEBUG.
  LogCapture dbg_cap;
  ok = ok &&
       CallEmptyMountWithLog(fn, DOKAN_VERSION, 0ULL, DOKAN_LOG_LEVEL_DEBUG,
                             true, &dbg_cap) == DOKAN_MOUNT_POINT_ERROR &&
       HasLogContaining(&dbg_cap, DOKAN_LOG_LEVEL_DEBUG,
                        L"Single thread mode enabled");

  // DOKAN_OPTION_STDERR alone does not enable DEBUG on a per-instance sink.
  LogCapture stderr_cap;
  ok = ok &&
       CallEmptyMountWithLog(fn, DOKAN_VERSION, DOKAN_OPTION_STDERR,
                             DOKAN_LOG_LEVEL_DEFAULT, true,
                             &stderr_cap) == DOKAN_MOUNT_POINT_ERROR &&
       LogCountAtLevel(&stderr_cap, DOKAN_LOG_LEVEL_DEBUG) == 0u &&
       HasLogContaining(&stderr_cap, DOKAN_LOG_LEVEL_ERROR,
                        L"MountPoint cannot be empty") &&
       LogCount(&init_cap) == init_before;

  // Wrong-major DOKAN_OPTIONS must not invoke its unvalidated LogCallback.
  LogCapture wrong_ver_cap;
  ok = ok &&
       CallEmptyMountWithLog(fn, DOKAN_MAKE_VERSION(4, 0, 0), 0ULL,
                             DOKAN_LOG_LEVEL_DEFAULT, false,
                             &wrong_ver_cap) == DOKAN_VERSION_ERROR &&
       LogCount(&wrong_ver_cap) == 0u &&
       HasLogContaining(&init_cap, DOKAN_LOG_LEVEL_ERROR,
                        L"Incompatible version (0x00040000)");

  return (fn.shutdown() == DOKAN_SUCCESS) && ok;
}

bool CheckMountLogInheritanceWithGlobalDebug(const LifecycleExports &fn) {
  LogCapture init_cap;
  DOKAN_INIT_OPTIONS init_opts{};
  init_opts.StructSize = static_cast<ULONG>(sizeof(init_opts));
  init_opts.Flags = DOKAN_INIT_FLAG_DEBUG;
  init_opts.LogCallback = &CaptureLogCallback;
  init_opts.LogContext = &init_cap;
  if (fn.init(&init_opts) != DOKAN_SUCCESS) {
    return false;
  }
  // Per-instance callback does not inherit global DEBUG when LogLevel is
  // DEFAULT, whereas LogCallback == NULL inherits it.
  LogCapture inst_cap;
  bool ok =
      CallEmptyMountWithLog(fn, DOKAN_VERSION, 0ULL, DOKAN_LOG_LEVEL_DEFAULT,
                            true, &inst_cap) == DOKAN_MOUNT_POINT_ERROR &&
      LogCountAtLevel(&inst_cap, DOKAN_LOG_LEVEL_DEBUG) == 0u &&
      LogCount(&init_cap) == 0u;
  ok = ok &&
       CallEmptyMountWithLog(fn, DOKAN_VERSION, 0ULL, DOKAN_LOG_LEVEL_DEFAULT,
                             true, nullptr) == DOKAN_MOUNT_POINT_ERROR &&
       HasLogContaining(&init_cap, DOKAN_LOG_LEVEL_DEBUG,
                        L"Single thread mode enabled");
  return (fn.shutdown() == DOKAN_SUCCESS) && ok;
}

int RunMountLogFallbackCase(const LifecycleExports &fn) {
  if (!CheckMountLogFallbackWithoutGlobalDebug(fn)) {
    return 43;
  }
  if (!CheckMountLogInheritanceWithGlobalDebug(fn)) {
    return 44;
  }
  return 0;
}

VOID DOKAN_CALLBACK CountLogCallback(ULONG, LPCWSTR, PVOID context) {
  auto *counter = static_cast<std::atomic<uint64_t> *>(context);
  if (counter != nullptr) {
    counter->fetch_add(1, std::memory_order_relaxed);
  }
}

void RunStressWorker(const LifecycleExports &fn, HANDLE start_event,
                     int thread_index, int iters,
                     std::atomic<uint64_t> *log_calls,
                     std::atomic<int> *failures) {
  if (::WaitForSingleObject(start_event, 10000) != WAIT_OBJECT_0) {
    failures->fetch_add(1);
    return;
  }
  DOKAN_INIT_OPTIONS valid{};
  valid.StructSize = static_cast<ULONG>(sizeof(valid));
  valid.Flags = DOKAN_INIT_FLAG_DEBUG;
  valid.LogCallback = &CountLogCallback;
  valid.LogContext = log_calls;

  DOKAN_INIT_OPTIONS invalid{};
  invalid.StructSize = static_cast<ULONG>(sizeof(invalid));
  invalid.Flags = (1u << 7);

  for (int i = 0; i < iters; ++i) {
    const DOKAN_INIT_OPTIONS *arg =
        ((thread_index + i) % 2 == 0) ? &valid : nullptr;
    if (fn.init(arg) != DOKAN_SUCCESS) {
      failures->fetch_add(1);
      continue;
    }
    if (i % 5 == 0 && fn.init(&invalid) != DOKAN_INVALID_PARAMETER_ERROR) {
      failures->fetch_add(1);
    }
    if (i % 4 == 0) {
      static_cast<void>(fn.set_debug_mode(0xFFFFFFFFu));
    }
    if (fn.shutdown() != DOKAN_SUCCESS) {
      failures->fetch_add(1);
    }
  }
}

void RunUnbalancedShutdownWorker(const LifecycleExports &fn, HANDLE start_event,
                                 std::atomic<int> *failures) {
  if (::WaitForSingleObject(start_event, 10000) != WAIT_OBJECT_0) {
    failures->fetch_add(1);
    return;
  }
  ::SetLastError(ERROR_SUCCESS);
  const int rc = fn.shutdown();
  const DWORD err = ::GetLastError();
  if (rc != DOKAN_NOT_INITIALIZED_ERROR || err != ERROR_NOT_READY) {
    failures->fetch_add(1);
  }
}

int RunConcurrentStressCase(const LifecycleExports &fn) {
  constexpr int kThreads = 8;
  constexpr int kIters = 40;
  fstest::core::UniqueHandle start(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!start.valid()) {
    return 30;
  }

  std::atomic<int> failures{0};
  std::atomic<uint64_t> log_calls{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back(RunStressWorker, std::cref(fn), start.get(), t, kIters,
                         &log_calls, &failures);
  }
  ::SetEvent(start.get());
  for (auto &w : workers) {
    w.join();
  }
  if (failures.load() != 0) {
    std::fprintf(stderr, "Stress worker failures=%d\n", failures.load());
    return 31;
  }

  // Concurrent unbalanced DokanShutdown calls at refcount 0 must all fail
  // cleanly without driving the refcount negative.
  ::ResetEvent(start.get());
  workers.clear();
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back(RunUnbalancedShutdownWorker, std::cref(fn),
                         start.get(), &failures);
  }
  ::SetEvent(start.get());
  for (auto &w : workers) {
    w.join();
  }
  if (failures.load() != 0) {
    std::fprintf(stderr, "Unbalanced shutdown burst failures=%d\n",
                 failures.load());
    return 32;
  }

  if (fn.init(nullptr) != DOKAN_SUCCESS || fn.shutdown() != DOKAN_SUCCESS) {
    std::fprintf(stderr, "Post-stress DokanInit/DokanShutdown failed\n");
    return 33;
  }
  return 0;
}

int RunInitLifecycleHelper(const std::vector<std::wstring> &args) {
  std::wstring dll_path;
  std::wstring test_case;
  if (!GetHelperArgValue(args, L"dokan-dll", &dll_path) ||
      !GetHelperArgValue(args, L"case", &test_case)) {
    std::fprintf(stderr, "Missing --dokan-dll or --case\n");
    return 10;
  }
  UniqueModule module;
  LifecycleExports fn;
  if (!LoadLifecycleExports(dll_path, &module, &fn)) {
    return 11;
  }
  if (test_case == L"lifecycle") {
    if (!CheckPreInitErrors(fn)) {
      return 12;
    }
    if (!CheckInvalidInitOptions(fn)) {
      return 13;
    }
    ::SetLastError(ERROR_SUCCESS);
    const int post_invalid_rc = fn.shutdown();
    if (!ExpectNotInitialized(post_invalid_rc, ::GetLastError(),
                              "after invalid DokanInit")) {
      return 14;
    }
    if (!CheckLogCallbackAndRefcount(fn)) {
      return 15;
    }
    if (!CheckShutdownWaitsForInFlightLogCallback(fn)) {
      return 16;
    }
    return 0;
  }
  if (test_case == L"stderr-only") {
    return RunStdErrCase(fn, DOKAN_INIT_FLAG_STDERR, /*use_callback=*/false);
  }
  if (test_case == L"stderr-debug") {
    return RunStdErrCase(fn, DOKAN_INIT_FLAG_STDERR | DOKAN_INIT_FLAG_DEBUG,
                         /*use_callback=*/false);
  }
  if (test_case == L"callback-overrides-stderr") {
    return RunStdErrCase(fn, DOKAN_INIT_FLAG_STDERR | DOKAN_INIT_FLAG_DEBUG,
                         /*use_callback=*/true);
  }
  if (test_case == L"mount-stderr-only") {
    return RunMountOptionStdErrCase(fn, DOKAN_OPTION_STDERR);
  }
  if (test_case == L"mount-stderr-debug") {
    return RunMountOptionStdErrCase(fn,
                                    DOKAN_OPTION_STDERR | DOKAN_OPTION_DEBUG);
  }
  if (test_case == L"mount-log-fallback") {
    return RunMountLogFallbackCase(fn);
  }
  if (test_case == L"stress") {
    return RunConcurrentStressCase(fn);
  }
  std::fprintf(stderr, "Unknown --case\n");
  return 19;
}

const ScopedHelperRegistration kRegisterInitLifecycle(L"init-lifecycle",
                                                      &RunInitLifecycleHelper);

void RunLifecycleSubprocess(std::wstring_view test_case, DWORD timeout_ms,
                            std::string *output_out) {
  const std::wstring self_exe = GetSelfExecutablePath();
  ASSERT_FALSE(self_exe.empty());
  const std::wstring &dll_path = GetDokanApi().loaded_path;
  ASSERT_FALSE(dll_path.empty());

  const std::wstring cmdline =
      QuoteWindowsArg(self_exe) + L" --helper=init-lifecycle " +
      QuoteWindowsArg(L"--dokan-dll=" + dll_path) + L" " +
      QuoteWindowsArg(L"--case=" + std::wstring(test_case));
  DWORD exit_code = 1;
  std::string error;
  ASSERT_TRUE(RunConsoleCommand(self_exe, cmdline, timeout_ms, &exit_code,
                                output_out, &error))
      << error;
  EXPECT_EQ(exit_code, 0u) << "case=" << fstest::core::WideToUtf8(test_case)
                           << " output:\n"
                           << *output_out;
}

bool ReadLoadedPeExportNames(HMODULE module, DWORD *num_functions_out,
                             std::set<std::string> *names_out) {
  const auto *base = reinterpret_cast<const uint8_t *>(module);
  const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
    return false;
  }
  const auto *nt =
      reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE) {
    return false;
  }
  const DWORD image_size = nt->OptionalHeader.SizeOfImage;
  const IMAGE_DATA_DIRECTORY &dir =
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY) ||
      image_size < sizeof(IMAGE_EXPORT_DIRECTORY) ||
      dir.VirtualAddress > image_size - sizeof(IMAGE_EXPORT_DIRECTORY)) {
    return false;
  }
  const auto *exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(
      base + dir.VirtualAddress);
  const uint64_t names_bytes =
      static_cast<uint64_t>(exp->NumberOfNames) * sizeof(DWORD);
  if (exp->AddressOfNames > image_size ||
      names_bytes > image_size - exp->AddressOfNames) {
    return false;
  }
  const auto *name_rvas =
      reinterpret_cast<const DWORD *>(base + exp->AddressOfNames);
  names_out->clear();
  for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
    const DWORD rva = name_rvas[i];
    if (rva >= image_size) {
      return false;
    }
    const auto *str = reinterpret_cast<const char *>(base + rva);
    const size_t max_len = image_size - rva;
    const size_t len = strnlen(str, max_len);
    if (len == max_len) {
      return false;
    }
    names_out->emplace(str, len);
  }
  *num_functions_out = exp->NumberOfFunctions;
  return true;
}

TEST(HarnessSmokeTest, ExportTableMatchesPublicAndPrivateContract) {
  const auto &api = GetDokanApi();
  ASSERT_NE(api.module, nullptr);

  static const std::array<const char *, 26> kPublicExports = {
      "DokanInit",
      "DokanShutdown",
      "DokanMain",
      "DokanCreateFileSystem",
      "DokanGetActiveFeatures",
      "DokanIsFileSystemRunning",
      "DokanWaitForFileSystemClosed",
      "DokanRegisterWaitForFileSystemClosed",
      "DokanUnregisterWaitForFileSystemClosed",
      "DokanCloseHandle",
      "DokanUnmount",
      "DokanRemoveMountPoint",
      "DokanIsNameInExpression",
      "DokanVersion",
      "DokanDriverVersion",
      "DokanResetTimeout",
      "DokanOpenRequestorToken",
      "DokanGetMountPointList",
      "DokanReleaseMountPointList",
      "DokanMapKernelToUserCreateFileFlags",
      "DokanNotifyCreate",
      "DokanNotifyDelete",
      "DokanNotifyUpdate",
      "DokanNotifyXAttrUpdate",
      "DokanNotifyRename",
      "DokanNtStatusFromWin32",
  };
  static const std::array<const char *, 6> kPrivateExports = {
      "DokanServiceInstall",         "DokanServiceDelete",
      "DokanNetworkProviderInstall", "DokanNetworkProviderUninstall",
      "DokanSetDebugMode",           "DokanDriverUnload",
  };
  static const std::array<const char *, 4> kForbiddenExports = {
      "DokanUseStdErr",
      "DokanDebugMode",
      "DokanMountPointsCleanUp",
      "DokanNotifyPath",
  };

  std::set<std::string> expected;
  for (const char *name : kPublicExports) {
    expected.emplace(name);
    EXPECT_NE(::GetProcAddress(api.module, name), nullptr) << name;
  }
  for (const char *name : kPrivateExports) {
    expected.emplace(name);
    EXPECT_NE(::GetProcAddress(api.module, name), nullptr) << name;
  }
  for (const char *name : kForbiddenExports) {
    EXPECT_EQ(::GetProcAddress(api.module, name), nullptr) << name;
  }

  DWORD num_functions = 0;
  std::set<std::string> actual;
  ASSERT_TRUE(ReadLoadedPeExportNames(api.module, &num_functions, &actual));
  EXPECT_EQ(num_functions, 32u);
  EXPECT_EQ(actual.size(), 32u);
  EXPECT_EQ(actual, expected);

  // Smoke-call PRIVATE DokanSetDebugMode via GetProcAddress with an invalid
  // bitmask so kernel debug state stays untouched.
  LifecycleExports::FnSetDebugMode set_debug_mode = nullptr;
  ASSERT_TRUE(ResolveExport(api.module, "DokanSetDebugMode", &set_debug_mode));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(set_debug_mode(0xFFFFFFFFu), FALSE);
  const DWORD err = ::GetLastError();
  EXPECT_TRUE(err == ERROR_INVALID_PARAMETER || err == ERROR_ACCESS_DENIED)
      << fstest::core::FormatWin32Error(err);
}

TEST(HarnessSmokeTest, InitShutdownLifecycleAndLogCallback) {
  std::string output;
  RunLifecycleSubprocess(L"lifecycle", GetTestConfig().timeout_ms, &output);
}

TEST(HarnessSmokeTest, InitFlagStdErrDoesNotEnableDebug) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string stderr_only;
  RunLifecycleSubprocess(L"stderr-only", timeout_ms, &stderr_only);
  EXPECT_NE(stderr_only.find(kInvalidServiceNameAscii), std::string::npos)
      << stderr_only;
  EXPECT_EQ(stderr_only.find("0x92004"), std::string::npos) << stderr_only;

  std::string stderr_debug;
  RunLifecycleSubprocess(L"stderr-debug", timeout_ms, &stderr_debug);
  EXPECT_NE(stderr_debug.find(kInvalidServiceNameAscii), std::string::npos)
      << stderr_debug;
  EXPECT_NE(stderr_debug.find("0x92004"), std::string::npos) << stderr_debug;

  std::string callback_only;
  RunLifecycleSubprocess(L"callback-overrides-stderr", timeout_ms,
                         &callback_only);
  EXPECT_EQ(callback_only.find(kInvalidServiceNameAscii), std::string::npos)
      << callback_only;
  EXPECT_EQ(callback_only.find("0x92004"), std::string::npos) << callback_only;
}

TEST(HarnessSmokeTest, ConcurrentInitShutdownRefcountStress) {
  const DWORD timeout_ms = std::max<DWORD>(GetTestConfig().timeout_ms, 30000u);
  std::string output;
  RunLifecycleSubprocess(L"stress", timeout_ms, &output);
}

TEST(HarnessSmokeTest, DokanCtlVersionListAndPrivateUnloadSmoke) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring &dll_path = GetDokanApi().loaded_path;
  const size_t slash = dll_path.find_last_of(L"\\/");
  ASSERT_NE(slash, std::wstring::npos);
  const std::wstring dokanctl =
      fstest::core::JoinPath(dll_path.substr(0, slash), L"dokanctl.exe");
  ASSERT_NE(::GetFileAttributesW(dokanctl.c_str()), INVALID_FILE_ATTRIBUTES)
      << "Expected dokanctl.exe beside dokan3.dll at "
      << fstest::core::WideToUtf8(dokanctl);

  DWORD exit_code = 1;
  std::string output;
  std::string error;
  ASSERT_TRUE(RunConsoleCommand(dokanctl, QuoteWindowsArg(dokanctl) + L" /v",
                                timeout_ms, &exit_code, &output, &error))
      << error;
  EXPECT_EQ(exit_code, 0u) << output;
  EXPECT_EQ(GetDokanApi().Version(), static_cast<ULONG>(DOKAN_VERSION));
  char expected_ver[64]{};
  std::snprintf(expected_ver, sizeof(expected_ver),
                "Dokan version : %lu.%lu.%lu (0x%08lx)",
                static_cast<unsigned long>(DOKAN_VERSION_MAJOR(DOKAN_VERSION)),
                static_cast<unsigned long>(DOKAN_VERSION_MINOR(DOKAN_VERSION)),
                static_cast<unsigned long>(DOKAN_VERSION_PATCH(DOKAN_VERSION)),
                static_cast<unsigned long>(DOKAN_VERSION));
  EXPECT_NE(output.find(expected_ver), std::string::npos) << output;
  EXPECT_NE(output.find("Dokan driver version : 0x00000300"), std::string::npos)
      << output;

  ASSERT_TRUE(RunConsoleCommand(dokanctl, QuoteWindowsArg(dokanctl) + L" /l a",
                                timeout_ms, &exit_code, &output, &error))
      << error;
  EXPECT_EQ(exit_code, 0u) << output;
  EXPECT_NE(output.find("Mount points:"), std::string::npos) << output;

  // Hold an extra global control handle so `dokanctl /s` exercises the
  // GetProcAddress-resolved PRIVATE DokanDriverUnload export and gets
  // ERROR_BUSY (170) without unloading the driver.
  auto guard = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(guard.ok()) << fstest::core::FormatWin32Error(guard.error);
  ASSERT_TRUE(RunConsoleCommand(dokanctl, QuoteWindowsArg(dokanctl) + L" /s",
                                timeout_ms, &exit_code, &output, &error))
      << error;
  EXPECT_EQ(exit_code, 1u) << output;
  EXPECT_EQ(output.find("Failed to resolve"), std::string::npos) << output;
  EXPECT_NE(output.find("Driver unload failed (error = 170)"),
            std::string::npos)
      << output;
  guard.value->reset();

  ULONG raw_version = 0;
  ASSERT_TRUE(QueryDriverVersionRaw(&raw_version, timeout_ms, &error)) << error;
  EXPECT_EQ(raw_version, static_cast<ULONG>(DOKAN_DRIVER_VERSION));
}

DOKAN_OPTIONS MakeValidTestOptions(LPCWSTR mount_point) {
  DOKAN_OPTIONS opts{};
  opts.StructSize = static_cast<ULONG>(sizeof(opts));
  opts.Version = DOKAN_VERSION;
  opts.Options = DOKAN_OPTION_CURRENT_SESSION;
  opts.MountPoint = mount_point;
  return opts;
}

void PoisonBytes(void *ptr, size_t size) noexcept {
  auto *bytes = static_cast<volatile uint8_t *>(ptr);
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = 0xA5u;
  }
}

void ExpectCreateFsRejected(const DOKAN_OPTIONS *opts,
                            const DOKAN_OPERATIONS *ops, int expected_rc,
                            DWORD expected_err, const char *label,
                            DWORD timeout_ms, bool *unexpected_mount) {
  SCOPED_TRACE(label);
  const auto &api = GetDokanApi();
  DOKAN_HANDLE handle =
      reinterpret_cast<DOKAN_HANDLE>(static_cast<uintptr_t>(1));
  ::SetLastError(ERROR_CRC);
  const int rc = api.CreateFileSystem(opts, ops, &handle);
  const DWORD err = ::GetLastError();
  if (rc == DOKAN_SUCCESS && handle != nullptr) {
    *unexpected_mount = true;
    if (opts != nullptr && opts->MountPoint != nullptr) {
      static_cast<void>(api.RemoveMountPoint(opts->MountPoint));
    }
    if (api.WaitForFileSystemClosed(handle, timeout_ms) == WAIT_OBJECT_0) {
      api.CloseHandle(handle);
    } else {
      MarkMountAbandoned();
    }
    ADD_FAILURE() << "DokanCreateFileSystem unexpectedly succeeded";
    return;
  }
  EXPECT_EQ(rc, expected_rc);
  EXPECT_EQ(err, expected_err);
  EXPECT_EQ(handle, nullptr);
}

std::vector<uint8_t> MakeRawRelativeSd(SECURITY_DESCRIPTOR_CONTROL control) {
  SECURITY_DESCRIPTOR_RELATIVE rel{};
  rel.Revision = SECURITY_DESCRIPTOR_REVISION;
  rel.Control = control;
  std::vector<uint8_t> bytes(sizeof(rel), 0u);
  std::memcpy(bytes.data(), &rel, sizeof(rel));
  return bytes;
}

bool SddlToBytes(const wchar_t *sddl, std::vector<uint8_t> *out,
                 std::string *error_out) {
  auto sd = fstest::core::SddlToSecurityDescriptor(sddl);
  if (!sd.ok()) {
    *error_out = fstest::core::FormatWin32Error(sd.error);
    return false;
  }
  const DWORD len = ::GetSecurityDescriptorLength(sd.value->get());
  if (len == 0u) {
    *error_out = "GetSecurityDescriptorLength returned 0";
    return false;
  }
  out->resize(len);
  std::memcpy(out->data(), sd.value->get(), len);
  return true;
}

void CheckRejectedOptionsFields(const std::wstring &mp,
                                const DOKAN_OPERATIONS &valid_ops,
                                DWORD timeout_ms, bool *unexpected_mount) {
  constexpr size_t kExtOptsSize = sizeof(DOKAN_OPTIONS) + 16u;
  alignas(DOKAN_OPTIONS) std::array<uint8_t, kExtOptsSize> buf{};
  auto *ext = reinterpret_cast<DOKAN_OPTIONS *>(buf.data());
  const auto reset = [&] {
    buf.fill(0);
    *ext = MakeValidTestOptions(mp.c_str());
  };

  const ULONG bad_sizes[] = {
      0u,
      DOKAN_OPTIONS_V3_0_SIZE - 8u,
      DOKAN_OPTIONS_V3_0_SIZE - 1u,
      static_cast<ULONG>(sizeof(DOKAN_OPTIONS)) + 1u,
      static_cast<ULONG>(sizeof(DOKAN_OPTIONS)) + 4u,
      static_cast<ULONG>(sizeof(DOKAN_OPTIONS)) + 7u,
  };
  for (const ULONG sz : bad_sizes) {
    reset();
    ext->StructSize = sz;
    ExpectCreateFsRejected(ext, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER, "bad options StructSize",
                           timeout_ms, unexpected_mount);
  }
  for (const size_t idx : {sizeof(DOKAN_OPTIONS), kExtOptsSize - 1u}) {
    reset();
    ext->StructSize = static_cast<ULONG>(kExtOptsSize);
    buf[idx] = 0x01u;
    ExpectCreateFsRejected(ext, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER, "non-zero options tail",
                           timeout_ms, unexpected_mount);
  }
  for (size_t i = 0; i < 3u; ++i) {
    reset();
    ext->Reserved0[i] = 1u;
    ExpectCreateFsRejected(ext, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER, "non-zero Reserved0",
                           timeout_ms, unexpected_mount);
  }
  int sentinel = 0;
  reset();
  ext->ReservedPtr = &sentinel;
  ExpectCreateFsRejected(ext, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                         ERROR_INVALID_PARAMETER, "non-null ReservedPtr",
                         timeout_ms, unexpected_mount);

  for (const ULONG level : {DOKAN_LOG_LEVEL_DEBUG + 1u, 0xFFFFFFFFu}) {
    reset();
    ext->LogLevel = level;
    ExpectCreateFsRejected(ext, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER, "bad LogLevel", timeout_ms,
                           unexpected_mount);
  }
  for (const unsigned int bit : {14u, 18u, 20u, 55u}) {
    reset();
    ext->Options |= (1ULL << bit);
    ExpectCreateFsRejected(ext, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER, "unknown standard option",
                           timeout_ms, unexpected_mount);
  }
  const ULONG bad_versions[] = {
      0u,
      300u,
      DOKAN_MAKE_VERSION(2, 3, 0),
      DOKAN_MAKE_VERSION(2, 255, 255),
      DOKAN_MAKE_VERSION(4, 0, 0),
  };
  for (const ULONG ver : bad_versions) {
    reset();
    ext->Version = ver;
    // DOKAN_VERSION_ERROR leaves caller LastError (ERROR_CRC) untouched.
    ExpectCreateFsRejected(ext, &valid_ops, DOKAN_VERSION_ERROR, ERROR_CRC,
                           "incompatible Version", timeout_ms,
                           unexpected_mount);
  }
}

void CheckRejectedOperationsAndStrings(const std::wstring &mp, DWORD timeout_ms,
                                       bool *unexpected_mount) {
  const DOKAN_OPTIONS valid_opts = MakeValidTestOptions(mp.c_str());
  constexpr size_t kExtOpsSize = sizeof(DOKAN_OPERATIONS) + sizeof(void *);
  alignas(DOKAN_OPERATIONS) std::array<uint8_t, kExtOpsSize> ops_buf{};
  auto *ext_ops = reinterpret_cast<DOKAN_OPERATIONS *>(ops_buf.data());

  const ULONG bad_ops_sizes[] = {
      0u,
      DOKAN_OPERATIONS_V3_0_SIZE - static_cast<ULONG>(sizeof(void *)),
      DOKAN_OPERATIONS_V3_0_SIZE - 1u,
      static_cast<ULONG>(sizeof(DOKAN_OPERATIONS)) + 1u,
      static_cast<ULONG>(sizeof(DOKAN_OPERATIONS)) +
          static_cast<ULONG>(sizeof(void *)) - 1u,
#if defined(_WIN64)
      static_cast<ULONG>(sizeof(DOKAN_OPERATIONS)) + 4u,
#endif
  };
  for (const ULONG sz : bad_ops_sizes) {
    ops_buf.fill(0);
    ext_ops->StructSize = sz;
    ExpectCreateFsRejected(&valid_opts, ext_ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER, "bad ops StructSize",
                           timeout_ms, unexpected_mount);
  }

  ops_buf.fill(0);
  ext_ops->StructSize = static_cast<ULONG>(sizeof(DOKAN_OPERATIONS));
  ext_ops->Reserved0 = 1u;
  ExpectCreateFsRejected(&valid_opts, ext_ops, DOKAN_INVALID_PARAMETER_ERROR,
                         ERROR_INVALID_PARAMETER, "non-zero ops Reserved0",
                         timeout_ms, unexpected_mount);

  // Complete non-NULL trailing callback pointer is accepted and ignored.
  ops_buf.fill(0);
  ext_ops->StructSize = static_cast<ULONG>(kExtOpsSize);
  const uintptr_t fake_cb = static_cast<uintptr_t>(0xDEADBEEFu);
  std::memcpy(ops_buf.data() + sizeof(DOKAN_OPERATIONS), &fake_cb,
              sizeof(fake_cb));
  DOKAN_OPTIONS empty_mp = MakeValidTestOptions(L"");
  ExpectCreateFsRejected(
      &empty_mp, ext_ops, DOKAN_MOUNT_POINT_ERROR, ERROR_INVALID_PARAMETER,
      "complete trailing ops pointer accepted", timeout_ms, unexpected_mount);

  // Oversized MountPoint (> 32754 WCHARs) and UNCName (> 32766 WCHARs) fail
  // cleanly with ERROR_FILENAME_EXCED_RANGE, while 32754-WCHAR MountPoint
  // passes the length guard and reaches option-combination validation.
  DOKAN_OPERATIONS valid_ops{};
  valid_ops.StructSize = static_cast<ULONG>(sizeof(valid_ops));
  const std::wstring max_mp =
      L"C:\\" +
      std::wstring(size_t{DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS} - 3u, L'a');
  DOKAN_OPTIONS max_mp_opts = MakeValidTestOptions(max_mp.c_str());
  max_mp_opts.Options =
      DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_MOUNT_MANAGER;
  ExpectCreateFsRejected(&max_mp_opts, &valid_ops, DOKAN_MOUNT_POINT_ERROR,
                         ERROR_INVALID_PARAMETER, "max-length MountPoint",
                         timeout_ms, unexpected_mount);

  const std::wstring long_mp = max_mp + L'a';
  DOKAN_OPTIONS long_mp_opts = MakeValidTestOptions(long_mp.c_str());
  long_mp_opts.Options = 0ULL;
  ExpectCreateFsRejected(&long_mp_opts, &valid_ops, DOKAN_MOUNT_POINT_ERROR,
                         ERROR_FILENAME_EXCED_RANGE, "oversized MountPoint",
                         timeout_ms, unexpected_mount);

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().RemoveMountPoint(long_mp.c_str()), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILENAME_EXCED_RANGE));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().RemoveMountPoint(nullptr), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().RemoveMountPoint(L""), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().RemoveMountPoint(L"\\"), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().RemoveMountPoint(L"C:\\\\"), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  DOKAN_OPTIONS double_slash_opts = MakeValidTestOptions(L"C:\\\\");
  double_slash_opts.Options = 0ULL;
  ExpectCreateFsRejected(&double_slash_opts, &valid_ops,
                         DOKAN_MOUNT_POINT_ERROR, ERROR_INVALID_PARAMETER,
                         "double-slash drive root MountPoint", timeout_ms,
                         unexpected_mount);

  const std::wstring long_unc =
      L"\\" + std::wstring(size_t{DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS}, L'u');
  DOKAN_OPTIONS long_unc_net = MakeValidTestOptions(mp.c_str());
  long_unc_net.Options = DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION;
  long_unc_net.UNCName = long_unc.c_str();
  ExpectCreateFsRejected(&long_unc_net, &valid_ops, DOKAN_MOUNT_POINT_ERROR,
                         ERROR_FILENAME_EXCED_RANGE,
                         "oversized network UNCName", timeout_ms,
                         unexpected_mount);

  DOKAN_OPTIONS long_unc_local = MakeValidTestOptions(mp.c_str());
  long_unc_local.UNCName = long_unc.c_str();
  ExpectCreateFsRejected(&long_unc_local, &valid_ops, DOKAN_MOUNT_POINT_ERROR,
                         ERROR_INVALID_PARAMETER,
                         "oversized non-network UNCName", timeout_ms,
                         unexpected_mount);
}

TEST(HarnessSmokeTest, CreateFileSystemValidatesOptionsAndOperationsStructs) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  const DOKAN_OPTIONS valid_opts =
      MakeValidTestOptions(slot.mount_point().c_str());
  DOKAN_OPERATIONS valid_ops{};
  valid_ops.StructSize = static_cast<ULONG>(sizeof(valid_ops));
  bool unexpected_mount = false;

  ExpectCreateFsRejected(nullptr, &valid_ops, DOKAN_INVALID_PARAMETER_ERROR,
                         ERROR_INVALID_PARAMETER, "null options", timeout_ms,
                         &unexpected_mount);
  ExpectCreateFsRejected(&valid_opts, nullptr, DOKAN_INVALID_PARAMETER_ERROR,
                         ERROR_INVALID_PARAMETER, "null operations", timeout_ms,
                         &unexpected_mount);
  ExpectCreateFsRejected(nullptr, nullptr, DOKAN_INVALID_PARAMETER_ERROR,
                         ERROR_INVALID_PARAMETER, "null both", timeout_ms,
                         &unexpected_mount);

  LifecycleExports::FnMain dokan_main = nullptr;
  ASSERT_TRUE(ResolveExport(GetDokanApi().module, "DokanMain", &dokan_main));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(dokan_main(nullptr, &valid_ops), DOKAN_INVALID_PARAMETER_ERROR);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(dokan_main(&valid_opts, nullptr), DOKAN_INVALID_PARAMETER_ERROR);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));

  CheckRejectedOptionsFields(slot.mount_point(), valid_ops, timeout_ms,
                             &unexpected_mount);
  CheckRejectedOperationsAndStrings(slot.mount_point(), timeout_ms,
                                    &unexpected_mount);
  if (!unexpected_mount) {
    slot_guard.Disarm();
  }
}

TEST(HarnessSmokeTest, CreateFileSystemValidatesVolumeSecurityDescriptor) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;
  std::vector<uint8_t> valid_sd;
  std::vector<uint8_t> full_sd;
  std::vector<uint8_t> owner_only_sd;
  ASSERT_TRUE(SddlToBytes(L"D:(A;;GA;;;WD)", &valid_sd, &error)) << error;
  ASSERT_TRUE(SddlToBytes(L"O:BAG:SYD:(A;;GA;;;WD)S:(AU;SAFA;GA;;;WD)",
                          &full_sd, &error))
      << error;
  ASSERT_TRUE(SddlToBytes(L"O:BA", &owner_only_sd, &error)) << error;

  {
    MountSlot slot;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    DOKAN_OPERATIONS ops{};
    ops.StructSize = static_cast<ULONG>(sizeof(ops));
    bool unexpected_mount = false;

    const auto check_sd = [&](const void *ptr, ULONG len, DWORD expected_err,
                              const char *label) {
      DOKAN_OPTIONS opts = MakeValidTestOptions(slot.mount_point().c_str());
      opts.VolumeSecurityDescriptor = ptr;
      opts.VolumeSecurityDescriptorLength = len;
      ExpectCreateFsRejected(&opts, &ops, DOKAN_INVALID_PARAMETER_ERROR,
                             expected_err, label, timeout_ms,
                             &unexpected_mount);
    };

    check_sd(nullptr, static_cast<ULONG>(sizeof(SECURITY_DESCRIPTOR_RELATIVE)),
             ERROR_INVALID_PARAMETER, "null ptr with nonzero len");
    check_sd(valid_sd.data(), 0u, ERROR_INVALID_PARAMETER,
             "non-null ptr with zero len");
    check_sd(valid_sd.data(), 1u, ERROR_INVALID_SECURITY_DESCR, "len 1");
    check_sd(valid_sd.data(),
             static_cast<ULONG>(sizeof(SECURITY_DESCRIPTOR_RELATIVE)) - 1u,
             ERROR_INVALID_SECURITY_DESCR, "len below relative header");
    std::vector<uint8_t> oversized(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE + 1u, 0);
    check_sd(oversized.data(), static_cast<ULONG>(oversized.size()),
             ERROR_INVALID_SECURITY_DESCR, "len above max");
    check_sd(valid_sd.data(), static_cast<ULONG>(valid_sd.size() - 1u),
             ERROR_INVALID_SECURITY_DESCR, "truncated valid SD");

    SECURITY_DESCRIPTOR abs_sd{};
    ASSERT_NE(
        ::InitializeSecurityDescriptor(&abs_sd, SECURITY_DESCRIPTOR_REVISION),
        FALSE);
    ACL empty_dacl{};
    ASSERT_NE(::InitializeAcl(&empty_dacl, sizeof(empty_dacl), ACL_REVISION),
              FALSE);
    ASSERT_NE(
        ::SetSecurityDescriptorDacl(&abs_sd, /*bDaclPresent=*/TRUE, &empty_dacl,
                                    /*bDaclDefaulted=*/FALSE),
        FALSE);
    check_sd(&abs_sd, static_cast<ULONG>(sizeof(abs_sd)),
             ERROR_INVALID_SECURITY_DESCR, "absolute SD");

    ASSERT_GE(valid_sd.size(), sizeof(SECURITY_DESCRIPTOR_RELATIVE));
    std::vector<uint8_t> raw_non_rel = valid_sd;
    SECURITY_DESCRIPTOR_RELATIVE non_rel_hdr{};
    std::memcpy(&non_rel_hdr, raw_non_rel.data(), sizeof(non_rel_hdr));
    non_rel_hdr.Control &= static_cast<SECURITY_DESCRIPTOR_CONTROL>(
        ~static_cast<unsigned int>(SE_SELF_RELATIVE));
    std::memcpy(raw_non_rel.data(), &non_rel_hdr, sizeof(non_rel_hdr));
    check_sd(raw_non_rel.data(), static_cast<ULONG>(raw_non_rel.size()),
             ERROR_INVALID_SECURITY_DESCR, "missing SE_SELF_RELATIVE");

    const auto raw_no_dacl = MakeRawRelativeSd(SE_SELF_RELATIVE);
    check_sd(raw_no_dacl.data(), static_cast<ULONG>(raw_no_dacl.size()),
             ERROR_INVALID_SECURITY_DESCR, "raw !SE_DACL_PRESENT");
    check_sd(owner_only_sd.data(), static_cast<ULONG>(owner_only_sd.size()),
             ERROR_INVALID_SECURITY_DESCR, "SDDL O:BA !SE_DACL_PRESENT");

    const auto raw_null_dacl =
        MakeRawRelativeSd(SE_SELF_RELATIVE | SE_DACL_PRESENT);
    check_sd(raw_null_dacl.data(), static_cast<ULONG>(raw_null_dacl.size()),
             ERROR_INVALID_SECURITY_DESCR, "raw SE_DACL_PRESENT with Dacl==0");

    if (!unexpected_mount) {
      slot_guard.Disarm();
    }
  }

  // Explicit DACL and valid Owner/Group/SACL (ignored by driver) are accepted.
  for (const auto *sd_bytes : {&valid_sd, &full_sd}) {
    auto fs = ControllableFs::Create(L"ValidSdVol");
    MountConfig cfg;
    cfg.extra_options = DOKAN_OPTION_CURRENT_SESSION;
    cfg.volume_security_descriptor = *sd_bytes;
    ScopedMount mount;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

struct SnapshotProbe {
  DOKAN_HANDLE *handle_slot = nullptr;
  uintptr_t caller_opts_addr = 0;
  uintptr_t caller_mp_addr = 0;
  uintptr_t caller_sd_addr = 0;
  std::wstring expected_mp;
  std::vector<uint8_t> expected_sd;
  ULONG expected_version = 0;
  ULONG64 expected_options = 0;
  ULONG64 expected_req_features = 0;
  ULONG expected_sector = 0;
  ULONG expected_alloc = 0;
  decltype(DOKAN_OPERATIONS::Mounted) orig_mounted = nullptr;
  decltype(DOKAN_OPERATIONS::ReadFile) orig_read = nullptr;
  decltype(DOKAN_OPERATIONS::Unmounted) orig_unmounted = nullptr;
  std::atomic<bool> caller_freed{false};
  std::atomic<DOKAN_HANDLE> mounted_handle{nullptr};
  std::atomic<bool> mounted_get_features_ok{false};
  std::atomic<ULONG64> mounted_features{0};
  std::atomic<bool> mounted_snapshot_ok{false};
  std::atomic<int> post_free_read_checks{0};
  std::atomic<bool> read_snapshot_ok{true};
  std::atomic<bool> unmounted_snapshot_ok{false};
};

bool SnapshotMatches(const SnapshotProbe &probe, const DOKAN_OPTIONS *snap) {
  if (snap == nullptr ||
      reinterpret_cast<uintptr_t>(snap) == probe.caller_opts_addr) {
    return false;
  }
  if (snap->StructSize != static_cast<ULONG>(sizeof(DOKAN_OPTIONS)) ||
      snap->Version != probe.expected_version ||
      snap->Options != probe.expected_options ||
      snap->RequestedFeatures != probe.expected_req_features ||
      snap->SectorSize != probe.expected_sector ||
      snap->AllocationUnitSize != probe.expected_alloc) {
    return false;
  }
  if (snap->MountPoint == nullptr ||
      reinterpret_cast<uintptr_t>(snap->MountPoint) == probe.caller_mp_addr ||
      probe.expected_mp != snap->MountPoint) {
    return false;
  }
  if (snap->VolumeSecurityDescriptorLength !=
      static_cast<ULONG>(probe.expected_sd.size())) {
    return false;
  }
  if (probe.expected_sd.empty()) {
    return snap->VolumeSecurityDescriptor == nullptr;
  }
  return snap->VolumeSecurityDescriptor != nullptr &&
         reinterpret_cast<uintptr_t>(snap->VolumeSecurityDescriptor) !=
             probe.caller_sd_addr &&
         std::memcmp(snap->VolumeSecurityDescriptor, probe.expected_sd.data(),
                     probe.expected_sd.size()) == 0;
}

NTSTATUS DOKAN_CALLBACK ProbeMounted(LPCWSTR mount_point,
                                     const DOKAN_FILE_INFO *info) {
  auto probe = std::static_pointer_cast<SnapshotProbe>(
      ControllableFs::UserDataFromInfo(info));
  if (probe != nullptr) {
    const DOKAN_HANDLE h =
        (probe->handle_slot != nullptr) ? *probe->handle_slot : nullptr;
    probe->mounted_handle.store(h, std::memory_order_release);
    if (h != nullptr) {
      ULONG64 features = 0;
      const BOOL ok = GetDokanApi().GetActiveFeatures(h, &features);
      probe->mounted_get_features_ok.store(ok != FALSE,
                                           std::memory_order_release);
      probe->mounted_features.store(features, std::memory_order_release);
    }
    probe->mounted_snapshot_ok.store(
        SnapshotMatches(*probe, info->DokanOptions), std::memory_order_release);
    if (probe->orig_mounted != nullptr) {
      return probe->orig_mounted(mount_point, info);
    }
  }
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK ProbeReadFile(LPCWSTR file_name, LPVOID buffer,
                                      DWORD buffer_length, LPDWORD read_length,
                                      LONGLONG offset,
                                      const DOKAN_FILE_INFO *info) {
  auto probe = std::static_pointer_cast<SnapshotProbe>(
      ControllableFs::UserDataFromInfo(info));
  if (probe != nullptr && probe->caller_freed.load(std::memory_order_acquire)) {
    if (!SnapshotMatches(*probe, info->DokanOptions)) {
      probe->read_snapshot_ok.store(false, std::memory_order_release);
    }
    probe->post_free_read_checks.fetch_add(1, std::memory_order_acq_rel);
  }
  if (probe != nullptr && probe->orig_read != nullptr) {
    return probe->orig_read(file_name, buffer, buffer_length, read_length,
                            offset, info);
  }
  return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS DOKAN_CALLBACK ProbeUnmounted(const DOKAN_FILE_INFO *info) {
  auto probe = std::static_pointer_cast<SnapshotProbe>(
      ControllableFs::UserDataFromInfo(info));
  if (probe != nullptr) {
    probe->unmounted_snapshot_ok.store(
        SnapshotMatches(*probe, info->DokanOptions), std::memory_order_release);
    if (probe->orig_unmounted != nullptr) {
      return probe->orig_unmounted(info);
    }
  }
  return STATUS_SUCCESS;
}

void ExpectMountListMasksPrivateBits(const std::wstring &mount_point) {
  std::wstring device_name;
  std::string error;
  ASSERT_TRUE(FindActiveMountPoint(mount_point, &device_name, &error)) << error;
  ULONG count = 0;
  const DOKAN_MOUNT_POINT_INFO *list =
      GetDokanApi().GetMountPointList(/*uncOnly=*/FALSE, &count);
  ASSERT_NE(list, nullptr);
  bool found = false;
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    if (device_name == entry->DeviceName) {
      found = true;
      EXPECT_EQ(entry->MountOptions & DOKAN_OPTION_PRIVATE_MASK, 0ULL);
    }
  }
  GetDokanApi().ReleaseMountPointList(list);
  EXPECT_TRUE(found);
}

TEST(HarnessSmokeTest,
     CreateFileSystemSnapshotsOptionsAndPublishesHandleBeforeMounted) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &api = GetDokanApi();
  std::string error;
  std::vector<uint8_t> expected_sd;
  ASSERT_TRUE(SddlToBytes(L"D:(A;;GA;;;WD)", &expected_sd, &error)) << error;

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring expected_mp = slot.mount_point();

  auto fs = ControllableFs::Create(L"SnapshotVol");
  const std::vector<uint8_t> payload = {'s', 'n', 'a', 'p', '3'};
  fs->SeedFile(L"\\hello.txt", payload);
  auto fs_holder = std::make_unique<std::shared_ptr<ControllableFs>>(fs);

  constexpr size_t kExtOptsSize = sizeof(DOKAN_OPTIONS) + 8u;
  constexpr size_t kExtOpsSize = sizeof(DOKAN_OPERATIONS) + sizeof(void *);
  auto opts_storage = std::make_unique<uint64_t[]>(kExtOptsSize / 8u);
  auto ops_storage = std::make_unique<uint64_t[]>((kExtOpsSize + 7u) / 8u);
  auto mp_storage = std::make_unique<WCHAR[]>(expected_mp.size() + 1u);
  std::memcpy(mp_storage.get(), expected_mp.c_str(),
              (expected_mp.size() + 1u) * sizeof(WCHAR));
  auto sd_storage = std::make_unique<uint8_t[]>(expected_sd.size());
  std::memcpy(sd_storage.get(), expected_sd.data(), expected_sd.size());

  auto *caller_opts = reinterpret_cast<DOKAN_OPTIONS *>(opts_storage.get());
  auto *caller_ops = reinterpret_cast<DOKAN_OPERATIONS *>(ops_storage.get());
  *caller_ops = fs->BuildOperations();

  DOKAN_HANDLE handle = nullptr;
  constexpr ULONG kVersion = DOKAN_MAKE_VERSION(3, 12, 5);
  constexpr ULONG64 kOptions =
      DOKAN_OPTION_CURRENT_SESSION | (1ULL << 56u) | (1ULL << 63u);
  constexpr ULONG64 kReqFeatures = DOKAN_FEATURE_NETWORK_FS |
                                   DOKAN_FEATURE_OPTIONAL_FSCTLS |
                                   (1ULL << 20u) | (1ULL << 56u);

  auto probe = std::make_shared<SnapshotProbe>();
  probe->handle_slot = &handle;
  probe->caller_opts_addr = reinterpret_cast<uintptr_t>(caller_opts);
  probe->caller_mp_addr = reinterpret_cast<uintptr_t>(mp_storage.get());
  probe->caller_sd_addr = reinterpret_cast<uintptr_t>(sd_storage.get());
  probe->expected_mp = expected_mp;
  probe->expected_sd = expected_sd;
  probe->expected_version = kVersion;
  probe->expected_options = kOptions;
  probe->expected_req_features = kReqFeatures;
  probe->expected_sector = 4096u;
  probe->expected_alloc = 4096u;
  probe->orig_mounted = caller_ops->Mounted;
  probe->orig_read = caller_ops->ReadFile;
  probe->orig_unmounted = caller_ops->Unmounted;
  fs->SetUserData(probe);

  caller_ops->StructSize = static_cast<ULONG>(kExtOpsSize);
  caller_ops->Mounted = &ProbeMounted;
  caller_ops->ReadFile = &ProbeReadFile;
  caller_ops->Unmounted = &ProbeUnmounted;
  const uintptr_t trailing_cb = static_cast<uintptr_t>(0xCAFEBABEu);
  std::memcpy(
      reinterpret_cast<uint8_t *>(ops_storage.get()) + sizeof(DOKAN_OPERATIONS),
      &trailing_cb, sizeof(trailing_cb));

  caller_opts->StructSize = static_cast<ULONG>(kExtOptsSize);
  caller_opts->Version = kVersion;
  caller_opts->Options = kOptions;
  caller_opts->GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(fs_holder.get()));
  caller_opts->RequestedFeatures = kReqFeatures;
  caller_opts->SectorSize = 4096u;
  caller_opts->AllocationUnitSize = 0u;
  caller_opts->MountPoint = mp_storage.get();
  caller_opts->VolumeSecurityDescriptor = sd_storage.get();
  caller_opts->VolumeSecurityDescriptorLength =
      static_cast<ULONG>(expected_sd.size());

  const int rc = api.CreateFileSystem(caller_opts, caller_ops, &handle);
  ASSERT_EQ(rc, DOKAN_SUCCESS)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_NE(handle, nullptr);

  // Caller struct must remain completely unmutated (including 0 default).
  EXPECT_EQ(caller_opts->StructSize, static_cast<ULONG>(kExtOptsSize));
  EXPECT_EQ(caller_opts->SectorSize, 4096u);
  EXPECT_EQ(caller_opts->AllocationUnitSize, 0u);

  // Poison and free all caller-owned inputs immediately after mount returns.
  PoisonBytes(opts_storage.get(), kExtOptsSize);
  PoisonBytes(ops_storage.get(), kExtOpsSize);
  PoisonBytes(mp_storage.get(), (expected_mp.size() + 1u) * sizeof(WCHAR));
  PoisonBytes(sd_storage.get(), expected_sd.size());
  opts_storage.reset();
  ops_storage.reset();
  mp_storage.reset();
  sd_storage.reset();
  probe->caller_freed.store(true, std::memory_order_release);

  EXPECT_EQ(probe->mounted_handle.load(std::memory_order_acquire), handle);
  EXPECT_TRUE(probe->mounted_get_features_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe->mounted_features.load(std::memory_order_acquire),
            DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS);
  EXPECT_TRUE(probe->mounted_snapshot_ok.load(std::memory_order_acquire));

  ExpectMountListMasksPrivateBits(expected_mp);

  if (WaitForDispatchReady(fs, expected_mp, timeout_ms, &error)) {
    const std::wstring path = fstest::core::JoinPath(expected_mp, L"hello.txt");
    fstest::core::UniqueHandle h(
        ::CreateFileW(path.c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    if (h.valid()) {
      std::vector<uint8_t> buf(payload.size(), 0u);
      DWORD read = 0;
      EXPECT_NE(::ReadFile(h.get(), buf.data(), static_cast<DWORD>(buf.size()),
                           &read, nullptr),
                FALSE);
      EXPECT_EQ(read, static_cast<DWORD>(payload.size()));
      EXPECT_EQ(buf, payload);
    }
  } else {
    ADD_FAILURE() << error;
  }

  static_cast<void>(api.RemoveMountPoint(expected_mp.c_str()));
  if (api.WaitForFileSystemClosed(handle, timeout_ms) == WAIT_OBJECT_0) {
    api.CloseHandle(handle);
    slot_guard.Disarm();
  } else {
    MarkMountAbandoned();
    static_cast<void>(fs_holder.release());
    FAIL() << "Timed out unmounting snapshot test volume";
  }

  EXPECT_GT(probe->post_free_read_checks.load(std::memory_order_acquire), 0);
  EXPECT_TRUE(probe->read_snapshot_ok.load(std::memory_order_acquire));
  EXPECT_TRUE(probe->unmounted_snapshot_ok.load(std::memory_order_acquire));

  // Verify 0/0 geometry resolves to 512/512 on the snapshot.
  auto fs_def = ControllableFs::Create(L"DefGeomVol");
  auto def_probe = std::make_shared<SnapshotProbe>();
  MountSlot def_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&def_slot, &error)) << error;
  SlotAbandonGuard def_guard(&def_slot);
  def_probe->expected_mp = def_slot.mount_point();
  def_probe->expected_version = DOKAN_VERSION;
  def_probe->expected_options = DOKAN_OPTION_CURRENT_SESSION;
  def_probe->expected_sector = 512u;
  def_probe->expected_alloc = 512u;
  fs_def->SetUserData(def_probe);
  MountConfig def_cfg;
  def_cfg.explicit_mount_point = def_slot.mount_point();
  def_cfg.extra_options = DOKAN_OPTION_CURRENT_SESSION;
  def_cfg.sector_size = 0u;
  def_cfg.allocation_unit_size = 0u;
  def_cfg.customize_ops = [def_probe](DOKAN_OPERATIONS *ops) {
    def_probe->orig_mounted = ops->Mounted;
    ops->Mounted = &ProbeMounted;
  };
  ScopedMount def_mount;
  ASSERT_TRUE(def_mount.Mount(fs_def, def_cfg, &error)) << error;
  EXPECT_TRUE(def_probe->mounted_snapshot_ok.load(std::memory_order_acquire));
  ASSERT_TRUE(def_mount.Unmount(timeout_ms, &error)) << error;
  def_guard.Disarm();
}

TEST(HarnessSmokeTest, GetActiveFeaturesAndFeatureNegotiation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &api = GetDokanApi();
  ASSERT_NE(api.GetActiveFeatures, nullptr);

  ULONG64 out = 0xFFFFFFFFFFFFFFFFULL;
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(api.GetActiveFeatures(nullptr, &out), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_HANDLE));
  EXPECT_EQ(out, 0ULL);

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(api.GetActiveFeatures(nullptr, nullptr), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_HANDLE));

  std::string error;
  {
    MountSlot slot;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    DOKAN_OPERATIONS ops{};
    ops.StructSize = static_cast<ULONG>(sizeof(ops));
    bool unexpected_mount = false;

    DOKAN_OPTIONS opts = MakeValidTestOptions(slot.mount_point().c_str());
    opts.RequestedFeatures = DOKAN_FEATURE_NETWORK_FS;
    opts.RequiredFeatures = DOKAN_FEATURE_OPTIONAL_FSCTLS;
    ExpectCreateFsRejected(
        &opts, &ops, DOKAN_INVALID_PARAMETER_ERROR, ERROR_INVALID_PARAMETER,
        "required not subset (DOKAN_FEATURE_OPTIONAL_FSCTLS)", timeout_ms,
        &unexpected_mount);

    opts.RequestedFeatures = 0ULL;
    opts.RequiredFeatures = DOKAN_FEATURE_NETWORK_FS;
    ExpectCreateFsRejected(&opts, &ops, DOKAN_INVALID_PARAMETER_ERROR,
                           ERROR_INVALID_PARAMETER,
                           "required not subset (DOKAN_FEATURE_NETWORK_FS)",
                           timeout_ms, &unexpected_mount);

    opts.RequestedFeatures = (1ULL << 20u);
    opts.RequiredFeatures = (1ULL << 20u);
    ExpectCreateFsRejected(&opts, &ops, DOKAN_START_ERROR, ERROR_NOT_SUPPORTED,
                           "unmet required standard feature", timeout_ms,
                           &unexpected_mount);
    if (!unexpected_mount) {
      slot_guard.Disarm();
    }
  }

  struct FeatureCase {
    ULONG64 requested;
    ULONG64 required;
    ULONG64 expected_active;
  };
  constexpr FeatureCase kCases[] = {
      {0ULL, 0ULL, 0ULL},
      {DOKAN_FEATURE_OPTIONAL_FSCTLS, 0ULL, DOKAN_FEATURE_OPTIONAL_FSCTLS},
      {DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS |
           (1ULL << 20u) | (1ULL << 56u),
       DOKAN_FEATURE_NETWORK_FS | (1ULL << 63u),
       DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS},
  };
  for (const FeatureCase &tc : kCases) {
    SCOPED_TRACE(tc.requested);
    auto fs = ControllableFs::Create(L"FeatVol");
    MountConfig cfg;
    cfg.extra_options = DOKAN_OPTION_CURRENT_SESSION;
    cfg.requested_features = tc.requested;
    cfg.required_features = tc.required;
    ScopedMount mount;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;

    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(api.GetActiveFeatures(mount.dokan_handle(), nullptr), FALSE);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));

    ULONG64 active = 0xFFFFFFFFFFFFFFFFULL;
    EXPECT_NE(api.GetActiveFeatures(mount.dokan_handle(), &active), FALSE);
    EXPECT_EQ(active, tc.expected_active);
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

TEST(HarnessSmokeTest, PerInstanceLoggingStdErrDecouplingAndIsolation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  std::string stderr_only;
  RunLifecycleSubprocess(L"mount-stderr-only", timeout_ms, &stderr_only);
  EXPECT_NE(stderr_only.find("MountPoint cannot be empty"), std::string::npos)
      << stderr_only;
  EXPECT_EQ(stderr_only.find("Dokan: use stderr"), std::string::npos)
      << stderr_only;
  EXPECT_EQ(stderr_only.find("Dokan: debug mode on"), std::string::npos)
      << stderr_only;
  EXPECT_EQ(stderr_only.find(kInvalidServiceNameAscii), std::string::npos)
      << stderr_only;
  EXPECT_EQ(stderr_only.find("0x92004"), std::string::npos) << stderr_only;

  std::string stderr_debug;
  RunLifecycleSubprocess(L"mount-stderr-debug", timeout_ms, &stderr_debug);
  EXPECT_NE(stderr_debug.find("Dokan: debug mode on"), std::string::npos)
      << stderr_debug;
  EXPECT_NE(stderr_debug.find("Dokan: use stderr"), std::string::npos)
      << stderr_debug;
  EXPECT_NE(stderr_debug.find("MountPoint cannot be empty"), std::string::npos)
      << stderr_debug;
  EXPECT_EQ(stderr_debug.find(kInvalidServiceNameAscii), std::string::npos)
      << stderr_debug;
  EXPECT_EQ(stderr_debug.find("0x92004"), std::string::npos) << stderr_debug;

  std::string fallback_out;
  RunLifecycleSubprocess(L"mount-log-fallback", timeout_ms, &fallback_out);

  // Live mount with DOKAN_OPTION_STDERR alone must emit zero DEBUG messages.
  // Pin each LogCapture via ControllableFs::SetUserData so it stays alive with
  // ScopedMount's pinned context even if Mount() or Unmount() abandons a
  // still-live instance on unmount timeout.
  std::string error;
  {
    auto cap = std::make_shared<LogCapture>();
    auto fs = ControllableFs::Create(L"StdErrOnlyVol");
    fs->SetUserData(cap);
    fs->SeedFile(L"\\hello.txt", std::vector<uint8_t>{'x'});
    MountConfig cfg;
    cfg.extra_options = DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_STDERR;
    cfg.log_callback = &CaptureLogCallback;
    cfg.log_context = cap.get();
    ScopedMount mount;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    EXPECT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
    const bool unmounted = mount.Unmount(timeout_ms, &error);
    EXPECT_TRUE(unmounted) << error;
    if (unmounted) {
      EXPECT_EQ(LogCountAtLevel(cap.get(), DOKAN_LOG_LEVEL_DEBUG), 0u);
    }
  }

  // Two simultaneous mounts (A: dedicated worker via single_thread; B: batched
  // worker via DOKAN_OPTION_ALLOW_IPC_BATCHING) must keep logs isolated across
  // mount, worker-thread I/O, and unmount.
  auto cap_a = std::make_shared<LogCapture>();
  auto cap_b = std::make_shared<LogCapture>();
  auto fs_a = ControllableFs::Create(L"LogIsoA");
  auto fs_b = ControllableFs::Create(L"LogIsoB");
  fs_a->SetUserData(cap_a);
  fs_b->SetUserData(cap_b);
  fs_a->SeedFile(L"\\a.txt", std::vector<uint8_t>{'a', 'a'});
  fs_b->SeedFile(L"\\b.txt", std::vector<uint8_t>{'b', 'b'});

  MountConfig cfg_a;
  cfg_a.extra_options = DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_DEBUG;
  cfg_a.single_thread = true;
  cfg_a.log_callback = &CaptureLogCallback;
  cfg_a.log_context = cap_a.get();

  MountConfig cfg_b;
  cfg_b.extra_options = DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_DEBUG |
                        DOKAN_OPTION_ALLOW_IPC_BATCHING;
  cfg_b.log_callback = &CaptureLogCallback;
  cfg_b.log_context = cap_b.get();

  ScopedMount mount_a;
  ScopedMount mount_b;
  ASSERT_TRUE(mount_a.Mount(fs_a, cfg_a, &error)) << error;
  if (!mount_b.Mount(fs_b, cfg_b, &error)) {
    std::string unmount_err;
    EXPECT_TRUE(mount_a.Unmount(timeout_ms, &unmount_err)) << unmount_err;
    FAIL() << error;
  }
  const std::wstring mounted_a = L"mounted: " + mount_a.mount_point();
  const std::wstring mounted_b = L"mounted: " + mount_b.mount_point();

  if (WaitForDispatchReady(fs_a, mount_a, timeout_ms, &error) &&
      WaitForDispatchReady(fs_b, mount_b, timeout_ms, &error)) {
    fstest::core::UniqueHandle ha(
        ::CreateFileW(mount_a.Path(L"a.txt").c_str(), GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    fstest::core::UniqueHandle hb(
        ::CreateFileW(mount_b.Path(L"b.txt").c_str(), GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(ha.valid());
    EXPECT_TRUE(hb.valid());
    if (ha.valid()) {
      EXPECT_NE(::FlushFileBuffers(ha.get()), FALSE);
    }
    if (hb.valid()) {
      const char data[4] = {'1', '2', '3', '4'};
      DWORD written = 0;
      EXPECT_NE(::WriteFile(hb.get(), data, sizeof(data), &written, nullptr),
                FALSE);
      EXPECT_EQ(written, 4u);
    }
    EXPECT_TRUE(
        HasLogContaining(cap_a.get(), DOKAN_LOG_LEVEL_DEBUG, L"###Flush"));
    EXPECT_FALSE(
        HasLogContaining(cap_a.get(), DOKAN_LOG_LEVEL_DEBUG, L"###WriteFile"));
    EXPECT_TRUE(
        HasLogContaining(cap_b.get(), DOKAN_LOG_LEVEL_DEBUG, L"###WriteFile"));
    EXPECT_FALSE(
        HasLogContaining(cap_b.get(), DOKAN_LOG_LEVEL_DEBUG, L"###Flush"));
  } else {
    ADD_FAILURE() << error;
  }

  std::string unmount_err_b;
  std::string unmount_err_a;
  const bool unmounted_b = mount_b.Unmount(timeout_ms, &unmount_err_b);
  const bool unmounted_a = mount_a.Unmount(timeout_ms, &unmount_err_a);
  EXPECT_TRUE(unmounted_b) << unmount_err_b;
  EXPECT_TRUE(unmounted_a) << unmount_err_a;
  if (unmounted_a && unmounted_b) {
    EXPECT_TRUE(
        HasLogContaining(cap_a.get(), DOKAN_LOG_LEVEL_DEBUG, mounted_a));
    EXPECT_FALSE(
        HasLogContaining(cap_a.get(), DOKAN_LOG_LEVEL_DEBUG, mounted_b));
    EXPECT_TRUE(
        HasLogContaining(cap_b.get(), DOKAN_LOG_LEVEL_DEBUG, mounted_b));
    EXPECT_FALSE(
        HasLogContaining(cap_b.get(), DOKAN_LOG_LEVEL_DEBUG, mounted_a));
    EXPECT_EQ(cap_a->active_calls.load(), 0);
    EXPECT_EQ(cap_b->active_calls.load(), 0);
  }
}

VOID DOKAN_CALLBACK DiscardLogMessage(ULONG, LPCWSTR, PVOID) {}

struct ArenaEntryCopy {
  ULONG type = 0;
  ULONG session_id = 0;
  ULONG64 mount_options = 0;
  std::wstring mount_point;
  std::wstring unc_name;
  std::wstring device_name;
};

bool CollectAndVerifyMountArena(bool unc_only,
                                std::vector<ArenaEntryCopy> *out) {
  out->clear();
  const auto &api = GetDokanApi();
  ULONG count = 0xDEADBEEFu;
  const DOKAN_MOUNT_POINT_INFO *list =
      api.GetMountPointList(static_cast<BOOL>(unc_only), &count);
  if (list == nullptr) {
    ADD_FAILURE() << "DokanGetMountPointList failed: "
                  << fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  ULONG walked = 0;
  for (; walked < count && entry != nullptr;
       ++walked, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    const auto addr = reinterpret_cast<uintptr_t>(entry);
    EXPECT_EQ(addr % 8u, 0u);
    EXPECT_EQ(entry->StructSize,
              static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
    EXPECT_EQ(entry->ReservedPtr, nullptr);
    if (walked + 1u < count) {
      EXPECT_GT(entry->NextEntryOffset,
                static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
      EXPECT_EQ(entry->NextEntryOffset % 8u, 0u);
    } else {
      EXPECT_EQ(entry->NextEntryOffset, 0u);
    }
    EXPECT_NE(entry->MountPoint, nullptr);
    EXPECT_NE(entry->UNCName, nullptr);
    EXPECT_NE(entry->DeviceName, nullptr);
    if (entry->MountPoint != nullptr && entry->UNCName != nullptr &&
        entry->DeviceName != nullptr) {
      EXPECT_EQ(reinterpret_cast<uintptr_t>(entry->MountPoint) % sizeof(WCHAR),
                0u);
      EXPECT_EQ(reinterpret_cast<uintptr_t>(entry->UNCName) % sizeof(WCHAR),
                0u);
      EXPECT_EQ(reinterpret_cast<uintptr_t>(entry->DeviceName) % sizeof(WCHAR),
                0u);
      EXPECT_EQ(std::wstring_view(entry->MountPoint).find(L"\\DosDevices\\"),
                std::wstring_view::npos);
      out->push_back({entry->Type, entry->SessionId, entry->MountOptions,
                      entry->MountPoint, entry->UNCName, entry->DeviceName});
    }
  }
  EXPECT_EQ(walked, count);
  if (count > 0u) {
    EXPECT_EQ(entry, nullptr);
  }
  api.ReleaseMountPointList(list);
  return walked == count;
}

const ArenaEntryCopy *FindArenaEntryByMountPoint(
    const std::vector<ArenaEntryCopy> &entries, std::wstring_view mp) {
  for (const auto &entry : entries) {
    if (fstest::core::EqualsIgnoreCase(entry.mount_point, mp)) {
      return &entry;
    }
  }
  return nullptr;
}

TEST(HarnessSmokeTest, MountPointListArenaContractAndMultiMountWalk) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &api = GetDokanApi();

  // NULL nbRead fails with ERROR_INVALID_PARAMETER; Release(NULL) is a no-op.
  for (const bool unc_only : {false, true}) {
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(api.GetMountPointList(static_cast<BOOL>(unc_only), nullptr),
              nullptr);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  }
  api.ReleaseMountPointList(nullptr);

  // Empty list returns a non-NULL sentinel with *nbRead == 0.
  std::vector<ArenaEntryCopy> initial_all;
  ASSERT_TRUE(CollectAndVerifyMountArena(/*unc_only=*/false, &initial_all));
  EXPECT_TRUE(initial_all.empty());

  std::string error;
  auto disk_fs = ControllableFs::Create(L"ArenaDisk");
  MountConfig disk_cfg;
  disk_cfg.kind = MountKind::kDriveLetter;
  disk_cfg.single_thread = true;
  disk_cfg.log_callback = &DiscardLogMessage;
  disk_cfg.extra_options = DOKAN_OPTION_CURRENT_SESSION |
                           DOKAN_OPTION_WRITE_PROTECT |
                           DOKAN_OPTION_POSIX_UNLINK_RENAME |
                           DOKAN_OPTION_DEBUG | DOKAN_OPTION_STDERR;
  ScopedMount disk_mount;
  ASSERT_TRUE(disk_mount.Mount(disk_fs, disk_cfg, &error)) << error;

  // With only a disk mount active, uncOnly=TRUE still returns a non-NULL
  // sentinel with *nbRead == 0.
  std::vector<ArenaEntryCopy> empty_unc;
  ASSERT_TRUE(CollectAndVerifyMountArena(/*unc_only=*/true, &empty_unc));
  EXPECT_TRUE(empty_unc.empty());

  auto dir_fs = ControllableFs::Create(L"ArenaDir");
  MountConfig dir_cfg;
  dir_cfg.kind = MountKind::kJunction;
  dir_cfg.single_thread = true;
  dir_cfg.extra_options = DOKAN_OPTION_ALT_STREAM | DOKAN_OPTION_CASE_SENSITIVE;
  ScopedMount dir_mount;
  ASSERT_TRUE(dir_mount.Mount(dir_fs, dir_cfg, &error)) << error;

  const std::wstring unc_name =
      L"\\dk4p" + std::to_wstring(::GetCurrentProcessId()) + L"t" +
      std::to_wstring(::GetTickCount64()) + L"\\share";
  auto net_fs = ControllableFs::Create(L"ArenaNet");
  MountConfig net_cfg;
  net_cfg.kind = MountKind::kDriveLetter;
  net_cfg.single_thread = true;
  net_cfg.unc_name = unc_name;
  net_cfg.extra_options = DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION |
                          DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE;
  ScopedMount net_mount;
  ASSERT_TRUE(net_mount.Mount(net_fs, net_cfg, &error)) << error;

  std::vector<ArenaEntryCopy> all_entries;
  ASSERT_TRUE(CollectAndVerifyMountArena(/*unc_only=*/false, &all_entries));
  EXPECT_GE(all_entries.size(), 3u);

  const ArenaEntryCopy *disk_entry =
      FindArenaEntryByMountPoint(all_entries, disk_mount.mount_point());
  ASSERT_NE(disk_entry, nullptr);
  EXPECT_EQ(disk_entry->type, static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM));
  EXPECT_EQ(disk_entry->mount_point, disk_mount.mount_point());
  EXPECT_TRUE(disk_entry->unc_name.empty());
  EXPECT_FALSE(disk_entry->device_name.empty());
  // DOKAN_EVENT_WRITE_PROTECT (1<<1) must not leak into DOKAN_OPTION_STDERR
  // (1<<1), and userland-only DEBUG/STDERR are never reported.
  EXPECT_EQ(disk_entry->mount_options, DOKAN_OPTION_CURRENT_SESSION |
                                           DOKAN_OPTION_WRITE_PROTECT |
                                           DOKAN_OPTION_POSIX_UNLINK_RENAME);
  EXPECT_EQ(disk_entry->mount_options & DOKAN_OPTION_STDERR, 0ULL);
  EXPECT_EQ(disk_entry->mount_options & DOKAN_OPTION_DEBUG, 0ULL);

  const ArenaEntryCopy *dir_entry =
      FindArenaEntryByMountPoint(all_entries, dir_mount.mount_point());
  ASSERT_NE(dir_entry, nullptr);
  EXPECT_EQ(dir_entry->type, static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM));
  EXPECT_EQ(dir_entry->mount_point, dir_mount.mount_point());
  EXPECT_TRUE(dir_entry->unc_name.empty());
  EXPECT_EQ(dir_entry->mount_options,
            DOKAN_OPTION_ALT_STREAM | DOKAN_OPTION_CASE_SENSITIVE);

  const ArenaEntryCopy *net_entry =
      FindArenaEntryByMountPoint(all_entries, net_mount.mount_point());
  ASSERT_NE(net_entry, nullptr);
  EXPECT_EQ(net_entry->type, static_cast<ULONG>(DOKAN_NETWORK_FILE_SYSTEM));
  EXPECT_EQ(net_entry->mount_point, net_mount.mount_point());
  EXPECT_EQ(net_entry->unc_name, unc_name);
  EXPECT_EQ(net_entry->mount_options,
            DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION |
                DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE);

  std::vector<ArenaEntryCopy> unc_entries;
  ASSERT_TRUE(CollectAndVerifyMountArena(/*unc_only=*/true, &unc_entries));
  EXPECT_EQ(FindArenaEntryByMountPoint(unc_entries, disk_mount.mount_point()),
            nullptr);
  EXPECT_EQ(FindArenaEntryByMountPoint(unc_entries, dir_mount.mount_point()),
            nullptr);
  EXPECT_NE(FindArenaEntryByMountPoint(unc_entries, net_mount.mount_point()),
            nullptr);

  // Exercise dokanctl /l a across multiple live arena entries.
  const std::wstring &dll_path = api.loaded_path;
  const size_t slash = dll_path.find_last_of(L"\\/");
  ASSERT_NE(slash, std::wstring::npos) << fstest::core::WideToUtf8(dll_path);
  const std::wstring dokanctl =
      fstest::core::JoinPath(dll_path.substr(0, slash), L"dokanctl.exe");
  ASSERT_NE(::GetFileAttributesW(dokanctl.c_str()), INVALID_FILE_ATTRIBUTES)
      << "Expected dokanctl.exe beside dokan3.dll at "
      << fstest::core::WideToUtf8(dokanctl);
  DWORD exit_code = 1;
  std::string output;
  ASSERT_TRUE(RunConsoleCommand(dokanctl, QuoteWindowsArg(dokanctl) + L" /l a",
                                timeout_ms, &exit_code, &output, &error))
      << error;
  EXPECT_EQ(exit_code, 0u) << output;
  EXPECT_EQ(output.find("\\DosDevices\\"), std::string::npos) << output;
  EXPECT_NE(output.find(fstest::core::WideToUtf8(disk_mount.mount_point())),
            std::string::npos)
      << output;
  // dokanctl prints via fwprintf in the default "C" locale (dokanctl.c), so
  // compare raw pipe bytes for the %TEMP%-based junction path only when it is
  // printable ASCII; the exact wide-string SDK path is already asserted above.
  const std::wstring &dir_mp = dir_mount.mount_point();
  const bool dir_is_ascii =
      std::all_of(dir_mp.begin(), dir_mp.end(),
                  [](wchar_t ch) { return ch >= 0x20 && ch <= 0x7E; });
  if (dir_is_ascii) {
    EXPECT_NE(output.find(fstest::core::WideToUtf8(dir_mp)), std::string::npos)
        << output;
  }
  EXPECT_NE(output.find(fstest::core::WideToUtf8(net_mount.mount_point())),
            std::string::npos)
      << output;
  EXPECT_NE(output.find(fstest::core::WideToUtf8(unc_name)), std::string::npos)
      << output;

  EXPECT_TRUE(net_mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(dir_mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(disk_mount.Unmount(timeout_ms, &error)) << error;
}

// Dynamically resolved Winsock exports so dokan_driver_test keeps its static
// PE import table within the base-OS allowlist (no ws2_32.dll/mswsock.dll).
struct WinsockApi {
  UniqueModule module;
  bool started = false;
  decltype(&::WSAStartup) startup = nullptr;
  decltype(&::WSACleanup) cleanup = nullptr;
  decltype(&::WSASocketW) socket_w = nullptr;
  decltype(&::closesocket) close_socket = nullptr;
  decltype(&::bind) bind_fn = nullptr;
  decltype(&::listen) listen_fn = nullptr;
  decltype(&::getsockname) get_sock_name = nullptr;
  decltype(&::connect) connect_fn = nullptr;
  decltype(&::accept) accept_fn = nullptr;
  decltype(&::recv) recv_fn = nullptr;
  decltype(&::setsockopt) set_sock_opt = nullptr;
  decltype(&::WSAIoctl) ioctl_fn = nullptr;
  decltype(&::WSAGetLastError) get_last_error = nullptr;
  decltype(&::WSAGetOverlappedResult) get_overlapped_result = nullptr;

  WinsockApi() = default;
  WinsockApi(const WinsockApi &) = delete;
  WinsockApi &operator=(const WinsockApi &) = delete;
  ~WinsockApi() {
    if (started && cleanup != nullptr) {
      static_cast<void>(cleanup());
    }
  }

  bool Init(std::string *error_out) {
    module.reset(
        ::LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (module == nullptr) {
      *error_out = "LoadLibraryExW(ws2_32.dll) failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    HMODULE raw = module.get();
    if (!ResolveExport(raw, "WSAStartup", &startup) ||
        !ResolveExport(raw, "WSACleanup", &cleanup) ||
        !ResolveExport(raw, "WSASocketW", &socket_w) ||
        !ResolveExport(raw, "closesocket", &close_socket) ||
        !ResolveExport(raw, "bind", &bind_fn) ||
        !ResolveExport(raw, "listen", &listen_fn) ||
        !ResolveExport(raw, "getsockname", &get_sock_name) ||
        !ResolveExport(raw, "connect", &connect_fn) ||
        !ResolveExport(raw, "accept", &accept_fn) ||
        !ResolveExport(raw, "recv", &recv_fn) ||
        !ResolveExport(raw, "setsockopt", &set_sock_opt) ||
        !ResolveExport(raw, "WSAIoctl", &ioctl_fn) ||
        !ResolveExport(raw, "WSAGetLastError", &get_last_error) ||
        !ResolveExport(raw, "WSAGetOverlappedResult", &get_overlapped_result)) {
      *error_out = "Failed to resolve required ws2_32.dll exports";
      return false;
    }
    WSADATA wsa_data{};
    const int rc = startup(MAKEWORD(2, 2), &wsa_data);
    if (rc != 0) {
      *error_out = "WSAStartup failed: " + std::to_string(rc);
      return false;
    }
    started = true;
    return true;
  }
};

class ScopedSocket {
 public:
  explicit ScopedSocket(const WinsockApi *api,
                        SOCKET sock = INVALID_SOCKET) noexcept
      : api_(api), sock_(sock) {}
  ScopedSocket(const ScopedSocket &) = delete;
  ScopedSocket &operator=(const ScopedSocket &) = delete;
  ~ScopedSocket() { reset(); }

  SOCKET get() const noexcept { return sock_; }
  bool valid() const noexcept { return sock_ != INVALID_SOCKET; }
  SOCKET release() noexcept {
    const SOCKET out = sock_;
    sock_ = INVALID_SOCKET;
    return out;
  }
  void reset(SOCKET sock = INVALID_SOCKET) noexcept {
    if (sock_ != INVALID_SOCKET && api_ != nullptr) {
      static_cast<void>(api_->close_socket(sock_));
    }
    sock_ = sock;
  }

 private:
  const WinsockApi *api_ = nullptr;
  SOCKET sock_ = INVALID_SOCKET;
};

bool CreateLoopbackTcpPair(const WinsockApi &api, DWORD timeout_ms,
                           ScopedSocket *client_out, ScopedSocket *server_out,
                           LPFN_TRANSMITFILE *transmit_file_out,
                           std::string *error_out) {
  constexpr DWORD kSockFlags = WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT;
  ScopedSocket listener(&api, api.socket_w(AF_INET, SOCK_STREAM, IPPROTO_TCP,
                                           nullptr, 0, kSockFlags));
  if (!listener.valid()) {
    *error_out =
        "listener WSASocketW failed: " + std::to_string(api.get_last_error());
    return false;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.S_un.S_un_b.s_b1 = 127;
  addr.sin_addr.S_un.S_un_b.s_b2 = 0;
  addr.sin_addr.S_un.S_un_b.s_b3 = 0;
  addr.sin_addr.S_un.S_un_b.s_b4 = 1;
  addr.sin_port = 0;
  int addr_len = static_cast<int>(sizeof(addr));
  if (api.bind_fn(listener.get(), reinterpret_cast<const sockaddr *>(&addr),
                  addr_len) == SOCKET_ERROR ||
      api.listen_fn(listener.get(), 1) == SOCKET_ERROR ||
      api.get_sock_name(listener.get(), reinterpret_cast<sockaddr *>(&addr),
                        &addr_len) == SOCKET_ERROR) {
    *error_out = "loopback bind/listen/getsockname failed: " +
                 std::to_string(api.get_last_error());
    return false;
  }

  ScopedSocket client(&api, api.socket_w(AF_INET, SOCK_STREAM, IPPROTO_TCP,
                                         nullptr, 0, kSockFlags));
  if (!client.valid()) {
    *error_out =
        "client WSASocketW failed: " + std::to_string(api.get_last_error());
    return false;
  }
  if (api.connect_fn(client.get(), reinterpret_cast<const sockaddr *>(&addr),
                     addr_len) == SOCKET_ERROR) {
    *error_out =
        "loopback connect failed: " + std::to_string(api.get_last_error());
    return false;
  }
  ScopedSocket server(&api, api.accept_fn(listener.get(), nullptr, nullptr));
  if (!server.valid()) {
    *error_out =
        "loopback accept failed: " + std::to_string(api.get_last_error());
    return false;
  }
  const DWORD rcv_timeout = timeout_ms;
  const int rcv_buf = 256 * 1024;
  if (api.set_sock_opt(server.get(), SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char *>(&rcv_timeout),
                       static_cast<int>(sizeof(rcv_timeout))) == SOCKET_ERROR) {
    *error_out = "setsockopt(SO_RCVTIMEO) failed: " +
                 std::to_string(api.get_last_error());
    return false;
  }
  static_cast<void>(api.set_sock_opt(server.get(), SOL_SOCKET, SO_RCVBUF,
                                     reinterpret_cast<const char *>(&rcv_buf),
                                     static_cast<int>(sizeof(rcv_buf))));

  GUID tf_guid = WSAID_TRANSMITFILE;
  LPFN_TRANSMITFILE tf_fn = nullptr;
  DWORD bytes = 0;
  if (api.ioctl_fn(client.get(), SIO_GET_EXTENSION_FUNCTION_POINTER, &tf_guid,
                   static_cast<DWORD>(sizeof(tf_guid)), &tf_fn,
                   static_cast<DWORD>(sizeof(tf_fn)), &bytes, nullptr,
                   nullptr) == SOCKET_ERROR ||
      tf_fn == nullptr) {
    *error_out = "WSAIoctl(WSAID_TRANSMITFILE) failed: " +
                 std::to_string(api.get_last_error());
    return false;
  }

  client_out->reset(client.release());
  server_out->reset(server.release());
  *transmit_file_out = tf_fn;
  return true;
}

struct TransmitFileOutcome {
  bool invoked = false;
  bool succeeded = false;
  bool timed_out = false;
  bool abandoned = false;
  DWORD bytes_transferred = 0;
  int error = 0;
};

struct PendingTransmitContext {
  OVERLAPPED ov{};
  fstest::core::UniqueHandle event;
};

TransmitFileOutcome RunTransmitFileBounded(const WinsockApi &api,
                                           LPFN_TRANSMITFILE transmit_file,
                                           SOCKET client, HANDLE file_handle,
                                           DWORD bytes_to_write,
                                           DWORD timeout_ms) {
  TransmitFileOutcome out;
  // Heap-allocate OVERLAPPED so an uncancellable timed-out request can leak the
  // record instead of writing into a returned stack frame.
  auto ctx = std::make_unique<PendingTransmitContext>();
  ctx->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                  /*bInitialState=*/FALSE, nullptr));
  if (!ctx->event.valid()) {
    const DWORD err = ::GetLastError();
    out.error = static_cast<int>(err);
    ADD_FAILURE() << "CreateEventW failed: "
                  << fstest::core::FormatWin32Error(err);
    return out;
  }
  ctx->ov.hEvent = ctx->event.get();

  out.invoked = true;
  const BOOL ok = transmit_file(client, file_handle, bytes_to_write,
                                /*nNumberOfBytesPerSend=*/0, &ctx->ov,
                                /*lpTransmitBuffers=*/nullptr, /*dwFlags=*/0);
  if (ok == FALSE) {
    const int start_err = api.get_last_error();
    static_assert(WSA_IO_PENDING == static_cast<int>(ERROR_IO_PENDING));
    if (start_err != WSA_IO_PENDING) {
      out.error = start_err;
      return out;
    }
    const DWORD wait_rc = ::WaitForSingleObject(ctx->event.get(), timeout_ms);
    if (wait_rc != WAIT_OBJECT_0) {
      out.timed_out = true;
      static_cast<void>(
          ::CancelIoEx(reinterpret_cast<HANDLE>(client), &ctx->ov));
      if (::WaitForSingleObject(ctx->event.get(), kCancelDrainTimeoutMs) !=
          WAIT_OBJECT_0) {
        out.abandoned = true;
        MarkHarnessLeaked();
        RecordFatalTeardownFailure();
        std::fprintf(stderr,
                     "[smoke_test] TransmitFile did not drain within %lu ms; "
                     "abandoning async state to avoid touching freed "
                     "OVERLAPPED storage on late completion.\n",
                     kCancelDrainTimeoutMs);
        ADD_FAILURE() << "TransmitFile did not drain within "
                      << kCancelDrainTimeoutMs
                      << " ms; abandoning async state.";
        static_cast<void>(ctx.release());
      }
      return out;
    }
  }

  DWORD transferred = 0;
  DWORD flags = 0;
  if (api.get_overlapped_result(client, &ctx->ov, &transferred,
                                /*fWait=*/FALSE, &flags) == FALSE) {
    out.error = api.get_last_error();
    return out;
  }
  out.succeeded = true;
  out.bytes_transferred = transferred;
  return out;
}

bool RecvExact(const WinsockApi &api, SOCKET server, size_t expected_bytes,
               std::vector<uint8_t> *out, int *error_out) {
  out->assign(expected_bytes, 0u);
  size_t received = 0;
  while (received < expected_bytes) {
    const int want = static_cast<int>(expected_bytes - received);
    const int got = api.recv_fn(
        server, reinterpret_cast<char *>(out->data() + received), want, 0);
    if (got <= 0) {
      *error_out = (got == 0) ? 0 : api.get_last_error();
      return false;
    }
    received += static_cast<size_t>(got);
  }
  return true;
}

// Verifies afd.sys TransmitFile continues to operate cleanly via the IRP path
// with the Cache Manager FastIoDispatch MDL/copy slots left NULL on a mounted
// Dokan file, and fails cleanly on bare volume and global control-device
// handles.
TEST(HarnessSmokeTest, TransmitFileOnMountedFileAndControlHandles) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  WinsockApi wsa;
  ASSERT_TRUE(wsa.Init(&error)) << error;

  constexpr size_t kPayloadSize = 4096u;
  std::vector<uint8_t> payload(kPayloadSize);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
  }

  auto fs = ControllableFs::Create(L"TransmitFileVol");
  fs->SeedFile(L"\\transmit.bin", payload);
  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  constexpr DWORD kShare =
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  {
    SCOPED_TRACE("mounted_file");
    ScopedSocket client(&wsa);
    ScopedSocket server(&wsa);
    LPFN_TRANSMITFILE transmit_file = nullptr;
    ASSERT_TRUE(CreateLoopbackTcpPair(wsa, timeout_ms, &client, &server,
                                      &transmit_file, &error))
        << error;
    fstest::core::UniqueHandle file_h(::CreateFileW(
        mount.Path(L"transmit.bin").c_str(), GENERIC_READ, kShare, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr));
    ASSERT_TRUE(file_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const TransmitFileOutcome res =
        RunTransmitFileBounded(wsa, transmit_file, client.get(), file_h.get(),
                               static_cast<DWORD>(payload.size()), timeout_ms);
    EXPECT_TRUE(res.invoked);
    EXPECT_FALSE(res.timed_out);
    EXPECT_FALSE(res.abandoned);
    EXPECT_TRUE(res.succeeded) << "TransmitFile error=" << res.error;
    if (res.succeeded) {
      EXPECT_EQ(res.bytes_transferred, static_cast<DWORD>(payload.size()));
      if (res.bytes_transferred == static_cast<DWORD>(payload.size())) {
        std::vector<uint8_t> observed;
        int recv_err = 0;
        EXPECT_TRUE(
            RecvExact(wsa, server.get(), payload.size(), &observed, &recv_err))
            << "recv error=" << recv_err;
        EXPECT_EQ(observed, payload);
      }
    }
  }

  {
    SCOPED_TRACE("bare_volume");
    ScopedSocket client(&wsa);
    ScopedSocket server(&wsa);
    LPFN_TRANSMITFILE transmit_file = nullptr;
    ASSERT_TRUE(CreateLoopbackTcpPair(wsa, timeout_ms, &client, &server,
                                      &transmit_file, &error))
        << error;
    fstest::core::UniqueHandle vol_h(
        ::CreateFileW(mount.VolumeDevicePath().c_str(), GENERIC_READ, kShare,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(vol_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const TransmitFileOutcome res = RunTransmitFileBounded(
        wsa, transmit_file, client.get(), vol_h.get(), 512u, timeout_ms);
    EXPECT_TRUE(res.invoked);
    EXPECT_FALSE(res.timed_out);
    EXPECT_FALSE(res.abandoned);
    EXPECT_FALSE(res.succeeded);
    EXPECT_NE(res.error, 0);
  }

  {
    SCOPED_TRACE("global_cdo");
    ScopedSocket client(&wsa);
    ScopedSocket server(&wsa);
    LPFN_TRANSMITFILE transmit_file = nullptr;
    ASSERT_TRUE(CreateLoopbackTcpPair(wsa, timeout_ms, &client, &server,
                                      &transmit_file, &error))
        << error;
    auto cdo = OpenGlobalControlDevice(GENERIC_READ);
    ASSERT_TRUE(cdo.ok()) << fstest::core::FormatWin32Error(cdo.error);

    const TransmitFileOutcome res = RunTransmitFileBounded(
        wsa, transmit_file, client.get(), cdo.value->get(), 64u, timeout_ms);
    EXPECT_TRUE(res.invoked);
    EXPECT_FALSE(res.timed_out);
    EXPECT_FALSE(res.abandoned);
    EXPECT_FALSE(res.succeeded);
    EXPECT_NE(res.error, 0);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
