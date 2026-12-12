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

#include "harness/async_io.h"
#include "harness/controllable_fs.h"
#include "harness/dokan_headers.h"
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "harness/token_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;
constexpr DWORD kBlockSize = 4096u;
constexpr DWORD kMountDevControlType = 0x0000004Du;
constexpr DWORD kIoctlMountDevQueryDeviceName =
    CTL_CODE(kMountDevControlType, 2, METHOD_BUFFERED, FILE_ANY_ACCESS);

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjRead = 0x03;
constexpr UCHAR kIrpMjWrite = 0x04;
constexpr ULONG kFileOpened = 1;
constexpr DWORD kLargeWriteSize = 64u * 1024u;
static_assert(kLargeWriteSize > EVENT_CONTEXT_MAX_SIZE);
constexpr uint8_t kLargeWriteFill = 0x5Au;
constexpr size_t kMaxVolumeLabelBytes = 64;

struct FsLabelInfo {
  ULONG volume_label_length;
  wchar_t volume_label[1];
};

bool VerifyReleaseDeniedOnHandles(HANDLE global, HANDLE disk,
                                  std::wstring_view mount_point,
                                  DWORD timeout_ms, std::string *detail_out) {
  const FsctlOutcome global_out =
      ReleaseMountByNameRaw(global, mount_point, timeout_ms);
  if (global_out.timed_out || global_out.status != STATUS_ACCESS_DENIED) {
    *detail_out = "global FSCTL_EVENT_RELEASE returned timed_out=" +
                  std::to_string(global_out.timed_out ? 1 : 0) +
                  " status=" + fstest::core::FormatNtStatus(global_out.status);
    return false;
  }
  const FsctlOutcome disk_out = SendFsctlBounded(
      disk, FSCTL_EVENT_RELEASE, nullptr, 0, nullptr, 0, timeout_ms);
  if (disk_out.timed_out || disk_out.status != STATUS_ACCESS_DENIED) {
    *detail_out = "disk FSCTL_EVENT_RELEASE returned timed_out=" +
                  std::to_string(disk_out.timed_out ? 1 : 0) +
                  " status=" + fstest::core::FormatNtStatus(disk_out.status);
    return false;
  }
  return true;
}

bool VerifyReleaseDeniedInCurrentContext(std::wstring_view mount_point,
                                         std::wstring_view disk_nt_path,
                                         DWORD timeout_ms,
                                         std::string *detail_out) {
  // Open both the global control device (\\.\Dokan_3) and the raw disk device
  // (\Device\Volume{...}) with attribute-only access (matching Win32
  // CreateFileW(..., 0, ...) in DokanCreateFileSystem) so Low-IL callers pass
  // mandatory integrity control on open and disk FSCTLs reach
  // DokanDiskUserFsRequest on the DCB without VPB traversal.
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  if (!global.ok()) {
    *detail_out = "OpenGlobalControlDevice failed: " +
                  fstest::core::FormatWin32Error(global.error);
    return false;
  }
  auto disk = OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           /*create_options=*/0);
  if (!disk.ok()) {
    *detail_out = "OpenNtObject(disk) failed: " +
                  fstest::core::FormatNtStatus(disk.status);
    return false;
  }
  return VerifyReleaseDeniedOnHandles(global.value->get(), disk.value->get(),
                                      mount_point, timeout_ms, detail_out);
}

int RunRestrictedReleaseHelper(const std::vector<std::wstring> &args) {
  std::wstring mount_point;
  std::wstring disk_nt_path;
  if (!GetHelperArgValue(args, L"mount-point", &mount_point) ||
      !GetHelperArgValue(args, L"disk-device", &disk_nt_path)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  std::string detail;
  if (!VerifyReleaseDeniedInCurrentContext(mount_point, disk_nt_path,
                                           timeout_ms, &detail)) {
    std::fprintf(stderr, "[restricted-release] %s\n", detail.c_str());
    return 20;
  }
  return 0;
}

const ScopedHelperRegistration kRegisterRestrictedRelease(
    L"restricted-release", &RunRestrictedReleaseHelper);

bool VerifySetDebugModeDeniedOnHandle(HANDLE global, DWORD timeout_ms,
                                      std::string *detail_out) {
  ULONG debug_mode = 1;
  const FsctlOutcome out =
      SendFsctlBounded(global, FSCTL_SET_DEBUG_MODE, &debug_mode,
                       sizeof(debug_mode), nullptr, 0, timeout_ms);
  if (out.timed_out || out.status != STATUS_ACCESS_DENIED) {
    *detail_out = "FSCTL_SET_DEBUG_MODE returned timed_out=" +
                  std::to_string(out.timed_out ? 1 : 0) +
                  " status=" + fstest::core::FormatNtStatus(out.status);
    return false;
  }
  return true;
}

bool VerifySetDebugModeDeniedInCurrentContext(DWORD timeout_ms,
                                              std::string *detail_out) {
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  if (!global.ok()) {
    *detail_out = "OpenGlobalControlDevice failed: " +
                  fstest::core::FormatWin32Error(global.error);
    return false;
  }
  return VerifySetDebugModeDeniedOnHandle(global.value->get(), timeout_ms,
                                          detail_out);
}

int RunRestrictedSetDebugModeHelper(const std::vector<std::wstring> &args) {
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  std::string detail;
  if (!VerifySetDebugModeDeniedInCurrentContext(timeout_ms, &detail)) {
    std::fprintf(stderr, "[restricted-set-debug-mode] %s\n", detail.c_str());
    return 20;
  }
  return 0;
}

const ScopedHelperRegistration kRegisterRestrictedSetDebugMode(
    L"restricted-set-debug-mode", &RunRestrictedSetDebugModeHelper);

std::vector<uint8_t> BuildNotifyPathPayload(std::wstring_view relative_path) {
  const ULONG byte_len =
      static_cast<ULONG>(relative_path.size() * sizeof(wchar_t));
  std::vector<uint8_t> buf(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE) + byte_len,
                           0u);
  auto *notify = reinterpret_cast<PDOKAN_NOTIFY_PATH_INTERMEDIATE>(buf.data());
  notify->CompletionFilter = FILE_NOTIFY_CHANGE_FILE_NAME;
  notify->Action = FILE_ACTION_ADDED;
  notify->Length = static_cast<USHORT>(byte_len);
  if (byte_len > 0) {
    std::memcpy(notify->Buffer, relative_path.data(), byte_len);
  }
  return buf;
}

void AppendFsctlMismatch(std::string *failures, const char *name,
                         const FsctlOutcome &out,
                         bool allow_invalid_parameter = false) {
  if (!out.timed_out &&
      (out.status == STATUS_ACCESS_DENIED ||
       (allow_invalid_parameter && out.status == STATUS_INVALID_PARAMETER))) {
    return;
  }
  if (!failures->empty()) {
    *failures += "; ";
  }
  *failures += std::string(name) +
               " returned timed_out=" + std::to_string(out.timed_out ? 1 : 0) +
               " status=" + fstest::core::FormatNtStatus(out.status);
}

