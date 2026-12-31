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

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {

inline constexpr wchar_t kDokanGlobalDevicePath[] = L"\\\\.\\Dokan_3";
inline constexpr DWORD kCancelDrainTimeoutMs = 5000;

struct FsctlOutcome {
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG_PTR information = 0;
  bool timed_out = false;

  bool ok() const noexcept {
    return !timed_out && status != STATUS_TIMEOUT &&
           fstest::nt::NtSuccess(status);
  }
  bool succeeded_strict() const noexcept {
    return !timed_out && status == STATUS_SUCCESS;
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
  uint64_t fsctl_volume_label_count = 0;
};

struct RawMountInfo {
  ULONG driver_version = 0;
  ULONG minor_version = 0;
  ULONG status = 0;
  ULONG flags = 0;
  ULONG device_number = 0;
  ULONG mount_id = 0;
  ULONG64 supported_features = 0;
  ULONG64 active_features = 0;
  NTSTATUS detail_status = STATUS_SUCCESS;
  std::wstring device_name;
  wchar_t actual_drive_letter = L'\0';
};

inline constexpr ULONG kDefaultDriverVersion = 0x0000300u;

struct RawEventStartParams {
  ULONG user_version = kDefaultDriverVersion;
  ULONG minor_version = 0;
  ULONG device_type = 0;
  ULONG64 flags = 0;
  ULONG64 requested_features = 0;
  ULONG64 required_features = 0;
  ULONG irp_timeout = 0;
  ULONG gc_interval_ms = 0;
  ULONG sector_size = 0;
  ULONG allocation_unit_size = 0;
  GUID base_volume_guid{};
  std::wstring mount_point;
  std::wstring unc_name;
  std::vector<uint8_t> volume_security_descriptor;
};

// Serializes an EVENT_START fixed header followed by its UTF-16 MountPoint and
// UNCName payloads (excluding trailing NUL) and optional 8-byte-aligned
// VolumeSecurityDescriptor bytes.
std::vector<uint8_t> PackEventStart(const RawEventStartParams &params);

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

// Sends a device IOCTL via dynamically resolved NtDeviceIoControlFile with a
// bounded wait, returning raw NTSTATUS and IoStatus.Information.
FsctlOutcome SendNtDeviceIoctlBounded(HANDLE handle, ULONG ioctl_code,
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

struct RawMountPointEntry {
  ULONG struct_size = 0;
  ULONG type = 0;
  ULONG session_id = 0;
  ULONG64 mount_options = 0;
  ULONG mount_point_length = 0;
  ULONG unc_name_length = 0;
  ULONG device_name_length = 0;
  std::wstring mount_point;
  std::wstring unc_name;
  std::wstring device_name;
};

// Queries FSCTL_EVENT_MOUNTPOINT_LIST (growing from 16 KiB up to 4 MiB on
// STATUS_BUFFER_OVERFLOW, pre-filling with 0xCC) and decodes every
// 8-byte-aligned EVENT_MOUNT_POINT_INFO entry, verifying slice bounds and the
// kernel-written trailing NUL terminator on each non-empty string.
bool QueryDecodedMountPointListRaw(
    HANDLE global_handle, DWORD timeout_ms,
    std::vector<RawMountPointEntry> *entries_out);

// Queries QueryDecodedMountPointListRaw and returns the first entry matching
// `matches`. Returns false if the query fails or any wire entry is malformed.
bool FindDecodedMountPointRaw(
    HANDLE global_handle, DWORD timeout_ms,
    const std::function<bool(const RawMountPointEntry &)> &matches,
    bool *found_out, RawMountPointEntry *entry_out);

// Polls QueryDecodedMountPointListRaw until the query succeeds with no entry
// matching `matches`, or timeout_ms elapses.
bool WaitUntilRawMountAbsent(
    HANDLE global_handle, DWORD timeout_ms,
    const std::function<bool(const RawMountPointEntry &)> &matches);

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

  bool Start(std::wstring_view mount_point, ULONG64 event_flags,
             ULONG gc_interval_ms, DWORD timeout_ms, std::string *error_out);
  bool OpenDiskDevice(std::string *error_out);
  // Releases the active mount via FSCTL_EVENT_RELEASE on disk_handle_ (or a
  // fresh device-name open if disk_handle_ was not opened), falling back to
  // FSCTL_GLOBAL_EVENT_RELEASE on failure. When primary_succeeded_out is
  // non-null, sets it to true only if the primary disk-handle release returned
  // STATUS_SUCCESS with IoStatus.Information == 0 (false if already inactive
  // or if only the global mount-point fallback succeeded).
  bool Release(DWORD timeout_ms, bool *primary_succeeded_out = nullptr);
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

// RAII guard that signals a shared stop flag and releases a RawDriverSession
// on scope exit. Declare after ScopedWorker instances so early ASSERT returns
// unblock FSCTL_EVENT_PROCESS_N_PULL before worker joins run.
struct RawSessionStopGuard {
  RawDriverSession *session = nullptr;
  std::shared_ptr<std::atomic<bool>> stop;
  DWORD timeout_ms = 0;
  bool released = false;

  RawSessionStopGuard(RawDriverSession *target_session,
                      std::shared_ptr<std::atomic<bool>> stop_flag,
                      DWORD release_timeout_ms) noexcept
      : session(target_session),
        stop(std::move(stop_flag)),
        timeout_ms(release_timeout_ms) {}
  ~RawSessionStopGuard() { ReleaseNow(); }

  RawSessionStopGuard(const RawSessionStopGuard &) = delete;
  RawSessionStopGuard &operator=(const RawSessionStopGuard &) = delete;

  void ReleaseNow() noexcept;
};

}  // namespace dokan_driver_test
