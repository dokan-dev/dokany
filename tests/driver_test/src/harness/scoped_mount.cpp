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

#include "harness/scoped_mount.h"

#include "harness/dokan_loader.h"
#include "harness/mount_allocator.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <memory>
#include <utility>

namespace dokan_driver_test {

struct ScopedMount::PinnedMountContext {
  std::shared_ptr<ControllableFs> fs;
  std::wstring mount_point;
  std::wstring unc_name;
  DOKAN_OPTIONS options{};
  DOKAN_OPERATIONS operations{};
};

ScopedMount::~ScopedMount() {
  try {
    std::string err;
    if (!Unmount(GetTestConfig().timeout_ms, &err)) {
      std::fprintf(stderr, "[ScopedMount] teardown failure: %s\n", err.c_str());
      if (IsRunningGtestCase()) {
        ADD_FAILURE() << "[ScopedMount] teardown failure: " << err;
      }
    }
  } catch (...) {
    slot_.Abandon();
    MarkMountAbandoned();
    RecordFatalTeardownFailure();
  }
}

bool ScopedMount::Mount(std::shared_ptr<ControllableFs> fs,
                        const MountConfig &config, std::string *error_out) {
  if (instance_ != nullptr) {
    *error_out = "ScopedMount already holds an active mount.";
    RecordFatalSetupFailure();
    return false;
  }
  const auto &api = GetDokanApi();
  if (!api.loaded()) {
    *error_out = "dokan3.dll is not loaded.";
    RecordFatalSetupFailure();
    return false;
  }

  std::wstring target = config.explicit_mount_point;
  MountSlot reserved;
  if (target.empty()) {
    const bool ok = (config.kind == MountKind::kJunction)
                        ? MountSlot::ReserveJunctionDir(&reserved, error_out)
                        : MountSlot::ReserveDriveLetter(&reserved, error_out);
    if (!ok) {
      RecordFatalSetupFailure();
      return false;
    }
    target = reserved.mount_point();
  }

  auto pinned = std::make_unique<PinnedMountContext>();
  pinned->fs = fs;
  pinned->mount_point = target;
  pinned->unc_name = config.unc_name;
  pinned->operations = fs->BuildOperations();
  if (config.customize_ops) {
    config.customize_ops(&pinned->operations);
  }
  pinned->options.StructSize = sizeof(pinned->options);
  pinned->options.Version = config.version;
  pinned->options.SingleThread = static_cast<BOOLEAN>(config.single_thread);
  pinned->options.Options = config.extra_options;
  pinned->options.RequestedFeatures = config.requested_features;
  pinned->options.RequiredFeatures = config.required_features;
  pinned->options.LogLevel = config.log_level;
  pinned->options.LogCallback = config.log_callback;
  pinned->options.LogContext = config.log_context;
  if (config.kind == MountKind::kMountManagerDrive) {
    pinned->options.Options |= DOKAN_OPTION_MOUNT_MANAGER;
  }
  pinned->options.GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&pinned->fs));
  pinned->options.MountPoint = pinned->mount_point.c_str();
  if (!pinned->unc_name.empty()) {
    pinned->options.UNCName = pinned->unc_name.c_str();
  }
  pinned->options.Timeout = config.timeout_ms;
  pinned->options.AllocationUnitSize = config.allocation_unit_size;
  pinned->options.SectorSize = config.sector_size;
  if (!config.volume_security_descriptor.empty()) {
    if (config.volume_security_descriptor.size() >
        VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) {
      *error_out = "VolumeSecurityDescriptor exceeds maximum wire size.";
      return false;
    }
    pinned->options.VolumeSecurityDescriptorLength =
        static_cast<ULONG>(config.volume_security_descriptor.size());
    pinned->options.VolumeSecurityDescriptor =
        config.volume_security_descriptor.data();
  }

  DOKAN_HANDLE handle = nullptr;
  const int rc =
      api.CreateFileSystem(&pinned->options, &pinned->operations, &handle);
  if (rc != DOKAN_SUCCESS || handle == nullptr) {
    *error_out = "DokanCreateFileSystem failed for '" +
                 fstest::core::WideToUtf8(target) + "' with status " +
                 std::to_string(rc);
    RecordFatalSetupFailure();
    return false;
  }

  slot_ = std::move(reserved);
  mount_point_ = std::move(target);
  fs_ = std::move(fs);
  instance_ = handle;
  closed_wait_complete_ = false;
  pinned_context_ = pinned.release();

  const DWORD wait_ms = GetTestConfig().timeout_ms;
  if (!fs_->WaitForMounted(wait_ms)) {
    std::string unmount_err;
    Unmount(wait_ms, &unmount_err);
    *error_out = "Timed out waiting for Mounted callback on '" +
                 fstest::core::WideToUtf8(mount_point_) + "'";
    if (!unmount_err.empty()) {
      *error_out += " (unmount: " + unmount_err + ")";
    }
    RecordFatalSetupFailure();
    return false;
  }
  const std::wstring assigned = fs_->MountedPoint();
  if (!assigned.empty()) {
    mount_point_ = assigned;
  }
  return true;
}