bool VerifyVolumeControlFsctlsDeniedOnHandles(HANDLE disk, HANDLE volume_file,
                                              HANDLE notify_file,
                                              DWORD timeout_ms,
                                              std::string *detail_out) {
  std::string failures;

  if (disk != nullptr && disk != INVALID_HANDLE_VALUE) {
    // FSCTL_EVENT_PROCESS_N_PULL with 0-byte in/out exits before KQUEUE wait.
    const FsctlOutcome pull_out = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_EVENT_PROCESS_N_PULL", pull_out);

    // Use SerialNumber = 0xFFFFFFFF so none of these touch a live pending IRP.
    EVENT_INFORMATION probe_in{};
    probe_in.SerialNumber = 0xFFFFFFFFu;
    const FsctlOutcome write_out = SendFsctlBounded(
        disk, FSCTL_EVENT_WRITE, &probe_in,
        static_cast<ULONG>(sizeof(probe_in)), nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_EVENT_WRITE", write_out);

    const FsctlOutcome reset_out = SendFsctlBounded(
        disk, FSCTL_RESET_TIMEOUT, &probe_in,
        static_cast<ULONG>(sizeof(probe_in)), nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_RESET_TIMEOUT", reset_out);

    EVENT_INFORMATION token_out{};
    const FsctlOutcome tok_res =
        SendFsctlBounded(disk, FSCTL_GET_ACCESS_TOKEN, &probe_in,
                         static_cast<ULONG>(sizeof(probe_in)), &token_out,
                         static_cast<ULONG>(sizeof(token_out)), timeout_ms);
    if (tok_res.ok() && token_out.Operation.AccessToken.Handle != nullptr &&
        token_out.Operation.AccessToken.Handle != INVALID_HANDLE_VALUE) {
      ::CloseHandle(token_out.Operation.AccessToken.Handle);
    }
    AppendFsctlMismatch(&failures, "FSCTL_GET_ACCESS_TOKEN", tok_res);
  }

  // Regular volume file: accept STATUS_ACCESS_DENIED or
  // STATUS_INVALID_PARAMETER (if the driver validates FCB type before caller
  // authorization, mirroring FSCTL_ACTIVATE_KEEPALIVE).
  const std::vector<uint8_t> notify_buf =
      BuildNotifyPathPayload(L"\\notify_probe.txt");
  const FsctlOutcome notify_out = SendFsctlBounded(
      volume_file, FSCTL_NOTIFY_PATH, notify_buf.data(),
      static_cast<ULONG>(notify_buf.size()), nullptr, 0, timeout_ms);
  AppendFsctlMismatch(&failures, "FSCTL_NOTIFY_PATH(file)", notify_out,
                      /*allow_invalid_parameter=*/true);

  // Special notification file handle (when create succeeded): dispatch-time
  // FSCTL_NOTIFY_PATH must reject unauthorized callers with
  // STATUS_ACCESS_DENIED.
  if (notify_file != nullptr && notify_file != INVALID_HANDLE_VALUE) {
    const FsctlOutcome special_notify_out = SendFsctlBounded(
        notify_file, FSCTL_NOTIFY_PATH, notify_buf.data(),
        static_cast<ULONG>(notify_buf.size()), nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_NOTIFY_PATH(notify_file)",
                        special_notify_out);
  }

  if (!failures.empty()) {
    *detail_out = std::move(failures);
    return false;
  }
  return true;
}

bool VerifyVolumeControlFsctlsDeniedInCurrentContext(
    std::wstring_view disk_nt_path, std::wstring_view file_nt_path,
    DWORD timeout_ms, std::string *detail_out) {
  // Open the raw DCB handle; tolerate create-time STATUS_ACCESS_DENIED in
  // self-open contexts (dispatch-time denial is still enforced by the
  // pre-opened identification_impersonation subcase).
  auto disk = OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           /*create_options=*/0);
  HANDLE disk_handle = nullptr;
  if (disk.ok()) {
    disk_handle = disk.value->get();
  } else if (disk.status != STATUS_ACCESS_DENIED) {
    *detail_out = "OpenNtObject(disk) failed: " +
                  fstest::core::FormatNtStatus(disk.status);
    return false;
  }
  auto file = OpenNtObject(file_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, FILE_NON_DIRECTORY_FILE);
  if (!file.ok()) {
    *detail_out = "OpenNtObject(volume_file) failed: " +
                  fstest::core::FormatNtStatus(file.status);
    return false;
  }
  // Probe the special notification file handle used by dokan3.dll.
  // Dispatch-time FSCTL_NOTIFY_PATH denial is required (enforced by the
  // pre-opened identification_impersonation subcase); create-time
  // STATUS_ACCESS_DENIED on open is also tolerated in self-open contexts.
  const std::wstring notify_nt_path =
      std::wstring(disk_nt_path) + DOKAN_NOTIFICATION_FILE_NAME;
  auto notify_file =
      OpenNtObject(notify_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   kShareAll, FILE_OPEN_FOR_BACKUP_INTENT);
  HANDLE notify_handle = nullptr;
  if (notify_file.ok()) {
    notify_handle = notify_file.value->get();
  } else if (notify_file.status != STATUS_ACCESS_DENIED) {
    *detail_out = "OpenNtObject(notification_file) failed: " +
                  fstest::core::FormatNtStatus(notify_file.status);
    return false;
  }
  return VerifyVolumeControlFsctlsDeniedOnHandles(
      disk_handle, file.value->get(), notify_handle, timeout_ms, detail_out);
}

int RunRestrictedVolumeFsctlsHelper(const std::vector<std::wstring> &args) {
  std::wstring disk_nt_path;
  std::wstring file_nt_path;
  if (!GetHelperArgValue(args, L"disk-device", &disk_nt_path) ||
      !GetHelperArgValue(args, L"file-path", &file_nt_path)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  std::string detail;
  if (!VerifyVolumeControlFsctlsDeniedInCurrentContext(
          disk_nt_path, file_nt_path, timeout_ms, &detail)) {
    std::fprintf(stderr, "[restricted-volume-fsctls] %s\n", detail.c_str());
    return 20;
  }
  return 0;
}

const ScopedHelperRegistration kRegisterRestrictedVolumeFsctls(
    L"restricted-volume-fsctls", &RunRestrictedVolumeFsctlsHelper);

void RunHelperExpectSuccess(const char *label, std::wstring_view mode,
                            const std::vector<std::wstring> &args, HANDLE token,
                            DWORD timeout_ms, const char *failure_detail) {
  SCOPED_TRACE(label);
  ChildHelperProcess child;
  std::string error;
  ASSERT_TRUE(child.Launch(mode, args, &error, token)) << error;
  DWORD exit_code = 1;
  ASSERT_TRUE(child.Wait(timeout_ms, &exit_code))
      << label << " helper timed out";
  EXPECT_EQ(exit_code, 0u) << label << " " << failure_detail;
}

void RunVolumeFsctlsHelperWithTokenExpectDenied(
    const char *label, HANDLE token, const std::wstring &disk_nt_path,
    const std::wstring &file_nt_path, DWORD timeout_ms) {
  RunHelperExpectSuccess(
      label, L"restricted-volume-fsctls",
      {L"--disk-device=" + disk_nt_path, L"--file-path=" + file_nt_path,
       L"--timeout-ms=" + std::to_wstring(timeout_ms)},
      token, timeout_ms, "volume control FSCTLs were not denied cleanly");
}

void RunSetDebugModeHelperWithTokenExpectDenied(const char *label, HANDLE token,
                                                DWORD timeout_ms) {
  RunHelperExpectSuccess(label, L"restricted-set-debug-mode",
                         {L"--timeout-ms=" + std::to_wstring(timeout_ms)},
                         token, timeout_ms,
                         "FSCTL_SET_DEBUG_MODE was not denied cleanly");
}

void RunImpersonatedCheck(
    const char *label, HANDLE primary_or_imp_token, bool is_primary,
    DWORD timeout_ms,
    std::function<bool(std::string *detail_out)> check_in_context) {
  SCOPED_TRACE(label);
  HANDLE dup = nullptr;
  if (is_primary) {
    ASSERT_NE(::DuplicateTokenEx(
                  primary_or_imp_token, TOKEN_IMPERSONATE | TOKEN_QUERY,
                  nullptr, SecurityImpersonation, TokenImpersonation, &dup),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  } else {
    ASSERT_NE(
        ::DuplicateHandle(::GetCurrentProcess(), primary_or_imp_token,
                          ::GetCurrentProcess(), &dup, 0,
                          /*bInheritHandle=*/FALSE, DUPLICATE_SAME_ACCESS),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }
  auto imp_token = std::make_shared<fstest::core::UniqueHandle>(dup);
  auto ok_flag = std::make_shared<std::atomic<bool>>(false);
  auto detail = std::make_shared<std::string>();
  ScopedWorker worker(timeout_ms);
  ASSERT_TRUE(worker.Start([imp_token, is_primary,
                            check_in_context = std::move(check_in_context),
                            ok_flag, detail] {
    ScopedThreadImpersonation imp;
    if (!imp.Impersonate(imp_token->get(), detail.get())) {
      return;
    }
    if (is_primary) {
      // Guard against silent SetThreadToken downgrade to
      // SecurityIdentification (for example if SeImpersonatePrivilege is
      // absent), which would mask the intended authorization branch.
      HANDLE thread_tok_raw = nullptr;
      if (::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY,
                            /*OpenAsSelf=*/TRUE, &thread_tok_raw) == FALSE) {
        *detail = "OpenThreadToken failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
        return;
      }
      fstest::core::UniqueHandle thread_tok(thread_tok_raw);
      SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
      DWORD returned = 0;
      if (::GetTokenInformation(thread_tok.get(), TokenImpersonationLevel,
                                &level, sizeof(level), &returned) == FALSE) {
        *detail = "GetTokenInformation(TokenImpersonationLevel) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
        return;
      }
      if (level != SecurityImpersonation) {
        *detail = "Thread impersonation silently degraded to level " +
                  std::to_string(static_cast<int>(level));
        return;
      }
    }
    ok_flag->store(check_in_context(detail.get()), std::memory_order_release);
  }));
  ASSERT_TRUE(worker.Join(timeout_ms));
  EXPECT_TRUE(ok_flag->load(std::memory_order_acquire)) << *detail;
}

void RunSetDebugModeImpersonatedExpectDenied(const char *label,
                                             HANDLE primary_or_imp_token,
                                             bool is_primary,
                                             DWORD timeout_ms) {
  std::shared_ptr<fstest::core::UniqueHandle> preopen_global;
  if (!is_primary) {
    auto g = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    ASSERT_TRUE(g.ok()) << fstest::core::FormatWin32Error(g.error);
    preopen_global =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*g.value));
  }
  RunImpersonatedCheck(label, primary_or_imp_token, is_primary, timeout_ms,
                       [preopen_global, timeout_ms](std::string *detail_out) {
                         return (preopen_global != nullptr)
                                    ? VerifySetDebugModeDeniedOnHandle(
                                          preopen_global->get(), timeout_ms,
                                          detail_out)
                                    : VerifySetDebugModeDeniedInCurrentContext(
                                          timeout_ms, detail_out);
                       });
}

void RunHelperWithTokenExpectDenied(const char *label, HANDLE token,
                                    const std::wstring &mount_point,
                                    const std::wstring &disk_nt_path,
                                    DWORD timeout_ms) {
  RunHelperExpectSuccess(
      label, L"restricted-release",
      {L"--mount-point=" + mount_point, L"--disk-device=" + disk_nt_path,
       L"--timeout-ms=" + std::to_wstring(timeout_ms)},
      token, timeout_ms, "release was not denied cleanly");
}

void RunImpersonatedExpectDenied(const char *label, HANDLE primary_or_imp_token,
                                 bool is_primary,
                                 const std::wstring &mount_point,
                                 const std::wstring &disk_nt_path,
                                 DWORD timeout_ms) {
  std::shared_ptr<fstest::core::UniqueHandle> preopen_global;
  std::shared_ptr<fstest::core::UniqueHandle> preopen_disk;
  if (!is_primary) {
    // Object Manager rejects CreateFileW/NtCreateFile while impersonating at
    // SecurityIdentification before an IRP reaches the driver. Pre-open both
    // device handles with attribute-only access so FSCTL_EVENT_RELEASE executes
    // inside DokanGlobalEventRelease and DokanDiskUserFsRequest under the
    // identification-level thread token.
    auto g = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    ASSERT_TRUE(g.ok()) << fstest::core::FormatWin32Error(g.error);
    auto d = OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE,
                          /*create_options=*/0);
    ASSERT_TRUE(d.ok()) << fstest::core::FormatNtStatus(d.status);
    preopen_global =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*g.value));
    preopen_disk =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*d.value));
  }
  RunImpersonatedCheck(
      label, primary_or_imp_token, is_primary, timeout_ms,
      [preopen_global, preopen_disk, mount_point, disk_nt_path,
       timeout_ms](std::string *detail_out) {
        return (preopen_global != nullptr && preopen_disk != nullptr)
                   ? VerifyReleaseDeniedOnHandles(
                         preopen_global->get(), preopen_disk->get(),
                         mount_point, timeout_ms, detail_out)
                   : VerifyReleaseDeniedInCurrentContext(
                         mount_point, disk_nt_path, timeout_ms, detail_out);
      });
}

