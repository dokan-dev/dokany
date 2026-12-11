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
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace dokan_driver_test {

inline constexpr wchar_t kDokanGlobalDevicePath[] = L"\\\\.\\Dokan_3";

struct FsctlOutcome {
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG_PTR information = 0;
  bool timed_out = false;

  bool ok() const noexcept {
    return !timed_out && status != STATUS_TIMEOUT &&
           fstest::nt::NtSuccess(status);
  }
};

struct IoctlOutcome {
  bool succeeded = false;
  DWORD win32_error = ERROR_SUCCESS;
  DWORD bytes_returned = 0;
  bool timed_out = false;
};

struct VolumeMetricsSnapshot {
  uint64_t normal_gc_cycles = 0;
  uint64_t normal_gc_passes = 0;
  uint64_t forced_gc_passes = 0;
  uint64_t fcb_allocations = 0;
  uint64_t fcb_deletions = 0;
  uint64_t fcb_gc_cancellations = 0;
  uint64_t large_irp_canceled = 0;
};

struct RawMountInfo {
  ULONG driver_version = 0;
  ULONG status = 0;
  ULONG flags = 0;
  ULONG device_number = 0;
  ULONG mount_id = 0;
  std::wstring device_name;
  wchar_t actual_drive_letter = L'\0';
};

// Normalizes a Dokan kernel device name (for example "\Volume{...}") into a
// full NT object path ("\Device\Volume{...}"), preserving existing "\Device\"
// or "\??\" prefixes.
std::wstring KernelDeviceToNtPath(std::wstring_view kernel_name);

// Opens the Dokan global control device (\\.\Dokan_3) with FILE_FLAG_OVERLAPPED
// support so callers can enforce bounded waits via CancelIoEx.
fstest::core::Win32Result<fstest::core::UniqueHandle> OpenGlobalControlDevice(
    ACCESS_MASK desired_access = GENERIC_READ | GENERIC_WRITE);

// Opens an arbitrary NT object path (for example "\Device\Volume{...}") via
// NtCreateFile without Win32 path rewriting.
fstest::core::NtResult<fstest::core::UniqueHandle> OpenNtObject(
    std::wstring_view nt_path, ACCESS_MASK desired_access, ULONG share_access,
    ULONG create_options);

// Sends an FSCTL via NtFsControlFile with a bounded wait; cancels the pending
// IRP if timeout_ms expires.
FsctlOutcome SendFsctlBounded(HANDLE handle, ULONG fsctl_code,
                              const void *in_buffer, ULONG in_size,
                              void *out_buffer, ULONG out_size,
                              DWORD timeout_ms);

// Sends a DeviceIoControl request on an overlapped handle with a bounded wait.
IoctlOutcome SendIoctlBounded(HANDLE handle, ULONG ioctl_code,
                              const void *in_buffer, DWORD in_size,
                              void *out_buffer, DWORD out_size,
                              DWORD timeout_ms);

bool QueryDriverVersionRaw(ULONG *version_out, DWORD timeout_ms,
                           std::string *error_out);

bool QueryVolumeMetricsRaw(std::wstring_view kernel_device_name,
                           VolumeMetricsSnapshot *metrics_out, DWORD timeout_ms,
                           std::string *error_out);

// Sends FSCTL_EVENT_RELEASE directly to the global control device or a disk
// device handle.
FsctlOutcome ReleaseMountByNameRaw(HANDLE global_handle,
                                   std::wstring_view mount_point,
                                   DWORD timeout_ms);

// Starts a raw kernel volume mount via FSCTL_EVENT_START without calling
// FSCTL_EVENT_PROCESS_N_PULL, allowing tests to inspect the pre-mount window
// and raw reply/framing paths. Releases the volume on destruction.
class RawDriverSession {
 public:
  RawDriverSession() = default;
  ~RawDriverSession();

  RawDriverSession(const RawDriverSession &) = delete;
  RawDriverSession &operator=(const RawDriverSession &) = delete;

  bool Start(std::wstring_view mount_point, ULONG event_flags,
             ULONG gc_interval_ms, DWORD timeout_ms, std::string *error_out);
  bool OpenDiskDevice(std::string *error_out);
  bool Release(DWORD timeout_ms);
  // Clears session state without issuing FSCTL_EVENT_RELEASE when the caller
  // has already verified teardown via another path (for example, keepalive
  // handle closure).
  void MarkReleased() noexcept;

  const RawMountInfo &info() const noexcept { return info_; }
  HANDLE disk_handle() const noexcept { return disk_handle_.get(); }
  bool active() const noexcept { return active_; }

 private:
  std::wstring mount_point_;
  RawMountInfo info_{};
  fstest::core::UniqueHandle disk_handle_;
  bool active_ = false;
};

}  // namespace dokan_driver_test
