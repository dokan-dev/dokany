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
#include "fstest/core/handle.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include "dokan/dokanc.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
  using FnMain = int(DOKANAPI *)(PDOKAN_OPTIONS, PDOKAN_OPERATIONS);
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
  opts->Version = DOKAN_VERSION;
  opts->MountPoint = L"";
  DOKAN_OPERATIONS ops{};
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
  mount_opts->MountPoint = L"";
  DOKAN_OPERATIONS mount_ops{};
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

  // Trigger formatted wide DbgPrintW and DokanDbgPrintW without mounting, and
  // confirm the log sink preserves LastError across a clobbering callback
  // (the Version=0 path returns DOKAN_VERSION_ERROR without calling
  // SetLastError).
  auto mount_opts = std::make_unique<DOKAN_OPTIONS>();
  mount_opts->Version = 0;
  mount_opts->MountPoint = L"M:\\";
  mount_opts->Options = DOKAN_OPTION_DEBUG;
  DOKAN_OPERATIONS mount_ops{};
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

  const std::wstring expected_ver =
      L"Incompatible version (0), minimum is (" +
      std::to_wstring(DOKAN_MINIMUM_COMPATIBLE_VERSION) + L")";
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

  static const std::array<const char *, 25> kPublicExports = {
      "DokanInit",
      "DokanShutdown",
      "DokanMain",
      "DokanCreateFileSystem",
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
  EXPECT_EQ(num_functions, 31u);
  EXPECT_EQ(actual.size(), 31u);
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
  EXPECT_NE(output.find("Dokan version :"), std::string::npos) << output;
  EXPECT_NE(output.find("Dokan driver version : 0x"), std::string::npos)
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

}  // namespace
}  // namespace dokan_driver_test