void RunVolumeFsctlsImpersonatedExpectDenied(const char *label,
                                             HANDLE primary_or_imp_token,
                                             bool is_primary,
                                             const std::wstring &disk_nt_path,
                                             const std::wstring &file_nt_path,
                                             DWORD timeout_ms) {
  std::shared_ptr<fstest::core::UniqueHandle> preopen_disk;
  std::shared_ptr<fstest::core::UniqueHandle> preopen_file;
  std::shared_ptr<fstest::core::UniqueHandle> preopen_notify;
  if (!is_primary) {
    auto d = OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE,
                          /*create_options=*/0);
    ASSERT_TRUE(d.ok()) << fstest::core::FormatNtStatus(d.status);
    auto f = OpenNtObject(file_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, FILE_NON_DIRECTORY_FILE);
    ASSERT_TRUE(f.ok()) << fstest::core::FormatNtStatus(f.status);
    const std::wstring notify_nt_path =
        disk_nt_path + DOKAN_NOTIFICATION_FILE_NAME;
    auto n = OpenNtObject(notify_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, FILE_OPEN_FOR_BACKUP_INTENT);
    ASSERT_TRUE(n.ok()) << fstest::core::FormatNtStatus(n.status);
    preopen_disk =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*d.value));
    preopen_file =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*f.value));
    preopen_notify =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*n.value));
  }
  RunImpersonatedCheck(
      label, primary_or_imp_token, is_primary, timeout_ms,
      [preopen_disk, preopen_file, preopen_notify, disk_nt_path, file_nt_path,
       timeout_ms](std::string *detail_out) {
        return (preopen_disk != nullptr && preopen_file != nullptr &&
                preopen_notify != nullptr)
                   ? VerifyVolumeControlFsctlsDeniedOnHandles(
                         preopen_disk->get(), preopen_file->get(),
                         preopen_notify->get(), timeout_ms, detail_out)
                   : VerifyVolumeControlFsctlsDeniedInCurrentContext(
                         disk_nt_path, file_nt_path, timeout_ms, detail_out);
      });
}

void RunUnauthorizedTokenMatrix(
    const std::function<void(const char *label, HANDLE token)> &run_helper,
    const std::function<void(const char *label, HANDLE token, bool is_primary)>
        &run_impersonated) {
  std::string error;

  fstest::core::UniqueHandle filtered_admin;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered_admin, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(
      run_helper("filtered_admin_token", filtered_admin.get()));

  fstest::core::UniqueHandle true_restricted;
  ASSERT_TRUE(CreateTrueRestrictedToken(&true_restricted, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated(
      "restricted_token", true_restricted.get(), /*is_primary=*/true));

  fstest::core::UniqueHandle low_il;
  ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(
      run_impersonated("low_il_token", low_il.get(), /*is_primary=*/true));

  fstest::core::UniqueHandle ident_token;
  ASSERT_TRUE(CreateIdentificationImpersonationToken(&ident_token, &error))
      << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated("identification_impersonation",
                                           ident_token.get(),
                                           /*is_primary=*/false));

  const TestConfig &cfg = GetTestConfig();
  if (!cfg.unprivileged_user.empty()) {
    std::wstring password;
    ScopedWstringScrub wipe{&password};
    ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password))
        << "--unprivileged-user was set without a populated "
           "--unprivileged-password-env variable";
    fstest::core::UniqueHandle user_token;
    ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                           &user_token, &error))
        << error;
    ASSERT_NO_FATAL_FAILURE(run_impersonated(
        "standard_local_user", user_token.get(), /*is_primary=*/true));
  }
}

NTSTATUS SetVolumeLabelRaw(HANDLE handle, ULONG declared_length,
                           const void *payload, size_t payload_bytes,
                           ULONG total_input_length) {
  const auto &ntdll = fstest::core::Ntdll();
  const size_t header = offsetof(FsLabelInfo, volume_label);
  const size_t alloc_bytes = std::max<size_t>(
      std::max<size_t>(total_input_length, header + payload_bytes),
      sizeof(uint64_t));
  std::vector<uint64_t> words(
      (alloc_bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0ULL);
  auto *bytes = reinterpret_cast<uint8_t *>(words.data());
  std::memcpy(bytes, &declared_length, sizeof(declared_length));
  if (payload != nullptr && payload_bytes > 0) {
    std::memcpy(bytes + header, payload, payload_bytes);
  }
  fstest::nt::IoStatusBlock iosb{};
  return ntdll.NtSetVolumeInformationFile(
      handle, &iosb, words.data(), total_input_length,
      fstest::nt::FsInfoClass::FileFsLabelInformation);
}

NTSTATUS SetVolumeLabelString(HANDLE handle, std::wstring_view label) {
  const size_t byte_len = label.size() * sizeof(wchar_t);
  const ULONG total_len = static_cast<ULONG>(std::max<size_t>(
      sizeof(FsLabelInfo), offsetof(FsLabelInfo, volume_label) + byte_len));
  return SetVolumeLabelRaw(handle, static_cast<ULONG>(byte_len), label.data(),
                           byte_len, total_len);
}

struct MalformedReplyState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  std::wstring target;
  bool trigger_read = false;
  ULONG bad_buffer_length = 0;
  NTSTATUS reply_status = STATUS_SUCCESS;
  DWORD timeout_ms = 0;
  std::atomic<bool> tested{false};
  std::atomic<bool> reply_timed_out{false};
  std::atomic<NTSTATUS> reply_nt{STATUS_SUCCESS};
  std::atomic<bool> stop{false};
};