bool ScopedMount::UnmountKeepHandle(DWORD timeout_ms, std::string *error_out) {
  if (instance_ == nullptr) {
    slot_.Release();
    return true;
  }
  if (closed_wait_complete_) {
    return true;
  }
  if (fs_ != nullptr) {
    fs_->DisarmAndReleaseAllHooks();
  }
  const auto &api = GetDokanApi();
  bool remove_failed = false;
  DWORD remove_err = ERROR_SUCCESS;
  if (api.IsFileSystemRunning(instance_) != FALSE) {
    ::SetLastError(ERROR_SUCCESS);
    if (api.RemoveMountPoint(mount_point_.c_str()) == FALSE) {
      remove_failed = true;
      remove_err = ::GetLastError();
    }
  }
  const DWORD wait_rc = api.WaitForFileSystemClosed(instance_, timeout_ms);
  if (wait_rc != WAIT_OBJECT_0) {
    const std::string active =
        (fs_ != nullptr) ? fs_->FormatActiveCallbacks() : std::string("n/a");
    if (error_out != nullptr) {
      *error_out = "Timed out waiting for unmount of '" +
                   fstest::core::WideToUtf8(mount_point_) +
                   "' (wait_rc=" + std::to_string(wait_rc) +
                   ", active_callbacks=" + active;
      if (remove_failed) {
        *error_out += ", RemoveMountPoint=FALSE [" +
                      fstest::core::FormatWin32Error(remove_err) + "]";
      }
      *error_out += ")";
    }
    // Intentionally keep instance_ and pinned_context_ alive so late kernel
    // completions cannot dereference torn-down options, operations, or fs state
    // while subsequent tests proceed on a fresh mount slot.
    RecordFatalTeardownFailure();
    MarkMountAbandoned();
    instance_ = nullptr;
    closed_wait_complete_ = false;
    pinned_context_ = nullptr;
    slot_.Abandon();
    fs_.reset();
    return false;
  }
  closed_wait_complete_ = true;
  return true;
}

bool ScopedMount::Unmount(DWORD timeout_ms, std::string *error_out) {
  if (!UnmountKeepHandle(timeout_ms, error_out)) {
    return false;
  }
  if (instance_ == nullptr) {
    return true;
  }
  GetDokanApi().CloseHandle(instance_);
  instance_ = nullptr;
  closed_wait_complete_ = false;
  delete pinned_context_;
  pinned_context_ = nullptr;
  fs_.reset();
  slot_.Release();
  return true;
}

std::wstring ScopedMount::Path(std::wstring_view relative) const {
  return fstest::core::JoinPath(mount_point_, relative);
}

