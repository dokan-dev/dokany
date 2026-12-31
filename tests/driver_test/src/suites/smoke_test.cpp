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
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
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

}  // namespace
}  // namespace dokan_driver_test