void RunMalformedReplyPump(const std::shared_ptr<MalformedReplyState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION reply{};
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  const UCHAR want_mj = st->trigger_read ? kIrpMjRead : kIrpMjCreate;
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data());
    reply = EVENT_INFORMATION{};
    reply.SerialNumber = ev->SerialNumber;
    reply.Context = 1;
    if (ev->MajorFunction == want_mj) {
      reply.Status = st->reply_status;
      reply.BufferLength = st->bad_buffer_length;
      const FsctlOutcome bad_res = SendFsctlBounded(
          st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &reply,
          static_cast<ULONG>(sizeof(reply)), nullptr, 0, st->timeout_ms);
      st->reply_timed_out.store(bad_res.timed_out, std::memory_order_release);
      st->reply_nt.store(bad_res.status, std::memory_order_release);
      st->tested.store(true, std::memory_order_release);
      return;
    }
    if (ev->MajorFunction == kIrpMjClose) {
      continue;
    }
    reply.Status = STATUS_SUCCESS;
    if (ev->MajorFunction == kIrpMjCreate) {
      reply.Operation.Create.Information = kFileOpened;
    }
    in_ptr = &reply;
    in_size = sizeof(reply);
  }
}

void RunMalformedReplyClient(const std::shared_ptr<MalformedReplyState> &st) {
  const ULONGLONG deadline = ::GetTickCount64() + st->timeout_ms;
  const ACCESS_MASK access =
      (st->trigger_read ? FILE_READ_DATA : FILE_READ_ATTRIBUTES) | SYNCHRONIZE;
  const ULONG options =
      FILE_SYNCHRONOUS_IO_NONALERT |
      (st->trigger_read ? FILE_NO_INTERMEDIATE_BUFFERING : 0u);
  while (!st->tested.load(std::memory_order_acquire) &&
         !st->stop.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    auto h = OpenNtObject(st->target, access, kShareAll, options);
    if (h.ok() && st->trigger_read) {
      VirtualBuffer buf(kBlockSize);
      if (buf.ptr != nullptr) {
        DWORD read_bytes = 0;
        ::ReadFile(h.value->get(), buf.ptr, kBlockSize, &read_bytes, nullptr);
      }
    }
    if (!st->tested.load(std::memory_order_acquire)) {
      WaitBoundedMs(10);
    }
  }
}

void RunMalformedReplyCase(const char *label, bool trigger_read,
                           ULONG bad_buffer_length, NTSTATUS reply_status,
                           DWORD timeout_ms) {
  SCOPED_TRACE(label);
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  // Open with attribute-only access (matching Win32 CreateFileW(..., 0, ...) in
  // DokanCreateFileSystem) so FSCTLs hit DokanDiskUserFsRequest on the raw DCB
  // without VPB traversal.
  auto opened_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<MalformedReplyState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\probe.bin";
  st->trigger_read = trigger_read;
  st->bad_buffer_length = bad_buffer_length;
  st->reply_status = reply_status;
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid());

  ScopedWorker pump(timeout_ms);
  ScopedWorker client(timeout_ms);
  // Stop and release the session before ScopedWorker destructors join so an
  // early ASSERT return unblocks FSCTL_EVENT_PROCESS_N_PULL immediately.
  RawSessionStopGuard stop_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};

  ASSERT_TRUE(pump.Start([st] { RunMalformedReplyPump(st); }));
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(client.Start([st] { RunMalformedReplyClient(st); }));

  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!st->tested.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    WaitBoundedMs(10);
  }
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(client.Join(timeout_ms));
  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << label << ": target IRP never observed";
  EXPECT_FALSE(st->reply_timed_out.load(std::memory_order_acquire));
  const NTSTATUS got = st->reply_nt.load(std::memory_order_acquire);
  EXPECT_EQ(got, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(got);
  // DokanCompleteIrp may already have initiated unmount when badUsageByCaller
  // was flagged, so Release returning false only requires the slot to vanish.
  error.clear();
  if (stop_guard.released ||
      (!FindActiveMountPoint(slot.mount_point(), nullptr, &error) &&
       error.empty())) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed()) << error;
}

TEST(IoctlSecurityAndBoundsSuite, EventReleaseRejectsUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"AuthVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);

  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        RunHelperWithTokenExpectDenied(label, token, mount.mount_point(),
                                       disk_nt, timeout_ms);
      },
      [&](const char *label, HANDLE token, bool is_primary) {
        RunImpersonatedExpectDenied(label, token, is_primary,
                                    mount.mount_point(), disk_nt, timeout_ms);
      }));

  // Malformed MountPoint validation on \\.\Dokan_3 (odd byte length >= 8 and
  // declared Length exceeding the passed DOKAN_UNICODE_STRING_INTERMEDIATE).
  // Short odd lengths (< 8) currently bypass the alignment check in
  // DokanGlobalEventRelease; see
  // GlobalEventReleaseRejectsShortOddMountPointLength (GAP-05, #1401).
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const wchar_t long_mp[] = L"C:\\mnt\\dok";
  std::vector<uint8_t> odd_buf(
      FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) + sizeof(long_mp),
      0);
  auto *odd_str =
      reinterpret_cast<PDOKAN_UNICODE_STRING_INTERMEDIATE>(odd_buf.data());
  odd_str->Length = 9;
  odd_str->MaximumLength = static_cast<USHORT>(sizeof(long_mp));
  std::memcpy(odd_str->Buffer, long_mp, sizeof(long_mp));
  const FsctlOutcome odd_out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, odd_buf.data(),
      static_cast<ULONG>(odd_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(odd_out.timed_out);
  EXPECT_EQ(odd_out.status, STATUS_BUFFER_OVERFLOW);

  std::vector<uint8_t> overlong_buf(
      FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) + 8, 0);
  auto *overlong_str =
      reinterpret_cast<PDOKAN_UNICODE_STRING_INTERMEDIATE>(overlong_buf.data());
  overlong_str->Length = 1024;
  overlong_str->MaximumLength = 1024;
  const FsctlOutcome overlong_out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, overlong_buf.data(),
      static_cast<ULONG>(overlong_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(overlong_out.timed_out);
  EXPECT_FALSE(overlong_out.ok());

  // Mount must remain registered until authorized teardown runs.
  error.clear();
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, SetDebugModeRejectsUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [timeout_ms](const char *label, HANDLE token) {
        RunSetDebugModeHelperWithTokenExpectDenied(label, token, timeout_ms);
      },
      [timeout_ms](const char *label, HANDLE token, bool is_primary) {
        RunSetDebugModeImpersonatedExpectDenied(label, token, is_primary,
                                                timeout_ms);
      }));

  // Elevated administrator succeeds and restores DOKAN_DEBUG_DEFAULT (1).
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  ULONG debug_mode = 1;
  const FsctlOutcome admin_out =
      SendFsctlBounded(global.value->get(), FSCTL_SET_DEBUG_MODE, &debug_mode,
                       sizeof(debug_mode), nullptr, 0, timeout_ms);
  EXPECT_FALSE(admin_out.timed_out);
  EXPECT_EQ(admin_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(admin_out.status);
}