std::wstring ScopedMount::VolumeDevicePath() const {
  std::wstring_view mp = mount_point_;
  if (mp.starts_with(L"\\\\?\\") || mp.starts_with(L"\\\\.\\")) {
    mp.remove_prefix(4);
  }
  while (mp.size() > 2 && mp.back() == L'\\') {
    mp.remove_suffix(1);
  }
  if (mp.size() == 2 && std::iswalpha(mp[0]) != 0 && mp[1] == L':') {
    return std::wstring(L"\\\\.\\") + mp[0] + L":";
  }
  std::wstring device_name;
  std::string ignored_err;
  if (FindActiveMountPoint(mount_point_, &device_name, &ignored_err) &&
      !device_name.empty()) {
    if (device_name.starts_with(L"\\Device\\") ||
        device_name.starts_with(L"\\??\\")) {
      return L"\\\\?\\GLOBALROOT" + device_name;
    }
    if (device_name.starts_with(L"\\")) {
      return L"\\\\?\\GLOBALROOT\\Device" + device_name;
    }
    return L"\\\\?\\GLOBALROOT\\Device\\" + device_name;
  }
  return {};
}

bool WaitForDispatchReady(const std::shared_ptr<ControllableFs> &fs,
                          std::wstring_view mount_point, DWORD timeout_ms,
                          std::string *error_out) {
  // DokanCreateFileSystem now arms Vcb->HasEventWait synchronously via
  // DOKAN_EVENT_INFO_NONBLOCKING before invoking Mounted; keep this probe as
  // defense-in-depth to confirm a live create reaches the user-mode callback.
  auto observed = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kCreate, [observed](const OpContext &ctx, NTSTATUS *st) {
    if (ctx.normalized_path == L"\\__DISPATCH_READY__") {
      observed->store(true, std::memory_order_release);
      *st = STATUS_OBJECT_NAME_NOT_FOUND;
      return true;
    }
    return false;
  });
  struct HookReset {
    ControllableFs *target;
    ~HookReset() { target->SetHook(FsOp::kCreate, nullptr); }
  } reset_hook{fs.get()};

  const std::wstring probe =
      fstest::core::JoinPath(mount_point, L"__dispatch_ready__");
  fstest::core::UniqueHandle wait_ev(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!observed->load(std::memory_order_acquire)) {
    fstest::core::UniqueHandle h(::CreateFileW(
        probe.c_str(), FILE_READ_ATTRIBUTES, fstest::core::kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (observed->load(std::memory_order_acquire)) {
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      *error_out = "timed out waiting for user-mode Create dispatch readiness";
      RecordFatalSetupFailure();
      return false;
    }
    const DWORD step =
        static_cast<DWORD>(std::min<ULONGLONG>(10, deadline - now));
    if (wait_ev.valid()) {
      ::WaitForSingleObject(wait_ev.get(), step);
    } else {
      ::Sleep(step);
    }
  }
  return true;
}

bool WaitForDispatchReady(const std::shared_ptr<ControllableFs> &fs,
                          const ScopedMount &mount, DWORD timeout_ms,
                          std::string *error_out) {
  return WaitForDispatchReady(fs, mount.mount_point(), timeout_ms, error_out);
}

int ComputePullThreadCount() noexcept {
  constexpr int kMinPullThreads = 2;
  constexpr int kMaxPullThreads = 16;
  DWORD_PTR proc_mask = 0;
  DWORD_PTR sys_mask = 0;
  if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc_mask, &sys_mask) ==
      FALSE) {
    return kMinPullThreads;
  }
  int bits = 0;
  while (proc_mask != 0) {
    bits += static_cast<int>(proc_mask & 1u);
    proc_mask >>= 1u;
  }
  return std::clamp(bits, kMinPullThreads, kMaxPullThreads);
}

std::wstring MakeUniqueTestUncName(std::wstring_view tag, int round) {
  static std::atomic<uint64_t> seq{0};
  const uint64_t id = seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
  std::wstring name(L"\\dokan_dt_");
  name.append(tag);
  name += L"_" + std::to_wstring(::GetCurrentProcessId()) + L"_" +
          std::to_wstring(round) + L"_" + std::to_wstring(id) + L"\\share";
  return name;
}

}  // namespace dokan_driver_test
