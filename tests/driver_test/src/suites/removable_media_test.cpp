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
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"

#include <winioctl.h>

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <ios>
#include <string>
#include <string_view>

namespace dokan_driver_test {
namespace {

using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::UniqueHandle;

// [MS-FSCC] 2.5.10 FileFsDeviceInformation Characteristics flags.
constexpr ULONG kFileRemovableMedia = 0x00000001UL;
constexpr ULONG kFileRemoteDevice = 0x00000010UL;

std::wstring DriveRootPath(std::wstring_view mount_point) {
  std::wstring root(mount_point);
  if (!root.empty() && root.back() != L'\\') {
    root.push_back(L'\\');
  }
  return root;
}

void VerifyDriveTypeAndFsDeviceInfo(const ScopedMount &mount,
                                    bool expect_removable) {
  const std::wstring root = DriveRootPath(mount.mount_point());
  const UINT expected_type = expect_removable ? DRIVE_REMOVABLE : DRIVE_FIXED;
  EXPECT_EQ(::GetDriveTypeW(root.c_str()), expected_type);

  UniqueHandle root_dir(::CreateFileW(
      root.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(root_dir.valid()) << FormatWin32Error(::GetLastError());

  const auto dev_res =
      fstest::core::QueryFixedVolumeInfo<fstest::nt::FileFsDeviceInfo>(
          root_dir.get(), fstest::nt::FsInfoClass::FileFsDeviceInformation);
  ASSERT_EQ(dev_res.status, STATUS_SUCCESS) << FormatNtStatus(dev_res.status);
  ASSERT_TRUE(dev_res.value.has_value());
  EXPECT_EQ(dev_res.value->device_type, static_cast<ULONG>(FILE_DEVICE_DISK));

  const ULONG chars = dev_res.value->characteristics;
  EXPECT_EQ(chars & kFileRemoteDevice, 0u)
      << "characteristics=0x" << std::hex << chars;
  if (expect_removable) {
    EXPECT_NE(chars & kFileRemovableMedia, 0u)
        << "characteristics=0x" << std::hex << chars;
  } else {
    EXPECT_EQ(chars & kFileRemovableMedia, 0u)
        << "characteristics=0x" << std::hex << chars;
  }
}

void VerifyStorageDeviceProperty(HANDLE handle, bool expect_removable,
                                 DWORD timeout_ms) {
  STORAGE_PROPERTY_QUERY query{};
  query.PropertyId = StorageDeviceProperty;
  query.QueryType = PropertyStandardQuery;
  STORAGE_DEVICE_DESCRIPTOR desc{};
  std::memset(&desc, 0xCC, sizeof(desc));

  const FsctlOutcome out =
      SendNtDeviceIoctlBounded(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query,
                               static_cast<ULONG>(sizeof(query)), &desc,
                               static_cast<ULONG>(sizeof(desc)), timeout_ms);
  ASSERT_FALSE(out.timed_out);
  ASSERT_EQ(out.status, STATUS_SUCCESS) << FormatNtStatus(out.status);
  ASSERT_EQ(out.information, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(desc.Version, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(desc.Size, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(desc.BusType, BusTypeVirtual);
  if (expect_removable) {
    EXPECT_EQ(desc.RemovableMedia, TRUE);
  } else {
    EXPECT_EQ(desc.RemovableMedia, FALSE);
  }
}

void VerifyStorageAndMediaIoctls(const ScopedMount &mount,
                                 bool expect_removable, DWORD timeout_ms) {
  const std::wstring vol_path = mount.VolumeDevicePath();
  // GENERIC_READ includes FILE_READ_DATA so the I/O Manager traverses the VPB
  // to Vcb->DeviceObject (VolumeDeviceControl -> DiskDeviceControlWithLock)
  // and satisfies FILE_READ_ACCESS on the media IOCTLs below.
  UniqueHandle vol(::CreateFileW(vol_path.c_str(), GENERIC_READ, kShareAll,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED,
                                 nullptr));
  ASSERT_TRUE(vol.valid()) << FormatWin32Error(::GetLastError());

  // Confirm VPB traversal: FSCTL_IS_VOLUME_MOUNTED succeeds only on Vcb
  // handles, whereas direct Dcb handles reject it below.
  const FsctlOutcome vol_mounted = SendFsctlBounded(
      vol.get(), FSCTL_IS_VOLUME_MOUNTED, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(vol_mounted.timed_out);
  EXPECT_EQ(vol_mounted.status, STATUS_SUCCESS)
      << FormatNtStatus(vol_mounted.status);

  {
    SCOPED_TRACE("vpb_volume_handle");
    VerifyStorageDeviceProperty(vol.get(), expect_removable, timeout_ms);
  }

  const std::array<ULONG, 3> check_verify_codes = {
      IOCTL_STORAGE_CHECK_VERIFY,
      IOCTL_STORAGE_CHECK_VERIFY2,
      IOCTL_DISK_CHECK_VERIFY,
  };
  for (const ULONG code : check_verify_codes) {
    SCOPED_TRACE(code);
    const FsctlOutcome out = SendNtDeviceIoctlBounded(
        vol.get(), code, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_SUCCESS) << FormatNtStatus(out.status);
    EXPECT_EQ(out.information, 0u);
  }

  const std::array<ULONG, 2> media_removal_codes = {
      IOCTL_STORAGE_MEDIA_REMOVAL,
      IOCTL_DISK_MEDIA_REMOVAL,
  };
  for (const ULONG code : media_removal_codes) {
    for (const bool prevent : {true, false}) {
      SCOPED_TRACE(code);
      SCOPED_TRACE(prevent);
      PREVENT_MEDIA_REMOVAL pmr{};
      pmr.PreventMediaRemoval = static_cast<BOOLEAN>(prevent);
      const FsctlOutcome out = SendNtDeviceIoctlBounded(
          vol.get(), code, &pmr, static_cast<ULONG>(sizeof(pmr)), nullptr, 0,
          timeout_ms);
      EXPECT_FALSE(out.timed_out);
      EXPECT_EQ(out.status, STATUS_SUCCESS) << FormatNtStatus(out.status);
      EXPECT_EQ(out.information, 0u);
    }
  }

  const std::array<ULONG, 2> eject_codes = {
      IOCTL_STORAGE_EJECT_MEDIA,
      IOCTL_DISK_EJECT_MEDIA,
  };
  for (const ULONG code : eject_codes) {
    SCOPED_TRACE(code);
    const FsctlOutcome out = SendNtDeviceIoctlBounded(
        vol.get(), code, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_INVALID_DEVICE_REQUEST)
        << FormatNtStatus(out.status);
    EXPECT_EQ(out.information, 0u);
  }
  vol.reset();

  // Also check the FILE_ANY_ACCESS storage IOCTLs on a metadata-only handle
  // (no FILE_READ_DATA), which opens Dcb->DeviceObject directly.
  UniqueHandle attr_only(::CreateFileW(vol_path.c_str(), FILE_READ_ATTRIBUTES,
                                       kShareAll, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(attr_only.valid()) << FormatWin32Error(::GetLastError());
  const FsctlOutcome direct_mounted =
      SendFsctlBounded(attr_only.get(), FSCTL_IS_VOLUME_MOUNTED, nullptr, 0,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(direct_mounted.timed_out);
  EXPECT_EQ(direct_mounted.status, STATUS_INVALID_DEVICE_REQUEST)
      << FormatNtStatus(direct_mounted.status);
  {
    SCOPED_TRACE("direct_disk_handle");
    VerifyStorageDeviceProperty(attr_only.get(), expect_removable, timeout_ms);
  }
  const FsctlOutcome verify2 =
      SendNtDeviceIoctlBounded(attr_only.get(), IOCTL_STORAGE_CHECK_VERIFY2,
                               nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(verify2.timed_out);
  EXPECT_EQ(verify2.status, STATUS_SUCCESS) << FormatNtStatus(verify2.status);
  EXPECT_EQ(verify2.information, 0u);
}

void VerifyBasicFileRoundTrip(const ScopedMount &mount) {
  std::string error;
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;

  constexpr std::string_view kPayload = "dokan-removable-ok";
  const std::wstring probe = mount.Path(L"removable_probe.txt");
  UniqueHandle file(::CreateFileW(probe.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  kShareAll, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(file.valid()) << FormatWin32Error(::GetLastError());

  DWORD written = 0;
  ASSERT_NE(::WriteFile(file.get(), kPayload.data(),
                        static_cast<DWORD>(kPayload.size()), &written, nullptr),
            FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, kPayload.size());

  LARGE_INTEGER zero{};
  ASSERT_NE(::SetFilePointerEx(file.get(), zero, nullptr, FILE_BEGIN), FALSE)
      << FormatWin32Error(::GetLastError());

  std::array<char, kPayload.size()> read_buf{};
  DWORD read_bytes = 0;
  ASSERT_NE(
      ::ReadFile(file.get(), read_buf.data(),
                 static_cast<DWORD>(read_buf.size()), &read_bytes, nullptr),
      FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_EQ(read_bytes, kPayload.size());
  EXPECT_EQ(std::memcmp(read_buf.data(), kPayload.data(), kPayload.size()), 0);
  file.reset();

  ASSERT_NE(::DeleteFileW(probe.c_str()), FALSE)
      << FormatWin32Error(::GetLastError());
  ::SetLastError(ERROR_SUCCESS);
  const DWORD attrs = ::GetFileAttributesW(probe.c_str());
  const DWORD attr_err = ::GetLastError();
  EXPECT_EQ(attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(attr_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
}

TEST(RemovableMediaSuite, FixedAndRemovableDriveAndMountManagerContracts) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  struct Case {
    const char *name;
    MountKind kind;
    bool removable;
  };
  const std::array<Case, 4> cases = {{
      {"fixed_drive_letter", MountKind::kDriveLetter, false},
      {"removable_drive_letter", MountKind::kDriveLetter, true},
      {"fixed_mount_manager", MountKind::kMountManagerDrive, false},
      {"removable_mount_manager", MountKind::kMountManagerDrive, true},
  }};

  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    auto fs = ControllableFs::Create(L"RemMedia");
    ScopedMount mount;
    MountConfig cfg;
    cfg.kind = tc.kind;
    if (tc.removable) {
      cfg.extra_options = DOKAN_OPTION_REMOVABLE;
    }
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
    const std::wstring mount_point = mount.mount_point();

    VerifyDriveTypeAndFsDeviceInfo(mount, tc.removable);
    VerifyStorageAndMediaIoctls(mount, tc.removable, timeout_ms);
    VerifyBasicFileRoundTrip(mount);

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
    EXPECT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
    EXPECT_EQ(fs->MountedCount(), 1);
    EXPECT_EQ(fs->UnmountedCount(), 1);
  }
}

}  // namespace
}  // namespace dokan_driver_test