// Known dokan3.sys validation bug tracked as GAP-05 (#1401) in
// baselines/dokan_driver.json: DokanGlobalEventRelease's short drive branch
// checks (szMountPoint->Length / sizeof(WCHAR)) < 4 before checking
// (szMountPoint->Length % sizeof(WCHAR)) != 0, so odd byte lengths in
// {1, 3, 5, 7} bypass alignment validation and release the drive named by
// Buffer[0].
TEST(IoctlSecurityAndBoundsSuite,
     GlobalEventReleaseRejectsShortOddMountPointLength) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"OddLenVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  std::vector<uint8_t> odd_buf(
      FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) + 8, 0);
  auto *odd_str =
      reinterpret_cast<PDOKAN_UNICODE_STRING_INTERMEDIATE>(odd_buf.data());
  odd_str->Length = 3;
  odd_str->MaximumLength = 6;
  const wchar_t short_mp[] = {mount.mount_point()[0], L':'};
  std::memcpy(odd_str->Buffer, short_mp, sizeof(short_mp));
  const FsctlOutcome odd_out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, odd_buf.data(),
      static_cast<ULONG>(odd_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(odd_out.timed_out);
  EXPECT_FALSE(odd_out.ok());
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     EjectMediaCompletesWithoutRemoveLockDeadlock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  struct Case {
    const char *name;
    MountKind kind;
    ULONG extra_options;
  };
  const std::array<Case, 2> cases = {{
      {"fixed_drive", MountKind::kDriveLetter, 0u},
      {"removable_mount_manager", MountKind::kMountManagerDrive,
       DOKAN_OPTION_REMOVABLE},
  }};

  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    auto fs = ControllableFs::Create(L"EjectVol");
    ScopedMount mount;
    MountConfig cfg;
    cfg.kind = tc.kind;
    cfg.extra_options = tc.extra_options;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring vol_path = mount.VolumeDevicePath();
    fstest::core::UniqueHandle vol(
        ::CreateFileW(vol_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(vol.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const IoctlOutcome out =
        SendIoctlBounded(vol.get(), IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0,
                         nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_FALSE(out.succeeded);
    EXPECT_EQ(out.win32_error, static_cast<DWORD>(ERROR_INVALID_FUNCTION))
        << fstest::core::FormatWin32Error(out.win32_error);
    vol.reset();

    // Volume must remain healthy after eject rejection.
    const std::wstring probe = mount.Path(L"after_eject.txt");
    fstest::core::UniqueHandle f(
        ::CreateFileW(probe.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(f.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    DWORD written = 0;
    EXPECT_NE(::WriteFile(f.get(), "ok", 2, &written, nullptr), FALSE);
    f.reset();

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     MountDevIsVolumeOpenGuardPreservesStorageAndFsctlOnFiles) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"MntMgrVol");
  fs->SeedFile(L"\\regular.bin", {'r'});
  fs->SeedDirectory(L"\\subdir");

  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kMountManagerDrive;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_p = mount.Path(L"regular.bin");
  const std::wstring dir_p = mount.Path(L"subdir");
  fstest::core::UniqueHandle file_h(::CreateFileW(
      file_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  fstest::core::UniqueHandle dir_h(::CreateFileW(
      dir_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(file_h.valid() && dir_h.valid());

  struct Target {
    const char *name;
    HANDLE handle;
  };
  for (const Target &t :
       {Target{"file", file_h.get()}, Target{"subdir", dir_h.get()}}) {
    SCOPED_TRACE(t.name);
    STORAGE_DEVICE_NUMBER dev_num{};
    const IoctlOutcome sdn =
        SendIoctlBounded(t.handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                         &dev_num, sizeof(dev_num), timeout_ms);
    EXPECT_FALSE(sdn.timed_out);
    EXPECT_TRUE(sdn.succeeded)
        << fstest::core::FormatWin32Error(sdn.win32_error);

    const IoctlOutcome wr = SendIoctlBounded(
        t.handle, IOCTL_DISK_IS_WRITABLE, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(wr.timed_out);
    EXPECT_TRUE(wr.succeeded) << fstest::core::FormatWin32Error(wr.win32_error);

    const FsctlOutcome mounted = SendFsctlBounded(
        t.handle, FSCTL_IS_VOLUME_MOUNTED, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(mounted.timed_out);
    EXPECT_TRUE(mounted.ok()) << fstest::core::FormatNtStatus(mounted.status);

    std::vector<uint8_t> name_buf(512, 0);
    const IoctlOutcome md = SendIoctlBounded(
        t.handle, kIoctlMountDevQueryDeviceName, nullptr, 0, name_buf.data(),
        static_cast<DWORD>(name_buf.size()), timeout_ms);
    EXPECT_FALSE(md.timed_out);
    EXPECT_FALSE(md.succeeded);
    EXPECT_EQ(md.win32_error, static_cast<DWORD>(ERROR_INVALID_PARAMETER))
        << fstest::core::FormatWin32Error(md.win32_error);
  }
  file_h.reset();
  dir_h.reset();

  const std::wstring vol_p = mount.VolumeDevicePath();
  fstest::core::UniqueHandle vol_h(::CreateFileW(
      vol_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(vol_h.valid());
  std::vector<uint8_t> vol_name_buf(512, 0);
  const IoctlOutcome vol_md = SendIoctlBounded(
      vol_h.get(), kIoctlMountDevQueryDeviceName, nullptr, 0,
      vol_name_buf.data(), static_cast<DWORD>(vol_name_buf.size()), timeout_ms);
  EXPECT_FALSE(vol_md.timed_out);
  EXPECT_TRUE(vol_md.succeeded)
      << fstest::core::FormatWin32Error(vol_md.win32_error);
  vol_h.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, ConcurrentVolumeLabelSetAndQueryBounds) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtSetVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"LabelVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring vol_p = mount.VolumeDevicePath();
  auto vol_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      vol_p.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  const std::wstring root_p = mount.Path(L"");
  auto dir_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      root_p.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(vol_h->valid() && dir_h->valid());

  // Populate Dcb->VolumeLabel once so every concurrent query exercises the
  // kernel-side Dcb->Resource guarded truncation path (sys/volume.c).
  ASSERT_EQ(SetVolumeLabelString(vol_h->get(), L"INITIAL_LABEL"),
            STATUS_SUCCESS);

  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto writer_err = std::make_shared<std::string>();
  auto reader_err = std::make_shared<std::string>();
  auto reader_ok = std::make_shared<std::atomic<bool>>(true);
  auto writer_ok = std::make_shared<std::atomic<bool>>(true);

  ScopedWorker reader(timeout_ms * 2);
  ScopedWorker writer(timeout_ms * 2);
  struct StopGuard {
    std::shared_ptr<std::atomic<bool>> flag;
    ~StopGuard() {
      if (flag != nullptr) {
        flag->store(true, std::memory_order_release);
      }
    }
  } stop_guard{stop};

  auto reader_ready =
      std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
          nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(reader_ready->valid());
  auto reader_iters = std::make_shared<std::atomic<int>>(0);

  ASSERT_TRUE(reader.Start([dir_h, stop, reader_ok, reader_err, reader_ready,
                            reader_iters, &ntdll] {
    constexpr size_t kHeader =
        offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
    constexpr size_t kSizes[] = {24u, 25u, 30u, 31u, 256u};
    std::array<uint64_t, 32> words{};
    ::SetEvent(reader_ready->get());
    while (!stop->load(std::memory_order_acquire)) {
      for (const size_t sz : kSizes) {
        words.fill(0xCCCCCCCCCCCCCCCCULL);
        fstest::nt::IoStatusBlock iosb{};
        const NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
            dir_h->get(), &iosb, words.data(), static_cast<ULONG>(sz),
            fstest::nt::FsInfoClass::FileFsVolumeInformation);
        if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) {
          *reader_err =
              "unexpected query status: " + fstest::core::FormatNtStatus(st);
          reader_ok->store(false, std::memory_order_release);
          return;
        }
        if (iosb.information < kHeader || iosb.information > sz) {
          *reader_err = "iosb.information out of bounds";
          reader_ok->store(false, std::memory_order_release);
          return;
        }
        const size_t label_bytes = iosb.information - kHeader;
        const auto *info =
            reinterpret_cast<const fstest::nt::FileFsVolumeInfo *>(
                words.data());
        if ((label_bytes % sizeof(wchar_t)) != 0 ||
            info->volume_label_length != label_bytes) {
          *reader_err = "unaligned or inconsistent Dokan VolumeLabelLength";
          reader_ok->store(false, std::memory_order_release);
          return;
        }
      }
      reader_iters->fetch_add(1, std::memory_order_acq_rel);
    }
  }));
  ASSERT_EQ(::WaitForSingleObject(reader_ready->get(), timeout_ms),
            WAIT_OBJECT_0);

  ASSERT_TRUE(writer.Start([vol_h, stop, writer_ok, writer_err] {
    const std::wstring max_label(kMaxVolumeLabelBytes / sizeof(wchar_t), L'M');
    const std::wstring overlong(kMaxVolumeLabelBytes / sizeof(wchar_t) + 1,
                                L'X');
    const wchar_t sample[] = L"ABCD";
    const wchar_t embedded[] = {L'A', L'\0', L'B'};
    const std::wstring embedded_str(embedded, std::size(embedded));
    const std::array<std::wstring, 4> valid_labels = {
        L"",
        L"A",
        L"DOKAN_LABEL_TEST",
        max_label,
    };
    for (int i = 0; i < 200; ++i) {
      const NTSTATUS st_ok =
          SetVolumeLabelString(vol_h->get(), valid_labels[i % 4]);
      if (st_ok != STATUS_SUCCESS) {
        *writer_err =
            "valid label rejected: " + fstest::core::FormatNtStatus(st_ok);
        writer_ok->store(false, std::memory_order_release);
        break;
      }
      if (SetVolumeLabelRaw(vol_h->get(), 0, nullptr, 0, 2) !=
              STATUS_INFO_LENGTH_MISMATCH ||
          SetVolumeLabelRaw(vol_h->get(), 0, nullptr, 0, 6) !=
              STATUS_INFO_LENGTH_MISMATCH ||
          SetVolumeLabelRaw(vol_h->get(), 16, sample, 4, 8) !=
              STATUS_INVALID_PARAMETER ||
          SetVolumeLabelRaw(vol_h->get(), 3, sample, sizeof(sample), 16) !=
              STATUS_INVALID_PARAMETER ||
          SetVolumeLabelString(vol_h->get(), overlong) !=
              STATUS_INVALID_VOLUME_LABEL ||
          SetVolumeLabelString(vol_h->get(), embedded_str) !=
              STATUS_INVALID_VOLUME_LABEL) {
        *writer_err = "malformed label validation returned unexpected status";
        writer_ok->store(false, std::memory_order_release);
        break;
      }
    }
    stop->store(true, std::memory_order_release);
  }));

  ASSERT_TRUE(writer.Join(timeout_ms * 2));
  stop->store(true, std::memory_order_release);
  ASSERT_TRUE(reader.Join(timeout_ms * 2));
  EXPECT_TRUE(writer_ok->load(std::memory_order_acquire)) << *writer_err;
  EXPECT_TRUE(reader_ok->load(std::memory_order_acquire)) << *reader_err;
  EXPECT_GT(reader_iters->load(std::memory_order_acquire), 0);
  vol_h.reset();
  dir_h.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     MalformedRawDeviceControlBuffersRejectedWithoutBugcheck) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  // Part 1: Undersized inputs on the global control device (\\.\Dokan_3).
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const size_t max_in_bytes =
      (std::max)({size_t{4096}, sizeof(EVENT_START), sizeof(EVENT_DRIVER_INFO),
                  sizeof(EVENT_INFORMATION),
                  sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE)});
  const size_t max_out_bytes =
      (std::max)({size_t{4096}, sizeof(EVENT_DRIVER_INFO)});
  const std::vector<uint8_t> in_zeros(max_in_bytes, 0);
  std::vector<uint8_t> out_buf(max_out_bytes, 0);
  struct GlobalCase {
    const char *name;
    ULONG code;
    ULONG in_len;
    ULONG out_len;
  };
  const std::array<GlobalCase, 7> global_cases = {{
      {"EVENT_START_0", FSCTL_EVENT_START, 0, 0},
      {"EVENT_START_short", FSCTL_EVENT_START,
       static_cast<ULONG>(sizeof(EVENT_START) - 1),
       static_cast<ULONG>(sizeof(EVENT_DRIVER_INFO))},
      {"EVENT_RELEASE_0", FSCTL_EVENT_RELEASE, 0, 0},
      {"EVENT_RELEASE_short", FSCTL_EVENT_RELEASE,
       static_cast<ULONG>(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) - 1), 0},
      {"GET_VERSION_short_out", FSCTL_GET_VERSION, 0, 2},
      {"SET_DEBUG_MODE_0", FSCTL_SET_DEBUG_MODE, 0, 0},
      {"SET_DEBUG_MODE_2", FSCTL_SET_DEBUG_MODE, 2, 0},
  }};
  for (const auto &tc : global_cases) {
    SCOPED_TRACE(tc.name);
    const FsctlOutcome out = SendFsctlBounded(
        global.value->get(), tc.code, tc.in_len > 0 ? in_zeros.data() : nullptr,
        tc.in_len, tc.out_len > 0 ? out_buf.data() : nullptr, tc.out_len,
        timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_FALSE(out.ok());
  }

  // Part 2: Undersized disk-device FSCTLs (and short mount-point list query
  // while at least one mount is active so ExtendOutputBufferBySize runs).
  {
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    RawDriverSession session;
    ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                              /*gc_interval_ms=*/2000, timeout_ms, &error))
        << error;
    const FsctlOutcome mp_short =
        SendFsctlBounded(global.value->get(), FSCTL_EVENT_MOUNTPOINT_LIST,
                         nullptr, 0, out_buf.data(), 2, timeout_ms);
    EXPECT_FALSE(mp_short.timed_out);
    EXPECT_EQ(mp_short.status, STATUS_BUFFER_OVERFLOW)
        << fstest::core::FormatNtStatus(mp_short.status);

    auto opened_disk =
        OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                     FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
    ASSERT_TRUE(opened_disk.ok())
        << fstest::core::FormatNtStatus(opened_disk.status);
    const HANDLE disk = opened_disk.value->get();

    for (const ULONG len :
         {ULONG{1}, ULONG{8},
          static_cast<ULONG>(sizeof(EVENT_INFORMATION) - 1)}) {
      const FsctlOutcome out =
          SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, in_zeros.data(),
                           len, nullptr, 0, timeout_ms);
      EXPECT_FALSE(out.timed_out);
      EXPECT_EQ(out.status, STATUS_BUFFER_TOO_SMALL);
    }

    const std::array<ULONG, 3> short_in_codes = {
        FSCTL_EVENT_WRITE,
        FSCTL_RESET_TIMEOUT,
        FSCTL_GET_ACCESS_TOKEN,
    };
    for (const ULONG code : short_in_codes) {
      for (const ULONG len : {ULONG{0}, ULONG{1}, ULONG{4}}) {
        const FsctlOutcome out =
            SendFsctlBounded(disk, code, len > 0 ? in_zeros.data() : nullptr,
                             len, nullptr, 0, timeout_ms);
        EXPECT_FALSE(out.timed_out);
        EXPECT_FALSE(out.ok());
      }
    }

    const FsctlOutcome metrics_short =
        SendFsctlBounded(disk, FSCTL_GET_VOLUME_METRICS, nullptr, 0,
                         out_buf.data(), 4, timeout_ms);
    EXPECT_FALSE(metrics_short.timed_out);
    EXPECT_FALSE(metrics_short.ok());

    ASSERT_TRUE(session.Release(timeout_ms));
    slot_guard.Disarm();
  }
  global.value->reset();

  // Part 3: Out-of-bounds and overflow BufferLength values inside matching
  // EVENT_INFORMATION completion replies (TryGetEventInfoSize in sys/event.c).
  constexpr ULONG kHeader =
      static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer));
  constexpr ULONG kTail =
      static_cast<ULONG>(sizeof(EVENT_INFORMATION)) - kHeader;
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "create_buffer_length_max", /*trigger_read=*/false,
      (std::numeric_limits<ULONG>::max)(), STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunMalformedReplyCase("create_buffer_length_wrap", /*trigger_read=*/false,
                            (std::numeric_limits<ULONG>::max)() - kHeader + 1u,
                            STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "create_buffer_length_past_input", /*trigger_read=*/false, kTail + 4u,
      STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "read_buffer_overflow_fixed_reply", /*trigger_read=*/true, kBlockSize,
      STATUS_BUFFER_OVERFLOW, timeout_ms));
}

// Known dokan3.sys authorization gap tracked as GAP-07 (#1401) in
// baselines/dokan_driver.json: DokanDiskUserFsRequest (process-and-pull,
// event-write, reset-timeout, get-access-token) and FSCTL_NOTIFY_PATH do not
// validate caller authorization.
TEST(IoctlSecurityAndBoundsSuite,
     VolumeControlFsctlsRejectUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"FsctlAuthVol");
  fs->SeedFile(L"\\notify_probe.txt", {'n'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);
  const std::wstring file_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"notify_probe.txt"));

  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        RunVolumeFsctlsHelperWithTokenExpectDenied(label, token, disk_nt,
                                                   file_nt, timeout_ms);
      },
      [&](const char *label, HANDLE token, bool is_primary) {
        RunVolumeFsctlsImpersonatedExpectDenied(label, token, is_primary,
                                                disk_nt, file_nt, timeout_ms);
      }));

  error.clear();
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Known dokan3.sys privilege-escalation gap tracked as GAP-08 (#1350) in
// baselines/dokan_driver.json: DokanGetAccessToken calls ObOpenObjectByPointer
// with GENERIC_ALL from KernelMode, granting mutation rights on the requestor's
// token handle.
TEST(IoctlSecurityAndBoundsSuite, RequestorTokenDoesNotGrantMutationRights) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"TokenRightsVol");
  fs->SeedFile(L"\\token_probe.bin", {'t'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct TokenProbeResult {
    std::atomic<bool> invoked{false};
    std::atomic<bool> token_valid{false};
    std::atomic<DWORD> open_err{ERROR_SUCCESS};
    std::atomic<NTSTATUS> query_status{STATUS_UNSUCCESSFUL};
    std::atomic<ACCESS_MASK> granted_access{0};
    std::atomic<bool> impersonate_ok{false};
    std::atomic<DWORD> impersonate_err{ERROR_SUCCESS};
    std::atomic<bool> revert_ok{false};
  };
  auto probe = std::make_shared<TokenProbeResult>();
  const DWORD self_pid = ::GetCurrentProcessId();
  {
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kCreate, [probe, self_pid](const OpContext &ctx,
                                                 NTSTATUS *) {
      if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
          ctx.normalized_path != L"\\TOKEN_PROBE.BIN" ||
          probe->invoked.exchange(true, std::memory_order_acq_rel)) {
        return false;
      }
      ::SetLastError(ERROR_SUCCESS);
      HANDLE raw_tok = GetDokanApi().OpenRequestorToken(ctx.file_info);
      if (raw_tok == nullptr || raw_tok == INVALID_HANDLE_VALUE) {
        probe->open_err.store(::GetLastError(), std::memory_order_release);
        return false;
      }
      fstest::core::UniqueHandle token(raw_tok);
      probe->token_valid.store(true, std::memory_order_release);

      const auto access_res = QueryObjectGrantedAccess(token.get());
      probe->query_status.store(access_res.status, std::memory_order_release);
      if (access_res.ok()) {
        probe->granted_access.store(*access_res.value,
                                    std::memory_order_release);
      }

      ::SetLastError(ERROR_SUCCESS);
      if (::ImpersonateLoggedOnUser(token.get()) != FALSE) {
        probe->impersonate_ok.store(true, std::memory_order_release);
        probe->revert_ok.store(::RevertToSelf() != FALSE,
                               std::memory_order_release);
      } else {
        probe->impersonate_err.store(::GetLastError(),
                                     std::memory_order_release);
      }
      return false;
    });

    const std::wstring target = mount.Path(L"token_probe.bin");
    fstest::core::UniqueHandle h(
        ::CreateFileW(target.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  }

  ASSERT_TRUE(probe->invoked.load(std::memory_order_acquire))
      << "kCreate hook never observed \\token_probe.bin";
  ASSERT_TRUE(probe->token_valid.load(std::memory_order_acquire))
      << "DokanOpenRequestorToken failed: "
      << fstest::core::FormatWin32Error(
             probe->open_err.load(std::memory_order_acquire));
  const NTSTATUS q_st = probe->query_status.load(std::memory_order_acquire);
  ASSERT_EQ(q_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(q_st);
  EXPECT_TRUE(probe->impersonate_ok.load(std::memory_order_acquire))
      << "ImpersonateLoggedOnUser failed: "
      << fstest::core::FormatWin32Error(
             probe->impersonate_err.load(std::memory_order_acquire));
  EXPECT_TRUE(probe->revert_ok.load(std::memory_order_acquire));

  constexpr ACCESS_MASK kForbiddenMutationRights =
      WRITE_DAC | WRITE_OWNER | DELETE | TOKEN_ADJUST_PRIVILEGES |
      TOKEN_ADJUST_GROUPS | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID |
      TOKEN_ASSIGN_PRIMARY;
  const ACCESS_MASK granted =
      probe->granted_access.load(std::memory_order_acquire);
  const ACCESS_MASK leaked = granted & kForbiddenMutationRights;
  EXPECT_EQ(leaked, 0u) << "Requestor token granted excessive rights "
                        << "(granted=0x" << std::hex << granted
                        << ", forbidden_overlap=0x" << leaked << std::dec
                        << ")";

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

enum class EventWriteProbeMode {
  kDuplicateWrite,
  kNonWriteCreate,
};

struct DuplicateEventWriteState {
  EventWriteProbeMode mode = EventWriteProbeMode::kDuplicateWrite;
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  std::wstring target;
  std::wstring target_suffix;
  DWORD timeout_ms = 0;
  std::atomic<bool> tested{false};
  std::atomic<bool> client_done{false};
  std::atomic<bool> stop{false};
  std::atomic<ULONG> request_length{0};
  std::atomic<bool> first_timed_out{false};
  std::atomic<NTSTATUS> first_nt{STATUS_UNSUCCESSFUL};
  std::atomic<ULONG_PTR> first_info{0};
  std::atomic<bool> payload_valid{false};
  std::atomic<bool> dup_timed_out{false};
  std::atomic<NTSTATUS> dup_nt{STATUS_UNSUCCESSFUL};
  std::atomic<ULONG_PTR> dup_info{0};
  std::atomic<bool> write_ok{false};
  std::atomic<DWORD> write_err{ERROR_SUCCESS};
  std::atomic<DWORD> write_bytes{0};
};

bool ValidateLargeWritePayload(const std::vector<uint8_t> &buf,
                               ULONG expected_serial,
                               ULONG expected_length) noexcept {
  if (buf.size() < expected_length || expected_length < sizeof(EVENT_CONTEXT)) {
    return false;
  }
  const auto *full_ev = reinterpret_cast<const EVENT_CONTEXT *>(buf.data());
  const ULONG offset = full_ev->Operation.Write.BufferOffset;
  if (full_ev->SerialNumber != expected_serial ||
      full_ev->Length != expected_length ||
      full_ev->Operation.Write.BufferLength != kLargeWriteSize ||
      offset > full_ev->Length || full_ev->Length - offset < kLargeWriteSize) {
    return false;
  }
  const auto *begin = buf.data() + offset;
  return std::all_of(begin, begin + kLargeWriteSize,
                     [](uint8_t b) { return b == kLargeWriteFill; });
}

void HandleLargeWriteEvent(const std::shared_ptr<DuplicateEventWriteState> &st,
                           const EVENT_CONTEXT *ev) {
  constexpr ULONG kMaxExpectedRequestLength = 1024u * 1024u;
  const ULONG req_len = ev->Operation.Write.RequestLength;
  st->request_length.store(req_len, std::memory_order_release);
  if (req_len >= sizeof(EVENT_CONTEXT) &&
      req_len <= kMaxExpectedRequestLength) {
    EVENT_INFORMATION req{};
    req.SerialNumber = ev->SerialNumber;
    std::vector<uint8_t> first_buf(req_len, 0);
    const FsctlOutcome first =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_WRITE, &req,
                         static_cast<ULONG>(sizeof(req)), first_buf.data(),
                         req_len, st->timeout_ms);
    st->first_timed_out.store(first.timed_out, std::memory_order_release);
    st->first_nt.store(first.status, std::memory_order_release);
    st->first_info.store(first.information, std::memory_order_release);
    if (first.ok() && first.information == req_len) {
      st->payload_valid.store(
          ValidateLargeWritePayload(first_buf, ev->SerialNumber, req_len),
          std::memory_order_release);
    }

    std::vector<uint8_t> dup_buf(req_len, 0);
    const FsctlOutcome dup =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_WRITE, &req,
                         static_cast<ULONG>(sizeof(req)), dup_buf.data(),
                         req_len, st->timeout_ms);
    st->dup_timed_out.store(dup.timed_out, std::memory_order_release);
    st->dup_nt.store(dup.status, std::memory_order_release);
    st->dup_info.store(dup.information, std::memory_order_release);
  }
  st->tested.store(true, std::memory_order_release);
}

bool CreateEventMatchesSuffix(const EVENT_CONTEXT *ev, ULONG_PTR info_bytes,
                              std::wstring_view suffix) {
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG rel_offset = ev->Operation.Create.FileNameOffset;
  const size_t create_offset = offsetof(EVENT_CONTEXT, Operation.Create);
  if ((name_len % sizeof(WCHAR)) != 0 || info_bytes < create_offset ||
      rel_offset > info_bytes - create_offset ||
      name_len > info_bytes - create_offset - rel_offset) {
    return false;
  }
  const size_t wchar_count = name_len / sizeof(WCHAR);
  if (wchar_count < suffix.size()) {
    return false;
  }
  std::wstring name(wchar_count, L'\0');
  const auto *src =
      reinterpret_cast<const uint8_t *>(&ev->Operation.Create) + rel_offset;
  std::memcpy(name.data(), src, name_len);
  return std::wstring_view(name).substr(wchar_count - suffix.size()) == suffix;
}

void HandleNonWriteEventWriteProbe(
    const std::shared_ptr<DuplicateEventWriteState> &st, ULONG serial_number) {
  EVENT_INFORMATION req{};
  req.SerialNumber = serial_number;
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  const FsctlOutcome res = SendFsctlBounded(
      st->disk.get(), FSCTL_EVENT_WRITE, &req, static_cast<ULONG>(sizeof(req)),
      out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
  st->dup_timed_out.store(res.timed_out, std::memory_order_release);
  st->dup_nt.store(res.status, std::memory_order_release);
  st->dup_info.store(res.information, std::memory_order_release);
  st->tested.store(true, std::memory_order_release);
}

void RunDuplicateEventWritePump(
    const std::shared_ptr<DuplicateEventWriteState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION reply{};
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data());
    if (ev->MajorFunction == kIrpMjClose) {
      continue;
    }
    reply = EVENT_INFORMATION{};
    reply.SerialNumber = ev->SerialNumber;
    reply.Context = 1;
    reply.Status = STATUS_SUCCESS;
    if (ev->MajorFunction == kIrpMjCreate) {
      if (st->mode == EventWriteProbeMode::kNonWriteCreate &&
          !st->tested.load(std::memory_order_relaxed) &&
          CreateEventMatchesSuffix(ev, res.information, st->target_suffix)) {
        HandleNonWriteEventWriteProbe(st, ev->SerialNumber);
      }
      reply.Operation.Create.Information = kFileOpened;
    } else if (st->mode == EventWriteProbeMode::kDuplicateWrite &&
               ev->MajorFunction == kIrpMjWrite &&
               ev->Operation.Write.RequestLength > 0 &&
               !st->tested.load(std::memory_order_relaxed)) {
      HandleLargeWriteEvent(st, ev);
      reply.BufferLength = kLargeWriteSize;
      reply.Operation.Write.CurrentByteOffset.QuadPart = kLargeWriteSize;
    }
    in_ptr = &reply;
    in_size = sizeof(reply);
  }
}

