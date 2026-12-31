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

#include "harness/controllable_fs.h"
#include "harness/mount_allocator.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {

enum class MountKind {
  kDriveLetter,
  kJunction,
  kMountManagerDrive,
};

struct MountConfig {
  MountKind kind = MountKind::kDriveLetter;
  std::wstring explicit_mount_point;
  std::wstring unc_name;
  ULONG64 extra_options = 0;
  ULONG timeout_ms = 0;
  ULONG allocation_unit_size = 4096;
  ULONG sector_size = 512;
  bool single_thread = false;
  std::vector<uint8_t> volume_security_descriptor;
  // Optional hook invoked on the DOKAN_OPERATIONS built by ControllableFs
  // immediately before DokanCreateFileSystem, allowing tests to wrap or install
  // individual callbacks while keeping ScopedMount's lifecycle guarantees.
  std::function<void(DOKAN_OPERATIONS *)> customize_ops;
  ULONG version = DOKAN_VERSION;
  ULONG64 requested_features = 0;
  ULONG64 required_features = 0;
  ULONG log_level = DOKAN_LOG_LEVEL_DEFAULT;
  DOKAN_LOG_CALLBACK log_callback = nullptr;
  PVOID log_context = nullptr;
};

// RAII owner for an in-process DokanCreateFileSystem mount backed by a
// ControllableFs. Disarms and releases all tracked CallbackGates before
// requesting unmount and pins the ControllableFs lifetime until closed.
class ScopedMount {
 public:
  ScopedMount() = default;
  ~ScopedMount();

  ScopedMount(const ScopedMount &) = delete;
  ScopedMount &operator=(const ScopedMount &) = delete;

  bool Mount(std::shared_ptr<ControllableFs> fs, const MountConfig &config,
             std::string *error_out);

  // Disarms gates, calls DokanRemoveMountPoint, and waits for shutdown while
  // keeping dokan_handle() and pinned state alive until Unmount() or
  // ~ScopedMount() calls DokanCloseHandle. Safe to call multiple times.
  bool UnmountKeepHandle(DWORD timeout_ms, std::string *error_out);

  // Disarms gates, calls DokanRemoveMountPoint, waits for shutdown, and closes
  // the instance handle. Safe to call multiple times.
  bool Unmount(DWORD timeout_ms, std::string *error_out);

  bool is_mounted() const noexcept {
    return instance_ != nullptr && !closed_wait_complete_;
  }
  DOKAN_HANDLE dokan_handle() const noexcept { return instance_; }
  const std::wstring &mount_point() const noexcept { return mount_point_; }
  std::wstring Path(std::wstring_view relative) const;
  std::wstring VolumeDevicePath() const;
  const std::shared_ptr<ControllableFs> &fs() const noexcept { return fs_; }

 private:
  struct PinnedMountContext;

  MountSlot slot_;
  std::wstring mount_point_;
  std::shared_ptr<ControllableFs> fs_;
  DOKAN_HANDLE instance_ = nullptr;
  bool closed_wait_complete_ = false;
  // Heap-owned bundle keeping the ControllableFs shared_ptr (referenced via
  // DOKAN_OPTIONS.GlobalContext) alive until DokanCloseHandle returns;
  // dokan3.dll deep-copies DOKAN_OPTIONS and DOKAN_OPERATIONS at mount time.
  // Intentionally leaked alongside instance_ if unmount times out.
  PinnedMountContext *pinned_context_ = nullptr;
};

// Probes user-mode CreateFile dispatch until at least one pull thread has
// entered FSCTL_EVENT_PROCESS_N_PULL and set Vcb->HasEventWait.
bool WaitForDispatchReady(const std::shared_ptr<ControllableFs> &fs,
                          std::wstring_view mount_point, DWORD timeout_ms,
                          std::string *error_out);
bool WaitForDispatchReady(const std::shared_ptr<ControllableFs> &fs,
                          const ScopedMount &mount, DWORD timeout_ms,
                          std::string *error_out);

// Matches dokan3.dll's pull-thread calculation (process affinity popcount
// clamped to [DOKAN_MAIN_PULL_THREAD_COUNT_MIN,
// DOKAN_MAIN_PULL_THREAD_COUNT_MAX] = [2, 16]) so tests waiting on
// simultaneously parked callbacks never starve on low-vCPU hosts.
int ComputePullThreadCount() noexcept;

// Builds a process- and sequence-unique UNC share name ("\dokan_dt_<tag>_...")
// for DOKAN_OPTION_NETWORK tests.
std::wstring MakeUniqueTestUncName(std::wstring_view tag, int round);

}  // namespace dokan_driver_test
