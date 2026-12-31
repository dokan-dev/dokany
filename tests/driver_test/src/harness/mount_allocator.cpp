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

#include "harness/mount_allocator.h"

#include "harness/dokan_loader.h"
#include "fstest/core/handle.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <utility>

namespace dokan_driver_test {
namespace {

SRWLOCK g_letter_lock = SRWLOCK_INIT;
DWORD g_reserved_mask = 0;

std::wstring NormalizeMountForCompare(std::wstring_view raw) {
  std::wstring upper(raw);
  for (wchar_t &ch : upper) {
    if (ch == L'/') {
      ch = L'\\';
    } else {
      ch = static_cast<wchar_t>(std::towupper(ch));
    }
  }
  constexpr std::wstring_view kPrefixes[] = {
      L"\\DOSDEVICES\\",
      L"\\??\\",
      L"\\\\?\\",
  };
  for (std::wstring_view prefix : kPrefixes) {
    if (upper.starts_with(prefix)) {
      upper.erase(0, prefix.size());
      break;
    }
  }
  std::wstring out = fstest::core::NormalizeWin32Path(upper);
  while (out.size() > 3 && out.back() == L'\\') {
    out.pop_back();
  }
  return out;
}

DWORD ActiveDokanDriveMask() {
  const auto &api = GetDokanApi();
  if (!api.loaded()) {
    return 0;
  }
  ULONG count = 0;
  const DOKAN_MOUNT_POINT_INFO *list =
      api.GetMountPointList(/*uncOnly=*/FALSE, &count);
  if (list == nullptr) {
    std::fprintf(stderr,
                 "[mount_allocator] DokanGetMountPointList returned nullptr: "
                 "%s\n",
                 fstest::core::FormatWin32Error(::GetLastError()).c_str());
    return 0;
  }
  DWORD mask = 0;
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    const std::wstring normalized = NormalizeMountForCompare(entry->MountPoint);
    if (normalized.size() == 3 && normalized[0] >= L'A' &&
        normalized[0] <= L'Z' && normalized[1] == L':' &&
        normalized[2] == L'\\') {
      mask |= (1u << (normalized[0] - L'A'));
    }
  }
  api.ReleaseMountPointList(list);
  return mask;
}

std::wstring GetTempBaseDir() {
  std::wstring buf(MAX_PATH + 2, L'\0');
  const DWORD len = ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
  if (len == 0 || len >= buf.size()) {
    return {};
  }
  buf.resize(len);
  return buf;
}

}  // namespace

MountSlot::~MountSlot() { Release(); }

MountSlot::MountSlot(MountSlot &&other) noexcept
    : mount_point_(std::move(other.mount_point_)),
      drive_letter_(std::exchange(other.drive_letter_, L'\0')),
      junction_parent_(std::move(other.junction_parent_)),
      abandoned_(std::exchange(other.abandoned_, false)) {}

MountSlot &MountSlot::operator=(MountSlot &&other) noexcept {
  if (this != &other) {
    Release();
    mount_point_ = std::move(other.mount_point_);
    drive_letter_ = std::exchange(other.drive_letter_, L'\0');
    junction_parent_ = std::move(other.junction_parent_);
    abandoned_ = std::exchange(other.abandoned_, false);
  }
  return *this;
}

bool MountSlot::ReserveDriveLetter(MountSlot *slot_out,
                                   std::string *error_out) {
  slot_out->Release();
  ::AcquireSRWLockExclusive(&g_letter_lock);
  const DWORD in_use =
      ::GetLogicalDrives() | ActiveDokanDriveMask() | g_reserved_mask;
  wchar_t chosen = L'\0';
  for (wchar_t letter = L'Z'; letter >= L'E'; --letter) {
    const DWORD bit = 1u << (letter - L'A');
    if ((in_use & bit) == 0) {
      g_reserved_mask |= bit;
      chosen = letter;
      break;
    }
  }
  ::ReleaseSRWLockExclusive(&g_letter_lock);

  if (chosen == L'\0') {
    *error_out = "No free drive letters available in range E:..Z:.";
    return false;
  }
  slot_out->drive_letter_ = chosen;
  slot_out->mount_point_ = std::wstring(1, chosen) + L":\\";
  slot_out->abandoned_ = false;
  return true;
}