void RunDuplicateEventWriteClient(
    const std::shared_ptr<DuplicateEventWriteState> &st) {
  VirtualBuffer buf(kLargeWriteSize);
  if (buf.ptr == nullptr) {
    st->client_done.store(true, std::memory_order_release);
    return;
  }
  std::memset(buf.ptr, kLargeWriteFill, kLargeWriteSize);
  const ULONGLONG deadline = ::GetTickCount64() + st->timeout_ms;
  while (!st->tested.load(std::memory_order_acquire) &&
         !st->stop.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    auto h = OpenNtObject(
        st->target, FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NO_INTERMEDIATE_BUFFERING);
    if (h.ok()) {
      if (st->mode == EventWriteProbeMode::kNonWriteCreate) {
        if (st->tested.load(std::memory_order_acquire)) {
          st->write_ok.store(true, std::memory_order_release);
          st->write_err.store(ERROR_SUCCESS, std::memory_order_release);
          h.value->reset();
          st->client_done.store(true, std::memory_order_release);
          return;
        }
      } else {
        DWORD written = 0;
        const BOOL ok = ::WriteFile(h.value->get(), buf.ptr, kLargeWriteSize,
                                    &written, nullptr);
        const DWORD err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
        if (st->tested.load(std::memory_order_acquire)) {
          st->write_ok.store(ok != FALSE, std::memory_order_release);
          st->write_err.store(err, std::memory_order_release);
          st->write_bytes.store(written, std::memory_order_release);
          h.value->reset();
          st->client_done.store(true, std::memory_order_release);
          return;
        }
      }
    }
    WaitBoundedMs(10);
  }
  st->client_done.store(true, std::memory_order_release);
}

