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
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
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

}  // namespace
}  // namespace dokan_driver_test
