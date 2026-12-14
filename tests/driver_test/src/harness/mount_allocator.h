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
#include "fstest/core/temp_dir.h"

#include <memory>
#include <string>

namespace dokan_driver_test {

// Reserves a free high drive letter ("Z:\" down to "E:\") or an empty NTFS
// directory for junction mounts, releasing the reservation on destruction.
class MountSlot {
 public:
  MountSlot() = default;
  ~MountSlot();

  MountSlot(const MountSlot &) = delete;
  MountSlot &operator=(const MountSlot &) = delete;
  MountSlot(MountSlot &&other) noexcept;
  MountSlot &operator=(MountSlot &&other) noexcept;

  static bool ReserveDriveLetter(MountSlot *slot_out, std::string *error_out);
  static bool ReserveJunctionDir(MountSlot *slot_out, std::string *error_out);

  const std::wstring &mount_point() const noexcept { return mount_point_; }
  wchar_t drive_letter() const noexcept { return drive_letter_; }
  bool is_junction() const noexcept {
    return valid() && drive_letter_ == L'\0';
  }
  bool valid() const noexcept { return !mount_point_.empty(); }

  // Keeps the drive letter or junction host directory reserved for the rest of
  // the process lifetime if kernel teardown wedged so subsequent tests never
  // collide with or recursively delete a live mount target.
  void Abandon() noexcept;
  void Release() noexcept;

 private:
  std::wstring mount_point_;
  wchar_t drive_letter_ = L'\0';
  std::unique_ptr<fstest::core::ScopedTempDir> junction_parent_;
  bool abandoned_ = false;
};

// RAII guard that, on scope exit while armed, abandons a MountSlot (and marks a
// fatal harness leak) only if its mount point is still registered or cannot be
// queried; otherwise releases the slot normally.
class SlotAbandonGuard {
 public:
  explicit SlotAbandonGuard(MountSlot *slot, bool armed = true) noexcept
      : slot_(slot), armed_(armed) {}
  ~SlotAbandonGuard();

  SlotAbandonGuard(const SlotAbandonGuard &) = delete;
  SlotAbandonGuard &operator=(const SlotAbandonGuard &) = delete;

  void Arm() noexcept { armed_ = true; }
  void Disarm() noexcept { armed_ = false; }
  bool is_armed() const noexcept { return armed_; }

 private:
  MountSlot *slot_ = nullptr;
  bool armed_ = true;
};

// Queries DokanGetMountPointList and returns true if mount_point is registered.
// When device_name_out is non-null, writes the matching kernel DeviceName.
bool FindActiveMountPoint(const std::wstring &mount_point,
                          std::wstring *device_name_out,
                          std::string *error_out);

// Polls FindActiveMountPoint until mount_point is no longer registered or
// timeout_ms elapses.
bool WaitUntilMountAbsent(const std::wstring &mount_point, DWORD timeout_ms);

}  // namespace dokan_driver_test