// Verifies a second FSCTL_EVENT_WRITE for the same pending large write serial
// number is rejected with STATUS_INVALID_PARAMETER without crashing, leaking,
// or aborting the pending write IRP.
TEST(IoctlSecurityAndBoundsSuite,
     DuplicateEventWriteRejectedAndWriteCompletes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;
  auto opened_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<DuplicateEventWriteState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->target = L"\\??\\" + std::wstring(1, slot.drive_letter()) +
               L":\\dup_event_write.bin";
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid());

  ScopedWorker pump(timeout_ms);
  ScopedWorker client(timeout_ms);
  RawSessionStopGuard stop_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};

  ASSERT_TRUE(pump.Start([st] { RunDuplicateEventWritePump(st); }));
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(client.Start([st] { RunDuplicateEventWriteClient(st); }));

  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!st->client_done.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    WaitBoundedMs(10);
  }
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(client.Join(timeout_ms));

  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << "large IRP_MJ_WRITE never observed";
  ASSERT_TRUE(st->client_done.load(std::memory_order_acquire))
      << "client WriteFile thread did not finish";
  const ULONG req_len = st->request_length.load(std::memory_order_acquire);
  EXPECT_GT(req_len, static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE));
  EXPECT_FALSE(st->first_timed_out.load(std::memory_order_acquire));
  const NTSTATUS first_nt = st->first_nt.load(std::memory_order_acquire);
  EXPECT_EQ(first_nt, STATUS_SUCCESS) << fstest::core::FormatNtStatus(first_nt);
  EXPECT_EQ(st->first_info.load(std::memory_order_acquire), req_len);
  EXPECT_TRUE(st->payload_valid.load(std::memory_order_acquire));

  EXPECT_FALSE(st->dup_timed_out.load(std::memory_order_acquire));
  const NTSTATUS dup_nt = st->dup_nt.load(std::memory_order_acquire);
  EXPECT_EQ(dup_nt, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(dup_nt);
  EXPECT_EQ(st->dup_info.load(std::memory_order_acquire), 0u);

  EXPECT_TRUE(st->write_ok.load(std::memory_order_acquire))
      << fstest::core::FormatWin32Error(
             st->write_err.load(std::memory_order_acquire));
  EXPECT_EQ(st->write_bytes.load(std::memory_order_acquire), kLargeWriteSize);

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

// Verifies FSCTL_EVENT_WRITE targeting a pending non-write (IRP_MJ_CREATE)
// serial number returns STATUS_INVALID_PARAMETER without disturbing the
// pending create IRP or its cancel routine.
TEST(IoctlSecurityAndBoundsSuite,
     NonWriteSerialEventWriteRejectedAndCreateCompletes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;
  auto opened_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<DuplicateEventWriteState>();
  st->mode = EventWriteProbeMode::kNonWriteCreate;
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->target_suffix = L"\\nonwrite_event_write.bin";
  st->target = L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":" +
               st->target_suffix;
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid());

  ScopedWorker pump(timeout_ms);
  ScopedWorker client(timeout_ms);
  RawSessionStopGuard stop_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};

  ASSERT_TRUE(pump.Start([st] { RunDuplicateEventWritePump(st); }));
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(client.Start([st] { RunDuplicateEventWriteClient(st); }));

  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!st->client_done.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    WaitBoundedMs(10);
  }
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(client.Join(timeout_ms));

  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << "target IRP_MJ_CREATE never observed";
  ASSERT_TRUE(st->client_done.load(std::memory_order_acquire))
      << "client open thread did not finish";
  EXPECT_FALSE(st->dup_timed_out.load(std::memory_order_acquire));
  const NTSTATUS probe_nt = st->dup_nt.load(std::memory_order_acquire);
  EXPECT_EQ(probe_nt, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(probe_nt);
  EXPECT_EQ(st->dup_info.load(std::memory_order_acquire), 0u);
  EXPECT_TRUE(st->write_ok.load(std::memory_order_acquire))
      << "probed IRP_MJ_CREATE did not complete cleanly";

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

}  // namespace
}  // namespace dokan_driver_test
