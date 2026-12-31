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

#include <string>
#include <type_traits>

namespace dokan_driver_test {

// Dynamically resolved dispatch table for dokan3.dll exports.
struct DokanApi {
  using FnInit = int(DOKANAPI *)(const DOKAN_INIT_OPTIONS *);
  using FnShutdown = int(DOKANAPI *)();
  using FnCreateFileSystem = int(DOKANAPI *)(const DOKAN_OPTIONS *,
                                             const DOKAN_OPERATIONS *,
                                             DOKAN_HANDLE *);
  using FnGetActiveFeatures = BOOL(DOKANAPI *)(DOKAN_HANDLE, PULONG64);
  using FnIsFileSystemRunning = BOOL(DOKANAPI *)(DOKAN_HANDLE);
  using FnWaitForFileSystemClosed = DWORD(DOKANAPI *)(DOKAN_HANDLE, DWORD);
  using FnCloseHandle = VOID(DOKANAPI *)(DOKAN_HANDLE);
  using FnRemoveMountPoint = BOOL(DOKANAPI *)(LPCWSTR);
  using FnGetMountPointList =
      const DOKAN_MOUNT_POINT_INFO *(DOKANAPI *)(BOOL, PULONG);
  using FnReleaseMountPointList =
      VOID(DOKANAPI *)(const DOKAN_MOUNT_POINT_INFO *);
  static_assert(
      std::is_same_v<FnGetMountPointList, decltype(&DokanGetMountPointList)>);
  static_assert(std::is_same_v<FnReleaseMountPointList,
                               decltype(&DokanReleaseMountPointList)>);
  using FnResetTimeout = BOOL(DOKANAPI *)(ULONG, const DOKAN_FILE_INFO *);
  using FnOpenRequestorToken = HANDLE(DOKANAPI *)(const DOKAN_FILE_INFO *);
  using FnNotifyCreate = BOOL(DOKANAPI *)(DOKAN_HANDLE, LPCWSTR, BOOL);
  using FnNotifyDelete = BOOL(DOKANAPI *)(DOKAN_HANDLE, LPCWSTR, BOOL);
  using FnNotifyUpdate = BOOL(DOKANAPI *)(DOKAN_HANDLE, LPCWSTR);
  using FnNotifyXAttrUpdate = BOOL(DOKANAPI *)(DOKAN_HANDLE, LPCWSTR);
  using FnNotifyRename = BOOL(DOKANAPI *)(DOKAN_HANDLE, LPCWSTR, LPCWSTR, BOOL,
                                          BOOL);
  using FnVersion = ULONG(DOKANAPI *)();
  using FnDriverVersion = ULONG(DOKANAPI *)();
  using FnMapKernelToUserCreateFileFlags = VOID(DOKANAPI *)(ACCESS_MASK, ULONG,
                                                            ULONG, ULONG,
                                                            ACCESS_MASK *,
                                                            DWORD *, DWORD *);
  using FnNtStatusFromWin32 = NTSTATUS(DOKANAPI *)(DWORD);
  using FnDriverUnload = BOOL(DOKANAPI *)();

  HMODULE module = nullptr;
  std::wstring loaded_path;
  FnInit Init = nullptr;
  FnShutdown Shutdown = nullptr;
  FnCreateFileSystem CreateFileSystem = nullptr;
  FnGetActiveFeatures GetActiveFeatures = nullptr;
  FnIsFileSystemRunning IsFileSystemRunning = nullptr;
  FnWaitForFileSystemClosed WaitForFileSystemClosed = nullptr;
  FnCloseHandle CloseHandle = nullptr;
  FnRemoveMountPoint RemoveMountPoint = nullptr;
  FnGetMountPointList GetMountPointList = nullptr;
  FnReleaseMountPointList ReleaseMountPointList = nullptr;
  FnResetTimeout ResetTimeout = nullptr;
  FnOpenRequestorToken OpenRequestorToken = nullptr;
  FnNotifyCreate NotifyCreate = nullptr;
  FnNotifyDelete NotifyDelete = nullptr;
  FnNotifyUpdate NotifyUpdate = nullptr;
  FnNotifyXAttrUpdate NotifyXAttrUpdate = nullptr;
  FnNotifyRename NotifyRename = nullptr;
  FnVersion Version = nullptr;
  FnDriverVersion DriverVersion = nullptr;
  FnMapKernelToUserCreateFileFlags MapKernelToUserCreateFileFlags = nullptr;
  FnNtStatusFromWin32 NtStatusFromWin32 = nullptr;
  FnDriverUnload DriverUnload = nullptr;

  bool loaded() const noexcept { return module != nullptr; }
};

// Loads dokan3.dll (explicit override, %DokanLibrary3%\dokan3.dll, or the
// directory beside the executable) and calls DokanInit(nullptr)/DokanShutdown()
// once.
class DokanRuntime {
 public:
  DokanRuntime() = default;
  ~DokanRuntime();

  DokanRuntime(const DokanRuntime &) = delete;
  DokanRuntime &operator=(const DokanRuntime &) = delete;

  bool Initialize(const std::wstring &override_path, std::string *error_out);
  void Shutdown() noexcept;
  const DokanApi &api() const noexcept { return api_; }

 private:
  DokanApi api_{};
  bool initialized_ = false;
};

// Returns the process-wide initialized DokanApi table (initialized in main()).
const DokanApi &GetDokanApi() noexcept;
void SetDokanApi(const DokanApi *api) noexcept;

// Records that at least one ScopedMount timed out during unmount and was left
// pinned so DokanRuntime::Shutdown() skips DokanShutdown()/FreeLibrary() and
// avoids waiting indefinitely on wedged instances at process exit.
void MarkMountAbandoned() noexcept;
bool HasAbandonedMounts() noexcept;

// Records that a worker thread, mount slot, or overlapped kernel request failed
// to drain and was intentionally abandoned so teardown skips FreeLibrary() and
// the runner exits with code 1 even on baselined XFAIL tests.
void MarkHarnessLeaked() noexcept;
bool HasHarnessLeaks() noexcept;

// Returns true only in the test-runner process while a GoogleTest test is
// executing (false in --helper subprocesses before InitGoogleTest).
bool IsRunningGtestCase() noexcept;

// Marks the active GoogleTest case with fstest_fatal_setup/teardown so
// infrastructure failures cannot be masked by an XFAIL baseline entry.
void RecordFatalSetupFailure() noexcept;
void RecordFatalTeardownFailure() noexcept;

}  // namespace dokan_driver_test