bool MountSlot::ReserveJunctionDir(MountSlot *slot_out,
                                   std::string *error_out) {
  slot_out->Release();
  const std::wstring temp_base = GetTempBaseDir();
  if (temp_base.empty()) {
    *error_out = "GetTempPathW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  auto parent = fstest::core::ScopedTempDir::Create(temp_base, L"dokan_dt");
  if (!parent.ok()) {
    *error_out = "Failed to create temp dir for junction mount: " +
                 fstest::core::FormatWin32Error(parent.error);
    return false;
  }
  const std::wstring mnt_dir = parent.value->ChildPath(L"mnt");
  if (::CreateDirectoryW(mnt_dir.c_str(), nullptr) == FALSE) {
    *error_out = "CreateDirectoryW failed for junction target: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  slot_out->junction_parent_ =
      std::make_unique<fstest::core::ScopedTempDir>(std::move(*parent.value));
  slot_out->drive_letter_ = L'\0';
  slot_out->mount_point_ = mnt_dir;
  slot_out->abandoned_ = false;
  return true;
}

void MountSlot::Abandon() noexcept { abandoned_ = true; }

void MountSlot::Release() noexcept {
  if (drive_letter_ != L'\0') {
    if (!abandoned_) {
      ::AcquireSRWLockExclusive(&g_letter_lock);
      g_reserved_mask &= ~(1u << (drive_letter_ - L'A'));
      ::ReleaseSRWLockExclusive(&g_letter_lock);
    }
    drive_letter_ = L'\0';
  }
  if (junction_parent_ != nullptr) {
    if (abandoned_) {
      // Intentionally detach without cleanup so ~ScopedTempDir never runs
      // ForceRemoveAll against a still-mounted junction directory.
      static_cast<void>(junction_parent_.release());
    } else {
      if (junction_parent_->IsActive()) {
        std::string cleanup_err;
        if (!junction_parent_->Cleanup(&cleanup_err)) {
          std::fprintf(stderr,
                       "[mount_allocator] junction temp dir cleanup failed: "
                       "%s\n",
                       cleanup_err.c_str());
        }
      }
      junction_parent_.reset();
    }
  }
  mount_point_.clear();
}

SlotAbandonGuard::~SlotAbandonGuard() {
  if (!armed_ || slot_ == nullptr || !slot_->valid()) {
    return;
  }
  bool still_active = true;
  try {
    std::string enum_err;
    still_active =
        FindActiveMountPoint(slot_->mount_point(), nullptr, &enum_err) ||
        !enum_err.empty();
  } catch (...) {
    still_active = true;
  }
  if (still_active) {
    slot_->Abandon();
    MarkHarnessLeaked();
    RecordFatalTeardownFailure();
  } else {
    slot_->Release();
  }
}

bool FindActiveMountPoint(const std::wstring &mount_point,
                          std::wstring *device_name_out,
                          std::string *error_out) {
  if (device_name_out != nullptr) {
    device_name_out->clear();
  }
  if (error_out != nullptr) {
    error_out->clear();
  }
  const auto &api = GetDokanApi();
  if (!api.loaded()) {
    if (error_out != nullptr) {
      *error_out = "dokan3.dll is not loaded.";
    }
    return false;
  }
  ULONG count = 0;
  const DOKAN_MOUNT_POINT_INFO *list =
      api.GetMountPointList(/*uncOnly=*/FALSE, &count);
  if (list == nullptr) {
    if (error_out != nullptr) {
      *error_out = "DokanGetMountPointList failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
    }
    return false;
  }
  const std::wstring target = NormalizeMountForCompare(mount_point);
  bool found = false;
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    if (NormalizeMountForCompare(entry->MountPoint) == target) {
      found = true;
      if (device_name_out != nullptr) {
        *device_name_out = entry->DeviceName;
      }
      break;
    }
  }
  api.ReleaseMountPointList(list);
  return found;
}

bool WaitUntilMountAbsent(const std::wstring &mount_point, DWORD timeout_ms) {
  fstest::core::UniqueHandle wait_ev(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    std::string enum_err;
    if (!FindActiveMountPoint(mount_point, nullptr, &enum_err) &&
        enum_err.empty()) {
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      return false;
    }
    const DWORD step =
        static_cast<DWORD>(std::min<ULONGLONG>(25, deadline - now));
    if (wait_ev.valid()) {
      ::WaitForSingleObject(wait_ev.get(), step);
    } else {
      ::Sleep(step);
    }
  }
}

}  // namespace dokan_driver_test
