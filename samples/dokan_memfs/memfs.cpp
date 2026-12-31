/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2019 Adrien J. <liryna.stark@gmail.com>
  Copyright (C) 2020 - 2026 Google, Inc.

  http://dokan-dev.github.io

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

#include "memfs.h"

#include "memfs_operations.h"

#include <spdlog/spdlog.h>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>

namespace memfs {

memfs::memfs(memfs_config config) : config_(std::move(config)) {}

memfs::~memfs() {
  if (instance_ != nullptr) {
    // DokanCloseHandle unmounts via the instance's stored mount point, waits
    // for teardown, and frees the handle without throwing C++ exceptions
    // (unlike stop(), which locks a std::mutex and copies a std::wstring).
    DokanCloseHandle(instance_);
    instance_ = nullptr;
  }
}

void memfs::start() {
  if (config_.mount_point.empty()) {
    throw std::runtime_error("Mount point error");
  }
  {
    std::lock_guard<std::mutex> lock(mount_point_mutex_);
    active_mount_point_ = config_.mount_point;
  }

  tree_ = std::make_unique<fs_filenodes>(config_.case_sensitive);

  // DokanCreateFileSystem deep-copies both DOKAN_OPTIONS (including MountPoint
  // and UNCName) and DOKAN_OPERATIONS into an instance-owned snapshot, so both
  // structs live on the stack for the duration of this call.
  DOKAN_OPTIONS dokan_options{};
  const DOKAN_OPERATIONS dokan_operations = make_memfs_operations();
  dokan_options.StructSize = sizeof(dokan_options);
  dokan_options.Version = DOKAN_VERSION;
  // memfs_movefile honors FILE_RENAME_POSIX_SEMANTICS and resolves open-handle
  // I/O through Context; without this opt-in, dokan3.sys rejects POSIX renames
  // with STATUS_NOT_SUPPORTED.
  dokan_options.Options =
      DOKAN_OPTION_ALT_STREAM | DOKAN_OPTION_POSIX_UNLINK_RENAME;
  if (config_.case_sensitive) {
    dokan_options.Options |= DOKAN_OPTION_CASE_SENSITIVE;
  }
  dokan_options.MountPoint = config_.mount_point.c_str();
  dokan_options.SingleThread = config_.single_thread;
  if (config_.debug_log) {
    dokan_options.Options |= DOKAN_OPTION_STDERR | DOKAN_OPTION_DEBUG;
    if (config_.dispatch_driver_logs) {
      dokan_options.Options |= DOKAN_OPTION_DISPATCH_DRIVER_LOGS;
    }
  } else {
    spdlog::set_level(spdlog::level::err);
  }
  if (config_.network_drive) {
    dokan_options.Options |= DOKAN_OPTION_NETWORK;
    dokan_options.UNCName = config_.unc_name.c_str();
    if (config_.enable_network_unmount) {
      dokan_options.Options |= DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE;
    }
  } else if (config_.removable_drive) {
    dokan_options.Options |= DOKAN_OPTION_REMOVABLE;
  } else {
    dokan_options.Options |= DOKAN_OPTION_MOUNT_MANAGER;
  }

  if (config_.current_session &&
      (dokan_options.Options & DOKAN_OPTION_MOUNT_MANAGER) == 0) {
    dokan_options.Options |= DOKAN_OPTION_CURRENT_SESSION;
  }

  dokan_options.Timeout = config_.timeout;
  dokan_options.GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(this));

  const int status =
      DokanCreateFileSystem(&dokan_options, &dokan_operations, &instance_);
  switch (status) {
    case DOKAN_SUCCESS:
      break;
    case DOKAN_ERROR:
      throw std::runtime_error("Error");
    case DOKAN_DRIVE_LETTER_ERROR:
      throw std::runtime_error("Bad Drive letter");
    case DOKAN_DRIVER_INSTALL_ERROR:
      throw std::runtime_error("Can't install driver");
    case DOKAN_START_ERROR:
      throw std::runtime_error("Driver something wrong");
    case DOKAN_MOUNT_ERROR:
      throw std::runtime_error("Can't assign a drive letter");
    case DOKAN_MOUNT_POINT_ERROR:
      throw std::runtime_error("Mount point error");
    case DOKAN_VERSION_ERROR:
      throw std::runtime_error("Version error");
    case DOKAN_NOT_INITIALIZED_ERROR:
      throw std::runtime_error("Dokan library is not initialized");
    case DOKAN_INVALID_PARAMETER_ERROR:
      throw std::runtime_error("Invalid parameter");
    case DOKAN_RESOURCE_ERROR:
      throw std::runtime_error("Resource allocation error");
    default:
      spdlog::error(L"DokanCreateFileSystem failed with {}", status);
      throw std::runtime_error("Unknown error");
  }
}

void memfs::wait() {
  if (instance_ != nullptr) {
    DokanWaitForFileSystemClosed(instance_, INFINITE);
    // Release instance resources while tree_ remains alive.
    DokanCloseHandle(instance_);
    instance_ = nullptr;
  }
}

void memfs::stop() {
  std::wstring target;
  {
    std::lock_guard<std::mutex> lock(mount_point_mutex_);
    target = active_mount_point_;
  }
  if (!target.empty()) {
    DokanRemoveMountPoint(target.c_str());
  }
}

void memfs::set_mounted_point(LPCWSTR mount_point) {
  if (mount_point == nullptr || mount_point[0] == L'\0') {
    return;
  }
  std::lock_guard<std::mutex> lock(mount_point_mutex_);
  active_mount_point_ = mount_point;
}

}  // namespace memfs
