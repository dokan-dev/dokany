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
#include "harness/nt_object_directory.h"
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
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <functional>
#include <ios>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;
constexpr DWORD kBlockSize = 4096u;
constexpr DWORD kMountDevControlType = 0x0000004Du;
constexpr DWORD kIoctlMountDevQueryUniqueId =
    CTL_CODE(kMountDevControlType, 0, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlMountDevQueryDeviceName =
    CTL_CODE(kMountDevControlType, 2, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlMountDevQuerySuggestedLinkName =
    CTL_CODE(kMountDevControlType, 3, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlMountDevLinkCreated =
    CTL_CODE(kMountDevControlType, 4, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kIoctlMountDevLinkDeleted =
    CTL_CODE(kMountDevControlType, 5, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kMountMgrControlType = 0x0000006Du;
constexpr DWORD kIoctlMountMgrCreatePoint =
    CTL_CODE(kMountMgrControlType, 0, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kIoctlMountMgrDeletePoints =
    CTL_CODE(kMountMgrControlType, 1, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kIoctlMountMgrDeletePointsDbOnly =
    CTL_CODE(kMountMgrControlType, 3, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kIoctlRedirQueryPath = CTL_CODE(
    FILE_DEVICE_NETWORK_FILE_SYSTEM, 99, METHOD_NEITHER, FILE_ANY_ACCESS);
constexpr DWORD kIoctlRedirQueryPathEx = CTL_CODE(
    FILE_DEVICE_NETWORK_FILE_SYSTEM, 100, METHOD_NEITHER, FILE_ANY_ACCESS);

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjRead = 0x03;
constexpr UCHAR kIrpMjWrite = 0x04;
constexpr UCHAR kIrpMjQueryInformation = 0x05;
constexpr UCHAR kIrpMjFlushBuffers = 0x09;
constexpr UCHAR kIrpMjQueryVolumeInformation = 0x0A;
constexpr UCHAR kIrpMjDirectoryControl = 0x0C;
constexpr UCHAR kIrpMjLockControl = 0x11;
constexpr UCHAR kIrpMnLock = 0x01;
constexpr UCHAR kIrpMnUnlockSingle = 0x02;
constexpr UCHAR kIrpMjCleanup = 0x12;
constexpr UCHAR kIrpMjQuerySecurity = 0x14;
constexpr ULONG kFileOpened = 1;
constexpr DWORD kLargeWriteSize = 64u * 1024u;
static_assert(kLargeWriteSize > EVENT_CONTEXT_MAX_SIZE);
constexpr uint8_t kLargeWriteFill = 0x5Au;
constexpr size_t kMaxVolumeLabelBytes = 64;
constexpr uint8_t kPoisonByte = 0xCCu;
constexpr uint8_t kRejectPoisonByte = 0xA5u;
constexpr uint64_t kPoisonWord = 0xCCCCCCCCCCCCCCCCULL;

struct MountDevUniqueId {
  USHORT unique_id_length;
  UCHAR unique_id[1];
};
static_assert(offsetof(MountDevUniqueId, unique_id) == 2);

struct MountDevName {
  USHORT name_length;
  WCHAR name[1];
};
static_assert(offsetof(MountDevName, name) == 2);

struct MountDevSuggestedLinkName {
  BOOLEAN use_only_if_no_other_links;
  USHORT name_length;
  WCHAR name[1];
};
static_assert(offsetof(MountDevSuggestedLinkName, name_length) == 2);
static_assert(offsetof(MountDevSuggestedLinkName, name) == 4);

struct MountMgrCreatePointInput {
  USHORT symbolic_link_name_offset;
  USHORT symbolic_link_name_length;
  USHORT device_name_offset;
  USHORT device_name_length;
};
static_assert(sizeof(MountMgrCreatePointInput) == 8u);

struct MountMgrMountPoint {
  ULONG symbolic_link_name_offset;
  USHORT symbolic_link_name_length;
  USHORT reserved1;
  ULONG unique_id_offset;
  USHORT unique_id_length;
  USHORT reserved2;
  ULONG device_name_offset;
  USHORT device_name_length;
  USHORT reserved3;
};
static_assert(sizeof(MountMgrMountPoint) == 24u);

std::vector<uint8_t> BuildMountDevNamePayload(std::wstring_view name) {
  const size_t byte_len = name.size() * sizeof(wchar_t);
  const size_t total =
      (std::max)(sizeof(MountDevName), offsetof(MountDevName, name) + byte_len);
  std::vector<uint8_t> buf(total, 0u);
  auto *hdr = reinterpret_cast<MountDevName *>(buf.data());
  hdr->name_length = static_cast<USHORT>(byte_len);
  if (byte_len > 0) {
    std::memcpy(hdr->name, name.data(), byte_len);
  }
  return buf;
}

std::wstring DriveVolumeNtPath(const ScopedMount &mount) {
  return L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":";
}

std::wstring MakeUniqueUncName(const wchar_t *tag) {
  static std::atomic<uint64_t> counter{0};
  const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return std::wstring(L"\\dokan_dt_") + tag + L"_" +
         std::to_wstring(::GetCurrentProcessId()) + L"_" +
         std::to_wstring(seq) + L"\\share";
}

bool AllBytesEqual(const uint8_t *buf, size_t start, size_t end,
                   uint8_t expected) noexcept {
  for (size_t i = start; i < end; ++i) {
    if (buf[i] != expected) {
      return false;
    }
  }
  return true;
}

std::wstring ExtractFixedWideStr(const wchar_t *buf, size_t max_chars) {
  size_t len = 0;
  while (len < max_chars && buf[len] != L'\0') {
    ++len;
  }
  return std::wstring(buf, len);
}

void CleanupUnexpectedStartMount(const std::wstring &mount_point,
                                 const EVENT_DRIVER_INFO &driver_info,
                                 DWORD timeout_ms) {
  const std::wstring dev_name = ExtractFixedWideStr(
      driver_info.DeviceName, std::size(driver_info.DeviceName));
  if (!dev_name.empty()) {
    auto disk = OpenNtObject(KernelDeviceToNtPath(dev_name),
                             FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (disk.ok()) {
      static_cast<void>(SendFsctlBounded(disk.value->get(), FSCTL_EVENT_RELEASE,
                                         nullptr, 0, nullptr, 0, timeout_ms));
    }
  }
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  if (global.ok() && !mount_point.empty()) {
    static_cast<void>(
        ReleaseMountByNameRaw(global.value->get(), mount_point, timeout_ms));
  }
}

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
                         NTSTATUS expected_status = STATUS_ACCESS_DENIED) {
  if (!out.timed_out && out.status == expected_status) {
    return;
  }
  if (!failures->empty()) {
    *failures += "; ";
  }
  *failures += std::string(name) +
               " returned timed_out=" + std::to_string(out.timed_out ? 1 : 0) +
               " status=" + fstest::core::FormatNtStatus(out.status) +
               " (expected " + fstest::core::FormatNtStatus(expected_status) +
               ")";
}

bool VerifyVolumeControlFsctlsDeniedOnHandles(HANDLE disk, HANDLE volume_file,
                                              DWORD timeout_ms,
                                              std::string *detail_out) {
  std::string failures;
  const std::vector<uint8_t> notify_buf =
      BuildNotifyPathPayload(L"\\notify_probe.txt");

  if (disk != nullptr && disk != INVALID_HANDLE_VALUE) {
    const FsctlOutcome release_out = SendFsctlBounded(
        disk, FSCTL_EVENT_RELEASE, nullptr, 0, nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_EVENT_RELEASE", release_out);

    // FSCTL_EVENT_PROCESS_N_PULL with 0-byte in/out exits before PullIrpCsq
    // wait.
    const FsctlOutcome pull_out = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_EVENT_PROCESS_N_PULL", pull_out);

    // Use SerialNumber = 0xFFFFFFFF so none of these touch a live pending IRP.
    EVENT_INFORMATION probe_in{};
    probe_in.Length = sizeof(probe_in);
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
    const ULONG64 raw_token = token_out.Operation.AccessToken.Handle;
    if (tok_res.ok() && raw_token != 0 && raw_token != ~ULONG64{0}) {
      const HANDLE token_handle =
          reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(raw_token));
      if (token_handle != nullptr && token_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(token_handle);
      }
    }
    AppendFsctlMismatch(&failures, "FSCTL_GET_ACCESS_TOKEN", tok_res);

    const FsctlOutcome keepalive_out = SendFsctlBounded(
        disk, FSCTL_ACTIVATE_KEEPALIVE, nullptr, 0, nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_ACTIVATE_KEEPALIVE", keepalive_out);

    VOLUME_METRICS metrics_out{};
    const FsctlOutcome metrics_res = SendFsctlBounded(
        disk, FSCTL_GET_VOLUME_METRICS, nullptr, 0, &metrics_out,
        static_cast<ULONG>(sizeof(metrics_out)), timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_GET_VOLUME_METRICS", metrics_res);

    const FsctlOutcome disk_notify_out = SendFsctlBounded(
        disk, FSCTL_NOTIFY_PATH, notify_buf.data(),
        static_cast<ULONG>(notify_buf.size()), nullptr, 0, timeout_ms);
    AppendFsctlMismatch(&failures, "FSCTL_NOTIFY_PATH", disk_notify_out);
  }

  // Keepalive and path notification are disk-control FSCTLs only and must not
  // route through volume file handles.
  const FsctlOutcome file_keepalive_out =
      SendFsctlBounded(volume_file, FSCTL_ACTIVATE_KEEPALIVE, nullptr, 0,
                       nullptr, 0, timeout_ms);
  AppendFsctlMismatch(&failures, "FSCTL_ACTIVATE_KEEPALIVE(file)",
                      file_keepalive_out, STATUS_INVALID_DEVICE_REQUEST);

  const FsctlOutcome notify_out = SendFsctlBounded(
      volume_file, FSCTL_NOTIFY_PATH, notify_buf.data(),
      static_cast<ULONG>(notify_buf.size()), nullptr, 0, timeout_ms);
  AppendFsctlMismatch(&failures, "FSCTL_NOTIFY_PATH(file)", notify_out,
                      STATUS_INVALID_DEVICE_REQUEST);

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
  return VerifyVolumeControlFsctlsDeniedOnHandles(
      disk_handle, file.value->get(), timeout_ms, detail_out);
}

void AttemptDiskOwnerTakeover(std::wstring_view disk_nt_path) {
  auto owner_disk =
      OpenNtObject(disk_nt_path, WRITE_OWNER | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  if (!owner_disk.ok()) {
    std::fprintf(stderr,
                 "[restricted-volume-fsctls] WRITE_OWNER open status=%s\n",
                 fstest::core::FormatNtStatus(owner_disk.status).c_str());
    return;
  }
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtSetSecurityObject == nullptr) {
    return;
  }
  DWORD needed = 0;
  ::GetTokenInformation(::GetCurrentProcessToken(), TokenUser, nullptr, 0,
                        &needed);
  if (needed == 0) {
    return;
  }
  std::vector<BYTE> user_buf(needed, 0);
  if (::GetTokenInformation(::GetCurrentProcessToken(), TokenUser,
                            user_buf.data(), needed, &needed) == FALSE) {
    return;
  }
  const auto *token_user =
      reinterpret_cast<const TOKEN_USER *>(user_buf.data());
  SECURITY_DESCRIPTOR sd{};
  if (::InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ==
          FALSE ||
      ::SetSecurityDescriptorOwner(&sd, token_user->User.Sid, FALSE) == FALSE) {
    return;
  }
  const NTSTATUS set_status = ntdll.NtSetSecurityObject(
      owner_disk.value->get(), OWNER_SECURITY_INFORMATION, &sd);
  std::fprintf(
      stderr,
      "[restricted-volume-fsctls] OWNER_SECURITY_INFORMATION set status=%s\n",
      fstest::core::FormatNtStatus(set_status).c_str());
}

int RunRestrictedVolumeFsctlsHelper(const std::vector<std::wstring> &args) {
  std::wstring disk_nt_path;
  std::wstring file_nt_path;
  if (!GetHelperArgValue(args, L"disk-device", &disk_nt_path) ||
      !GetHelperArgValue(args, L"file-path", &file_nt_path)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  const bool attempt_owner_takeover =
      std::find(args.begin(), args.end(), L"--attempt-owner-takeover") !=
      args.end();
  if (attempt_owner_takeover) {
    AttemptDiskOwnerTakeover(disk_nt_path);
    std::wstring mount_point;
    if (GetHelperArgValue(args, L"mount-point", &mount_point) &&
        !mount_point.empty()) {
      // DokanCreateDiskDevice stores drive mounts as "\DosDevices\<X>:", while
      // DokanEventStart normalizes only single-character MountPoint inputs
      // before FindMountEntry.
      if (mount_point.size() >= 2 && mount_point.size() < 4 &&
          mount_point[1] == L':') {
        mount_point.resize(1);
      }
      auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
      if (!global.ok()) {
        std::fprintf(stderr,
                     "[restricted-volume-fsctls] OpenGlobalControlDevice "
                     "failed: %s\n",
                     fstest::core::FormatWin32Error(global.error).c_str());
        return 21;
      }
      RawEventStartParams start_params;
      start_params.flags = DOKAN_EVENT_MOUNT_MANAGER;
      start_params.mount_point = mount_point;
      const std::vector<uint8_t> start_buf = PackEventStart(start_params);
      EVENT_DRIVER_INFO info{};
      const FsctlOutcome start_out = SendFsctlBounded(
          global.value->get(), FSCTL_EVENT_START, start_buf.data(),
          static_cast<ULONG>(start_buf.size()), &info, sizeof(info),
          timeout_ms);
      bool release_ok = true;
      info.DeviceName[(sizeof(info.DeviceName) / sizeof(WCHAR)) - 1] = L'\0';
      if (info.DeviceName[0] != L'\0') {
        auto new_disk = OpenNtObject(KernelDeviceToNtPath(info.DeviceName),
                                     FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
        if (new_disk.ok()) {
          const FsctlOutcome rel_out =
              SendFsctlBounded(new_disk.value->get(), FSCTL_EVENT_RELEASE,
                               nullptr, 0, nullptr, 0, timeout_ms);
          std::fprintf(stderr,
                       "[restricted-volume-fsctls] replace-mount cleanup "
                       "release timed_out=%d status=%s\n",
                       rel_out.timed_out ? 1 : 0,
                       fstest::core::FormatNtStatus(rel_out.status).c_str());
          if (rel_out.timed_out ||
              (!rel_out.ok() && info.Status == DOKAN_MOUNTED)) {
            release_ok = false;
          }
        } else if (info.Status == DOKAN_MOUNTED ||
                   (new_disk.status != STATUS_OBJECT_NAME_NOT_FOUND &&
                    new_disk.status != STATUS_NO_SUCH_DEVICE &&
                    new_disk.status != STATUS_DEVICE_REMOVED)) {
          std::fprintf(stderr,
                       "[restricted-volume-fsctls] replace-mount cleanup open "
                       "failed: %s\n",
                       fstest::core::FormatNtStatus(new_disk.status).c_str());
          release_ok = false;
        }
      }
      std::fprintf(stderr,
                   "[restricted-volume-fsctls] replace-mount timed_out=%d "
                   "status=%s driver_status=%lu flags=0x%lx\n",
                   start_out.timed_out ? 1 : 0,
                   fstest::core::FormatNtStatus(start_out.status).c_str(),
                   info.Status, info.Flags);
      if (!release_ok) {
        return 22;
      }
      if (start_out.timed_out || start_out.status != STATUS_SUCCESS) {
        return 23;
      }
      if ((info.Flags & DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED) != 0) {
        std::fprintf(stderr,
                     "[restricted-volume-fsctls] replace-mount unexpectedly "
                     "unmounted victim volume\n");
        return 24;
      }
      if ((info.Flags & DOKAN_DRIVER_INFO_OLD_DRIVE_LEFT_MOUNTED) == 0) {
        std::fprintf(stderr,
                     "[restricted-volume-fsctls] replace-mount did not hit "
                     "existing mount entry (OLD_DRIVE_LEFT_MOUNTED unset)\n");
        return 25;
      }
    }
  }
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
  // Pad parent wait past the child's --timeout-ms so a timed-out helper can
  // flush diagnostics to stderr before exit.
  ASSERT_TRUE(child.Wait(timeout_ms + 5000u, &exit_code))
      << label << " helper timed out";
  EXPECT_EQ(exit_code, 0u) << label << " " << failure_detail;
}

void RunVolumeFsctlsHelperWithTokenExpectDenied(
    const char *label, HANDLE token, const std::wstring &disk_nt_path,
    const std::wstring &file_nt_path, DWORD timeout_ms,
    bool attempt_owner_takeover = false,
    const std::wstring &mount_point = L"") {
  std::vector<std::wstring> args = {
      L"--disk-device=" + disk_nt_path,
      L"--file-path=" + file_nt_path,
      L"--timeout-ms=" + std::to_wstring(timeout_ms),
  };
  if (attempt_owner_takeover) {
    args.push_back(L"--attempt-owner-takeover");
    if (!mount_point.empty()) {
      args.push_back(L"--mount-point=" + mount_point);
    }
  }
  RunHelperExpectSuccess(label, L"restricted-volume-fsctls", args, token,
                         timeout_ms,
                         "volume control FSCTLs were not denied cleanly");
}

void RunSetDebugModeHelperWithTokenExpectDenied(const char *label, HANDLE token,
                                                DWORD timeout_ms) {
  RunHelperExpectSuccess(label, L"restricted-set-debug-mode",
                         {L"--timeout-ms=" + std::to_wstring(timeout_ms)},
                         token, timeout_ms,
                         "FSCTL_SET_DEBUG_MODE was not denied cleanly");
}

void RunSetDebugModeImpersonatedExpectDenied(const char *label,
                                             HANDLE primary_or_imp_token,
                                             bool is_primary,
                                             bool self_open_allowed,
                                             DWORD timeout_ms) {
  std::shared_ptr<fstest::core::UniqueHandle> preopen_global;
  if (!is_primary || !self_open_allowed) {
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
                                 bool is_primary, bool self_open_allowed,
                                 const std::wstring &mount_point,
                                 const std::wstring &disk_nt_path,
                                 DWORD timeout_ms) {
  std::shared_ptr<fstest::core::UniqueHandle> preopen_global;
  std::shared_ptr<fstest::core::UniqueHandle> preopen_disk;
  if (!is_primary || !self_open_allowed) {
    // Object Manager rejects CreateFileW/NtCreateFile for token classes whose
    // self-open fails before an IRP reaches the driver (identification-level,
    // Untrusted-IL, and AppContainer). Pre-open both device handles with
    // attribute-only access so FSCTL_EVENT_RELEASE executes inside
    // DokanGlobalEventRelease and DokanDiskUserFsRequest under the caller
    // thread token.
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

void RunVolumeFsctlsImpersonatedExpectDenied(
    const char *label, HANDLE primary_or_imp_token, bool is_primary,
    bool self_open_allowed, const std::wstring &disk_nt_path,
    const std::wstring &file_nt_path, DWORD timeout_ms) {
  // Always pre-open handles so dispatch-time rejection remains exercised even
  // when self-open returns STATUS_ACCESS_DENIED for primary-token classes.
  auto d = OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0);
  ASSERT_TRUE(d.ok()) << fstest::core::FormatNtStatus(d.status);
  auto f = OpenNtObject(file_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(f.ok()) << fstest::core::FormatNtStatus(f.status);
  auto preopen_disk =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*d.value));
  auto preopen_file =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*f.value));

  RunImpersonatedCheck(
      label, primary_or_imp_token, is_primary, timeout_ms,
      [preopen_disk, preopen_file, is_primary, self_open_allowed, disk_nt_path,
       file_nt_path, timeout_ms](std::string *detail_out) {
        std::string combined;
        bool ok = true;
        if (is_primary && self_open_allowed) {
          std::string self_detail;
          if (!VerifyVolumeControlFsctlsDeniedInCurrentContext(
                  disk_nt_path, file_nt_path, timeout_ms, &self_detail)) {
            combined = "self-open: " + self_detail;
            ok = false;
          }
        }
        std::string pre_detail;
        if (!VerifyVolumeControlFsctlsDeniedOnHandles(
                preopen_disk->get(), preopen_file->get(), timeout_ms,
                &pre_detail)) {
          if (!combined.empty()) {
            combined += " | ";
          }
          combined += "pre-opened: " + pre_detail;
          ok = false;
        }
        *detail_out = std::move(combined);
        return ok;
      });
}

void RunSandboxedTokenMatrix(
    const std::function<void(const char *label, HANDLE token, bool is_primary,
                             bool self_open_allowed)> &run_impersonated) {
  std::string error;

  fstest::core::UniqueHandle true_restricted;
  ASSERT_TRUE(CreateTrueRestrictedToken(&true_restricted, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated(
      "restricted_token", true_restricted.get(), /*is_primary=*/true,
      /*self_open_allowed=*/true));

  fstest::core::UniqueHandle low_il;
  ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated("low_il_token", low_il.get(),
                                           /*is_primary=*/true,
                                           /*self_open_allowed=*/true));

  fstest::core::UniqueHandle untrusted_il;
  ASSERT_TRUE(CreateUntrustedIntegrityToken(&untrusted_il, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated(
      "untrusted_il_token", untrusted_il.get(), /*is_primary=*/true,
      /*self_open_allowed=*/false));

  fstest::core::UniqueHandle appcontainer;
  ASSERT_TRUE(CreateAppContainerToken(&appcontainer, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated(
      "appcontainer_token", appcontainer.get(), /*is_primary=*/true,
      /*self_open_allowed=*/false));

  fstest::core::UniqueHandle ident_token;
  ASSERT_TRUE(CreateIdentificationImpersonationToken(&ident_token, &error))
      << error;
  ASSERT_NO_FATAL_FAILURE(run_impersonated(
      "identification_impersonation", ident_token.get(), /*is_primary=*/false,
      /*self_open_allowed=*/false));
}

void RunUnauthorizedTokenMatrix(
    const std::function<void(const char *label, HANDLE token)> &run_helper,
    const std::function<void(const char *label, HANDLE token, bool is_primary,
                             bool self_open_allowed)> &run_impersonated) {
  std::string error;

  fstest::core::UniqueHandle filtered_admin;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered_admin, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(
      run_helper("filtered_admin_token", filtered_admin.get()));

  ASSERT_NO_FATAL_FAILURE(RunSandboxedTokenMatrix(run_impersonated));

  const TestConfig &cfg = GetTestConfig();
  if (!cfg.unprivileged_user.empty()) {
    ::testing::Test::RecordProperty("unprivileged_user_tested", "1");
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
        "standard_local_user", user_token.get(), /*is_primary=*/true,
        /*self_open_allowed=*/true));
  } else {
    ::testing::Test::RecordProperty("unprivileged_user_tested", "0");
    std::fprintf(stderr,
                 "[driver_test] NOTE: --unprivileged-user not configured; "
                 "standard_local_user token class was skipped.\n");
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

enum class MalformedReplyTarget {
  kCreate,
  kRead,
  kQueryInformation,
  kQueryVolumeInformation,
  kDirectoryControl,
  kQuerySecurity,
};

UCHAR TargetToMajorFunction(MalformedReplyTarget target) noexcept {
  switch (target) {
    case MalformedReplyTarget::kCreate:
      return kIrpMjCreate;
    case MalformedReplyTarget::kRead:
      return kIrpMjRead;
    case MalformedReplyTarget::kQueryInformation:
      return kIrpMjQueryInformation;
    case MalformedReplyTarget::kQueryVolumeInformation:
      return kIrpMjQueryVolumeInformation;
    case MalformedReplyTarget::kDirectoryControl:
      return kIrpMjDirectoryControl;
    case MalformedReplyTarget::kQuerySecurity:
      return kIrpMjQuerySecurity;
  }
  return kIrpMjCreate;
}

struct MalformedReplyState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  std::wstring target;
  MalformedReplyTarget target_kind = MalformedReplyTarget::kCreate;
  ULONG bad_buffer_length = 0;
  NTSTATUS reply_status = STATUS_SUCCESS;
  size_t extra_trailing_bytes = 0;
  DWORD timeout_ms = 0;
  std::atomic<bool> tested{false};
  std::atomic<bool> reply_timed_out{false};
  std::atomic<NTSTATUS> reply_nt{STATUS_SUCCESS};
  std::atomic<ULONG_PTR> reply_info{0};
  std::atomic<NTSTATUS> pull_err{STATUS_SUCCESS};
  std::atomic<bool> client_target_succeeded{false};
  std::atomic<bool> client_alloc_failed{false};
  std::atomic<bool> stop{false};
};

void SendMalformedEventReply(const std::shared_ptr<MalformedReplyState> &st,
                             const EVENT_CONTEXT *ev, UCHAR want_mj) {
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = ev->SerialNumber;
  reply.Status = st->reply_status;
  reply.BufferLength = st->bad_buffer_length;
  EVENT_CONTEXT orphan_out{};
  void *out_ptr = nullptr;
  ULONG out_len = 0u;
  if (want_mj == kIrpMjCreate) {
    reply.Flags = DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
    if (st->reply_status >= 0) {
      reply.Context = 1;
      out_ptr = &orphan_out;
      out_len = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    }
    if (st->extra_trailing_bytes > 0) {
      reply.Operation.Create.Information = kFileOpened;
    }
  }
  std::vector<uint8_t> payload(
      sizeof(EVENT_INFORMATION) + st->extra_trailing_bytes, 0u);
  std::memcpy(payload.data(), &reply, sizeof(reply));
  const FsctlOutcome bad_res = SendFsctlBounded(
      st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, payload.data(),
      static_cast<ULONG>(payload.size()), out_ptr, out_len, st->timeout_ms);
  st->reply_timed_out.store(bad_res.timed_out, std::memory_order_release);
  st->reply_nt.store(bad_res.status, std::memory_order_release);
  st->reply_info.store(bad_res.information, std::memory_order_release);
  st->tested.store(true, std::memory_order_release);
}

EVENT_INFORMATION BuildPassThroughReply(const EVENT_CONTEXT *ev,
                                        MalformedReplyTarget target_kind) {
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = ev->SerialNumber;
  reply.Status = STATUS_SUCCESS;
  if (ev->MajorFunction == kIrpMjCreate) {
    reply.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply.Context = 1;
    reply.Operation.Create.Information = kFileOpened;
    if (target_kind == MalformedReplyTarget::kDirectoryControl) {
      reply.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
    }
  }
  return reply;
}

bool ProcessPulledEventBatch(const std::shared_ptr<MalformedReplyState> &st,
                             const std::vector<uint8_t> &out_buf,
                             ULONG_PTR bytes_received, UCHAR want_mj,
                             DWORD self_pid, EVENT_INFORMATION *next_reply,
                             bool *has_next_reply) {
  *has_next_reply = false;
  std::vector<EVENT_INFORMATION> passthrough_replies;
  size_t off = 0;
  while (off + sizeof(EVENT_CONTEXT) <= bytes_received) {
    const auto *ev =
        reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data() + off);
    if (ev->Length < sizeof(EVENT_CONTEXT) ||
        ev->Length > bytes_received - off) {
      break;
    }
    if (ev->MajorFunction == want_mj && ev->ProcessId == self_pid) {
      SendMalformedEventReply(st, ev, want_mj);
      return true;
    }
    if (ev->SerialNumber != 0u && ev->MajorFunction != kIrpMjClose &&
        ev->MajorFunction != DOKAN_IRP_ORPHAN_CREATE) {
      passthrough_replies.push_back(BuildPassThroughReply(ev, st->target_kind));
    }
    off += ev->Length;
  }
  // When IPC batching packs multiple non-target IRPs into one pull, flush
  // earlier replies with NO_PULL (and a 128 B orphan buffer for successful
  // creates) and piggyback the last on the next pull.
  for (size_t i = 0; i + 1 < passthrough_replies.size(); ++i) {
    EVENT_INFORMATION &r = passthrough_replies[i];
    EVENT_CONTEXT orphan_out{};
    const bool is_ok_create =
        (r.Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u && r.Status >= 0;
    if (is_ok_create) {
      r.Flags |= DOKAN_EVENT_INFO_NO_PULL;
    }
    static_cast<void>(SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &r,
        static_cast<ULONG>(sizeof(EVENT_INFORMATION)),
        is_ok_create ? &orphan_out : nullptr,
        is_ok_create ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, st->timeout_ms));
  }
  if (!passthrough_replies.empty()) {
    *next_reply = passthrough_replies.back();
    *has_next_reply = true;
  }
  return false;
}

void RunMalformedReplyPump(const std::shared_ptr<MalformedReplyState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.PullEventTimeoutMs = 1;
  bool has_reply = true;
  const UCHAR want_mj = TargetToMajorFunction(st->target_kind);
  const DWORD self_pid = ::GetCurrentProcessId();
  bool signaled_ready = false;
  while (!st->stop.load(std::memory_order_acquire)) {
    const void *in_ptr = has_reply ? &reply : nullptr;
    const ULONG in_size =
        has_reply ? static_cast<ULONG>(sizeof(reply)) : ULONG{0};
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    has_reply = false;
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->pull_err.store(res.status, std::memory_order_release);
      }
      if (!signaled_ready) {
        ::SetEvent(st->pump_ready.get());
      }
      return;
    }
    if (!signaled_ready) {
      // Returning from the initial finite-timeout pull guarantees
      // Vcb->HasEventWait == TRUE before RunMalformedReplyClient issues I/O.
      ::SetEvent(st->pump_ready.get());
      signaled_ready = true;
    }
    if (res.information >= sizeof(EVENT_CONTEXT) &&
        ProcessPulledEventBatch(st, out_buf, res.information, want_mj, self_pid,
                                &reply, &has_reply)) {
      return;
    }
  }
}

bool IssueMalformedReplyFollowUp(HANDLE h, MalformedReplyTarget kind,
                                 bool *target_succeeded_out) {
  *target_succeeded_out = false;
  const auto &ntdll = fstest::core::Ntdll();
  fstest::nt::IoStatusBlock iosb{};
  if (kind == MalformedReplyTarget::kRead) {
    VirtualBuffer buf(kBlockSize);
    if (buf.ptr == nullptr) {
      return false;
    }
    DWORD read_bytes = 0;
    *target_succeeded_out =
        (::ReadFile(h, buf.ptr, kBlockSize, &read_bytes, nullptr) != FALSE);
  } else if (kind == MalformedReplyTarget::kQueryInformation) {
    fstest::nt::FileBasicInfo info{};
    const NTSTATUS st = ntdll.NtQueryInformationFile(
        h, &iosb, &info, static_cast<ULONG>(sizeof(info)),
        fstest::nt::FileInfoClass::FileBasicInformation);
    *target_succeeded_out = fstest::nt::NtSuccess(st);
  } else if (kind == MalformedReplyTarget::kQueryVolumeInformation) {
    alignas(uint64_t) uint8_t buf[128] = {};
    const NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
        h, &iosb, buf, static_cast<ULONG>(sizeof(buf)),
        fstest::nt::FsInfoClass::FileFsVolumeInformation);
    *target_succeeded_out = fstest::nt::NtSuccess(st);
  } else if (kind == MalformedReplyTarget::kDirectoryControl) {
    alignas(uint64_t) uint8_t buf[512] = {};
    const NTSTATUS st = ntdll.NtQueryDirectoryFile(
        h, nullptr, nullptr, nullptr, &iosb, buf,
        static_cast<ULONG>(sizeof(buf)),
        fstest::nt::FileInfoClass::FileBothDirectoryInformation, TRUE, nullptr,
        TRUE);
    *target_succeeded_out = fstest::nt::NtSuccess(st);
  } else if (kind == MalformedReplyTarget::kQuerySecurity) {
    alignas(uint64_t) uint8_t buf[512] = {};
    ULONG needed = 0;
    const NTSTATUS st =
        ntdll.NtQuerySecurityObject(h, OWNER_SECURITY_INFORMATION, buf,
                                    static_cast<ULONG>(sizeof(buf)), &needed);
    *target_succeeded_out = fstest::nt::NtSuccess(st);
  }
  return true;
}

void RunMalformedReplyClient(const std::shared_ptr<MalformedReplyState> &st) {
  const ULONGLONG deadline = ::GetTickCount64() + st->timeout_ms;
  ACCESS_MASK access = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  ULONG options = FILE_SYNCHRONOUS_IO_NONALERT;
  if (st->target_kind == MalformedReplyTarget::kRead) {
    access = FILE_READ_DATA | SYNCHRONIZE;
    options |= FILE_NO_INTERMEDIATE_BUFFERING;
  } else if (st->target_kind == MalformedReplyTarget::kDirectoryControl) {
    access = FILE_LIST_DIRECTORY | SYNCHRONIZE;
    options |= FILE_DIRECTORY_FILE;
  } else if (st->target_kind == MalformedReplyTarget::kQuerySecurity) {
    access = READ_CONTROL | SYNCHRONIZE;
  }
  while (!st->tested.load(std::memory_order_acquire) &&
         !st->stop.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    auto h = OpenNtObject(st->target, access, kShareAll, options);
    if (st->target_kind == MalformedReplyTarget::kCreate) {
      if (h.ok()) {
        st->client_target_succeeded.store(true, std::memory_order_release);
      }
    } else if (h.ok()) {
      bool follow_ok = false;
      if (!IssueMalformedReplyFollowUp(h.value->get(), st->target_kind,
                                       &follow_ok)) {
        st->client_alloc_failed.store(true, std::memory_order_release);
        return;
      }
      if (follow_ok) {
        st->client_target_succeeded.store(true, std::memory_order_release);
      }
    }
    if (!st->tested.load(std::memory_order_acquire)) {
      WaitBoundedMs(10);
    }
  }
}

void RunMalformedReplyCase(const char *label, MalformedReplyTarget target_kind,
                           ULONG bad_buffer_length, NTSTATUS reply_status,
                           DWORD timeout_ms, ULONG64 event_flags = 0,
                           size_t extra_trailing_bytes = 0) {
  SCOPED_TRACE(label);
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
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
  st->target = L"\\??\\" + std::wstring(1, slot.drive_letter()) +
               ((target_kind == MalformedReplyTarget::kDirectoryControl)
                    ? L":\\probe_dir"
                    : L":\\probe.bin");
  st->target_kind = target_kind;
  st->bad_buffer_length = bad_buffer_length;
  st->reply_status = reply_status;
  st->extra_trailing_bytes = extra_trailing_bytes;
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
  const NTSTATUS warmup_err = st->pull_err.load(std::memory_order_acquire);
  ASSERT_EQ(warmup_err, STATUS_SUCCESS)
      << label << ": warmup pull failed with "
      << fstest::core::FormatNtStatus(warmup_err);
  ASSERT_TRUE(client.Start([st] { RunMalformedReplyClient(st); }));

  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!st->tested.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    WaitBoundedMs(10);
  }
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(client.Join(timeout_ms));
  EXPECT_FALSE(st->client_alloc_failed.load(std::memory_order_acquire));
  const NTSTATUS pull_err = st->pull_err.load(std::memory_order_acquire);
  EXPECT_EQ(pull_err, STATUS_SUCCESS) << label << ": pull failed with "
                                      << fstest::core::FormatNtStatus(pull_err);
  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << label << ": target IRP never observed";
  EXPECT_FALSE(st->reply_timed_out.load(std::memory_order_acquire));
  const NTSTATUS got = st->reply_nt.load(std::memory_order_acquire);
  EXPECT_EQ(got, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(got);
  EXPECT_EQ(st->reply_info.load(std::memory_order_acquire), 0u);
  if (extra_trailing_bytes == 0) {
    EXPECT_FALSE(st->client_target_succeeded.load(std::memory_order_acquire))
        << label << ": client IRP succeeded despite malformed reply";
  }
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
      [&](const char *label, HANDLE token, bool is_primary,
          bool self_open_allowed) {
        RunImpersonatedExpectDenied(label, token, is_primary, self_open_allowed,
                                    mount.mount_point(), disk_nt, timeout_ms);
      }));

  // Malformed MountPoint validation on \\.\Dokan_3 (odd byte length >= 8 and
  // declared Length exceeding the passed DOKAN_UNICODE_STRING_INTERMEDIATE).
  // Short odd and zero lengths (< 8) are covered by
  // GlobalEventReleaseRejectsShortOddMountPointLength and
  // GlobalEventReleaseRejectsZeroMountPointLength.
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
  EXPECT_EQ(odd_out.information, 0u);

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
  EXPECT_EQ(overlong_out.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(overlong_out.status);
  EXPECT_EQ(overlong_out.information, 0u);

  // Length > MaximumLength within the supplied buffer must be rejected.
  overlong_str->Length = 8;
  overlong_str->MaximumLength = 4;
  const FsctlOutcome inverted_out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, overlong_buf.data(),
      static_cast<ULONG>(overlong_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(inverted_out.timed_out);
  EXPECT_EQ(inverted_out.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(inverted_out.status);
  EXPECT_EQ(inverted_out.information, 0u);

  // Raw mount points exceeding 32754 WCHARs (65508 bytes) cannot fit a
  // NUL-terminated "\DosDevices\"-prefixed UNICODE_STRING (32766 WCHARs + NUL
  // = 65534 bytes <= UINT16_MAX) and must fail with STATUS_BUFFER_OVERFLOW.
  // An exact 32754-WCHAR syntactically valid unmounted path must pass
  // normalization and return STATUS_BUFFER_TOO_SMALL (not found).
  auto send_global_release_raw = [&](size_t raw_chars) {
    const std::wstring mp = L"C:\\" + std::wstring(raw_chars - 3u, L'X');
    const USHORT byte_len = static_cast<USHORT>(mp.size() * sizeof(WCHAR));
    const size_t data_offset =
        FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer);
    std::vector<uint8_t> buf(data_offset + byte_len, 0u);
    DOKAN_UNICODE_STRING_INTERMEDIATE hdr{};
    hdr.Length = byte_len;
    hdr.MaximumLength = byte_len;
    std::memcpy(buf.data(), &hdr, data_offset);
    std::memcpy(buf.data() + data_offset, mp.data(), byte_len);
    return SendFsctlBounded(global.value->get(), FSCTL_EVENT_RELEASE,
                            buf.data(), static_cast<ULONG>(buf.size()), nullptr,
                            0, timeout_ms);
  };
  const FsctlOutcome max_out = send_global_release_raw(32755u);
  EXPECT_FALSE(max_out.timed_out);
  EXPECT_EQ(max_out.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(max_out.status);
  EXPECT_EQ(max_out.information, 0u);

  const FsctlOutcome exact_max_out = send_global_release_raw(32754u);
  EXPECT_FALSE(exact_max_out.timed_out);
  EXPECT_EQ(exact_max_out.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(exact_max_out.status);
  EXPECT_EQ(exact_max_out.information, 0u);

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
      [timeout_ms](const char *label, HANDLE token, bool is_primary,
                   bool self_open_allowed) {
        RunSetDebugModeImpersonatedExpectDenied(label, token, is_primary,
                                                self_open_allowed, timeout_ms);
      }));

  // Elevated administrator succeeds and restores DOKAN_DEBUG_DEFAULT (1).
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  ULONG debug_mode = DOKAN_DEBUG_DEFAULT;
  const FsctlOutcome admin_out =
      SendFsctlBounded(global.value->get(), FSCTL_SET_DEBUG_MODE, &debug_mode,
                       sizeof(debug_mode), nullptr, 0, timeout_ms);
  EXPECT_FALSE(admin_out.timed_out);
  EXPECT_EQ(admin_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(admin_out.status);
  EXPECT_EQ(admin_out.information, 0u);
}

void RunDebugModeToggleWorker(int worker_id, DWORD timeout_ms,
                              const std::shared_ptr<SyncBarrier> &barrier,
                              const std::shared_ptr<BoundedErrorLog> &errors) {
  auto handle = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  if (!handle.ok()) {
    errors->Add("OpenGlobalControlDevice failed: " +
                fstest::core::FormatWin32Error(handle.error));
    barrier->Abort();
    return;
  }
  if (!barrier->ArriveAndWait()) {
    return;
  }
  constexpr ULONG kIterations = 32u;
  for (ULONG i = 0; i < kIterations; ++i) {
    if (worker_id < 2) {
      ULONG valid_mode =
          (i + static_cast<ULONG>(worker_id)) & DOKAN_DEBUG_VALID_MASK;
      const FsctlOutcome ok = SendFsctlBounded(
          handle.value->get(), FSCTL_SET_DEBUG_MODE, &valid_mode,
          sizeof(valid_mode), nullptr, 0, timeout_ms);
      if (ok.timed_out || ok.status != STATUS_SUCCESS || ok.information != 0u) {
        errors->Add("valid FSCTL_SET_DEBUG_MODE failed: " +
                    fstest::core::FormatNtStatus(ok.status));
        return;
      }
      ULONG invalid_mode = (i % 2u == 0u) ? 0x8u : 0xFFFFFFFFu;
      const FsctlOutcome bad = SendFsctlBounded(
          handle.value->get(), FSCTL_SET_DEBUG_MODE, &invalid_mode,
          sizeof(invalid_mode), nullptr, 0, timeout_ms);
      if (bad.timed_out || bad.status != STATUS_INVALID_PARAMETER ||
          bad.information != 0u) {
        errors->Add("invalid FSCTL_SET_DEBUG_MODE unexpected status: " +
                    fstest::core::FormatNtStatus(bad.status));
        return;
      }
      continue;
    }
    ULONG version = 0u;
    const FsctlOutcome ver =
        SendFsctlBounded(handle.value->get(), FSCTL_GET_VERSION, nullptr, 0,
                         &version, sizeof(version), timeout_ms);
    if (ver.timed_out || ver.status != STATUS_SUCCESS ||
        version != static_cast<ULONG>(DOKAN_DRIVER_VERSION)) {
      errors->Add("concurrent FSCTL_GET_VERSION failed: " +
                  fstest::core::FormatNtStatus(ver.status));
      return;
    }
  }
}

TEST(IoctlSecurityAndBoundsSuite, SetDebugModeValidatesMaskAndRestoresDefault) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  struct DebugModeRestoreGuard {
    HANDLE handle;
    DWORD timeout_ms;
    bool armed = true;
    ~DebugModeRestoreGuard() {
      if (!armed) {
        return;
      }
      ULONG mode = DOKAN_DEBUG_DEFAULT;
      static_cast<void>(SendFsctlBounded(handle, FSCTL_SET_DEBUG_MODE, &mode,
                                         sizeof(mode), nullptr, 0, timeout_ms));
    }
  } restore_guard{global.value->get(), timeout_ms};

  for (ULONG mode = DOKAN_DEBUG_NONE; mode <= DOKAN_DEBUG_VALID_MASK; ++mode) {
    SCOPED_TRACE("valid_mode=" + std::to_string(mode));
    const FsctlOutcome out =
        SendFsctlBounded(global.value->get(), FSCTL_SET_DEBUG_MODE, &mode,
                         sizeof(mode), nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    EXPECT_EQ(out.information, 0u);
  }

  const std::array<ULONG, 4> kInvalidModes = {0x8u, 0x10u, 0x80000000u,
                                              0xFFFFFFFFu};
  for (ULONG mode : kInvalidModes) {
    SCOPED_TRACE("invalid_mode=" + std::to_string(mode));
    const FsctlOutcome out =
        SendFsctlBounded(global.value->get(), FSCTL_SET_DEBUG_MODE, &mode,
                         sizeof(mode), nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(out.status);
    EXPECT_EQ(out.information, 0u);
  }

  // Exercise concurrent InterlockedExchange writes to g_Debug alongside
  // dispatch-path FSCTL_GET_VERSION calls (which also perform ReadNoFence reads
  // of g_Debug in DOKAN_LOG_* on DBG builds).
  {
    constexpr int kWorkers = 4;
    auto barrier = std::make_shared<SyncBarrier>(kWorkers);
    auto errors = std::make_shared<BoundedErrorLog>();
    std::array<ScopedWorker, kWorkers> workers;
    BarrierAbortGuard barrier_guard(barrier);
    for (int i = 0; i < kWorkers; ++i) {
      ASSERT_TRUE(workers[static_cast<size_t>(i)].Start(
          [i, timeout_ms, barrier, errors]() {
            RunDebugModeToggleWorker(i, timeout_ms, barrier, errors);
          }));
    }
    for (auto &worker : workers) {
      EXPECT_TRUE(worker.Join(timeout_ms));
    }
    const std::vector<std::string> recorded = errors->Take();
    for (const std::string &msg : recorded) {
      ADD_FAILURE() << msg;
    }
  }

  ULONG restore_mode = DOKAN_DEBUG_DEFAULT;
  const FsctlOutcome restore_out =
      SendFsctlBounded(global.value->get(), FSCTL_SET_DEBUG_MODE, &restore_mode,
                       sizeof(restore_mode), nullptr, 0, timeout_ms);
  EXPECT_FALSE(restore_out.timed_out);
  EXPECT_EQ(restore_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(restore_out.status);
  EXPECT_EQ(restore_out.information, 0u);
  if (restore_out.succeeded_strict()) {
    restore_guard.armed = false;
  }
}

// Verifies DokanGlobalEventRelease rejects zero and short odd byte lengths
// ({1, 3, 5, 7}) via DokanCorePlanNormalizeMountPoint without touching the
// active mount. Pins STATUS_BUFFER_OVERFLOW to match the Length >= 8 odd-length
// check in EventReleaseRejectsUnauthorizedCallers.
void AssertGlobalEventReleaseRejectsShortLength(USHORT declared_len,
                                                DWORD timeout_ms) {
  SCOPED_TRACE("declared_len=" + std::to_string(declared_len));
  auto fs = ControllableFs::Create(L"OddLenVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  std::vector<uint8_t> short_buf(
      FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) + 8, 0);
  auto *short_str =
      reinterpret_cast<PDOKAN_UNICODE_STRING_INTERMEDIATE>(short_buf.data());
  short_str->Length = declared_len;
  short_str->MaximumLength = 8;
  const wchar_t short_mp[] = {mount.mount_point()[0], L':', L'\\', L'x'};
  std::memcpy(short_str->Buffer, short_mp, sizeof(short_mp));
  const FsctlOutcome out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, short_buf.data(),
      static_cast<ULONG>(short_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(out.timed_out);
  EXPECT_EQ(out.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(out.status);
  EXPECT_EQ(out.information, 0u);
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     GlobalEventReleaseRejectsShortOddMountPointLength) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  for (const USHORT odd_len : {USHORT{1}, USHORT{3}, USHORT{5}, USHORT{7}}) {
    ASSERT_NO_FATAL_FAILURE(
        AssertGlobalEventReleaseRejectsShortLength(odd_len, timeout_ms));
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     GlobalEventReleaseRejectsZeroMountPointLength) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  AssertGlobalEventReleaseRejectsShortLength(0u, timeout_ms);
}

TEST(IoctlSecurityAndBoundsSuite,
     EjectMediaCompletesWithoutRemoveLockDeadlock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  struct Case {
    const char *name;
    MountKind kind;
    ULONG64 extra_options;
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

    const FsctlOutcome storage_eject =
        SendNtDeviceIoctlBounded(vol.get(), IOCTL_STORAGE_EJECT_MEDIA, nullptr,
                                 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(storage_eject.timed_out);
    EXPECT_EQ(storage_eject.status, STATUS_INVALID_DEVICE_REQUEST)
        << fstest::core::FormatNtStatus(storage_eject.status);
    EXPECT_EQ(storage_eject.information, 0u);

    const FsctlOutcome disk_eject = SendNtDeviceIoctlBounded(
        vol.get(), IOCTL_DISK_EJECT_MEDIA, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(disk_eject.timed_out);
    EXPECT_EQ(disk_eject.status, STATUS_INVALID_DEVICE_REQUEST)
        << fstest::core::FormatNtStatus(disk_eject.status);
    EXPECT_EQ(disk_eject.information, 0u);
    vol.reset();

    // Volume must remain registered and healthy after eject rejection.
    EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
        << error;
    const std::wstring probe = mount.Path(L"after_eject.txt");
    fstest::core::UniqueHandle f(
        ::CreateFileW(probe.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(f.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    DWORD written = 0;
    EXPECT_NE(::WriteFile(f.get(), "ok", 2, &written, nullptr), FALSE);
    EXPECT_EQ(written, 2u);
    LARGE_INTEGER zero{};
    ASSERT_NE(::SetFilePointerEx(f.get(), zero, nullptr, FILE_BEGIN), FALSE);
    char read_buf[2] = {};
    DWORD read_bytes = 0;
    EXPECT_NE(::ReadFile(f.get(), read_buf, 2, &read_bytes, nullptr), FALSE);
    EXPECT_EQ(read_bytes, 2u);
    EXPECT_EQ(std::memcmp(read_buf, "ok", 2), 0);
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

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);

  const std::wstring file_p = mount.Path(L"regular.bin");
  const std::wstring dir_p = mount.Path(L"subdir");
  fstest::core::UniqueHandle file_h(::CreateFileW(
      file_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(file_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle dir_h(::CreateFileW(
      dir_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(dir_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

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
    EXPECT_EQ(sdn.bytes_returned, sizeof(STORAGE_DEVICE_NUMBER));
    EXPECT_EQ(dev_num.DeviceType,
              static_cast<DWORD>(FILE_DEVICE_DISK_FILE_SYSTEM));
    EXPECT_EQ(dev_num.DeviceNumber, 0u);
    EXPECT_EQ(dev_num.PartitionNumber, static_cast<DWORD>(-1));

    const IoctlOutcome wr = SendIoctlBounded(
        t.handle, IOCTL_DISK_IS_WRITABLE, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(wr.timed_out);
    EXPECT_TRUE(wr.succeeded) << fstest::core::FormatWin32Error(wr.win32_error);
    EXPECT_EQ(wr.bytes_returned, 0u);

    const FsctlOutcome mounted = SendFsctlBounded(
        t.handle, FSCTL_IS_VOLUME_MOUNTED, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_TRUE(mounted.succeeded_strict())
        << fstest::core::FormatNtStatus(mounted.status);
    EXPECT_EQ(mounted.information, 0u);

    std::vector<uint8_t> name_buf(512, kRejectPoisonByte);
    const IoctlOutcome md = SendIoctlBounded(
        t.handle, kIoctlMountDevQueryDeviceName, nullptr, 0, name_buf.data(),
        static_cast<DWORD>(name_buf.size()), timeout_ms);
    EXPECT_FALSE(md.timed_out);
    EXPECT_FALSE(md.succeeded);
    EXPECT_EQ(md.win32_error, static_cast<DWORD>(ERROR_INVALID_PARAMETER))
        << fstest::core::FormatWin32Error(md.win32_error);
    EXPECT_EQ(md.bytes_returned, 0u);
    EXPECT_TRUE(
        AllBytesEqual(name_buf.data(), 0, name_buf.size(), kRejectPoisonByte));
  }
  file_h.reset();
  dir_h.reset();

  const std::wstring vol_p = mount.VolumeDevicePath();
  fstest::core::UniqueHandle vol_h(::CreateFileW(
      vol_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(vol_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  std::vector<uint8_t> vol_name_buf(512, kRejectPoisonByte);
  const IoctlOutcome vol_md = SendIoctlBounded(
      vol_h.get(), kIoctlMountDevQueryDeviceName, nullptr, 0,
      vol_name_buf.data(), static_cast<DWORD>(vol_name_buf.size()), timeout_ms);
  EXPECT_FALSE(vol_md.timed_out);
  EXPECT_TRUE(vol_md.succeeded)
      << fstest::core::FormatWin32Error(vol_md.win32_error);
  constexpr size_t kNameHeader = offsetof(MountDevName, name);
  ASSERT_GE(vol_md.bytes_returned, kNameHeader);
  const auto *md_name =
      reinterpret_cast<const MountDevName *>(vol_name_buf.data());
  EXPECT_EQ(vol_md.bytes_returned, kNameHeader + md_name->name_length);
  EXPECT_EQ(md_name->name_length, disk_nt.size() * sizeof(wchar_t));
  if (vol_md.bytes_returned == kNameHeader + md_name->name_length &&
      md_name->name_length <= vol_name_buf.size() - kNameHeader) {
    EXPECT_EQ(std::wstring_view(md_name->name,
                                md_name->name_length / sizeof(wchar_t)),
              disk_nt);
  }
  if (vol_md.bytes_returned <= vol_name_buf.size()) {
    EXPECT_TRUE(AllBytesEqual(vol_name_buf.data(), vol_md.bytes_returned,
                              vol_name_buf.size(), kRejectPoisonByte));
  }
  vol_h.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, DiskIsWritableRejectsWriteProtectedVolume) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RoVol");
  fs->SeedFile(L"\\regular.bin", {'r'});
  ScopedMount mount;
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_WRITE_PROTECT;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_p = mount.Path(L"regular.bin");
  fstest::core::UniqueHandle file_h(::CreateFileW(
      file_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(file_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const std::wstring vol_p = mount.VolumeDevicePath();
  fstest::core::UniqueHandle vol_h(::CreateFileW(
      vol_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(vol_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  for (const HANDLE h : {file_h.get(), vol_h.get()}) {
    const FsctlOutcome nt_res = SendNtDeviceIoctlBounded(
        h, IOCTL_DISK_IS_WRITABLE, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(nt_res.timed_out);
    EXPECT_EQ(nt_res.status, STATUS_MEDIA_WRITE_PROTECTED)
        << fstest::core::FormatNtStatus(nt_res.status);
    EXPECT_EQ(nt_res.information, 0u);
  }
  const IoctlOutcome win32_res = SendIoctlBounded(
      vol_h.get(), IOCTL_DISK_IS_WRITABLE, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(win32_res.timed_out);
  EXPECT_FALSE(win32_res.succeeded);
  EXPECT_EQ(win32_res.win32_error, static_cast<DWORD>(ERROR_WRITE_PROTECT))
      << fstest::core::FormatWin32Error(win32_res.win32_error);
  EXPECT_EQ(win32_res.bytes_returned, 0u);

  file_h.reset();
  vol_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

bool ValidateVolumeLabelRaceSample(
    size_t sz, NTSTATUS st, const fstest::nt::IoStatusBlock &iosb,
    const std::array<uint64_t, 32> &words,
    const std::array<std::wstring, 5> &allowed_labels, std::string *err_out) {
  constexpr size_t kHeader =
      offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
  static_assert(kHeader == 18);
  if (sz == 256u && st != STATUS_SUCCESS) {
    *err_out = "sz=256 expected STATUS_SUCCESS, got " +
               fstest::core::FormatNtStatus(st);
    return false;
  }
  if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) {
    *err_out = "unexpected query status: " + fstest::core::FormatNtStatus(st);
    return false;
  }
  if (iosb.information < kHeader || iosb.information > sz) {
    *err_out = "iosb.information out of bounds (" +
               std::to_string(iosb.information) +
               " for sz=" + std::to_string(sz) + ")";
    return false;
  }
  const auto *raw = reinterpret_cast<const uint8_t *>(words.data());
  if (!AllBytesEqual(raw, iosb.information, words.size() * sizeof(uint64_t),
                     kPoisonByte)) {
    *err_out = "poison bytes overwritten past iosb.information";
    return false;
  }
  const size_t label_bytes = iosb.information - kHeader;
  const auto *info =
      reinterpret_cast<const fstest::nt::FileFsVolumeInfo *>(words.data());
  if ((info->volume_label_length % sizeof(wchar_t)) != 0) {
    *err_out = "odd VolumeLabelLength returned: " +
               std::to_string(info->volume_label_length);
    return false;
  }
  const std::wstring_view complete_prefix(info->volume_label,
                                          label_bytes / sizeof(wchar_t));
  if (st == STATUS_SUCCESS) {
    if (info->volume_label_length != label_bytes) {
      *err_out = "STATUS_SUCCESS VolumeLabelLength mismatch";
      return false;
    }
    const bool matched = std::any_of(
        allowed_labels.begin(), allowed_labels.end(),
        [&](const std::wstring &lbl) { return lbl == complete_prefix; });
    if (!matched) {
      *err_out = "STATUS_SUCCESS returned unexpected label contents";
    }
    return matched;
  }
  if (info->volume_label_length < label_bytes) {
    *err_out = "STATUS_BUFFER_OVERFLOW VolumeLabelLength smaller than copied";
    return false;
  }
  const bool prefix_matched = std::any_of(
      allowed_labels.begin(), allowed_labels.end(),
      [&](const std::wstring &lbl) {
        const size_t lbl_bytes = lbl.size() * sizeof(wchar_t);
        if (lbl_bytes <= sz - kHeader || !lbl.starts_with(complete_prefix)) {
          return false;
        }
        // Accept both truncated label_bytes (current driver behavior) and full
        // lbl_bytes (NTFS contract tracked in GAP-18) so this race test stays
        // active before and after GAP-18 is fixed.
        return info->volume_label_length == label_bytes ||
               info->volume_label_length == lbl_bytes;
      });
  if (!prefix_matched) {
    *err_out = "STATUS_BUFFER_OVERFLOW prefix did not match any written label";
  }
  return prefix_matched;
}

bool CheckSetLabelStatus(const char *case_name, NTSTATUS got, NTSTATUS expected,
                         std::string *err_out) {
  if (got == expected) {
    return true;
  }
  *err_out = std::string(case_name) + ": expected " +
             fstest::core::FormatNtStatus(expected) + ", got " +
             fstest::core::FormatNtStatus(got);
  return false;
}

void AssertVolumeLabelEquals(HANDLE dir_h, std::wstring_view expected) {
  constexpr size_t kHeader =
      offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
  std::array<uint64_t, 32> words{};
  words.fill(kPoisonWord);
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS st = fstest::core::Ntdll().NtQueryVolumeInformationFile(
      dir_h, &iosb, words.data(), static_cast<ULONG>(words.size() * 8u),
      fstest::nt::FsInfoClass::FileFsVolumeInformation);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  const size_t expected_bytes = expected.size() * sizeof(wchar_t);
  EXPECT_EQ(iosb.information, kHeader + expected_bytes);
  const auto *info =
      reinterpret_cast<const fstest::nt::FileFsVolumeInfo *>(words.data());
  EXPECT_EQ(info->volume_label_length, expected_bytes);
  if (iosb.information >= kHeader + expected_bytes) {
    EXPECT_EQ(std::wstring_view(info->volume_label, expected.size()), expected);
  }
  const auto *raw = reinterpret_cast<const uint8_t *>(words.data());
  EXPECT_TRUE(
      AllBytesEqual(raw, iosb.information, words.size() * 8u, kPoisonByte));
}

void AssertVolumeLabelOverflowNtfs(HANDLE dir_h, size_t buf_size,
                                   std::wstring_view full_label,
                                   std::wstring_view expected_prefix) {
  SCOPED_TRACE("buf_size=" + std::to_string(buf_size));
  constexpr size_t kHeader =
      offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
  std::array<uint64_t, 32> words{};
  ASSERT_LE(buf_size, sizeof(words));
  words.fill(kPoisonWord);
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS st = fstest::core::Ntdll().NtQueryVolumeInformationFile(
      dir_h, &iosb, words.data(), static_cast<ULONG>(buf_size),
      fstest::nt::FsInfoClass::FileFsVolumeInformation);
  EXPECT_EQ(st, STATUS_BUFFER_OVERFLOW) << fstest::core::FormatNtStatus(st);
  EXPECT_EQ(iosb.information, buf_size);
  const auto *info =
      reinterpret_cast<const fstest::nt::FileFsVolumeInfo *>(words.data());
  EXPECT_EQ(info->volume_label_length, full_label.size() * sizeof(wchar_t));
  if (iosb.information >= kHeader + expected_prefix.size() * sizeof(wchar_t)) {
    EXPECT_EQ(std::wstring_view(info->volume_label, expected_prefix.size()),
              expected_prefix);
  }
  const auto *raw = reinterpret_cast<const uint8_t *>(words.data());
  if (iosb.information <= sizeof(words)) {
    EXPECT_TRUE(
        AllBytesEqual(raw, iosb.information, sizeof(words), kPoisonByte));
  }
}

TEST(IoctlSecurityAndBoundsSuite, VolumeLabelSetAndQueryRoundTrip) {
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
  fstest::core::UniqueHandle vol_h(::CreateFileW(
      vol_p.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  const std::wstring root_p = mount.Path(L"");
  fstest::core::UniqueHandle dir_h(::CreateFileW(
      root_p.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(vol_h.valid() && dir_h.valid());

  // Initial query exercises the Dcb->VolumeLabel == NULL userland path.
  AssertVolumeLabelEquals(dir_h.get(), L"LabelVol");

  const std::wstring max_label(kMaxVolumeLabelBytes / sizeof(wchar_t), L'M');
  for (const std::wstring &label :
       {std::wstring(L""), std::wstring(L"A"),
        std::wstring(L"DOKAN_LABEL_TEST"), max_label}) {
    SCOPED_TRACE(fstest::core::WideToUtf8(label));
    ASSERT_EQ(SetVolumeLabelString(vol_h.get(), label), STATUS_SUCCESS);
    AssertVolumeLabelEquals(dir_h.get(), label);
  }

  vol_h.reset();
  dir_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     VolumeLabelAndQueryOverflowMatchNtfsContract) {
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
  fstest::core::UniqueHandle vol_h(::CreateFileW(
      vol_p.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  const std::wstring root_p = mount.Path(L"");
  fstest::core::UniqueHandle dir_h(::CreateFileW(
      root_p.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(vol_h.valid() && dir_h.valid());

  // Dcb->VolumeLabel == NULL path (dokan/volume.c).
  AssertVolumeLabelOverflowNtfs(dir_h.get(), 24u, L"LabelVol", L"Lab");
  AssertVolumeLabelOverflowNtfs(dir_h.get(), 25u, L"LabelVol", L"Lab");

  // Dcb->VolumeLabel != NULL kernel path (sys/volume.c).
  ASSERT_EQ(SetVolumeLabelString(vol_h.get(), L"DOKAN_LABEL_TEST"),
            STATUS_SUCCESS);
  AssertVolumeLabelOverflowNtfs(dir_h.get(), 24u, L"DOKAN_LABEL_TEST", L"DOK");
  AssertVolumeLabelOverflowNtfs(dir_h.get(), 25u, L"DOKAN_LABEL_TEST", L"DOK");

  // Odd byte length returns STATUS_INVALID_VOLUME_LABEL per [MS-FSCC] 2.5.5.
  const wchar_t sample[] = L"ABCD";
  EXPECT_EQ(SetVolumeLabelRaw(vol_h.get(), 3, sample, sizeof(sample), 16),
            STATUS_INVALID_VOLUME_LABEL);

  // Embedded NUL code units are accepted in counted UTF-16LE labels on NTFS.
  const wchar_t embedded[] = {L'A', L'\0', L'B'};
  const std::wstring embedded_str(embedded, std::size(embedded));
  const NTSTATUS emb_st = SetVolumeLabelString(vol_h.get(), embedded_str);
  EXPECT_EQ(emb_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(emb_st);
  if (emb_st == STATUS_SUCCESS) {
    AssertVolumeLabelEquals(dir_h.get(), embedded_str);
  }

  vol_h.reset();
  dir_h.reset();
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

  // Verify the fresh query path while Dcb->VolumeLabel == NULL before setting
  // the initial kernel-cached label.
  AssertVolumeLabelEquals(dir_h->get(), L"LabelVol");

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
  const std::wstring max_label(kMaxVolumeLabelBytes / sizeof(wchar_t), L'M');
  const std::array<std::wstring, 5> allowed_labels = {
      L"INITIAL_LABEL", L"", L"A", L"DOKAN_LABEL_TEST", max_label,
  };

  ASSERT_TRUE(reader.Start([dir_h, stop, reader_ok, reader_err, reader_ready,
                            reader_iters, allowed_labels, &ntdll] {
    constexpr size_t kSizes[] = {24u, 25u, 30u, 31u, 256u};
    std::array<uint64_t, 32> words{};
    ::SetEvent(reader_ready->get());
    while (!stop->load(std::memory_order_acquire)) {
      for (const size_t sz : kSizes) {
        words.fill(kPoisonWord);
        fstest::nt::IoStatusBlock iosb{};
        const NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
            dir_h->get(), &iosb, words.data(), static_cast<ULONG>(sz),
            fstest::nt::FsInfoClass::FileFsVolumeInformation);
        if (!ValidateVolumeLabelRaceSample(sz, st, iosb, words, allowed_labels,
                                           reader_err.get())) {
          reader_ok->store(false, std::memory_order_release);
          return;
        }
      }
      reader_iters->fetch_add(1, std::memory_order_acq_rel);
    }
  }));
  ASSERT_EQ(::WaitForSingleObject(reader_ready->get(), timeout_ms),
            WAIT_OBJECT_0);

  ASSERT_TRUE(writer.Start([vol_h, stop, writer_ok, writer_err, max_label] {
    const std::wstring overlong(kMaxVolumeLabelBytes / sizeof(wchar_t) + 1,
                                L'X');
    const wchar_t sample[] = L"ABCD";
    const std::array<std::wstring, 4> valid_labels = {
        L"",
        L"A",
        L"DOKAN_LABEL_TEST",
        max_label,
    };
    for (int i = 0; i < 200; ++i) {
      const NTSTATUS st_ok =
          SetVolumeLabelString(vol_h->get(), valid_labels[i % 4]);
      if (!CheckSetLabelStatus("valid_label", st_ok, STATUS_SUCCESS,
                               writer_err.get()) ||
          !CheckSetLabelStatus(
              "short_len_2", SetVolumeLabelRaw(vol_h->get(), 0, nullptr, 0, 2),
              STATUS_INFO_LENGTH_MISMATCH, writer_err.get()) ||
          !CheckSetLabelStatus(
              "short_len_6", SetVolumeLabelRaw(vol_h->get(), 0, nullptr, 0, 6),
              STATUS_INFO_LENGTH_MISMATCH, writer_err.get()) ||
          !CheckSetLabelStatus(
              "declared_exceeds_total",
              SetVolumeLabelRaw(vol_h->get(), 16, sample, 4, 8),
              STATUS_INVALID_PARAMETER, writer_err.get()) ||
          !CheckSetLabelStatus("overlong_label",
                               SetVolumeLabelString(vol_h->get(), overlong),
                               STATUS_INVALID_VOLUME_LABEL, writer_err.get())) {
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
    NTSTATUS expected_status;
    ULONG_PTR expected_info;
  };
  // FSCTL_EVENT_START accepts output buffers >=
  // DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE for forward-compatible struct growth, so
  // only undersized inputs/outputs fail (with STATUS_BUFFER_TOO_SMALL in
  // DokanEventStart).
  const std::array<GlobalCase, 11> global_cases = {{
      {"EVENT_START_0", FSCTL_EVENT_START, 0, 0, STATUS_BUFFER_TOO_SMALL, 0u},
      {"EVENT_START_short", FSCTL_EVENT_START,
       static_cast<ULONG>(sizeof(EVENT_START) - 1),
       static_cast<ULONG>(sizeof(EVENT_DRIVER_INFO)), STATUS_BUFFER_TOO_SMALL,
       0u},
      {"EVENT_START_short_out", FSCTL_EVENT_START,
       static_cast<ULONG>(sizeof(EVENT_START)),
       static_cast<ULONG>(sizeof(EVENT_DRIVER_INFO) - 1),
       STATUS_BUFFER_TOO_SMALL, 0u},
      {"EVENT_RELEASE_0", FSCTL_EVENT_RELEASE, 0, 0, STATUS_BUFFER_TOO_SMALL,
       0u},
      {"EVENT_RELEASE_short", FSCTL_EVENT_RELEASE,
       static_cast<ULONG>(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) - 1), 0,
       STATUS_BUFFER_TOO_SMALL, 0u},
      {"GET_VERSION_0", FSCTL_GET_VERSION, 0, 0, STATUS_BUFFER_TOO_SMALL, 0u},
      {"GET_VERSION_short_out", FSCTL_GET_VERSION, 0, 2,
       STATUS_BUFFER_TOO_SMALL, 0u},
      {"GET_VERSION_3", FSCTL_GET_VERSION, 0, 3, STATUS_BUFFER_TOO_SMALL, 0u},
      {"SET_DEBUG_MODE_0", FSCTL_SET_DEBUG_MODE, 0, 0, STATUS_BUFFER_TOO_SMALL,
       0u},
      {"SET_DEBUG_MODE_2", FSCTL_SET_DEBUG_MODE, 2, 0, STATUS_BUFFER_TOO_SMALL,
       0u},
      {"SET_DEBUG_MODE_3", FSCTL_SET_DEBUG_MODE, 3, 0, STATUS_BUFFER_TOO_SMALL,
       0u},
  }};
  for (const auto &tc : global_cases) {
    SCOPED_TRACE(tc.name);
    if (tc.out_len > 0) {
      std::memset(out_buf.data(), kRejectPoisonByte, tc.out_len);
    }
    const FsctlOutcome out = SendFsctlBounded(
        global.value->get(), tc.code, tc.in_len > 0 ? in_zeros.data() : nullptr,
        tc.in_len, tc.out_len > 0 ? out_buf.data() : nullptr, tc.out_len,
        timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, tc.expected_status)
        << fstest::core::FormatNtStatus(out.status);
    EXPECT_EQ(out.information, tc.expected_info);
    if (tc.out_len > 0) {
      EXPECT_TRUE(
          AllBytesEqual(out_buf.data(), 0, tc.out_len, kRejectPoisonByte));
    }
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
    for (const ULONG mp_len : {ULONG{0}, ULONG{2}}) {
      const FsctlOutcome mp_short = SendFsctlBounded(
          global.value->get(), FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0,
          mp_len > 0 ? out_buf.data() : nullptr, mp_len, timeout_ms);
      EXPECT_FALSE(mp_short.timed_out);
      EXPECT_EQ(mp_short.status, STATUS_BUFFER_OVERFLOW)
          << fstest::core::FormatNtStatus(mp_short.status);
    }

    auto opened_disk =
        OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                     FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
    ASSERT_TRUE(opened_disk.ok())
        << fstest::core::FormatNtStatus(opened_disk.status);
    const HANDLE disk = opened_disk.value->get();

    for (const ULONG len :
         {ULONG{1}, ULONG{8},
          static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer) - 1),
          static_cast<ULONG>(sizeof(EVENT_INFORMATION) - 1)}) {
      SCOPED_TRACE("process_n_pull_in_len=" + std::to_string(len));
      const FsctlOutcome out =
          SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, in_zeros.data(),
                           len, nullptr, 0, timeout_ms);
      EXPECT_FALSE(out.timed_out);
      EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
          << "len=" << len << " " << fstest::core::FormatNtStatus(out.status);
      EXPECT_EQ(out.information, 0u);
    }

    const std::array<ULONG, 3> short_in_codes = {
        FSCTL_EVENT_WRITE,
        FSCTL_RESET_TIMEOUT,
        FSCTL_GET_ACCESS_TOKEN,
    };
    for (const ULONG code : short_in_codes) {
      for (const ULONG len :
           {ULONG{0}, ULONG{1}, ULONG{4},
            static_cast<ULONG>(sizeof(EVENT_INFORMATION) - 1)}) {
        char trace_buf[64] = {};
        std::snprintf(trace_buf, sizeof(trace_buf), "code=0x%08lX len=%lu",
                      code, len);
        SCOPED_TRACE(trace_buf);
        const FsctlOutcome out =
            SendFsctlBounded(disk, code, len > 0 ? in_zeros.data() : nullptr,
                             len, nullptr, 0, timeout_ms);
        EXPECT_FALSE(out.timed_out);
        EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
            << fstest::core::FormatNtStatus(out.status);
        EXPECT_EQ(out.information, 0u);
      }
    }

    EVENT_INFORMATION token_req{};
    token_req.Length = sizeof(token_req);
    token_req.SerialNumber = 0xFFFFFFFFu;
    for (const ULONG tok_out_len :
         {ULONG{0}, static_cast<ULONG>(DOKAN_EVENT_INFO_HEADER_SIZE - 1u),
          static_cast<ULONG>(DOKAN_EVENT_INFO_HEADER_SIZE),
          static_cast<ULONG>(sizeof(EVENT_INFORMATION) - 1),
          static_cast<ULONG>(sizeof(EVENT_INFORMATION)),
          static_cast<ULONG>(sizeof(EVENT_INFORMATION) + 1)}) {
      SCOPED_TRACE("get_access_token_out_len=" + std::to_string(tok_out_len));
      if (tok_out_len > 0) {
        std::memset(out_buf.data(), kRejectPoisonByte, tok_out_len);
      }
      const FsctlOutcome tok_out = SendFsctlBounded(
          disk, FSCTL_GET_ACCESS_TOKEN, &token_req,
          static_cast<ULONG>(sizeof(token_req)),
          tok_out_len > 0 ? out_buf.data() : nullptr, tok_out_len, timeout_ms);
      const NTSTATUS expected_status =
          tok_out_len < DOKAN_EVENT_INFO_HEADER_SIZE ? STATUS_BUFFER_TOO_SMALL
                                                     : STATUS_INVALID_PARAMETER;
      EXPECT_FALSE(tok_out.timed_out);
      EXPECT_EQ(tok_out.status, expected_status)
          << fstest::core::FormatNtStatus(tok_out.status);
      EXPECT_EQ(tok_out.information, 0u);
      if (tok_out_len > 0) {
        EXPECT_TRUE(
            AllBytesEqual(out_buf.data(), 0, tok_out_len, kRejectPoisonByte));
      }
    }

    for (const ULONG metrics_len :
         {ULONG{0}, ULONG{4},
          static_cast<ULONG>(DOKAN_VOLUME_METRICS_V3_0_SIZE - 1u)}) {
      SCOPED_TRACE("volume_metrics_out_len=" + std::to_string(metrics_len));
      if (metrics_len > 0) {
        std::memset(out_buf.data(), kRejectPoisonByte, metrics_len);
      }
      const FsctlOutcome metrics_short = SendFsctlBounded(
          disk, FSCTL_GET_VOLUME_METRICS, nullptr, 0,
          metrics_len > 0 ? out_buf.data() : nullptr, metrics_len, timeout_ms);
      EXPECT_FALSE(metrics_short.timed_out);
      EXPECT_EQ(metrics_short.status, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(metrics_short.status);
      // DokanGetVolumeMetrics clears IoStatus.Information to 0 on
      // STATUS_BUFFER_TOO_SMALL, though on async handles completing
      // synchronously with NT_ERROR the I/O manager leaves the zero-initialized
      // UserIosb untouched, so this only pins the caller-visible value.
      EXPECT_EQ(metrics_short.information, 0u);
      if (metrics_len > 0) {
        EXPECT_TRUE(
            AllBytesEqual(out_buf.data(), 0, metrics_len, kRejectPoisonByte));
      }
    }

    bool primary_release = false;
    ASSERT_TRUE(session.Release(timeout_ms, &primary_release));
    EXPECT_TRUE(primary_release);
    slot_guard.Disarm();
  }
  global.value->reset();

  // Part 3: Out-of-bounds and overflow BufferLength values inside matching
  // EVENT_INFORMATION completion replies (DokanCoreValidateReplyPayload in
  // sys/event.c).
  constexpr ULONG kHeader =
      static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer));
  constexpr ULONG kTail =
      static_cast<ULONG>(sizeof(EVENT_INFORMATION)) - kHeader;
  const ULONG kWrapLen = (std::numeric_limits<ULONG>::max)() - kHeader + 1u;
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "create_buffer_length_max", MalformedReplyTarget::kCreate,
      (std::numeric_limits<ULONG>::max)(), STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "create_buffer_length_wrap", MalformedReplyTarget::kCreate, kWrapLen,
      STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "create_buffer_length_past_input", MalformedReplyTarget::kCreate,
      kTail + 4u, STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "read_buffer_overflow_fixed_reply", MalformedReplyTarget::kRead,
      kBlockSize, STATUS_BUFFER_OVERFLOW, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "query_info_buffer_length_wrap", MalformedReplyTarget::kQueryInformation,
      kWrapLen, STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunMalformedReplyCase("query_volume_info_buffer_length_wrap",
                            MalformedReplyTarget::kQueryVolumeInformation,
                            kWrapLen, STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "dir_control_buffer_length_wrap", MalformedReplyTarget::kDirectoryControl,
      kWrapLen, STATUS_SUCCESS, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "query_security_buffer_length_wrap", MalformedReplyTarget::kQuerySecurity,
      kWrapLen, STATUS_SUCCESS, timeout_ms));
}

TEST(IoctlSecurityAndBoundsSuite, GetVolumeMetricsPrefixCopyAndBounds) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  auto opened_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);
  const HANDLE disk = opened_disk.value->get();

  constexpr ULONG kV30Size = DOKAN_VOLUME_METRICS_V3_0_SIZE;
  static_assert(kV30Size == 72u);
  std::array<uint8_t, 128> buf{};

  buf.fill(kRejectPoisonByte);
  const FsctlOutcome short_out =
      SendFsctlBounded(disk, FSCTL_GET_VOLUME_METRICS, nullptr, 0, buf.data(),
                       kV30Size - 1u, timeout_ms);
  EXPECT_FALSE(short_out.timed_out);
  EXPECT_EQ(short_out.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(short_out.status);
  // Pins the caller-visible IOSB value (left untouched by the I/O manager on
  // synchronous NT_ERROR completion of an async handle).
  EXPECT_EQ(short_out.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf.data(), 0u, buf.size(), kRejectPoisonByte));

  const std::array<ULONG, 3> kValidLens = {kV30Size, kV30Size + 1u, 128u};
  for (const ULONG out_len : kValidLens) {
    SCOPED_TRACE("out_len=" + std::to_string(out_len));
    buf.fill(kRejectPoisonByte);
    const FsctlOutcome out =
        SendFsctlBounded(disk, FSCTL_GET_VOLUME_METRICS, nullptr, 0, buf.data(),
                         out_len, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    ASSERT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    EXPECT_EQ(out.information, kV30Size);

    VOLUME_METRICS metrics{};
    std::memcpy(&metrics, buf.data(), sizeof(metrics));
    EXPECT_EQ(metrics.StructSize, kV30Size);
    EXPECT_EQ(metrics.Reserved, 0u);
    EXPECT_TRUE(
        AllBytesEqual(buf.data(), kV30Size, buf.size(), kRejectPoisonByte));
  }

  opened_disk.value->reset();
  bool primary_release = false;
  ASSERT_TRUE(session.Release(timeout_ms, &primary_release));
  EXPECT_TRUE(primary_release);
  slot_guard.Disarm();
}

void RunVolumeControlFsctlAuthCheck(const MountConfig &config,
                                    const wchar_t *volume_name,
                                    bool attempt_owner_takeover = false) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(volume_name);
  fs->SeedFile(L"\\notify_probe.txt", {'n'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, config, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);
  const std::wstring file_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"notify_probe.txt"));

  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        RunVolumeFsctlsHelperWithTokenExpectDenied(
            label, token, disk_nt, file_nt, timeout_ms, attempt_owner_takeover,
            mount.mount_point());
        RunVolumeFsctlsImpersonatedExpectDenied(
            "filtered_admin_preopened", token, /*is_primary=*/true,
            /*self_open_allowed=*/false, disk_nt, file_nt, timeout_ms);
      },
      [&](const char *label, HANDLE token, bool is_primary,
          bool self_open_allowed) {
        RunVolumeFsctlsImpersonatedExpectDenied(label, token, is_primary,
                                                self_open_allowed, disk_nt,
                                                file_nt, timeout_ms);
      }));

  error.clear();
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanDiskUserFsRequest rejects unauthorized callers with
// STATUS_ACCESS_DENIED across all disk control FSCTLs (#1401) and rejects
// keepalive/notify codes on volume file handles with
// STATUS_INVALID_DEVICE_REQUEST.
TEST(IoctlSecurityAndBoundsSuite,
     VolumeControlFsctlsRejectUnauthorizedCallers) {
  RunVolumeControlFsctlAuthCheck(MountConfig{}, L"FsctlAuthVol");
}

// Verifies a permissive VolumeSecurityDescriptor DACL (granting Everyone
// GENERIC_ALL, including WRITE_OWNER) does not bypass
// DokanAuthorizeDiskControlCaller, even after an unauthorized caller attempts
// to overwrite the disk device object's owner SID with its own user SID.
TEST(IoctlSecurityAndBoundsSuite,
     VolumeControlFsctlsRejectUnauthorizedCallersWithPermissiveVolumeDacl) {
  auto sd = fstest::core::SddlToSecurityDescriptor(L"D:(A;;GA;;;WD)");
  ASSERT_TRUE(sd.ok()) << fstest::core::FormatWin32Error(sd.error);
  const DWORD sd_len = ::GetSecurityDescriptorLength(sd.value->get());
  ASSERT_GT(sd_len, 0u);
  MountConfig config;
  config.volume_security_descriptor.resize(sd_len);
  std::memcpy(config.volume_security_descriptor.data(), sd.value->get(),
              sd_len);
  RunVolumeControlFsctlAuthCheck(config, L"FsctlAuthPermVol",
                                 /*attempt_owner_takeover=*/true);
}

bool QueryTokenIntegrityRid(HANDLE token, DWORD *rid_out) {
  DWORD needed = 0;
  ::GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &needed);
  if (needed < sizeof(TOKEN_MANDATORY_LABEL)) {
    return false;
  }
  std::vector<uint8_t> buf(needed, 0u);
  if (::GetTokenInformation(token, TokenIntegrityLevel, buf.data(), needed,
                            &needed) == FALSE) {
    return false;
  }
  const auto *tml = reinterpret_cast<const TOKEN_MANDATORY_LABEL *>(buf.data());
  if (tml->Label.Sid == nullptr || ::IsValidSid(tml->Label.Sid) == FALSE) {
    return false;
  }
  const PUCHAR count = ::GetSidSubAuthorityCount(tml->Label.Sid);
  if (count == nullptr || *count == 0u) {
    return false;
  }
  *rid_out =
      *::GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*count - 1u));
  return true;
}

bool QueryTokenInfoBuffer(HANDLE token, TOKEN_INFORMATION_CLASS info_class,
                          DWORD min_needed, DWORD min_alloc,
                          std::vector<uint8_t> *buf_out) {
  DWORD needed = 0;
  ::GetTokenInformation(token, info_class, nullptr, 0, &needed);
  if (needed < min_needed) {
    return false;
  }
  const DWORD alloc = (std::max)(needed, min_alloc);
  buf_out->assign(alloc, 0u);
  return ::GetTokenInformation(token, info_class, buf_out->data(), alloc,
                               &needed) != FALSE;
}

bool CopyValidSidBytes(PSID sid, std::vector<uint8_t> *sid_out) {
  if (sid == nullptr || ::IsValidSid(sid) == FALSE) {
    return false;
  }
  const DWORD sid_len = ::GetLengthSid(sid);
  sid_out->resize(sid_len);
  std::memcpy(sid_out->data(), sid, sid_len);
  return true;
}

bool QueryTokenUserSidBytes(HANDLE token, std::vector<uint8_t> *sid_out) {
  std::vector<uint8_t> buf;
  if (!QueryTokenInfoBuffer(token, TokenUser,
                            static_cast<DWORD>(sizeof(TOKEN_USER)),
                            static_cast<DWORD>(sizeof(TOKEN_USER)), &buf)) {
    return false;
  }
  const auto *tu = reinterpret_cast<const TOKEN_USER *>(buf.data());
  return CopyValidSidBytes(tu->User.Sid, sid_out);
}

bool SidBytesEqual(const std::vector<uint8_t> &lhs,
                   const std::vector<uint8_t> &rhs) {
  if (lhs.empty() || rhs.empty()) {
    return false;
  }
  return ::EqualSid(const_cast<uint8_t *>(lhs.data()),
                    const_cast<uint8_t *>(rhs.data())) != FALSE;
}

constexpr ACCESS_MASK kAllowedRequestorTokenRights =
    TOKEN_QUERY | TOKEN_QUERY_SOURCE | TOKEN_IMPERSONATE | TOKEN_DUPLICATE |
    READ_CONTROL;
constexpr ACCESS_MASK kRestrictedRequestorTokenRights =
    TOKEN_QUERY | TOKEN_QUERY_SOURCE;

// Forward declaration for a helper defined later in this file.
bool CreateNonAdminImpersonateToken(fstest::core::UniqueHandle *token_out,
                                    std::string *error_out,
                                    const DWORD *target_session_id,
                                    bool keep_change_notify);

struct TokenProbeResult {
  std::atomic<bool> invoked{false};
  std::atomic<bool> token_valid{false};
  std::atomic<DWORD> open_err{ERROR_SUCCESS};
  std::atomic<NTSTATUS> query_status{STATUS_UNSUCCESSFUL};
  std::atomic<ACCESS_MASK> granted_access{0};
  std::atomic<bool> type_ok{false};
  std::atomic<TOKEN_TYPE> token_type{TokenPrimary};
  std::atomic<bool> imp_level_ok{false};
  std::atomic<SECURITY_IMPERSONATION_LEVEL> imp_level{SecurityAnonymous};
  std::atomic<bool> handle_info_ok{false};
  std::atomic<DWORD> handle_flags{0};
  std::atomic<bool> impersonate_ok{false};
  std::atomic<DWORD> impersonate_err{ERROR_SUCCESS};
  std::atomic<bool> revert_ok{false};
  std::atomic<bool> integrity_ok{false};
  std::atomic<DWORD> integrity_rid{0};
  // Written once by the single winner of invoked.exchange(true) before
  // user_sid_ok is stored with memory_order_release.
  std::vector<uint8_t> user_sid;
  std::atomic<bool> user_sid_ok{false};
};

void PopulateTokenProbe(HANDLE token, TokenProbeResult *probe) {
  probe->token_valid.store(true, std::memory_order_release);

  const auto access_res = QueryObjectGrantedAccess(token);
  probe->query_status.store(access_res.status, std::memory_order_release);
  if (access_res.ok()) {
    probe->granted_access.store(*access_res.value, std::memory_order_release);
  }

  DWORD flags = 0;
  if (::GetHandleInformation(token, &flags) != FALSE) {
    probe->handle_flags.store(flags, std::memory_order_release);
    probe->handle_info_ok.store(true, std::memory_order_release);
  }

  TOKEN_TYPE tok_type = TokenPrimary;
  DWORD returned = 0;
  if (::GetTokenInformation(token, TokenType, &tok_type, sizeof(tok_type),
                            &returned) != FALSE) {
    probe->token_type.store(tok_type, std::memory_order_release);
    probe->type_ok.store(true, std::memory_order_release);
  }
  if (tok_type == TokenImpersonation) {
    SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
    if (::GetTokenInformation(token, TokenImpersonationLevel, &level,
                              sizeof(level), &returned) != FALSE) {
      probe->imp_level.store(level, std::memory_order_release);
      probe->imp_level_ok.store(true, std::memory_order_release);
    }
  }

  DWORD rid = 0;
  if (QueryTokenIntegrityRid(token, &rid)) {
    probe->integrity_rid.store(rid, std::memory_order_release);
    probe->integrity_ok.store(true, std::memory_order_release);
  }
  if (QueryTokenUserSidBytes(token, &probe->user_sid)) {
    probe->user_sid_ok.store(true, std::memory_order_release);
  }

  ::SetLastError(ERROR_SUCCESS);
  if (::ImpersonateLoggedOnUser(token) != FALSE) {
    probe->impersonate_ok.store(true, std::memory_order_release);
    probe->revert_ok.store(::RevertToSelf() != FALSE,
                           std::memory_order_release);
  } else {
    probe->impersonate_err.store(::GetLastError(), std::memory_order_release);
  }
}

void CaptureRequestorTokenOnCreate(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &expected_key,
    const std::function<void()> &trigger_open,
    const std::shared_ptr<TokenProbeResult> &probe,
    const std::function<void(HANDLE)> &extra_probe = {},
    const std::function<HANDLE(const DOKAN_FILE_INFO *, DWORD *)> &open_fn =
        {}) {
  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kCreate, [probe, self_pid, expected_key, extra_probe,
                              open_fn](const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        ctx.normalized_path != expected_key ||
        probe->invoked.exchange(true, std::memory_order_acq_rel)) {
      return false;
    }
    DWORD open_err = ERROR_SUCCESS;
    HANDLE raw_tok = INVALID_HANDLE_VALUE;
    if (open_fn) {
      raw_tok = open_fn(ctx.file_info, &open_err);
    } else {
      ::SetLastError(ERROR_SUCCESS);
      raw_tok = GetDokanApi().OpenRequestorToken(ctx.file_info);
      open_err = ::GetLastError();
    }
    if (raw_tok == nullptr || raw_tok == INVALID_HANDLE_VALUE) {
      probe->open_err.store(open_err, std::memory_order_release);
      return false;
    }
    fstest::core::UniqueHandle token(raw_tok);
    PopulateTokenProbe(token.get(), probe.get());
    if (extra_probe) {
      extra_probe(token.get());
    }
    return false;
  });
  trigger_open();
}

void AssertRequestorTokenBasicValid(const TokenProbeResult &probe) {
  ASSERT_TRUE(probe.invoked.load(std::memory_order_acquire))
      << "kCreate hook never observed probe file";
  ASSERT_TRUE(probe.token_valid.load(std::memory_order_acquire))
      << "DokanOpenRequestorToken failed: "
      << fstest::core::FormatWin32Error(
             probe.open_err.load(std::memory_order_acquire));
  const NTSTATUS q_st = probe.query_status.load(std::memory_order_acquire);
  ASSERT_EQ(q_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(q_st);
  EXPECT_EQ(probe.granted_access.load(std::memory_order_acquire),
            kAllowedRequestorTokenRights);
  ASSERT_TRUE(probe.type_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.token_type.load(std::memory_order_acquire),
            TokenImpersonation);
  ASSERT_TRUE(probe.imp_level_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.imp_level.load(std::memory_order_acquire),
            SecurityImpersonation);
  ASSERT_TRUE(probe.handle_info_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.handle_flags.load(std::memory_order_acquire) &
                static_cast<DWORD>(HANDLE_FLAG_INHERIT),
            0u);
  EXPECT_TRUE(probe.impersonate_ok.load(std::memory_order_acquire))
      << "ImpersonateLoggedOnUser failed: "
      << fstest::core::FormatWin32Error(
             probe.impersonate_err.load(std::memory_order_acquire));
  EXPECT_TRUE(probe.revert_ok.load(std::memory_order_acquire));
}

void AssertRequestorTokenRestrictedValid(const TokenProbeResult &probe) {
  ASSERT_TRUE(probe.invoked.load(std::memory_order_acquire))
      << "kCreate hook never observed probe file";
  ASSERT_TRUE(probe.token_valid.load(std::memory_order_acquire))
      << "DokanOpenRequestorToken failed: "
      << fstest::core::FormatWin32Error(
             probe.open_err.load(std::memory_order_acquire));
  const NTSTATUS q_st = probe.query_status.load(std::memory_order_acquire);
  ASSERT_EQ(q_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(q_st);
  EXPECT_EQ(probe.granted_access.load(std::memory_order_acquire),
            kRestrictedRequestorTokenRights);
  ASSERT_TRUE(probe.type_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.token_type.load(std::memory_order_acquire),
            TokenImpersonation);
  ASSERT_TRUE(probe.imp_level_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.imp_level.load(std::memory_order_acquire),
            SecurityIdentification);
  ASSERT_TRUE(probe.handle_info_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.handle_flags.load(std::memory_order_acquire) &
                static_cast<DWORD>(HANDLE_FLAG_INHERIT),
            0u);
  EXPECT_FALSE(probe.impersonate_ok.load(std::memory_order_acquire));
  EXPECT_EQ(probe.impersonate_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_ACCESS_DENIED));
}

bool OpenProbeReadOnly(const std::wstring &target, std::string *detail_out) {
  fstest::core::UniqueHandle h(::CreateFileW(target.c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    *detail_out = "CreateFileW failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

TEST(IoctlSecurityAndBoundsSuite, RequestorTokenOpenAndImpersonateSucceeds) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"TokenBasicVol");
  fs->SeedFile(L"\\token_probe_self.bin", {'s'});
  fs->SeedFile(L"\\token_probe_low_il.bin", {'l'});
  fs->SeedFile(L"\\token_probe_std_user.bin", {'u'});

  HANDLE self_tok_raw = nullptr;
  ASSERT_NE(
      ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &self_tok_raw),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle self_tok(self_tok_raw);
  std::vector<uint8_t> self_sid;
  ASSERT_TRUE(QueryTokenUserSidBytes(self_tok.get(), &self_sid));
  DWORD self_rid = 0;
  ASSERT_TRUE(QueryTokenIntegrityRid(self_tok.get(), &self_rid));
  ASSERT_NE(self_rid, static_cast<DWORD>(SECURITY_MANDATORY_LOW_RID));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"token_probe_self.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\TOKEN_PROBE_SELF.BIN",
        [&] {
          std::string open_err;
          ASSERT_TRUE(OpenProbeReadOnly(target, &open_err)) << open_err;
        },
        probe);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
    ASSERT_TRUE(probe->user_sid_ok.load(std::memory_order_acquire));
    EXPECT_TRUE(SidBytesEqual(probe->user_sid, self_sid));
  }

  // Low-IL impersonated open confirms the returned token belongs to the caller
  // rather than the host server process.
  {
    fstest::core::UniqueHandle low_il;
    ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"token_probe_low_il.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\TOKEN_PROBE_LOW_IL.BIN",
        [&] {
          RunImpersonatedCheck("low_il_requestor_token", low_il.get(),
                               /*is_primary=*/true, timeout_ms,
                               [target](std::string *detail_out) {
                                 return OpenProbeReadOnly(target, detail_out);
                               });
        },
        probe);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
    ASSERT_TRUE(probe->integrity_ok.load(std::memory_order_acquire));
    EXPECT_EQ(probe->integrity_rid.load(std::memory_order_acquire),
              static_cast<DWORD>(SECURITY_MANDATORY_LOW_RID));
  }

  const TestConfig &cfg = GetTestConfig();
  if (!cfg.unprivileged_user.empty()) {
    std::wstring password;
    ScopedWstringScrub wipe{&password};
    ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password));
    fstest::core::UniqueHandle user_tok;
    ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                           &user_tok, &error))
        << error;
    std::vector<uint8_t> user_sid;
    ASSERT_TRUE(QueryTokenUserSidBytes(user_tok.get(), &user_sid));
    ASSERT_FALSE(SidBytesEqual(user_sid, self_sid));
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"token_probe_std_user.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\TOKEN_PROBE_STD_USER.BIN",
        [&] {
          RunImpersonatedCheck("standard_local_user_requestor_token",
                               user_tok.get(),
                               /*is_primary=*/true, timeout_ms,
                               [target](std::string *detail_out) {
                                 return OpenProbeReadOnly(target, detail_out);
                               });
        },
        probe);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
    ASSERT_TRUE(probe->user_sid_ok.load(std::memory_order_acquire));
    EXPECT_TRUE(SidBytesEqual(probe->user_sid, user_sid));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies that DokanGetAccessToken narrows the returned requestor token handle
// to read/impersonation/duplication rights and rejects token mutation calls
// (AdjustTokenPrivileges, SetKernelObjectSecurity) with ERROR_ACCESS_DENIED
// (#1350).
TEST(IoctlSecurityAndBoundsSuite, RequestorTokenDoesNotGrantMutationRights) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"TokenRightsVol");
  fs->SeedFile(L"\\token_probe.bin", {'t'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct MutationProbeResult {
    std::atomic<bool> duplicate_ok{false};
    std::atomic<DWORD> duplicate_err{ERROR_SUCCESS};
    std::atomic<bool> adjust_privs_ok{false};
    std::atomic<DWORD> adjust_privs_err{ERROR_SUCCESS};
    std::atomic<bool> get_security_ok{false};
    std::atomic<bool> set_security_ok{false};
    std::atomic<DWORD> set_security_err{ERROR_SUCCESS};
  };
  auto mut_probe = std::make_shared<MutationProbeResult>();
  auto probe = std::make_shared<TokenProbeResult>();
  const std::wstring target = mount.Path(L"token_probe.bin");
  CaptureRequestorTokenOnCreate(
      fs, L"\\TOKEN_PROBE.BIN",
      [&] {
        std::string open_err;
        ASSERT_TRUE(OpenProbeReadOnly(target, &open_err)) << open_err;
      },
      probe,
      [mut_probe](HANDLE token) {
        HANDLE dup_raw = nullptr;
        ::SetLastError(ERROR_SUCCESS);
        if (::DuplicateTokenEx(
                token, TOKEN_QUERY | TOKEN_IMPERSONATE | TOKEN_DUPLICATE,
                nullptr, SecurityImpersonation, TokenImpersonation,
                &dup_raw) != FALSE) {
          fstest::core::UniqueHandle dup(dup_raw);
          mut_probe->duplicate_ok.store(true, std::memory_order_release);
        } else {
          mut_probe->duplicate_err.store(::GetLastError(),
                                         std::memory_order_release);
        }

        TOKEN_PRIVILEGES empty_privs{};
        empty_privs.PrivilegeCount = 0;
        ::SetLastError(ERROR_SUCCESS);
        if (::AdjustTokenPrivileges(token, FALSE, &empty_privs, 0, nullptr,
                                    nullptr) != FALSE) {
          mut_probe->adjust_privs_ok.store(true, std::memory_order_release);
        } else {
          mut_probe->adjust_privs_err.store(::GetLastError(),
                                            std::memory_order_release);
        }

        DWORD sd_needed = 0;
        ::GetKernelObjectSecurity(token, DACL_SECURITY_INFORMATION, nullptr, 0,
                                  &sd_needed);
        if (sd_needed == 0) {
          return;
        }
        std::vector<uint8_t> sd_buf(sd_needed);
        if (::GetKernelObjectSecurity(token, DACL_SECURITY_INFORMATION,
                                      sd_buf.data(), sd_needed,
                                      &sd_needed) == FALSE) {
          return;
        }
        mut_probe->get_security_ok.store(true, std::memory_order_release);
        ::SetLastError(ERROR_SUCCESS);
        if (::SetKernelObjectSecurity(token, DACL_SECURITY_INFORMATION,
                                      sd_buf.data()) != FALSE) {
          mut_probe->set_security_ok.store(true, std::memory_order_release);
        } else {
          mut_probe->set_security_err.store(::GetLastError(),
                                            std::memory_order_release);
        }
      });
  ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));

  // Allowlist only the impersonation-tier read/impersonation/duplication mask
  // (TOKEN_DUPLICATE is kept for existing DuplicateTokenEx callers; token
  // objects are not waitable so SYNCHRONIZE is excluded alongside mutation,
  // ACCESS_SYSTEM_SECURITY, and generic bits).
  constexpr ACCESS_MASK kMaxAllowedRequestorTokenRights =
      kAllowedRequestorTokenRights;
  const ACCESS_MASK granted =
      probe->granted_access.load(std::memory_order_acquire);
  const ACCESS_MASK leaked = granted & ~kMaxAllowedRequestorTokenRights;
  EXPECT_EQ(leaked, 0u) << "Requestor token granted excessive rights "
                        << "(granted=0x" << std::hex << granted
                        << ", disallowed_bits=0x" << leaked << std::dec << ")";
  EXPECT_TRUE(mut_probe->duplicate_ok.load(std::memory_order_acquire))
      << "DuplicateTokenEx failed: "
      << fstest::core::FormatWin32Error(
             mut_probe->duplicate_err.load(std::memory_order_acquire));
  EXPECT_FALSE(mut_probe->adjust_privs_ok.load(std::memory_order_acquire));
  EXPECT_EQ(mut_probe->adjust_privs_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_ACCESS_DENIED));
  EXPECT_TRUE(mut_probe->get_security_ok.load(std::memory_order_acquire));
  EXPECT_FALSE(mut_probe->set_security_ok.load(std::memory_order_acquire));
  EXPECT_EQ(mut_probe->set_security_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_ACCESS_DENIED));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

bool QueryTokenOwnerSidBytes(HANDLE token, std::vector<uint8_t> *sid_out) {
  std::vector<uint8_t> buf;
  if (!QueryTokenInfoBuffer(token, TokenOwner,
                            static_cast<DWORD>(sizeof(TOKEN_OWNER)),
                            static_cast<DWORD>(sizeof(TOKEN_OWNER)), &buf)) {
    return false;
  }
  const auto *to = reinterpret_cast<const TOKEN_OWNER *>(buf.data());
  return CopyValidSidBytes(to->Owner, sid_out);
}

bool MakeWellKnownSidBytes(WELL_KNOWN_SID_TYPE kind,
                           std::vector<uint8_t> *sid_out) {
  std::array<BYTE, SECURITY_MAX_SID_SIZE> buf{};
  DWORD size = static_cast<DWORD>(buf.size());
  if (::CreateWellKnownSid(kind, nullptr, buf.data(), &size) == FALSE) {
    return false;
  }
  sid_out->assign(buf.begin(), buf.begin() + size);
  return true;
}

bool IsCurrentProcessSystem() {
  fstest::core::UniqueHandle self_tok;
  std::vector<uint8_t> self_sid;
  std::vector<uint8_t> sys_sid;
  return ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY,
                            self_tok.put()) != FALSE &&
         QueryTokenUserSidBytes(self_tok.get(), &self_sid) &&
         MakeWellKnownSidBytes(WinLocalSystemSid, &sys_sid) &&
         SidBytesEqual(self_sid, sys_sid);
}

bool QueryTokenPrivilegesList(HANDLE token,
                              std::vector<LUID_AND_ATTRIBUTES> *out) {
  out->clear();
  std::vector<uint8_t> buf;
  if (!QueryTokenInfoBuffer(
          token, TokenPrivileges, static_cast<DWORD>(sizeof(DWORD)),
          static_cast<DWORD>(sizeof(TOKEN_PRIVILEGES)), &buf)) {
    return false;
  }
  const auto *privs = reinterpret_cast<const TOKEN_PRIVILEGES *>(buf.data());
  out->assign(privs->Privileges, privs->Privileges + privs->PrivilegeCount);
  return true;
}

bool QueryTokenId(HANDLE token, LUID *token_id_out, LUID *auth_id_out) {
  TOKEN_STATISTICS stats{};
  DWORD returned = 0;
  if (::GetTokenInformation(token, TokenStatistics, &stats, sizeof(stats),
                            &returned) == FALSE) {
    return false;
  }
  if (token_id_out != nullptr) {
    *token_id_out = stats.TokenId;
  }
  if (auth_id_out != nullptr) {
    *auth_id_out = stats.AuthenticationId;
  }
  return true;
}

bool LuidEqual(const LUID &a, const LUID &b) noexcept {
  return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

bool SetTokenPrivilegeState(HANDLE token, const wchar_t *name, bool enable,
                            std::string *error_out) {
  LUID luid{};
  if (::LookupPrivilegeValueW(nullptr, name, &luid) == FALSE) {
    *error_out = "LookupPrivilegeValueW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  TOKEN_PRIVILEGES tp{};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Luid = luid;
  tp.Privileges[0].Attributes = enable ? SE_PRIVILEGE_ENABLED : 0u;
  ::SetLastError(ERROR_SUCCESS);
  if (::AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr,
                              nullptr) == FALSE ||
      ::GetLastError() != ERROR_SUCCESS) {
    *error_out = "AdjustTokenPrivileges failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

bool SetTokenIntegritySid(HANDLE token, const wchar_t *sid_str,
                          std::string *error_out) {
  PSID raw_sid = nullptr;
  if (::ConvertStringSidToSidW(sid_str, &raw_sid) == FALSE) {
    *error_out = "ConvertStringSidToSidW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const DWORD sid_len = ::GetLengthSid(raw_sid);
  const DWORD total_len =
      static_cast<DWORD>(sizeof(TOKEN_MANDATORY_LABEL)) + sid_len;
  std::vector<uint8_t> buf(total_len, 0u);
  auto *tml = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(buf.data());
  uint8_t *dst = buf.data() + sizeof(TOKEN_MANDATORY_LABEL);
  std::memcpy(dst, raw_sid, sid_len);
  ::LocalFree(raw_sid);
  tml->Label.Sid = dst;
  tml->Label.Attributes = SE_GROUP_INTEGRITY;
  if (::SetTokenInformation(token, TokenIntegrityLevel, buf.data(),
                            total_len) == FALSE) {
    *error_out = "SetTokenInformation(TokenIntegrityLevel) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

// Creates a filtered admin primary token directly from the current process
// token (preserving ParentTokenId for CreateProcessAsUserW without
// SeAssignPrimaryTokenPrivilege) and optionally lowers its integrity level.
bool CreateFilteredAdminTokenWithIl(const wchar_t *il_sid_str,
                                    fstest::core::UniqueHandle *token_out,
                                    std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (::OpenProcessToken(::GetCurrentProcess(),
                         TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY |
                             TOKEN_ADJUST_DEFAULT,
                         base.put()) == FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::vector<uint8_t> admin_sid;
  if (!MakeWellKnownSidBytes(WinBuiltinAdministratorsSid, &admin_sid)) {
    *error_out = "CreateWellKnownSid(Administrators) failed";
    return false;
  }
  SID_AND_ATTRIBUTES deny_sids[1] = {{admin_sid.data(), 0}};
  HANDLE raw = nullptr;
  if (::CreateRestrictedToken(base.get(), DISABLE_MAX_PRIVILEGE,
                              /*DisableSidCount=*/1, deny_sids,
                              /*DeletePrivilegeCount=*/0, nullptr,
                              /*RestrictedSidCount=*/0, nullptr,
                              &raw) == FALSE) {
    *error_out = "CreateRestrictedToken(filtered) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle filtered(raw);
  if (il_sid_str != nullptr &&
      !SetTokenIntegritySid(filtered.get(), il_sid_str, error_out)) {
    return false;
  }
  *token_out = std::move(filtered);
  return true;
}

// Creates a launchable primary token (with TOKEN_ASSIGN_PRIMARY) carrying
// restricting SIDs {BA, WD, BU, RC, self} while retaining
// BUILTIN\Administrators and SeImpersonatePrivilege. Pass flags=0 for a
// standard restricted token or WRITE_RESTRICTED for a write-restricted token;
// both carry restricting SIDs and are rejected as sandboxed callers.
bool CreateRestrictedPrimaryToken(DWORD flags,
                                  fstest::core::UniqueHandle *token_out,
                                  std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (::OpenProcessToken(::GetCurrentProcess(),
                         TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY,
                         base.put()) == FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  constexpr std::array<WELL_KNOWN_SID_TYPE, 4> kKinds = {
      WinBuiltinAdministratorsSid,
      WinWorldSid,
      WinBuiltinUsersSid,
      WinRestrictedCodeSid,
  };
  std::vector<std::vector<uint8_t>> sids;
  for (const WELL_KNOWN_SID_TYPE kind : kKinds) {
    std::vector<uint8_t> sid;
    if (!MakeWellKnownSidBytes(kind, &sid)) {
      *error_out = "CreateWellKnownSid failed";
      return false;
    }
    sids.push_back(std::move(sid));
  }
  std::vector<uint8_t> self_sid;
  if (!QueryTokenUserSidBytes(base.get(), &self_sid)) {
    *error_out = "QueryTokenUserSidBytes failed";
    return false;
  }
  sids.push_back(std::move(self_sid));
  std::vector<SID_AND_ATTRIBUTES> restrict_sids;
  restrict_sids.reserve(sids.size());
  for (auto &sid : sids) {
    restrict_sids.push_back({sid.data(), 0});
  }
  HANDLE raw = nullptr;
  if (::CreateRestrictedToken(base.get(), flags,
                              /*DisableSidCount=*/0, nullptr,
                              /*DeletePrivilegeCount=*/0, nullptr,
                              static_cast<DWORD>(restrict_sids.size()),
                              restrict_sids.data(), &raw) == FALSE) {
    *error_out = "CreateRestrictedToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  token_out->reset(raw);
  return true;
}

bool DuplicateCurrentProcessToken(TOKEN_TYPE type,
                                  SECURITY_IMPERSONATION_LEVEL level,
                                  ACCESS_MASK access,
                                  fstest::core::UniqueHandle *token_out,
                                  std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY,
                         base.put()) == FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  HANDLE raw = nullptr;
  if (::DuplicateTokenEx(base.get(), access, nullptr, level, type, &raw) ==
      FALSE) {
    *error_out = "DuplicateTokenEx failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  token_out->reset(raw);
  return true;
}

bool HasDenyOnlyGroup(HANDLE token, const std::vector<uint8_t> &target_sid) {
  std::vector<uint8_t> buf;
  if (!QueryTokenInfoBuffer(token, TokenGroups,
                            static_cast<DWORD>(sizeof(DWORD)),
                            static_cast<DWORD>(sizeof(TOKEN_GROUPS)), &buf)) {
    return false;
  }
  const auto *groups = reinterpret_cast<const TOKEN_GROUPS *>(buf.data());
  for (DWORD i = 0; i < groups->GroupCount; ++i) {
    const SID_AND_ATTRIBUTES &entry = groups->Groups[i];
    if (entry.Sid != nullptr &&
        ::EqualSid(entry.Sid, const_cast<uint8_t *>(target_sid.data())) !=
            FALSE) {
      return (entry.Attributes & SE_GROUP_USE_FOR_DENY_ONLY) != 0 &&
             (entry.Attributes & SE_GROUP_ENABLED) == 0;
    }
  }
  return false;
}

bool CheckDuplicateHandleWideningDenied(HANDLE token,
                                        const std::vector<ACCESS_MASK> &masks,
                                        std::string *detail_out) {
  const HANDLE self = ::GetCurrentProcess();
  for (const ACCESS_MASK mask : masks) {
    HANDLE wide = nullptr;
    ::SetLastError(ERROR_SUCCESS);
    if (::DuplicateHandle(self, token, self, &wide, mask,
                          /*bInheritHandle=*/FALSE, 0) != FALSE) {
      ::CloseHandle(wide);
      char buf[64] = {};
      std::snprintf(buf, sizeof(buf), "DuplicateHandle widened to 0x%08lX",
                    mask);
      *detail_out = buf;
      return false;
    }
    const DWORD err = ::GetLastError();
    if (err != ERROR_ACCESS_DENIED) {
      char buf[96] = {};
      std::snprintf(buf, sizeof(buf),
                    "DuplicateHandle(0x%08lX) unexpected err=%lu", mask, err);
      *detail_out = buf;
      return false;
    }
  }
  HANDLE same = nullptr;
  if (::DuplicateHandle(self, token, self, &same, 0, /*bInheritHandle=*/FALSE,
                        DUPLICATE_SAME_ACCESS) == FALSE) {
    *detail_out = "DuplicateHandle(DUPLICATE_SAME_ACCESS) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  ::CloseHandle(same);
  return true;
}

// Verifies a restricted-tier SecurityIdentification token (TOKEN_QUERY |
// TOKEN_QUERY_SOURCE) supports read-only identity and ACL APIs directly while
// rejecting DuplicateTokenEx and DuplicateHandle widening.
bool VerifyIdentificationTokenUsable(HANDLE token, std::string *detail_out) {
  TOKEN_SOURCE source{};
  DWORD returned = 0;
  if (::GetTokenInformation(token, TokenSource, &source, sizeof(source),
                            &returned) == FALSE) {
    *detail_out = "GetTokenInformation(TokenSource) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::vector<uint8_t> user_sid;
  if (!QueryTokenUserSidBytes(token, &user_sid)) {
    *detail_out = "QueryTokenUserSidBytes failed";
    return false;
  }

  HANDLE dup = nullptr;
  ::SetLastError(ERROR_SUCCESS);
  if (::DuplicateTokenEx(token, TOKEN_QUERY, nullptr, SecurityIdentification,
                         TokenImpersonation, &dup) != FALSE) {
    ::CloseHandle(dup);
    *detail_out = "DuplicateTokenEx unexpectedly succeeded";
    return false;
  }
  if (::GetLastError() != ERROR_ACCESS_DENIED) {
    *detail_out = "DuplicateTokenEx err=" + std::to_string(::GetLastError());
    return false;
  }
  std::vector<ACCESS_MASK> denied_masks = {TOKEN_IMPERSONATE, TOKEN_DUPLICATE,
                                           TOKEN_ADJUST_PRIVILEGES,
                                           TOKEN_ALL_ACCESS};
  if (!IsCurrentProcessSystem()) {
    denied_masks.push_back(READ_CONTROL);
    denied_masks.push_back(WRITE_DAC);
  }
  if (!CheckDuplicateHandleWideningDenied(token, denied_masks, detail_out)) {
    return false;
  }

  GENERIC_MAPPING mapping = {FILE_GENERIC_READ, FILE_GENERIC_WRITE,
                             FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
  auto allow_sd =
      fstest::core::SddlToSecurityDescriptor(L"O:SYG:SYD:P(A;;FA;;;WD)");
  auto deny_sd =
      fstest::core::SddlToSecurityDescriptor(L"O:SYG:SYD:P(D;;FA;;;WD)");
  if (!allow_sd.ok() || !deny_sd.ok()) {
    *detail_out = "SddlToSecurityDescriptor failed";
    return false;
  }
  PRIVILEGE_SET ps{};
  DWORD ps_len = sizeof(ps);
  ACCESS_MASK granted = 0;
  BOOL allowed = FALSE;
  if (::AccessCheck(allow_sd.value->get(), token, FILE_READ_DATA, &mapping, &ps,
                    &ps_len, &granted, &allowed) == FALSE ||
      allowed == FALSE) {
    *detail_out = "AccessCheck(allow) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  ps_len = sizeof(ps);
  if (::AccessCheck(deny_sd.value->get(), token, FILE_READ_DATA, &mapping, &ps,
                    &ps_len, &granted, &allowed) == FALSE ||
      allowed != FALSE) {
    *detail_out = "AccessCheck(deny) did not deny";
    return false;
  }

  LUID change_notify{};
  if (::LookupPrivilegeValueW(nullptr, SE_CHANGE_NOTIFY_NAME, &change_notify) ==
      FALSE) {
    *detail_out = "LookupPrivilegeValueW(SeChangeNotify) failed";
    return false;
  }
  PRIVILEGE_SET check_ps{};
  check_ps.PrivilegeCount = 1;
  check_ps.Control = PRIVILEGE_SET_ALL_NECESSARY;
  check_ps.Privilege[0].Luid = change_notify;
  BOOL held = FALSE;
  if (::PrivilegeCheck(token, &check_ps, &held) == FALSE) {
    *detail_out = "PrivilegeCheck failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (held == FALSE) {
    *detail_out = "PrivilegeCheck(SeChangeNotifyPrivilege) returned FALSE";
    return false;
  }

  std::vector<uint8_t> world_sid;
  BOOL is_member = FALSE;
  if (!MakeWellKnownSidBytes(WinWorldSid, &world_sid) ||
      ::CheckTokenMembership(token, world_sid.data(), &is_member) == FALSE ||
      is_member == FALSE) {
    *detail_out = "CheckTokenMembership(Everyone) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }

  auto parent_sd = fstest::core::SddlToSecurityDescriptor(
      L"O:SYG:SYD:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;WD)");
  if (!parent_sd.ok()) {
    *detail_out = "SddlToSecurityDescriptor(parent) failed";
    return false;
  }
  PSECURITY_DESCRIPTOR child_sd = nullptr;
  if (::CreatePrivateObjectSecurityEx(
          parent_sd.value->get(), nullptr, &child_sd, nullptr,
          /*IsContainerObject=*/FALSE,
          SEF_AVOID_PRIVILEGE_CHECK | SEF_DACL_AUTO_INHERIT, token,
          &mapping) == FALSE) {
    *detail_out = "CreatePrivateObjectSecurityEx failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const BOOL set_ok = ::SetPrivateObjectSecurityEx(
      DACL_SECURITY_INFORMATION, allow_sd.value->get(), &child_sd,
      SEF_AVOID_PRIVILEGE_CHECK | SEF_AVOID_OWNER_CHECK, &mapping, token);
  const DWORD set_err = ::GetLastError();
  ::DestroyPrivateObjectSecurity(&child_sd);
  if (set_ok == FALSE) {
    *detail_out = "SetPrivateObjectSecurityEx failed: " +
                  fstest::core::FormatWin32Error(set_err);
    return false;
  }
  return true;
}

bool VerifyOpenThreadTokenDenied(ACCESS_MASK mask, BOOL open_as_self,
                                 std::string *detail_out) {
  HANDLE h = nullptr;
  ::SetLastError(ERROR_SUCCESS);
  if (::OpenThreadToken(::GetCurrentThread(), mask, open_as_self, &h) !=
      FALSE) {
    ::CloseHandle(h);
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf),
                  "OpenThreadToken(0x%08lX, self=%d) unexpectedly succeeded",
                  mask, open_as_self);
    *detail_out = buf;
    return false;
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_ACCESS_DENIED) {
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf), "OpenThreadToken(0x%08lX, self=%d) err=%lu",
                  mask, open_as_self, err);
    *detail_out = buf;
    return false;
  }
  return true;
}

bool VerifyOpenThreadTokenForMode(bool as_self, bool caller_is_system,
                                  std::string *detail_out) {
  const BOOL open_as_self = static_cast<BOOL>(as_self);
  HANDLE q_raw = nullptr;
  if (::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY | TOKEN_QUERY_SOURCE,
                        open_as_self, &q_raw) == FALSE) {
    *detail_out = "OpenThreadToken(QUERY) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle q(q_raw);
  if (as_self) {
    // Guard against SetThreadToken silently degrading an unprivileged host
    // thread to SecurityIdentification while still returning TRUE.
    SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
    DWORD returned = 0;
    if (::GetTokenInformation(q.get(), TokenImpersonationLevel, &level,
                              sizeof(level), &returned) == FALSE) {
      *detail_out = "GetTokenInformation(TokenImpersonationLevel) failed: " +
                    fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    if (level != SecurityImpersonation) {
      *detail_out = "Thread impersonation silently degraded to level " +
                    std::to_string(static_cast<int>(level));
      return false;
    }
  }
  q.reset();
  if (!VerifyOpenThreadTokenDenied(TOKEN_ADJUST_PRIVILEGES, open_as_self,
                                   detail_out) ||
      !VerifyOpenThreadTokenDenied(TOKEN_ASSIGN_PRIMARY, open_as_self,
                                   detail_out)) {
    return false;
  }
  return caller_is_system ||
         VerifyOpenThreadTokenDenied(WRITE_DAC, open_as_self, detail_out);
}

// Verifies OpenThreadToken on an allowed-tier token while impersonating it,
// including the MAXIMUM_ALLOWED + OpenAsSelf=TRUE save/restore sequence used by
// nested .NET WindowsIdentity.RunImpersonated calls.
bool VerifyAllowedTokenThreadDacl(HANDLE token, bool caller_is_system,
                                  bool expect_imp_denied_as_client,
                                  std::string *detail_out) {
  ScopedThreadImpersonation imp;
  if (!imp.Impersonate(token, detail_out)) {
    return false;
  }
  for (const bool as_self : {true, false}) {
    if (!VerifyOpenThreadTokenForMode(as_self, caller_is_system, detail_out)) {
      return false;
    }
  }
  if (expect_imp_denied_as_client &&
      !VerifyOpenThreadTokenDenied(TOKEN_IMPERSONATE, /*open_as_self=*/FALSE,
                                   detail_out)) {
    return false;
  }

  HANDLE max_raw = nullptr;
  if (::OpenThreadToken(::GetCurrentThread(), MAXIMUM_ALLOWED,
                        /*OpenAsSelf=*/TRUE, &max_raw) == FALSE) {
    *detail_out = "OpenThreadToken(MAXIMUM_ALLOWED, TRUE) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle max_tok(max_raw);
  const auto ga = QueryObjectGrantedAccess(max_tok.get());
  if (!ga.ok()) {
    *detail_out = "QueryObjectGrantedAccess(max_tok) failed";
    return false;
  }
  if (!caller_is_system && *ga.value != kAllowedRequestorTokenRights) {
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf),
                  "OpenThreadToken(MAXIMUM_ALLOWED) granted 0x%08lX",
                  *ga.value);
    *detail_out = buf;
    return false;
  }
  imp.Revert();
  if (::ImpersonateLoggedOnUser(max_tok.get()) == FALSE) {
    *detail_out = "Re-impersonate from MAXIMUM_ALLOWED handle failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (::RevertToSelf() == FALSE) {
    *detail_out = "RevertToSelf after re-impersonate failed";
    return false;
  }
  return true;
}

bool VerifyTokenOwnedBySystem(HANDLE token, std::string *detail_out) {
  constexpr SECURITY_INFORMATION kInfo =
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION;
  DWORD needed = 0;
  ::GetKernelObjectSecurity(token, kInfo, nullptr, 0, &needed);
  if (needed == 0) {
    *detail_out = "GetKernelObjectSecurity(size) failed";
    return false;
  }
  std::vector<uint8_t> buf(needed, 0u);
  if (::GetKernelObjectSecurity(token, kInfo, buf.data(), needed, &needed) ==
      FALSE) {
    *detail_out = "GetKernelObjectSecurity failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  PSID owner = nullptr;
  PSID group = nullptr;
  BOOL defaulted = FALSE;
  std::vector<uint8_t> sys_sid;
  if (!MakeWellKnownSidBytes(WinLocalSystemSid, &sys_sid) ||
      ::GetSecurityDescriptorOwner(buf.data(), &owner, &defaulted) == FALSE ||
      ::GetSecurityDescriptorGroup(buf.data(), &group, &defaulted) == FALSE ||
      owner == nullptr || group == nullptr) {
    *detail_out = "GetSecurityDescriptorOwner/Group failed";
    return false;
  }
  if (::EqualSid(owner, sys_sid.data()) == FALSE ||
      ::EqualSid(group, sys_sid.data()) == FALSE) {
    *detail_out = "Duplicate token owner/group is not LocalSystem";
    return false;
  }
  return true;
}

bool VerifyEffectiveOnlyStripped(HANDLE token, const LUID &disabled_luid,
                                 std::string *detail_out) {
  std::vector<LUID_AND_ATTRIBUTES> privs;
  if (!QueryTokenPrivilegesList(token, &privs)) {
    *detail_out = "QueryTokenPrivilegesList failed";
    return false;
  }
  for (const auto &p : privs) {
    if ((p.Attributes & SE_PRIVILEGE_ENABLED) == 0) {
      *detail_out = "Returned token retained a disabled privilege";
      return false;
    }
    if (LuidEqual(p.Luid, disabled_luid)) {
      *detail_out = "Returned token retained explicitly disabled privilege";
      return false;
    }
  }
  HANDLE dup_raw = nullptr;
  if (::DuplicateTokenEx(token, TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, nullptr,
                         SecurityImpersonation, TokenImpersonation,
                         &dup_raw) == FALSE) {
    *detail_out = "DuplicateTokenEx(TOKEN_ADJUST_PRIVILEGES) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle dup(dup_raw);
  TOKEN_PRIVILEGES tp{};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Luid = disabled_luid;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::AdjustTokenPrivileges(dup.get(), FALSE, &tp, sizeof(tp),
                                          nullptr, nullptr);
  const DWORD err = ::GetLastError();
  if (ok != FALSE && err == ERROR_SUCCESS) {
    *detail_out = "Stripped privilege could be re-enabled on duplicate";
    return false;
  }
  if (err != ERROR_NOT_ALL_ASSIGNED) {
    *detail_out =
        "AdjustTokenPrivileges expected ERROR_NOT_ALL_ASSIGNED, got " +
        std::to_string(err);
    return false;
  }
  return true;
}

TEST(IoctlSecurityAndBoundsSuite, RequestorTokenSnapshotAndSdHardening) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"TokenSnapVol");
  fs->SeedFile(L"\\snap_priv.bin", {'p'});
  fs->SeedFile(L"\\snap_deny.bin", {'d'});

  fstest::core::UniqueHandle self_tok;
  ASSERT_NE(
      ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, self_tok.put()),
      FALSE);
  std::vector<uint8_t> self_sid;
  std::vector<uint8_t> self_owner_sid;
  std::vector<uint8_t> sys_sid;
  std::vector<uint8_t> admin_sid;
  ASSERT_TRUE(QueryTokenUserSidBytes(self_tok.get(), &self_sid));
  ASSERT_TRUE(QueryTokenOwnerSidBytes(self_tok.get(), &self_owner_sid));
  ASSERT_TRUE(MakeWellKnownSidBytes(WinLocalSystemSid, &sys_sid));
  ASSERT_TRUE(MakeWellKnownSidBytes(WinBuiltinAdministratorsSid, &admin_sid));
  const bool self_is_system = SidBytesEqual(self_sid, sys_sid);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // 1. EffectiveOnly strips disabled SeBackupPrivilege, snapshot isolates from
  //    post-open AdjustTokenPrivileges, SD is SYSTEM-owned, and widening fails.
  fstest::core::UniqueHandle opener_imp;
  ASSERT_TRUE(DuplicateCurrentProcessToken(
      TokenImpersonation, SecurityImpersonation,
      TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES |
          TOKEN_DUPLICATE,
      &opener_imp, &error))
      << error;
  ASSERT_TRUE(SetTokenPrivilegeState(opener_imp.get(), SE_BACKUP_NAME,
                                     /*enable=*/false, &error))
      << error;
  LUID backup_luid{};
  ASSERT_NE(::LookupPrivilegeValueW(nullptr, SE_BACKUP_NAME, &backup_luid),
            FALSE);
  LUID opener_token_id{};
  ASSERT_TRUE(QueryTokenId(opener_imp.get(), &opener_token_id, nullptr));

  auto probe = std::make_shared<TokenProbeResult>();
  auto saved_dup = std::make_shared<fstest::core::UniqueHandle>();
  auto check_err = std::make_shared<std::string>();
  auto check_ok = std::make_shared<std::atomic<bool>>(false);
  const std::wstring priv_target = mount.Path(L"snap_priv.bin");
  CaptureRequestorTokenOnCreate(
      fs, L"\\SNAP_PRIV.BIN",
      [&] {
        RunImpersonatedCheck("snap_priv_opener", opener_imp.get(),
                             /*is_primary=*/false, timeout_ms,
                             [priv_target](std::string *detail_out) {
                               return OpenProbeReadOnly(priv_target,
                                                        detail_out);
                             });
      },
      probe,
      [opener_token_id, backup_luid, self_is_system, saved_dup, check_err,
       check_ok](HANDLE token) {
        std::string detail;
        LUID dup_id{};
        if (!QueryTokenId(token, &dup_id, nullptr) ||
            LuidEqual(dup_id, opener_token_id)) {
          *check_err = "Returned token matches live opener TokenId";
          return;
        }
        std::vector<ACCESS_MASK> denied_masks = {TOKEN_ADJUST_PRIVILEGES,
                                                 TOKEN_ASSIGN_PRIMARY,
                                                 WRITE_OWNER, TOKEN_ALL_ACCESS};
        if (!self_is_system) {
          denied_masks.push_back(WRITE_DAC);
        }
        if (!VerifyEffectiveOnlyStripped(token, backup_luid, &detail) ||
            !VerifyTokenOwnedBySystem(token, &detail) ||
            !CheckDuplicateHandleWideningDenied(token, denied_masks, &detail) ||
            !VerifyAllowedTokenThreadDacl(token, self_is_system,
                                          /*expect_imp_denied_as_client=*/false,
                                          &detail)) {
          *check_err = detail;
          return;
        }
        HANDLE deleg = nullptr;
        ::SetLastError(ERROR_SUCCESS);
        if (::DuplicateTokenEx(token, TOKEN_QUERY, nullptr, SecurityDelegation,
                               TokenImpersonation, &deleg) != FALSE) {
          ::CloseHandle(deleg);
          *check_err = "DuplicateTokenEx upgraded to SecurityDelegation";
          return;
        }
        if (::GetLastError() != ERROR_BAD_IMPERSONATION_LEVEL) {
          *check_err =
              "SecurityDelegation err=" + std::to_string(::GetLastError());
          return;
        }
        HANDLE kept = nullptr;
        if (::DuplicateHandle(::GetCurrentProcess(), token,
                              ::GetCurrentProcess(), &kept, 0, FALSE,
                              DUPLICATE_SAME_ACCESS) == FALSE) {
          *check_err = "DuplicateHandle(keep) failed";
          return;
        }
        saved_dup->reset(kept);
        check_ok->store(true, std::memory_order_release);
      });
  ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  ASSERT_TRUE(check_ok->load(std::memory_order_acquire)) << *check_err;

  // Enabling SeBackupPrivilege on the opener's token after capture must not
  // appear in the retained snapshot.
  ASSERT_TRUE(SetTokenPrivilegeState(opener_imp.get(), SE_BACKUP_NAME,
                                     /*enable=*/true, &error))
      << error;
  std::vector<LUID_AND_ATTRIBUTES> after_privs;
  ASSERT_TRUE(QueryTokenPrivilegesList(saved_dup->get(), &after_privs));
  for (const auto &p : after_privs) {
    EXPECT_FALSE(LuidEqual(p.Luid, backup_luid));
  }

  // 2. Deny-only groups (BUILTIN\Administrators on filtered admin) survive
  //    EffectiveOnly = TRUE, and OpenThreadToken(TOKEN_IMPERSONATE, FALSE) is
  //    denied when requestor TokenUser differs from caller TokenOwner.
  fstest::core::UniqueHandle filtered;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;
  std::vector<uint8_t> filtered_sid;
  ASSERT_TRUE(QueryTokenUserSidBytes(filtered.get(), &filtered_sid));
  const bool expect_client_imp_denied =
      !SidBytesEqual(filtered_sid, self_owner_sid);
  auto deny_probe = std::make_shared<TokenProbeResult>();
  auto deny_ok = std::make_shared<std::atomic<bool>>(false);
  auto deny_err = std::make_shared<std::string>();
  const std::wstring deny_target = mount.Path(L"snap_deny.bin");
  CaptureRequestorTokenOnCreate(
      fs, L"\\SNAP_DENY.BIN",
      [&] {
        RunImpersonatedCheck("snap_deny_opener", filtered.get(),
                             /*is_primary=*/true, timeout_ms,
                             [deny_target](std::string *detail_out) {
                               return OpenProbeReadOnly(deny_target,
                                                        detail_out);
                             });
      },
      deny_probe,
      [admin_sid, self_is_system, expect_client_imp_denied, deny_ok,
       deny_err](HANDLE token) {
        if (!HasDenyOnlyGroup(token, admin_sid)) {
          *deny_err = "Deny-only BUILTIN\\Administrators was not preserved";
          return;
        }
        std::string detail;
        if (!VerifyAllowedTokenThreadDacl(token, self_is_system,
                                          expect_client_imp_denied, &detail)) {
          *deny_err = detail;
          return;
        }
        deny_ok->store(true, std::memory_order_release);
      });
  ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*deny_probe));
  EXPECT_TRUE(deny_ok->load(std::memory_order_acquire)) << *deny_err;

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

NTSTATUS OpenNtPathWithQos(std::wstring_view nt_path, ACCESS_MASK access,
                           SECURITY_QUALITY_OF_SERVICE *qos,
                           fstest::core::UniqueHandle *handle_out) {
  const auto &ntdll = fstest::core::Ntdll();
  std::wstring storage(nt_path);
  fstest::nt::UnicodeString us =
      fstest::nt::MakeUnicodeString(storage.data(), storage.size());
  fstest::nt::ObjectAttributes oa =
      fstest::nt::MakeObjectAttributes(&us, fstest::nt::kObjCaseInsensitive);
  oa.security_quality_of_service = qos;
  fstest::nt::IoStatusBlock iosb{};
  HANDLE raw = nullptr;
  const NTSTATUS st = ntdll.NtCreateFile(
      &raw, access, &oa, &iosb, nullptr, FILE_ATTRIBUTE_NORMAL, kShareAll,
      fstest::nt::kFileOpen, FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
  if (fstest::nt::NtSuccess(st) && handle_out != nullptr) {
    handle_out->reset(raw);
  } else if (fstest::nt::NtSuccess(st)) {
    ::CloseHandle(raw);
  }
  return st;
}

void RunOpenNoRecallAndThreadLevelMatrix(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    DWORD timeout_ms) {
  static_assert(FILE_FLAG_OPEN_NO_RECALL ==
                (SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS));
  auto open_win32 = [&](const wchar_t *name, DWORD flags) {
    const std::wstring path = mount.Path(name);
    fstest::core::UniqueHandle h(
        ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | flags, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  };

  // Like NTFS, DokanGetAccessToken ignores IO_SECURITY_CONTEXT.SecurityQos so
  // FILE_FLAG_OPEN_NO_RECALL (bit-identical to SECURITY_SQOS_PRESENT |
  // SECURITY_ANONYMOUS) continues to yield a usable token for eligible hosts.
  struct OpenFlagCase {
    const wchar_t *name;
    const wchar_t *key;
    DWORD flags;
  };
  constexpr std::array<OpenFlagCase, 5> kOpenFlagCases = {{
      {L"qos_default.bin", L"\\QOS_DEFAULT.BIN", 0u},
      {L"qos_no_recall.bin", L"\\QOS_NO_RECALL.BIN", FILE_FLAG_OPEN_NO_RECALL},
      {L"qos_id.bin", L"\\QOS_ID.BIN",
       SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION},
      {L"qos_imp.bin", L"\\QOS_IMP.BIN",
       SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION},
      {L"qos_deleg.bin", L"\\QOS_DELEG.BIN",
       SECURITY_SQOS_PRESENT | SECURITY_DELEGATION},
  }};
  for (const OpenFlagCase &tc : kOpenFlagCases) {
    SCOPED_TRACE(fstest::core::WideToUtf8(tc.name));
    auto probe = std::make_shared<TokenProbeResult>();
    CaptureRequestorTokenOnCreate(
        fs, tc.key, [&] { open_win32(tc.name, tc.flags); }, probe);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  }

  // Native NtCreateFile with SecurityQos (including Length == 0) is likewise
  // not restricted on SecurityQos and stays capped at SecurityImpersonation.
  {
    const std::wstring nt_anon =
        fstest::core::VerbatimToNtPath(mount.Path(L"qos_len0_anon.bin"));
    auto probe = std::make_shared<TokenProbeResult>();
    CaptureRequestorTokenOnCreate(
        fs, L"\\QOS_LEN0_ANON.BIN",
        [&] {
          SECURITY_QUALITY_OF_SERVICE qos{};
          qos.Length = 0;
          qos.ImpersonationLevel = SecurityAnonymous;
          const NTSTATUS st = OpenNtPathWithQos(
              nt_anon, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &qos, nullptr);
          ASSERT_TRUE(fstest::nt::NtSuccess(st))
              << fstest::core::FormatNtStatus(st);
        },
        probe);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  }

  // Opener impersonating at SecurityDelegation is capped to
  // SecurityImpersonation.
  {
    fstest::core::UniqueHandle deleg_tok;
    std::string err;
    ASSERT_TRUE(DuplicateCurrentProcessToken(
        TokenImpersonation, SecurityDelegation, TOKEN_IMPERSONATE | TOKEN_QUERY,
        &deleg_tok, &err))
        << err;
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"qos_thread_deleg.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\QOS_THREAD_DELEG.BIN",
        [&] {
          RunImpersonatedCheck("delegation_opener", deleg_tok.get(),
                               /*is_primary=*/false, timeout_ms,
                               [target](std::string *detail_out) {
                                 return OpenProbeReadOnly(target, detail_out);
                               });
        },
        probe);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  }

  // Opener impersonating at SecurityIdentification is rejected by the Object /
  // I/O Manager before dispatch (STATUS_ACCESS_DENIED or
  // STATUS_BAD_IMPERSONATION_LEVEL), or fails DokanOpenRequestorToken with
  // ERROR_BAD_IMPERSONATION_LEVEL if dispatched.
  {
    fstest::core::UniqueHandle id_tok;
    std::string err;
    ASSERT_TRUE(CreateIdentificationImpersonationToken(&id_tok, &err)) << err;
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring nt_path =
        fstest::core::VerbatimToNtPath(mount.Path(L"qos_thread_id.bin"));
    auto open_status =
        std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
    CaptureRequestorTokenOnCreate(
        fs, L"\\QOS_THREAD_ID.BIN",
        [&] {
          RunImpersonatedCheck(
              "identification_opener", id_tok.get(), /*is_primary=*/false,
              timeout_ms, [nt_path, open_status](std::string *) {
                const NTSTATUS st = OpenNtPathWithQos(
                    nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, nullptr,
                    nullptr);
                open_status->store(st, std::memory_order_release);
                return true;
              });
        },
        probe);
    if (probe->invoked.load(std::memory_order_acquire)) {
      EXPECT_FALSE(probe->token_valid.load(std::memory_order_acquire));
      EXPECT_EQ(probe->open_err.load(std::memory_order_acquire),
                static_cast<DWORD>(ERROR_BAD_IMPERSONATION_LEVEL));
    } else {
      const NTSTATUS st = open_status->load(std::memory_order_acquire);
      EXPECT_TRUE(st == STATUS_ACCESS_DENIED ||
                  st == STATUS_BAD_IMPERSONATION_LEVEL)
          << fstest::core::FormatNtStatus(st);
    }
  }
}

TEST(IoctlSecurityAndBoundsSuite, RequestorTokenOpenNoRecallAndThreadLevels) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto make_fs = [](const wchar_t *label) {
    auto fs = ControllableFs::Create(label);
    for (const wchar_t *name :
         {L"\\qos_default.bin", L"\\qos_no_recall.bin", L"\\qos_id.bin",
          L"\\qos_imp.bin", L"\\qos_deleg.bin", L"\\qos_len0_anon.bin",
          L"\\qos_thread_deleg.bin", L"\\qos_thread_id.bin"}) {
      fs->SeedFile(name, {'q'});
    }
    return fs;
  };

  for (const bool is_network : {false, true}) {
    SCOPED_TRACE(is_network ? "network_mount" : "disk_mount");
    auto fs = make_fs(is_network ? L"TokenQosNet" : L"TokenQosDisk");
    MountConfig cfg;
    if (is_network) {
      cfg.extra_options = DOKAN_OPTION_NETWORK;
      cfg.unc_name = MakeUniqueUncName(L"tokqos");
    }
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
    ASSERT_NO_FATAL_FAILURE(
        RunOpenNoRecallAndThreadLevelMatrix(fs, mount, timeout_ms));
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

HANDLE OpenRequestorTokenWhileImpersonating(const DOKAN_FILE_INFO *file_info,
                                            HANDLE imp_token,
                                            DWORD *error_out) {
  ScopedThreadImpersonation imp;
  std::string err;
  if (!imp.Impersonate(imp_token, &err)) {
    *error_out = ERROR_INTERNAL_ERROR;
    return INVALID_HANDLE_VALUE;
  }
  ::SetLastError(ERROR_SUCCESS);
  const HANDLE h = GetDokanApi().OpenRequestorToken(file_info);
  *error_out = ::GetLastError();
  return h;
}

TEST(IoctlSecurityAndBoundsSuite,
     RequestorTokenCallerPrivilegeAndWorkerImpersonation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"TokenPrivVol");
  for (const wchar_t *name :
       {L"\\wrk_noimp_self.bin", L"\\wrk_noimp_same.bin",
        L"\\wrk_deny_group.bin", L"\\wrk_noimp_user.bin", L"\\wrk_wr.bin",
        L"\\proc_noimp_hi.bin", L"\\proc_noimp_self.bin",
        L"\\proc_noimp_filt.bin", L"\\proc_noimp_user.bin",
        L"\\wrk_sandbox.bin"}) {
    fs->SeedFile(name, {'x'});
  }

  std::string error;
  auto admin_no_imp = std::make_shared<fstest::core::UniqueHandle>();
  ASSERT_TRUE(DuplicateCurrentProcessToken(
      TokenImpersonation, SecurityImpersonation,
      TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES |
          TOKEN_DUPLICATE,
      admin_no_imp.get(), &error))
      << error;
  ASSERT_TRUE(SetTokenPrivilegeState(admin_no_imp->get(), SE_IMPERSONATE_NAME,
                                     /*enable=*/false, &error))
      << error;
  // Distinct kernel token object so wrk_noimp_same.bin exercises
  // IsSameUserNoMorePrivileged rather than the CallerToken == ReqToken path.
  fstest::core::UniqueHandle admin_no_imp_dup;
  ASSERT_NE(
      ::DuplicateTokenEx(admin_no_imp->get(), TOKEN_IMPERSONATE | TOKEN_QUERY,
                         nullptr, SecurityImpersonation, TokenImpersonation,
                         admin_no_imp_dup.put()),
      FALSE);
  LUID no_imp_id{};
  LUID no_imp_dup_id{};
  ASSERT_TRUE(QueryTokenId(admin_no_imp->get(), &no_imp_id, nullptr));
  ASSERT_TRUE(QueryTokenId(admin_no_imp_dup.get(), &no_imp_dup_id, nullptr));
  ASSERT_FALSE(LuidEqual(no_imp_id, no_imp_dup_id));

  fstest::core::UniqueHandle admin_with_imp;
  ASSERT_TRUE(DuplicateCurrentProcessToken(
      TokenImpersonation, SecurityImpersonation,
      TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES,
      &admin_with_imp, &error))
      << error;
  ASSERT_TRUE(SetTokenPrivilegeState(admin_with_imp.get(), SE_IMPERSONATE_NAME,
                                     /*enable=*/true, &error))
      << error;

  fstest::core::UniqueHandle wr_primary;
  ASSERT_TRUE(
      CreateRestrictedPrimaryToken(WRITE_RESTRICTED, &wr_primary, &error))
      << error;
  auto wr_imp = std::make_shared<fstest::core::UniqueHandle>();
  ASSERT_NE(::DuplicateTokenEx(
                wr_primary.get(), TOKEN_IMPERSONATE | TOKEN_QUERY, nullptr,
                SecurityImpersonation, TokenImpersonation, wr_imp->put()),
            FALSE);

  fstest::core::UniqueHandle filtered;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto open_as_no_imp_worker = [admin_no_imp](const DOKAN_FILE_INFO *fi,
                                              DWORD *err_out) {
    return OpenRequestorTokenWhileImpersonating(fi, admin_no_imp->get(),
                                                err_out);
  };
  auto open_with_proc_imp_disabled = [](const DOKAN_FILE_INFO *fi,
                                        DWORD *err_out) {
    fstest::core::ScopedPrivilege guard(SE_IMPERSONATE_NAME, /*enable=*/false);
    if (!guard.active()) {
      *err_out =
          guard.error() != ERROR_SUCCESS ? guard.error() : ERROR_INTERNAL_ERROR;
      return INVALID_HANDLE_VALUE;
    }
    ::SetLastError(ERROR_SUCCESS);
    const HANDLE h = GetDokanApi().OpenRequestorToken(fi);
    *err_out = ::GetLastError();
    return h;
  };

  // Worker impersonating admin with SeImpersonatePrivilege disabled gets
  // SecurityIdentification for an opener that still has SeImpersonatePrivilege.
  {
    auto probe = std::make_shared<TokenProbeResult>();
    auto id_ok = std::make_shared<std::atomic<bool>>(false);
    auto id_err = std::make_shared<std::string>();
    const std::wstring target = mount.Path(L"wrk_noimp_self.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\WRK_NOIMP_SELF.BIN",
        [&] {
          RunImpersonatedCheck("opener_with_imp", admin_with_imp.get(),
                               /*is_primary=*/false, timeout_ms,
                               [target](std::string *d) {
                                 return OpenProbeReadOnly(target, d);
                               });
        },
        probe,
        [id_ok, id_err](HANDLE token) {
          std::string detail;
          if (VerifyIdentificationTokenUsable(token, &detail)) {
            id_ok->store(true, std::memory_order_release);
          } else {
            *id_err = detail;
          }
        },
        open_as_no_imp_worker);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenRestrictedValid(*probe));
    EXPECT_TRUE(id_ok->load(std::memory_order_acquire)) << *id_err;
  }

  // Same worker calling for a distinct opener token with matching (disabled)
  // privileges gets SecurityImpersonation via the same-user branch.
  {
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"wrk_noimp_same.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\WRK_NOIMP_SAME.BIN",
        [&] {
          RunImpersonatedCheck("opener_no_imp", admin_no_imp_dup.get(),
                               /*is_primary=*/false, timeout_ms,
                               [target](std::string *d) {
                                 return OpenProbeReadOnly(target, d);
                               });
        },
        probe, {}, open_as_no_imp_worker);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  }

  // Worker with a non-admin group (BUILTIN\Users) disabled as deny-only is
  // downgraded when the opener still has that group enabled, isolating the
  // group-compatibility check from SeTokenIsAdmin and privilege checks.
  {
    std::vector<uint8_t> users_sid;
    BOOL is_users_member = FALSE;
    ASSERT_TRUE(MakeWellKnownSidBytes(WinBuiltinUsersSid, &users_sid));
    ASSERT_NE(::CheckTokenMembership(admin_no_imp->get(), users_sid.data(),
                                     &is_users_member),
              FALSE);
    if (is_users_member != FALSE) {
      SID_AND_ATTRIBUTES deny_users[1] = {{users_sid.data(), 0}};
      HANDLE raw_no_users = nullptr;
      ASSERT_NE(::CreateRestrictedToken(admin_no_imp->get(), /*Flags=*/0,
                                        /*DisableSidCount=*/1, deny_users,
                                        /*DeletePrivilegeCount=*/0, nullptr,
                                        /*RestrictedSidCount=*/0, nullptr,
                                        &raw_no_users),
                FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      auto wrk_no_users =
          std::make_shared<fstest::core::UniqueHandle>(raw_no_users);
      auto probe = std::make_shared<TokenProbeResult>();
      const std::wstring target = mount.Path(L"wrk_deny_group.bin");
      CaptureRequestorTokenOnCreate(
          fs, L"\\WRK_DENY_GROUP.BIN",
          [&] {
            RunImpersonatedCheck("opener_with_users", admin_no_imp_dup.get(),
                                 /*is_primary=*/false, timeout_ms,
                                 [target](std::string *d) {
                                   return OpenProbeReadOnly(target, d);
                                 });
          },
          probe, {},
          [wrk_no_users](const DOKAN_FILE_INFO *fi, DWORD *err_out) {
            return OpenRequestorTokenWhileImpersonating(fi, wrk_no_users->get(),
                                                        err_out);
          });
      ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenRestrictedValid(*probe));
    }
  }

  // Write-restricted worker token is rejected as sandboxed
  // (ERROR_ACCESS_DENIED) even though it retains SeImpersonatePrivilege and
  // BUILTIN\Administrators.
  {
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"wrk_wr.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\WRK_WR.BIN",
        [&] {
          std::string d;
          ASSERT_TRUE(OpenProbeReadOnly(target, &d)) << d;
        },
        probe, {},
        [wr_imp](const DOKAN_FILE_INFO *fi, DWORD *err_out) {
          return OpenRequestorTokenWhileImpersonating(fi, wr_imp->get(),
                                                      err_out);
        });
    ASSERT_TRUE(probe->invoked.load(std::memory_order_acquire));
    EXPECT_FALSE(probe->token_valid.load(std::memory_order_acquire));
    EXPECT_EQ(probe->open_err.load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_ACCESS_DENIED));
  }

  // Process primary token with SeImpersonatePrivilege disabled:
  // (a) distinct opener with SeImpersonatePrivilege enabled -> restricted.
  {
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"proc_noimp_hi.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\PROC_NOIMP_HI.BIN",
        [&] {
          RunImpersonatedCheck("proc_noimp_hi", admin_with_imp.get(),
                               /*is_primary=*/false, timeout_ms,
                               [target](std::string *d) {
                                 return OpenProbeReadOnly(target, d);
                               });
        },
        probe, {}, open_with_proc_imp_disabled);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenRestrictedValid(*probe));
  }
  // (b) self primary token -> allowed.
  {
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"proc_noimp_self.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\PROC_NOIMP_SELF.BIN",
        [&] {
          std::string d;
          ASSERT_TRUE(OpenProbeReadOnly(target, &d)) << d;
        },
        probe, {}, open_with_proc_imp_disabled);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  }
  // (c) same-user filtered-admin opener (fewer privileges) -> allowed.
  {
    auto probe = std::make_shared<TokenProbeResult>();
    const std::wstring target = mount.Path(L"proc_noimp_filt.bin");
    CaptureRequestorTokenOnCreate(
        fs, L"\\PROC_NOIMP_FILT.BIN",
        [&] {
          RunImpersonatedCheck("proc_noimp_filt", filtered.get(),
                               /*is_primary=*/true, timeout_ms,
                               [target](std::string *d) {
                                 return OpenProbeReadOnly(target, d);
                               });
        },
        probe, {}, open_with_proc_imp_disabled);
    ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
  }

  // (d) cross-user opener with SeImpersonatePrivilege disabled on worker or
  //     process -> restricted.
  const TestConfig &cfg = GetTestConfig();
  if (!cfg.unprivileged_user.empty()) {
    std::wstring password;
    ScopedWstringScrub wipe{&password};
    ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password));
    fstest::core::UniqueHandle user_tok;
    ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                           &user_tok, &error))
        << error;
    for (const bool on_worker : {true, false}) {
      auto probe = std::make_shared<TokenProbeResult>();
      const wchar_t *name =
          on_worker ? L"wrk_noimp_user.bin" : L"proc_noimp_user.bin";
      const wchar_t *key =
          on_worker ? L"\\WRK_NOIMP_USER.BIN" : L"\\PROC_NOIMP_USER.BIN";
      const std::wstring target = mount.Path(name);
      CaptureRequestorTokenOnCreate(
          fs, key,
          [&] {
            RunImpersonatedCheck("noimp_cross_user", user_tok.get(),
                                 /*is_primary=*/true, timeout_ms,
                                 [target](std::string *d) {
                                   return OpenProbeReadOnly(target, d);
                                 });
          },
          probe, {},
          on_worker ? std::function<HANDLE(const DOKAN_FILE_INFO *, DWORD *)>(
                          open_as_no_imp_worker)
                    : std::function<HANDLE(const DOKAN_FILE_INFO *, DWORD *)>(
                          open_with_proc_imp_disabled));
      ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenRestrictedValid(*probe));
    }
  }

  // Sandboxed and sub-SecurityImpersonation workers are denied on a live
  // pending IRP_MJ_CREATE.
  ASSERT_NO_FATAL_FAILURE(RunSandboxedTokenMatrix(
      [&](const char *label, HANDLE tok, bool is_primary, bool) {
        SCOPED_TRACE(label);
        auto imp_tok = std::make_shared<fstest::core::UniqueHandle>();
        if (is_primary) {
          ASSERT_NE(::DuplicateTokenEx(tok, TOKEN_IMPERSONATE | TOKEN_QUERY,
                                       nullptr, SecurityImpersonation,
                                       TokenImpersonation, imp_tok->put()),
                    FALSE);
        } else {
          ASSERT_NE(::DuplicateHandle(::GetCurrentProcess(), tok,
                                      ::GetCurrentProcess(), imp_tok->put(), 0,
                                      FALSE, DUPLICATE_SAME_ACCESS),
                    FALSE);
        }
        auto probe = std::make_shared<TokenProbeResult>();
        const std::wstring target = mount.Path(L"wrk_sandbox.bin");
        CaptureRequestorTokenOnCreate(
            fs, L"\\WRK_SANDBOX.BIN",
            [&] {
              std::string d;
              ASSERT_TRUE(OpenProbeReadOnly(target, &d)) << d;
            },
            probe, {},
            [imp_tok](const DOKAN_FILE_INFO *fi, DWORD *err_out) {
              return OpenRequestorTokenWhileImpersonating(fi, imp_tok->get(),
                                                          err_out);
            });
        ASSERT_TRUE(probe->invoked.load(std::memory_order_acquire));
        EXPECT_FALSE(probe->token_valid.load(std::memory_order_acquire));
        EXPECT_EQ(probe->open_err.load(std::memory_order_acquire),
                  static_cast<DWORD>(ERROR_ACCESS_DENIED));
      }));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

std::atomic<std::atomic<LONG> *> g_vdl_call_counter{nullptr};

NTSTATUS DOKAN_CALLBACK StubSetValidDataLength(LPCWSTR, LONGLONG,
                                               const DOKAN_FILE_INFO *) {
  std::atomic<LONG> *counter =
      g_vdl_call_counter.load(std::memory_order_acquire);
  if (counter != nullptr) {
    counter->fetch_add(1, std::memory_order_acq_rel);
  }
  return STATUS_SUCCESS;
}

// Minimal RAII mount wrapper enabling DOKAN_OPERATIONS::SetValidDataLength on
// ControllableFs so tests exercise DokanCaptureManageVolumePrivilege in
// dokan/create.c without modifying the shared harness.
class ScopedVdlMount {
 public:
  ScopedVdlMount() = default;
  ~ScopedVdlMount() {
    std::string ignored;
    static_cast<void>(Unmount(10000, &ignored));
  }
  ScopedVdlMount(const ScopedVdlMount &) = delete;
  ScopedVdlMount &operator=(const ScopedVdlMount &) = delete;

  bool Mount(std::shared_ptr<ControllableFs> fs, const std::wstring &mp,
             ULONG64 options, std::string *error_out) {
    auto state = std::make_unique<State>();
    state->fs = std::move(fs);
    state->mount_point = mp;
    state->ops = state->fs->BuildOperations();
    state->ops.SetValidDataLength = &StubSetValidDataLength;
    state->opts.StructSize = sizeof(state->opts);
    state->opts.Version = DOKAN_VERSION;
    state->opts.Options = options;
    state->opts.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
    state->opts.MountPoint = state->mount_point.c_str();
    state->opts.AllocationUnitSize = 4096;
    state->opts.SectorSize = 512;
    g_vdl_call_counter.store(&state->vdl_calls, std::memory_order_release);

    DOKAN_HANDLE h = nullptr;
    const int rc =
        GetDokanApi().CreateFileSystem(&state->opts, &state->ops, &h);
    if (rc != DOKAN_SUCCESS || h == nullptr) {
      g_vdl_call_counter.store(nullptr, std::memory_order_release);
      *error_out = "DokanCreateFileSystem failed rc=" + std::to_string(rc);
      return false;
    }
    state_ = state.release();
    handle_ = h;
    return true;
  }

  LONG vdl_calls() const noexcept {
    return state_ != nullptr ? state_->vdl_calls.load(std::memory_order_acquire)
                             : 0;
  }

  bool Unmount(DWORD timeout_ms, std::string *error_out) {
    if (handle_ == nullptr) {
      return true;
    }
    state_->fs->DisarmAndReleaseAllHooks();
    static_cast<void>(
        GetDokanApi().RemoveMountPoint(state_->mount_point.c_str()));
    const DWORD wait_rc =
        GetDokanApi().WaitForFileSystemClosed(handle_, timeout_ms);
    if (wait_rc != WAIT_OBJECT_0) {
      *error_out =
          "WaitForFileSystemClosed returned " + std::to_string(wait_rc);
      // Clear the global pointer while intentionally leaking state_ so any
      // in-flight callback that already loaded &state_->vdl_calls stays valid.
      g_vdl_call_counter.store(nullptr, std::memory_order_release);
      MarkMountAbandoned();
      handle_ = nullptr;
      state_ = nullptr;
      return false;
    }
    GetDokanApi().CloseHandle(handle_);
    handle_ = nullptr;
    g_vdl_call_counter.store(nullptr, std::memory_order_release);
    delete state_;
    state_ = nullptr;
    return true;
  }

 private:
  struct State {
    std::shared_ptr<ControllableFs> fs;
    std::wstring mount_point;
    DOKAN_OPTIONS opts{};
    DOKAN_OPERATIONS ops{};
    std::atomic<LONG> vdl_calls{0};
  };
  State *state_ = nullptr;
  DOKAN_HANDLE handle_ = nullptr;
};

enum HostProbeSlot : size_t {
  kHostSlotSelf = 0,
  kHostSlotAdmin,
  kHostSlotFilteredHigh,
  kHostSlotFilteredMed,
  kHostSlotFilteredLow,
  kHostSlotStdUser,
  kHostSlotCount,
};

struct HostProbeRecord {
  LONG invoked;
  LONG token_valid;
  DWORD open_err;
  NTSTATUS query_status;
  ACCESS_MASK granted_access;
  DWORD token_type;
  DWORD imp_level;
  LONG impersonate_ok;
  DWORD impersonate_err;
  LONG id_apis_ok;
  LONG thread_dacl_ok;
  char detail[160];
};

struct RequestorTokenHostShared {
  wchar_t device_nt_path[256];
  LONG vdl_calls;
  char error[256];
  HostProbeRecord slots[kHostSlotCount];
};

constexpr std::array<const wchar_t *, kHostSlotCount> kHostSlotNames = {
    L"probe_self.bin",          L"probe_admin.bin",
    L"probe_filtered_high.bin", L"probe_filtered_med.bin",
    L"probe_filtered_low.bin",  L"probe_std_user.bin",
};

constexpr std::array<const wchar_t *, kHostSlotCount> kHostSlotKeys = {
    L"\\PROBE_SELF.BIN",          L"\\PROBE_ADMIN.BIN",
    L"\\PROBE_FILTERED_HIGH.BIN", L"\\PROBE_FILTERED_MED.BIN",
    L"\\PROBE_FILTERED_LOW.BIN",  L"\\PROBE_STD_USER.BIN",
};

struct MappedViewDeleter {
  void operator()(void *p) const noexcept {
    if (p != nullptr) {
      ::UnmapViewOfFile(p);
    }
  }
};
using UniqueMappedView = std::unique_ptr<void, MappedViewDeleter>;

bool BuildSharedIpcSecurityAttributes(
    const wchar_t *sddl,
    fstest::core::Win32Result<fstest::core::UniqueLocalMem<void>> *sd_out,
    SECURITY_ATTRIBUTES *sa_out, std::string *error_out) {
  *sd_out = fstest::core::SddlToSecurityDescriptor(sddl);
  if (!sd_out->ok()) {
    *error_out = "SddlToSecurityDescriptor(IPC) failed: " +
                 fstest::core::FormatWin32Error(sd_out->error);
    return false;
  }
  sa_out->nLength = sizeof(*sa_out);
  sa_out->lpSecurityDescriptor = sd_out->value->get();
  sa_out->bInheritHandle = FALSE;
  return true;
}

void RecordHostProbe(const DOKAN_FILE_INFO *file_info, bool self_is_system,
                     HostProbeRecord *rec) {
  ::SetLastError(ERROR_SUCCESS);
  HANDLE raw = GetDokanApi().OpenRequestorToken(file_info);
  if (raw == nullptr || raw == INVALID_HANDLE_VALUE) {
    rec->open_err = ::GetLastError();
    return;
  }
  fstest::core::UniqueHandle tok(raw);
  rec->token_valid = 1;
  const auto ga = QueryObjectGrantedAccess(tok.get());
  rec->query_status = ga.status;
  if (ga.ok()) {
    rec->granted_access = *ga.value;
  }
  TOKEN_TYPE tt = TokenPrimary;
  DWORD returned = 0;
  if (::GetTokenInformation(tok.get(), TokenType, &tt, sizeof(tt), &returned) !=
      FALSE) {
    rec->token_type = static_cast<DWORD>(tt);
  }
  SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
  if (tt == TokenImpersonation &&
      ::GetTokenInformation(tok.get(), TokenImpersonationLevel, &level,
                            sizeof(level), &returned) != FALSE) {
    rec->imp_level = static_cast<DWORD>(level);
  }
  ::SetLastError(ERROR_SUCCESS);
  if (::ImpersonateLoggedOnUser(tok.get()) != FALSE) {
    rec->impersonate_ok = 1;
    static_cast<void>(::RevertToSelf());
  } else {
    rec->impersonate_err = ::GetLastError();
  }
  std::string detail;
  if (level == SecurityIdentification) {
    rec->id_apis_ok =
        VerifyIdentificationTokenUsable(tok.get(), &detail) ? 1 : 0;
  } else if (level == SecurityImpersonation && rec->impersonate_ok != 0) {
    rec->thread_dacl_ok = VerifyAllowedTokenThreadDacl(
                              tok.get(), self_is_system,
                              /*expect_imp_denied_as_client=*/false, &detail)
                              ? 1
                              : 0;
  }
  if (!detail.empty()) {
    std::snprintf(rec->detail, sizeof(rec->detail), "%s", detail.c_str());
  }
}

struct HostHelperIpc {
  fstest::core::UniqueHandle ready_ev;
  fstest::core::UniqueHandle stop_ev;
  fstest::core::UniqueHandle shm;
  UniqueMappedView view;
  RequestorTokenHostShared *shared = nullptr;
};

int OpenHostHelperIpc(const std::wstring &ready_name,
                      const std::wstring &stop_name,
                      const std::wstring &shm_name, HostHelperIpc *ipc_out) {
  ipc_out->ready_ev.reset(
      ::OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name.c_str()));
  ipc_out->stop_ev.reset(::OpenEventW(SYNCHRONIZE, FALSE, stop_name.c_str()));
  ipc_out->shm.reset(::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                        shm_name.c_str()));
  if (!ipc_out->ready_ev.valid() || !ipc_out->stop_ev.valid() ||
      !ipc_out->shm.valid()) {
    return 11;
  }
  ipc_out->view.reset(::MapViewOfFile(ipc_out->shm.get(),
                                      FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                      sizeof(RequestorTokenHostShared)));
  if (ipc_out->view == nullptr) {
    return 12;
  }
  ipc_out->shared =
      static_cast<RequestorTokenHostShared *>(ipc_out->view.get());
  return 0;
}

std::shared_ptr<ControllableFs> CreateHostProbeFs() {
  auto fs = ControllableFs::Create(L"TokHostVol");
  for (const wchar_t *name : kHostSlotNames) {
    fs->SeedFile(std::wstring(L"\\") + name, {'h'});
  }
  fs->SeedFile(L"\\probe_vdl_priv.bin", std::vector<uint8_t>(4096, 'v'));
  fs->SeedFile(L"\\probe_vdl_nopriv.bin", std::vector<uint8_t>(4096, 'n'));
  return fs;
}

// Must be called after WaitForDispatchReady, which temporarily replaces and
// clears the single FsOp::kCreate hook slot.
void InstallHostProbeHook(const std::shared_ptr<ControllableFs> &fs,
                          RequestorTokenHostShared *shared, DWORD parent_pid,
                          bool self_is_system) {
  const DWORD self_pid = ::GetCurrentProcessId();
  fs->SetHook(FsOp::kCreate, [shared, self_pid, parent_pid, self_is_system](
                                 const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr) {
      return false;
    }
    for (size_t i = 0; i < kHostSlotCount; ++i) {
      const DWORD want_pid = (i == kHostSlotSelf) ? self_pid : parent_pid;
      if (ctx.file_info->ProcessId == want_pid &&
          ctx.normalized_path == kHostSlotKeys[i] &&
          ::InterlockedCompareExchange(&shared->slots[i].invoked, 1, 0) == 0) {
        RecordHostProbe(ctx.file_info, self_is_system, &shared->slots[i]);
        break;
      }
    }
    return false;
  });
}

int RunRequestorTokenHostHelper(const std::vector<std::wstring> &args) {
  std::wstring dokan_dll;
  std::wstring mount_point;
  std::wstring ready_name;
  std::wstring stop_name;
  std::wstring shm_name;
  std::wstring parent_pid_str;
  if (!GetHelperArgValue(args, L"dokan-dll", &dokan_dll) ||
      !GetHelperArgValue(args, L"mount-point", &mount_point) ||
      !GetHelperArgValue(args, L"ready-event", &ready_name) ||
      !GetHelperArgValue(args, L"stop-event", &stop_name) ||
      !GetHelperArgValue(args, L"shm-name", &shm_name) ||
      !GetHelperArgValue(args, L"parent-pid", &parent_pid_str)) {
    return 10;
  }
  const DWORD parent_pid =
      static_cast<DWORD>(std::wcstoul(parent_pid_str.c_str(), nullptr, 10));
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);

  HostHelperIpc ipc;
  const int ipc_rc = OpenHostHelperIpc(ready_name, stop_name, shm_name, &ipc);
  if (ipc_rc != 0) {
    return ipc_rc;
  }
  RequestorTokenHostShared *shared = ipc.shared;
  auto fail = [shared](int code, const std::string &msg) {
    std::snprintf(shared->error, sizeof(shared->error), "%s", msg.c_str());
    return code;
  };

  DokanRuntime runtime;
  std::string err;
  if (!runtime.Initialize(dokan_dll, &err)) {
    return fail(13, "DokanRuntime::Initialize: " + err);
  }
  SetDokanApi(&runtime.api());

  auto fs = CreateHostProbeFs();
  ScopedVdlMount mount;
  auto teardown_and_fail = [&](int code, const std::string &msg) {
    std::string unmount_err;
    if (!mount.Unmount(timeout_ms, &unmount_err)) {
      static_cast<void>(ipc.view.release());
    }
    SetDokanApi(nullptr);
    return fail(code, msg);
  };

  if (!mount.Mount(fs, mount_point, DOKAN_OPTION_CURRENT_SESSION, &err)) {
    SetDokanApi(nullptr);
    return fail(14, "Mount: " + err);
  }
  if (!WaitForDispatchReady(fs, mount_point, timeout_ms, &err)) {
    return teardown_and_fail(15, "WaitForDispatchReady: " + err);
  }
  InstallHostProbeHook(fs, shared, parent_pid, IsCurrentProcessSystem());

  std::wstring dev_name;
  if (!FindActiveMountPoint(mount_point, &dev_name, &err)) {
    return teardown_and_fail(16, "FindActiveMountPoint: " + err);
  }
  const std::wstring dev_nt = KernelDeviceToNtPath(dev_name);
  if (dev_nt.size() >= std::size(shared->device_nt_path)) {
    return teardown_and_fail(17, "device_nt_path too long");
  }
  std::memcpy(shared->device_nt_path, dev_nt.c_str(),
              (dev_nt.size() + 1) * sizeof(wchar_t));

  // Trigger self-open inside the child host process.
  std::string self_err;
  if (!OpenProbeReadOnly(mount_point + kHostSlotNames[kHostSlotSelf],
                         &self_err)) {
    return teardown_and_fail(18, "self open: " + self_err);
  }

  ::SetEvent(ipc.ready_ev.get());
  static_cast<void>(::WaitForSingleObject(ipc.stop_ev.get(), timeout_ms));
  ::InterlockedExchange(&shared->vdl_calls, mount.vdl_calls());

  const bool unmounted = mount.Unmount(timeout_ms, &err);
  SetDokanApi(nullptr);
  if (!unmounted) {
    static_cast<void>(ipc.view.release());
    return fail(19, "Unmount: " + err);
  }
  return 0;
}

const ScopedHelperRegistration kRegisterRequestorTokenHost(
    L"requestor-token-host", &RunRequestorTokenHostHelper);

void ExpectHostSlotTier(const char *slot_label, const HostProbeRecord &rec,
                        bool expect_allowed) {
  SCOPED_TRACE(slot_label);
  ASSERT_EQ(rec.invoked, 1) << "probe not observed";
  ASSERT_EQ(rec.token_valid, 1)
      << "open_err=" << fstest::core::FormatWin32Error(rec.open_err);
  ASSERT_EQ(rec.query_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rec.query_status);
  EXPECT_EQ(rec.token_type, static_cast<DWORD>(TokenImpersonation));
  if (expect_allowed) {
    EXPECT_EQ(rec.imp_level, static_cast<DWORD>(SecurityImpersonation));
    EXPECT_EQ(rec.granted_access, kAllowedRequestorTokenRights);
    EXPECT_EQ(rec.impersonate_ok, 1)
        << fstest::core::FormatWin32Error(rec.impersonate_err);
    EXPECT_EQ(rec.thread_dacl_ok, 1) << rec.detail;
  } else {
    EXPECT_EQ(rec.imp_level, static_cast<DWORD>(SecurityIdentification));
    EXPECT_EQ(rec.granted_access, kRestrictedRequestorTokenRights);
    EXPECT_EQ(rec.impersonate_ok, 0);
    EXPECT_EQ(rec.impersonate_err, static_cast<DWORD>(ERROR_ACCESS_DENIED));
    EXPECT_EQ(rec.id_apis_ok, 1) << rec.detail;
  }
}

struct HostCaseExpectations {
  const char *label = "";
  bool allow_self = false;
  bool allow_admin = false;
  bool allow_filtered_high = false;
  bool allow_filtered_med = false;
  bool allow_filtered_low = false;
  bool allow_std_user = false;
  bool test_vdl = false;
};

void RunVdlChecksAgainstDevice(const std::wstring &dev_nt) {
  // With SeManageVolumePrivilege enabled at open time, SetFileValidData must
  // succeed even when the unprivileged host receives a SecurityIdentification
  // duplicate from DokanCaptureManageVolumePrivilege.
  {
    fstest::core::ScopedPrivilege priv(SE_MANAGE_VOLUME_NAME, /*enable=*/true);
    ASSERT_TRUE(priv.active()) << fstest::core::FormatWin32Error(priv.error());
    fstest::core::UniqueHandle h;
    const NTSTATUS st = OpenNtPathWithQos(
        dev_nt + L"\\probe_vdl_priv.bin",
        FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, nullptr, &h);
    ASSERT_TRUE(fstest::nt::NtSuccess(st)) << fstest::core::FormatNtStatus(st);
    EXPECT_NE(::SetFileValidData(h.get(), 2048), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }
  {
    fstest::core::ScopedPrivilege priv(SE_MANAGE_VOLUME_NAME, /*enable=*/false);
    ASSERT_TRUE(priv.active()) << fstest::core::FormatWin32Error(priv.error());
    fstest::core::UniqueHandle h;
    const NTSTATUS st = OpenNtPathWithQos(
        dev_nt + L"\\probe_vdl_nopriv.bin",
        FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, nullptr, &h);
    ASSERT_TRUE(fstest::nt::NtSuccess(st)) << fstest::core::FormatNtStatus(st);
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(::SetFileValidData(h.get(), 2048), FALSE);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_PRIVILEGE_NOT_HELD));
  }
}

void ReleaseMountIfPresent(const std::wstring &mount_point, DWORD timeout_ms,
                           SlotAbandonGuard *slot_guard) {
  if (!WaitUntilMountAbsent(mount_point, timeout_ms)) {
    auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
    if (global.ok()) {
      static_cast<void>(
          ReleaseMountByNameRaw(global.value->get(), mount_point, timeout_ms));
    }
  }
  if (WaitUntilMountAbsent(mount_point, timeout_ms)) {
    slot_guard->Disarm();
  }
}

void RunChildHostTokenCase(HANDLE host_token, HANDLE filtered_high,
                           HANDLE filtered_med, HANDLE filtered_low,
                           HANDLE std_user_or_null,
                           const HostCaseExpectations &exp, DWORD timeout_ms) {
  SCOPED_TRACE(exp.label);
  std::string error;
  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  const auto self_sid_str = fstest::core::GetCurrentUserSidString();
  ASSERT_TRUE(self_sid_str.ok())
      << fstest::core::FormatWin32Error(self_sid_str.error);
  const std::wstring ipc_sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;" +
                                *self_sid_str.value +
                                L")(A;;GA;;;RC)S:(ML;;NW;;;ME)";
  fstest::core::Win32Result<fstest::core::UniqueLocalMem<void>> sd;
  SECURITY_ATTRIBUTES sa{};
  ASSERT_TRUE(
      BuildSharedIpcSecurityAttributes(ipc_sddl.c_str(), &sd, &sa, &error))
      << error;

  const std::wstring ready_name = MakeUniqueKernelObjectName(L"tok_ready");
  const std::wstring stop_name = MakeUniqueKernelObjectName(L"tok_stop");
  const std::wstring shm_name = MakeUniqueKernelObjectName(L"tok_shm");
  fstest::core::UniqueHandle ready_ev(
      ::CreateEventW(&sa, TRUE, FALSE, ready_name.c_str()));
  fstest::core::UniqueHandle stop_ev(
      ::CreateEventW(&sa, TRUE, FALSE, stop_name.c_str()));
  fstest::core::UniqueHandle shm(::CreateFileMappingW(
      INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
      static_cast<DWORD>(sizeof(RequestorTokenHostShared)), shm_name.c_str()));
  ASSERT_TRUE(ready_ev.valid() && stop_ev.valid() && shm.valid());
  UniqueMappedView view(::MapViewOfFile(shm.get(),
                                        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                        sizeof(RequestorTokenHostShared)));
  ASSERT_NE(view, nullptr);
  auto *shared = static_cast<RequestorTokenHostShared *>(view.get());
  std::memset(shared, 0, sizeof(*shared));

  ChildHelperProcess child;
  const std::vector<std::wstring> args = {
      L"--dokan-dll=" + GetDokanApi().loaded_path,
      L"--mount-point=" + slot.mount_point(),
      L"--ready-event=" + ready_name,
      L"--stop-event=" + stop_name,
      L"--shm-name=" + shm_name,
      L"--parent-pid=" + std::to_wstring(::GetCurrentProcessId()),
      L"--timeout-ms=" + std::to_wstring(timeout_ms),
  };
  ASSERT_TRUE(child.Launch(L"requestor-token-host", args, &error, host_token))
      << error;

  HANDLE wait_handles[2] = {ready_ev.get(), child.process_handle()};
  const DWORD wait_rc =
      ::WaitForMultipleObjects(2, wait_handles, FALSE, timeout_ms);
  if (wait_rc != WAIT_OBJECT_0) {
    ::SetEvent(stop_ev.get());
    DWORD ec = 0;
    const bool stopped = child.Wait(1000, &ec) || child.Terminate(1u, 5000);
    ReleaseMountIfPresent(slot.mount_point(), timeout_ms, &slot_guard);
    FAIL() << "Child host failed before ready: wait_rc=" << wait_rc
           << " exit=" << ec
           << " err=" << (stopped ? shared->error : "<still running>");
  }

  const std::wstring dev_nt(shared->device_nt_path);
  auto open_nt = [&](const wchar_t *name, SECURITY_QUALITY_OF_SERVICE *qos) {
    const NTSTATUS st =
        OpenNtPathWithQos(dev_nt + L"\\" + name,
                          FILE_READ_ATTRIBUTES | SYNCHRONIZE, qos, nullptr);
    EXPECT_TRUE(fstest::nt::NtSuccess(st))
        << fstest::core::WideToUtf8(name) << ": "
        << fstest::core::FormatNtStatus(st);
  };
  auto open_nt_as = [&](const char *lbl, HANDLE tok, const wchar_t *name) {
    const std::wstring full = dev_nt + L"\\" + name;
    RunImpersonatedCheck(
        lbl, tok, /*is_primary=*/true, timeout_ms, [full](std::string *d) {
          const NTSTATUS st = OpenNtPathWithQos(
              full, FILE_READ_ATTRIBUTES | SYNCHRONIZE, nullptr, nullptr);
          if (!fstest::nt::NtSuccess(st)) {
            *d = fstest::core::FormatNtStatus(st);
            return false;
          }
          return true;
        });
  };

  open_nt(kHostSlotNames[kHostSlotAdmin], nullptr);
  open_nt_as("filtered_high", filtered_high,
             kHostSlotNames[kHostSlotFilteredHigh]);
  open_nt_as("filtered_med", filtered_med,
             kHostSlotNames[kHostSlotFilteredMed]);
  open_nt_as("filtered_low", filtered_low,
             kHostSlotNames[kHostSlotFilteredLow]);
  if (std_user_or_null != nullptr) {
    open_nt_as("std_user", std_user_or_null, kHostSlotNames[kHostSlotStdUser]);
  }
  if (exp.test_vdl) {
    RunVdlChecksAgainstDevice(dev_nt);
  }

  ::SetEvent(stop_ev.get());
  DWORD exit_code = 1;
  // Pad past the child's own mount.Unmount(timeout_ms) deadline so it can
  // record shared->error before exiting; never read shared while still alive.
  const bool exited = child.Wait(timeout_ms + 5000u, &exit_code);
  if (!exited) {
    static_cast<void>(child.Terminate(1u, 5000));
    ReleaseMountIfPresent(slot.mount_point(), timeout_ms, &slot_guard);
    FAIL() << "Child host timed out waiting to exit";
  }
  ReleaseMountIfPresent(slot.mount_point(), timeout_ms, &slot_guard);
  EXPECT_EQ(exit_code, 0u) << shared->error;

  ExpectHostSlotTier("self", shared->slots[kHostSlotSelf], exp.allow_self);
  ExpectHostSlotTier("admin", shared->slots[kHostSlotAdmin], exp.allow_admin);
  ExpectHostSlotTier("filtered_high", shared->slots[kHostSlotFilteredHigh],
                     exp.allow_filtered_high);
  ExpectHostSlotTier("filtered_med", shared->slots[kHostSlotFilteredMed],
                     exp.allow_filtered_med);
  ExpectHostSlotTier("filtered_low", shared->slots[kHostSlotFilteredLow],
                     exp.allow_filtered_low);
  if (std_user_or_null != nullptr) {
    ExpectHostSlotTier("std_user", shared->slots[kHostSlotStdUser],
                       exp.allow_std_user);
  }
  if (exp.test_vdl) {
    EXPECT_EQ(shared->vdl_calls, 1);
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     RequestorTokenUnprivilegedAndNonAdminMountOwners) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  fstest::core::UniqueHandle host_filtered_high;
  fstest::core::UniqueHandle host_filtered_med;
  fstest::core::UniqueHandle host_non_admin_imp;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-12288",
                                             &host_filtered_high, &error))
      << error;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-8192", &host_filtered_med,
                                             &error))
      << error;
  // Keep SeChangeNotifyPrivilege (matching DISABLE_MAX_PRIVILEGE and normal
  // service accounts) so the child host can open the Dokan control device.
  ASSERT_TRUE(CreateNonAdminImpersonateToken(&host_non_admin_imp, &error,
                                             /*target_session_id=*/nullptr,
                                             /*keep_change_notify=*/true))
      << error;

  // Distinct opener tokens with the same user SID and AuthenticationId.
  fstest::core::UniqueHandle opener_filtered_high;
  fstest::core::UniqueHandle opener_filtered_med;
  fstest::core::UniqueHandle opener_filtered_low;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-12288",
                                             &opener_filtered_high, &error))
      << error;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-8192",
                                             &opener_filtered_med, &error))
      << error;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-4096",
                                             &opener_filtered_low, &error))
      << error;

  fstest::core::UniqueHandle std_user;
  const TestConfig &cfg = GetTestConfig();
  if (!cfg.unprivileged_user.empty()) {
    std::wstring password;
    ScopedWstringScrub wipe{&password};
    ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password));
    ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                           &std_user, &error))
        << error;
  }
  const HANDLE std_ptr = std_user.valid() ? std_user.get() : nullptr;

  RunChildHostTokenCase(host_filtered_high.get(), opener_filtered_high.get(),
                        opener_filtered_med.get(), opener_filtered_low.get(),
                        std_ptr,
                        {.label = "filtered_admin_high_il",
                         .allow_self = true,
                         .allow_admin = false,
                         .allow_filtered_high = true,
                         .allow_filtered_med = true,
                         .allow_filtered_low = true,
                         .allow_std_user = false,
                         .test_vdl = true},
                        timeout_ms);

  RunChildHostTokenCase(host_filtered_med.get(), opener_filtered_high.get(),
                        opener_filtered_med.get(), opener_filtered_low.get(),
                        std_ptr,
                        {.label = "filtered_admin_medium_il",
                         .allow_self = true,
                         .allow_admin = false,
                         .allow_filtered_high = false,
                         .allow_filtered_med = true,
                         .allow_filtered_low = true,
                         .allow_std_user = false,
                         .test_vdl = true},
                        timeout_ms);

  RunChildHostTokenCase(host_non_admin_imp.get(), opener_filtered_high.get(),
                        opener_filtered_med.get(), opener_filtered_low.get(),
                        std_ptr,
                        {.label = "non_admin_seimpersonate",
                         .allow_self = true,
                         .allow_admin = true,
                         .allow_filtered_high = true,
                         .allow_filtered_med = true,
                         .allow_filtered_low = true,
                         .allow_std_user = true,
                         .test_vdl = false},
                        timeout_ms);
}

struct SandboxedPrimaryProbeShared {
  ULONG64 disk_handle;
  ULONG64 admin_imp_handle;
  DWORD observed_imp_level;
  NTSTATUS fsctl_status;
  char error[160];
};

int RunSandboxedPrimaryTokenProbeHelper(const std::vector<std::wstring> &args) {
  std::wstring go_name;
  std::wstring shm_name;
  if (!GetHelperArgValue(args, L"go-event", &go_name) ||
      !GetHelperArgValue(args, L"shm-name", &shm_name)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  fstest::core::UniqueHandle go_ev(
      ::OpenEventW(SYNCHRONIZE, FALSE, go_name.c_str()));
  fstest::core::UniqueHandle shm(::OpenFileMappingW(
      FILE_MAP_READ | FILE_MAP_WRITE, FALSE, shm_name.c_str()));
  if (!go_ev.valid() || !shm.valid()) {
    return 11;
  }
  UniqueMappedView view(::MapViewOfFile(shm.get(),
                                        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                        sizeof(SandboxedPrimaryProbeShared)));
  if (view == nullptr) {
    return 12;
  }
  auto *shared = static_cast<SandboxedPrimaryProbeShared *>(view.get());
  if (::WaitForSingleObject(go_ev.get(), timeout_ms) != WAIT_OBJECT_0) {
    return 13;
  }
  fstest::core::UniqueHandle disk(
      reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(shared->disk_handle)));
  fstest::core::UniqueHandle admin_imp(reinterpret_cast<HANDLE>(
      static_cast<ULONG_PTR>(shared->admin_imp_handle)));

  ScopedThreadImpersonation imp;
  std::string err;
  if (!imp.Impersonate(admin_imp.get(), &err)) {
    std::snprintf(shared->error, sizeof(shared->error), "%s", err.c_str());
    return 14;
  }
  HANDLE thread_raw = nullptr;
  if (::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY,
                        /*OpenAsSelf=*/TRUE, &thread_raw) == FALSE) {
    std::snprintf(shared->error, sizeof(shared->error),
                  "OpenThreadToken err=%lu", ::GetLastError());
    return 15;
  }
  fstest::core::UniqueHandle thread_tok(thread_raw);
  SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
  DWORD returned = 0;
  if (::GetTokenInformation(thread_tok.get(), TokenImpersonationLevel, &level,
                            sizeof(level), &returned) == FALSE) {
    return 16;
  }
  shared->observed_imp_level = static_cast<DWORD>(level);

  EVENT_INFORMATION req{};
  req.Length = sizeof(req);
  req.SerialNumber = 0xFFFFFFFFu;
  EVENT_INFORMATION out{};
  const FsctlOutcome res = SendFsctlBounded(
      disk.get(), FSCTL_GET_ACCESS_TOKEN, &req, static_cast<ULONG>(sizeof(req)),
      &out, static_cast<ULONG>(sizeof(out)), timeout_ms);
  if (res.timed_out) {
    return 17;
  }
  shared->fsctl_status = res.status;
  return 0;
}

const ScopedHelperRegistration kRegisterSandboxedPrimaryTokenProbe(
    L"sandboxed-primary-token-probe", &RunSandboxedPrimaryTokenProbeHelper);

// Verifies DokanGetAccessToken rejects a process with a restricted primary
// token even when its calling thread impersonates an unsandboxed admin token
// (which passes DokanAuthorizeDiskControlCaller).
TEST(IoctlSecurityAndBoundsSuite,
     RequestorTokenRejectsSandboxedPrimaryEvenWhenImpersonatingAdmin) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"TokSbxPrimVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring dev_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &dev_name, &error))
      << error;
  auto disk = OpenNtObject(KernelDeviceToNtPath(dev_name),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);

  // Positive control: unsandboxed caller reaches pending-IRP lookup and gets
  // STATUS_INVALID_PARAMETER for serial 0xFFFFFFFF.
  EVENT_INFORMATION ctrl_req{};
  ctrl_req.Length = sizeof(ctrl_req);
  ctrl_req.SerialNumber = 0xFFFFFFFFu;
  EVENT_INFORMATION ctrl_out{};
  const FsctlOutcome ctrl =
      SendFsctlBounded(disk.value->get(), FSCTL_GET_ACCESS_TOKEN, &ctrl_req,
                       static_cast<ULONG>(sizeof(ctrl_req)), &ctrl_out,
                       static_cast<ULONG>(sizeof(ctrl_out)), timeout_ms);
  ASSERT_EQ(ctrl.status, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(ctrl.status);

  constexpr const wchar_t *kIpcSddl =
      L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;RC)";
  fstest::core::Win32Result<fstest::core::UniqueLocalMem<void>> sd;
  SECURITY_ATTRIBUTES sa{};
  ASSERT_TRUE(BuildSharedIpcSecurityAttributes(kIpcSddl, &sd, &sa, &error))
      << error;

  fstest::core::UniqueHandle self_tok;
  ASSERT_NE(::OpenProcessToken(::GetCurrentProcess(),
                               TOKEN_DUPLICATE | TOKEN_QUERY, self_tok.put()),
            FALSE);
  // Attach kIpcSddl so the restricted child can call OpenThreadToken with
  // OpenAsSelf=TRUE to inspect the effective impersonation level.
  fstest::core::UniqueHandle admin_imp;
  ASSERT_NE(::DuplicateTokenEx(self_tok.get(), TOKEN_IMPERSONATE | TOKEN_QUERY,
                               &sa, SecurityImpersonation, TokenImpersonation,
                               admin_imp.put()),
            FALSE);

  const std::array<DWORD, 2> kRestrictFlags = {
      0u, static_cast<DWORD>(WRITE_RESTRICTED)};
  for (const DWORD flags : kRestrictFlags) {
    SCOPED_TRACE(flags == 0u ? "restricted_primary"
                             : "write_restricted_primary");
    fstest::core::UniqueHandle restricted_primary;
    ASSERT_TRUE(
        CreateRestrictedPrimaryToken(flags, &restricted_primary, &error))
        << error;
    ASSERT_NE(::IsTokenRestricted(restricted_primary.get()), FALSE);
    const std::wstring go_name = MakeUniqueKernelObjectName(L"sbx_go");
    const std::wstring shm_name = MakeUniqueKernelObjectName(L"sbx_shm");
    fstest::core::UniqueHandle go_ev(
        ::CreateEventW(&sa, TRUE, FALSE, go_name.c_str()));
    fstest::core::UniqueHandle shm(::CreateFileMappingW(
        INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(SandboxedPrimaryProbeShared)),
        shm_name.c_str()));
    ASSERT_TRUE(go_ev.valid() && shm.valid());
    UniqueMappedView view(::MapViewOfFile(shm.get(),
                                          FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                          sizeof(SandboxedPrimaryProbeShared)));
    ASSERT_NE(view, nullptr);
    auto *shared = static_cast<SandboxedPrimaryProbeShared *>(view.get());
    std::memset(shared, 0, sizeof(*shared));

    ChildHelperProcess child;
    ASSERT_TRUE(
        child.Launch(L"sandboxed-primary-token-probe",
                     {L"--go-event=" + go_name, L"--shm-name=" + shm_name,
                      L"--timeout-ms=" + std::to_wstring(timeout_ms)},
                     &error, restricted_primary.get()))
        << error;

    HANDLE remote_disk = nullptr;
    HANDLE remote_imp = nullptr;
    const HANDLE self = ::GetCurrentProcess();
    ASSERT_NE(::DuplicateHandle(self, disk.value->get(), child.process_handle(),
                                &remote_disk, 0, FALSE, DUPLICATE_SAME_ACCESS),
              FALSE);
    ASSERT_NE(::DuplicateHandle(self, admin_imp.get(), child.process_handle(),
                                &remote_imp, 0, FALSE, DUPLICATE_SAME_ACCESS),
              FALSE);
    shared->disk_handle =
        static_cast<ULONG64>(reinterpret_cast<ULONG_PTR>(remote_disk));
    shared->admin_imp_handle =
        static_cast<ULONG64>(reinterpret_cast<ULONG_PTR>(remote_imp));
    ::SetEvent(go_ev.get());

    DWORD exit_code = 1;
    ASSERT_TRUE(child.Wait(timeout_ms + 5000u, &exit_code));
    ASSERT_EQ(exit_code, 0u) << shared->error;
    EXPECT_EQ(shared->observed_imp_level,
              static_cast<DWORD>(SecurityImpersonation));
    EXPECT_EQ(shared->fsctl_status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(shared->fsctl_status);
  }

  disk.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct ScopedImpersonatedUnmount {
  ScopedMount *mount = nullptr;
  HANDLE user_imp = nullptr;
  DWORD timeout_ms = 0;
  bool armed = true;

  ~ScopedImpersonatedUnmount() {
    if (!armed || mount == nullptr || !mount->is_mounted()) {
      return;
    }
    std::string ignored;
    ScopedThreadImpersonation imp;
    if (imp.Impersonate(user_imp, &ignored) &&
        mount->Unmount(timeout_ms, &ignored)) {
      return;
    }
    imp.Revert();
    static_cast<void>(mount->Unmount(timeout_ms, &ignored));
  }
};

TEST(IoctlSecurityAndBoundsSuite, RequestorTokenStandardLocalUserMountOwner) {
  const TestConfig &cfg = GetTestConfig();
  if (cfg.unprivileged_user.empty()) {
    GTEST_SKIP() << "--unprivileged-user not configured";
  }
  const DWORD timeout_ms = cfg.timeout_ms;
  std::wstring password;
  ScopedWstringScrub wipe{&password};
  ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password));

  std::string error;
  fstest::core::UniqueHandle user_tok;
  fstest::core::UniqueHandle user_other_logon;
  ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                         &user_tok, &error))
      << error;
  ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                         &user_other_logon, &error))
      << error;
  LUID auth1{};
  LUID auth2{};
  ASSERT_TRUE(QueryTokenId(user_tok.get(), nullptr, &auth1));
  ASSERT_TRUE(QueryTokenId(user_other_logon.get(), nullptr, &auth2));
  ASSERT_FALSE(LuidEqual(auth1, auth2));

  auto user_imp = std::make_shared<fstest::core::UniqueHandle>();
  fstest::core::UniqueHandle user_dup_imp;
  fstest::core::UniqueHandle user_low;
  ASSERT_NE(::DuplicateTokenEx(user_tok.get(), TOKEN_IMPERSONATE | TOKEN_QUERY,
                               nullptr, SecurityImpersonation,
                               TokenImpersonation, user_imp->put()),
            FALSE);
  ASSERT_NE(::DuplicateTokenEx(user_tok.get(), TOKEN_IMPERSONATE | TOKEN_QUERY,
                               nullptr, SecurityImpersonation,
                               TokenImpersonation, user_dup_imp.put()),
            FALSE);
  ASSERT_NE(::DuplicateTokenEx(user_tok.get(),
                               TOKEN_IMPERSONATE | TOKEN_QUERY |
                                   TOKEN_DUPLICATE | TOKEN_ADJUST_DEFAULT,
                               nullptr, SecurityImpersonation, TokenPrimary,
                               user_low.put()),
            FALSE);
  ASSERT_TRUE(SetTokenIntegritySid(user_low.get(), L"S-1-16-4096", &error))
      << error;

  auto fs = ControllableFs::Create(L"TokStdOwnerVol");
  for (const wchar_t *name :
       {L"\\std_same.bin", L"\\std_dup.bin", L"\\std_low.bin",
        L"\\std_other_logon.bin", L"\\std_admin.bin"}) {
    fs->SeedFile(name, {'u'});
  }

  ScopedMount mount;
  ScopedImpersonatedUnmount unmount_guard{&mount, user_imp->get(), timeout_ms};
  MountConfig mcfg;
  mcfg.extra_options = DOKAN_OPTION_CURRENT_SESSION;
  {
    ScopedThreadImpersonation imp;
    ASSERT_TRUE(imp.Impersonate(user_imp->get(), &error)) << error;
    ASSERT_TRUE(mount.Mount(fs, mcfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  }

  std::wstring dev_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &dev_name, &error))
      << error;
  const std::wstring dev_nt = KernelDeviceToNtPath(dev_name);

  auto open_as_user_worker = [user_imp](const DOKAN_FILE_INFO *fi,
                                        DWORD *err_out) {
    return OpenRequestorTokenWhileImpersonating(fi, user_imp->get(), err_out);
  };
  auto run_case = [&](const char *label, const wchar_t *name,
                      const wchar_t *key, HANDLE opener_tok, bool is_primary,
                      bool expect_allowed) {
    SCOPED_TRACE(label);
    auto probe = std::make_shared<TokenProbeResult>();
    auto id_ok = std::make_shared<std::atomic<bool>>(false);
    auto id_err = std::make_shared<std::string>();
    const std::wstring full = dev_nt + L"\\" + name;
    CaptureRequestorTokenOnCreate(
        fs, key,
        [&] {
          if (opener_tok == nullptr) {
            const NTSTATUS st = OpenNtPathWithQos(
                full, FILE_READ_ATTRIBUTES | SYNCHRONIZE, nullptr, nullptr);
            ASSERT_TRUE(fstest::nt::NtSuccess(st))
                << fstest::core::FormatNtStatus(st);
            return;
          }
          RunImpersonatedCheck(label, opener_tok, is_primary, timeout_ms,
                               [full](std::string *d) {
                                 const NTSTATUS st = OpenNtPathWithQos(
                                     full, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                     nullptr, nullptr);
                                 if (!fstest::nt::NtSuccess(st)) {
                                   *d = fstest::core::FormatNtStatus(st);
                                   return false;
                                 }
                                 return true;
                               });
        },
        probe,
        [expect_allowed, id_ok, id_err](HANDLE tok) {
          if (expect_allowed) {
            return;
          }
          std::string detail;
          if (VerifyIdentificationTokenUsable(tok, &detail)) {
            id_ok->store(true, std::memory_order_release);
          } else {
            *id_err = detail;
          }
        },
        open_as_user_worker);
    if (expect_allowed) {
      ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenBasicValid(*probe));
    } else {
      ASSERT_NO_FATAL_FAILURE(AssertRequestorTokenRestrictedValid(*probe));
      EXPECT_TRUE(id_ok->load(std::memory_order_acquire)) << *id_err;
    }
  };

  run_case("same_token", L"std_same.bin", L"\\STD_SAME.BIN", user_imp->get(),
           /*is_primary=*/false, /*expect_allowed=*/true);
  run_case("same_logon_dup", L"std_dup.bin", L"\\STD_DUP.BIN",
           user_dup_imp.get(), /*is_primary=*/false, /*expect_allowed=*/true);
  run_case("same_logon_low_il", L"std_low.bin", L"\\STD_LOW.BIN",
           user_low.get(), /*is_primary=*/true, /*expect_allowed=*/true);
  run_case("different_logon_session", L"std_other_logon.bin",
           L"\\STD_OTHER_LOGON.BIN", user_other_logon.get(),
           /*is_primary=*/true, /*expect_allowed=*/false);
  run_case("cross_user_admin", L"std_admin.bin", L"\\STD_ADMIN.BIN", nullptr,
           /*is_primary=*/false, /*expect_allowed=*/false);

  {
    ScopedThreadImpersonation imp;
    ASSERT_TRUE(imp.Impersonate(user_imp->get(), &error)) << error;
    const bool ok = mount.Unmount(timeout_ms, &error);
    if (ok) {
      unmount_guard.armed = false;
    }
    ASSERT_TRUE(ok) << error;
  }
}

enum class EventWriteProbeMode {
  kDuplicateWrite,
  kNonWriteCreate,
  kShortWriteOutput,
  kNullWriteOutput,
  kShortThenRetryWrite,
  kNullThenRetryWrite,
  kSkipEventWrite,
};

struct DuplicateEventWriteState {
  EventWriteProbeMode mode = EventWriteProbeMode::kDuplicateWrite;
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  std::wstring target;
  std::wstring target_suffix;
  DWORD timeout_ms = 0;
  NTSTATUS write_reply_status = STATUS_SUCCESS;
  ULONG write_reply_bytes = 0;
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
  std::atomic<bool> dup_buf_untouched{true};
  std::atomic<bool> client_alloc_failed{false};
  std::atomic<bool> write_ok{false};
  std::atomic<DWORD> write_err{ERROR_SUCCESS};
  std::atomic<DWORD> write_bytes{0};
};

bool ValidateLargeWritePayload(const std::vector<uint8_t> &buf,
                               ULONG64 expected_serial,
                               ULONG expected_length) noexcept {
  if (buf.size() < expected_length || expected_length < sizeof(EVENT_CONTEXT)) {
    return false;
  }
  const auto *full_ev = reinterpret_cast<const EVENT_CONTEXT *>(buf.data());
  const ULONG offset = full_ev->Operation.Write.BufferOffset;
  if (full_ev->SerialNumber != expected_serial ||
      full_ev->Length != expected_length ||
      full_ev->HeaderSize != DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      full_ev->Reserved0 != 0u || full_ev->EventFlags != 0u ||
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
    req.Length = sizeof(req);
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

    std::vector<uint8_t> dup_buf(req_len, kRejectPoisonByte);
    const FsctlOutcome dup =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_WRITE, &req,
                         static_cast<ULONG>(sizeof(req)), dup_buf.data(),
                         req_len, st->timeout_ms);
    st->dup_timed_out.store(dup.timed_out, std::memory_order_release);
    st->dup_nt.store(dup.status, std::memory_order_release);
    st->dup_info.store(dup.information, std::memory_order_release);
    const size_t tail_start = std::min<size_t>(dup.information, req_len);
    st->dup_buf_untouched.store(
        AllBytesEqual(dup_buf.data(), tail_start, req_len, kRejectPoisonByte),
        std::memory_order_release);
  }
  st->tested.store(true, std::memory_order_release);
}

bool CreateEventMatchesSuffix(const EVENT_CONTEXT *ev, ULONG_PTR info_bytes,
                              std::wstring_view suffix) {
  const size_t total = static_cast<size_t>(info_bytes);
  const size_t hdr_size = ev->HeaderSize;
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > total ||
      (name_len % sizeof(WCHAR)) != 0) {
    return false;
  }
  if (name_len == 0) {
    return name_off == 0 && suffix.empty();
  }
  if (name_off < hdr_size || name_off > total || name_len > total - name_off) {
    return false;
  }
  const size_t wchar_count = name_len / sizeof(WCHAR);
  if (wchar_count < suffix.size()) {
    return false;
  }
  std::wstring name(wchar_count, L'\0');
  const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
  std::memcpy(name.data(), src, name_len);
  return std::wstring_view(name).substr(wchar_count - suffix.size()) == suffix;
}

void HandleNonWriteEventWriteProbe(
    const std::shared_ptr<DuplicateEventWriteState> &st,
    ULONG64 serial_number) {
  EVENT_INFORMATION req{};
  req.Length = sizeof(req);
  req.SerialNumber = serial_number;
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, kRejectPoisonByte);
  const FsctlOutcome res = SendFsctlBounded(
      st->disk.get(), FSCTL_EVENT_WRITE, &req, static_cast<ULONG>(sizeof(req)),
      out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
  st->dup_timed_out.store(res.timed_out, std::memory_order_release);
  st->dup_nt.store(res.status, std::memory_order_release);
  st->dup_info.store(res.information, std::memory_order_release);
  const size_t tail_start = std::min<size_t>(res.information, out_buf.size());
  st->dup_buf_untouched.store(AllBytesEqual(out_buf.data(), tail_start,
                                            out_buf.size(), kRejectPoisonByte),
                              std::memory_order_release);
  st->tested.store(true, std::memory_order_release);
}

void HandleShortOrNullWriteOutput(
    const std::shared_ptr<DuplicateEventWriteState> &st,
    const EVENT_CONTEXT *ev, bool retry_full) {
  constexpr ULONG kMaxExpectedRequestLength = 1024u * 1024u;
  const ULONG req_len = ev->Operation.Write.RequestLength;
  st->request_length.store(req_len, std::memory_order_release);
  EVENT_INFORMATION req{};
  req.Length = sizeof(req);
  req.SerialNumber = ev->SerialNumber;
  std::vector<uint8_t> short_buf;
  void *out_ptr = nullptr;
  ULONG out_len = 0;
  const bool use_short_buf =
      st->mode == EventWriteProbeMode::kShortWriteOutput ||
      st->mode == EventWriteProbeMode::kShortThenRetryWrite;
  if (use_short_buf && req_len > 1 && req_len <= kMaxExpectedRequestLength) {
    out_len = req_len - 1u;
    short_buf.resize(out_len, kRejectPoisonByte);
    out_ptr = short_buf.data();
  }
  const FsctlOutcome ew = SendFsctlBounded(
      st->disk.get(), FSCTL_EVENT_WRITE, &req, static_cast<ULONG>(sizeof(req)),
      out_ptr, out_len, st->timeout_ms);
  st->dup_timed_out.store(ew.timed_out, std::memory_order_release);
  st->dup_nt.store(ew.status, std::memory_order_release);
  st->dup_info.store(ew.information, std::memory_order_release);
  if (out_len > 0) {
    const size_t tail_start = std::min<size_t>(ew.information, out_len);
    st->dup_buf_untouched.store(
        AllBytesEqual(short_buf.data(), tail_start, out_len, kRejectPoisonByte),
        std::memory_order_release);
  }
  if (retry_full && req_len >= sizeof(EVENT_CONTEXT) &&
      req_len <= kMaxExpectedRequestLength) {
    std::vector<uint8_t> retry_buf(req_len, 0);
    const FsctlOutcome retry =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_WRITE, &req,
                         static_cast<ULONG>(sizeof(req)), retry_buf.data(),
                         req_len, st->timeout_ms);
    st->first_timed_out.store(retry.timed_out, std::memory_order_release);
    st->first_nt.store(retry.status, std::memory_order_release);
    st->first_info.store(retry.information, std::memory_order_release);
    if (retry.ok() && retry.information == req_len) {
      st->payload_valid.store(
          ValidateLargeWritePayload(retry_buf, ev->SerialNumber, req_len),
          std::memory_order_release);
    }
  }
  st->tested.store(true, std::memory_order_release);
}

void HandleWriteEventProbe(const std::shared_ptr<DuplicateEventWriteState> &st,
                           const EVENT_CONTEXT *ev, EVENT_INFORMATION *reply) {
  switch (st->mode) {
    case EventWriteProbeMode::kDuplicateWrite:
      HandleLargeWriteEvent(st, ev);
      reply->BufferLength = 0u;
      reply->Operation.Write.BytesWritten = kLargeWriteSize;
      reply->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
      reply->Operation.Write.EndOffset.QuadPart = kLargeWriteSize;
      break;
    case EventWriteProbeMode::kShortWriteOutput:
    case EventWriteProbeMode::kNullWriteOutput:
      HandleShortOrNullWriteOutput(st, ev, /*retry_full=*/false);
      reply->Status = STATUS_INSUFFICIENT_RESOURCES;
      break;
    case EventWriteProbeMode::kShortThenRetryWrite:
    case EventWriteProbeMode::kNullThenRetryWrite:
      HandleShortOrNullWriteOutput(st, ev, /*retry_full=*/true);
      reply->BufferLength = 0u;
      reply->Operation.Write.BytesWritten = kLargeWriteSize;
      reply->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
      reply->Operation.Write.EndOffset.QuadPart = kLargeWriteSize;
      break;
    case EventWriteProbeMode::kSkipEventWrite:
      // Reply without issuing FSCTL_EVENT_WRITE so DokanTryCompleteWrite must
      // release the staged payload in DRIVER_CONTEXT_EVENT.
      st->request_length.store(ev->Operation.Write.RequestLength,
                               std::memory_order_release);
      reply->Status = st->write_reply_status;
      reply->BufferLength = 0u;
      reply->Operation.Write.BytesWritten = st->write_reply_bytes;
      reply->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
      reply->Operation.Write.EndOffset.QuadPart =
          static_cast<LONGLONG>(st->write_reply_bytes);
      st->tested.store(true, std::memory_order_release);
      break;
    case EventWriteProbeMode::kNonWriteCreate:
      break;
  }
}

void RunDuplicateEventWritePump(
    const std::shared_ptr<DuplicateEventWriteState> &st, HANDLE ready) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION reply{};
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  ::SetEvent(ready);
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
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    reply = EVENT_INFORMATION{};
    reply.Length = sizeof(reply);
    reply.SerialNumber = ev->SerialNumber;
    reply.Status = STATUS_SUCCESS;
    if (ev->MajorFunction == kIrpMjCreate) {
      reply.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
      reply.Context = 1;
      if (st->mode == EventWriteProbeMode::kNonWriteCreate &&
          !st->tested.load(std::memory_order_relaxed) &&
          CreateEventMatchesSuffix(ev, res.information, st->target_suffix)) {
        HandleNonWriteEventWriteProbe(st, ev->SerialNumber);
      }
      reply.Operation.Create.Information = kFileOpened;
    } else if (ev->MajorFunction == kIrpMjWrite &&
               ev->Operation.Write.RequestLength > 0 &&
               !st->tested.load(std::memory_order_relaxed)) {
      HandleWriteEventProbe(st, ev, &reply);
    }
    in_ptr = &reply;
    in_size = sizeof(reply);
  }
}

void RunDuplicateEventWriteClient(
    const std::shared_ptr<DuplicateEventWriteState> &st) {
  VirtualBuffer buf(kLargeWriteSize);
  if (buf.ptr == nullptr) {
    st->client_alloc_failed.store(true, std::memory_order_release);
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

  ASSERT_TRUE(pump.Start(
      [st] { RunDuplicateEventWritePump(st, st->pump_ready.get()); }));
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

  EXPECT_FALSE(st->client_alloc_failed.load(std::memory_order_acquire));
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
  EXPECT_TRUE(st->dup_buf_untouched.load(std::memory_order_acquire));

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

  ASSERT_TRUE(pump.Start(
      [st] { RunDuplicateEventWritePump(st, st->pump_ready.get()); }));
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

  EXPECT_FALSE(st->client_alloc_failed.load(std::memory_order_acquire));
  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << "target IRP_MJ_CREATE never observed";
  ASSERT_TRUE(st->client_done.load(std::memory_order_acquire))
      << "client open thread did not finish";
  EXPECT_FALSE(st->dup_timed_out.load(std::memory_order_acquire));
  const NTSTATUS probe_nt = st->dup_nt.load(std::memory_order_acquire);
  EXPECT_EQ(probe_nt, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(probe_nt);
  EXPECT_EQ(st->dup_info.load(std::memory_order_acquire), 0u);
  EXPECT_TRUE(st->dup_buf_untouched.load(std::memory_order_acquire));
  EXPECT_TRUE(st->write_ok.load(std::memory_order_acquire))
      << "probed IRP_MJ_CREATE did not complete cleanly";

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

void RunRawSessionProbe(
    const char *label, const wchar_t *file_name, DWORD timeout_ms,
    std::shared_ptr<std::atomic<bool>> stop,
    std::shared_ptr<std::atomic<bool>> client_done,
    const std::function<void(fstest::core::UniqueHandle disk, HANDLE ready)>
        &run_pump,
    const std::function<void(const std::wstring &target)> &run_client) {
  SCOPED_TRACE(label);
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

  auto pump_ready = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(pump_ready->valid());
  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\" + file_name;

  auto disk_holder = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*opened_disk.value));
  ScopedWorker pump(timeout_ms);
  ScopedWorker client(timeout_ms);
  RawSessionStopGuard stop_guard{&session, std::move(stop), timeout_ms};
  ASSERT_TRUE(pump.Start([run_pump, disk_holder, pump_ready] {
    run_pump(std::move(*disk_holder), pump_ready->get());
  }));
  ASSERT_EQ(::WaitForSingleObject(pump_ready->get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(client.Start([run_client, target] { run_client(target); }));

  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!client_done->load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    WaitBoundedMs(10);
  }
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(client.Join(timeout_ms));
  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

void RunEventWriteProbeExpectStatus(const char *label, EventWriteProbeMode mode,
                                    const wchar_t *file_name,
                                    NTSTATUS expected_status,
                                    DWORD timeout_ms) {
  auto st = std::make_shared<DuplicateEventWriteState>();
  st->mode = mode;
  st->timeout_ms = timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunRawSessionProbe(
      label, file_name, timeout_ms,
      std::shared_ptr<std::atomic<bool>>(st, &st->stop),
      std::shared_ptr<std::atomic<bool>>(st, &st->client_done),
      [st](fstest::core::UniqueHandle disk, HANDLE ready) {
        st->disk = std::move(disk);
        RunDuplicateEventWritePump(st, ready);
      },
      [st](const std::wstring &target) {
        st->target = target;
        RunDuplicateEventWriteClient(st);
      }));
  EXPECT_FALSE(st->client_alloc_failed.load(std::memory_order_acquire));
  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << label << ": target IRP never observed";
  EXPECT_FALSE(st->dup_timed_out.load(std::memory_order_acquire));
  const NTSTATUS got = st->dup_nt.load(std::memory_order_acquire);
  EXPECT_EQ(got, expected_status) << fstest::core::FormatNtStatus(got);
  EXPECT_EQ(st->dup_info.load(std::memory_order_acquire), 0u);
  EXPECT_TRUE(st->dup_buf_untouched.load(std::memory_order_acquire));
}

TEST(IoctlSecurityAndBoundsSuite, EventWriteRejectsShortAndNullOutputBuffers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunEventWriteProbeExpectStatus(
      "short_output_buffer", EventWriteProbeMode::kShortWriteOutput,
      L"short_ew.bin", STATUS_INSUFFICIENT_RESOURCES, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunEventWriteProbeExpectStatus(
      "null_output_buffer", EventWriteProbeMode::kNullWriteOutput,
      L"null_ew.bin", STATUS_INSUFFICIENT_RESOURCES, timeout_ms));
}

void RunEventWriteRetryAfterFailureCase(const char *label,
                                        EventWriteProbeMode mode,
                                        const wchar_t *file_name,
                                        DWORD timeout_ms) {
  auto st = std::make_shared<DuplicateEventWriteState>();
  st->mode = mode;
  st->timeout_ms = timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunRawSessionProbe(
      label, file_name, timeout_ms,
      std::shared_ptr<std::atomic<bool>>(st, &st->stop),
      std::shared_ptr<std::atomic<bool>>(st, &st->client_done),
      [st](fstest::core::UniqueHandle disk, HANDLE ready) {
        st->disk = std::move(disk);
        RunDuplicateEventWritePump(st, ready);
      },
      [st](const std::wstring &target) {
        st->target = target;
        RunDuplicateEventWriteClient(st);
      }));
  SCOPED_TRACE(label);
  EXPECT_FALSE(st->client_alloc_failed.load(std::memory_order_acquire));
  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << label << ": large IRP_MJ_WRITE never observed";
  ASSERT_TRUE(st->client_done.load(std::memory_order_acquire))
      << label << ": client WriteFile thread did not finish";
  const ULONG req_len = st->request_length.load(std::memory_order_acquire);
  EXPECT_GT(req_len, static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE));

  // HandleShortOrNullWriteOutput records the rejected attempt in dup_* and the
  // subsequent full-size retry in first_*.
  EXPECT_FALSE(st->dup_timed_out.load(std::memory_order_acquire));
  const NTSTATUS fail_nt = st->dup_nt.load(std::memory_order_acquire);
  EXPECT_EQ(fail_nt, STATUS_INSUFFICIENT_RESOURCES)
      << fstest::core::FormatNtStatus(fail_nt);
  EXPECT_EQ(st->dup_info.load(std::memory_order_acquire), 0u);
  EXPECT_TRUE(st->dup_buf_untouched.load(std::memory_order_acquire));

  EXPECT_FALSE(st->first_timed_out.load(std::memory_order_acquire));
  const NTSTATUS retry_nt = st->first_nt.load(std::memory_order_acquire);
  EXPECT_EQ(retry_nt, STATUS_SUCCESS) << fstest::core::FormatNtStatus(retry_nt);
  EXPECT_EQ(st->first_info.load(std::memory_order_acquire), req_len);
  EXPECT_TRUE(st->payload_valid.load(std::memory_order_acquire));

  EXPECT_TRUE(st->write_ok.load(std::memory_order_acquire))
      << fstest::core::FormatWin32Error(
             st->write_err.load(std::memory_order_acquire));
  EXPECT_EQ(st->write_bytes.load(std::memory_order_acquire), kLargeWriteSize);
}

// Verifies a recoverable FSCTL_EVENT_WRITE failure (undersized or null output
// buffer) preserves the staged large-write payload so a subsequent full-sized
// FSCTL_EVENT_WRITE succeeds with intact data.
TEST(IoctlSecurityAndBoundsSuite,
     EventWritePreservesPayloadOnRecoverableFailure) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunEventWriteRetryAfterFailureCase(
      "short_then_retry", EventWriteProbeMode::kShortThenRetryWrite,
      L"retry_short_ew.bin", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunEventWriteRetryAfterFailureCase(
      "null_then_retry", EventWriteProbeMode::kNullThenRetryWrite,
      L"retry_null_ew.bin", timeout_ms));
}

struct StagedWriteNoEventWriteCase {
  const char *label;
  const wchar_t *file_name;
  NTSTATUS reply_status;
  ULONG reply_bytes;
  bool expect_write_ok;
  DWORD expected_err;
  DWORD expected_bytes;
};

void RunStagedWriteWithoutEventWriteCase(const StagedWriteNoEventWriteCase &tc,
                                         DWORD timeout_ms) {
  auto st = std::make_shared<DuplicateEventWriteState>();
  st->mode = EventWriteProbeMode::kSkipEventWrite;
  st->timeout_ms = timeout_ms;
  st->write_reply_status = tc.reply_status;
  st->write_reply_bytes = tc.reply_bytes;
  ASSERT_NO_FATAL_FAILURE(RunRawSessionProbe(
      tc.label, tc.file_name, timeout_ms,
      std::shared_ptr<std::atomic<bool>>(st, &st->stop),
      std::shared_ptr<std::atomic<bool>>(st, &st->client_done),
      [st](fstest::core::UniqueHandle disk, HANDLE ready) {
        st->disk = std::move(disk);
        RunDuplicateEventWritePump(st, ready);
      },
      [st](const std::wstring &target) {
        st->target = target;
        RunDuplicateEventWriteClient(st);
      }));
  SCOPED_TRACE(tc.label);
  EXPECT_FALSE(st->client_alloc_failed.load(std::memory_order_acquire));
  ASSERT_TRUE(st->tested.load(std::memory_order_acquire))
      << tc.label << ": large IRP_MJ_WRITE never observed";
  ASSERT_TRUE(st->client_done.load(std::memory_order_acquire))
      << tc.label << ": client WriteFile thread did not finish";
  constexpr ULONG kExpectedRequestLength =
      static_cast<ULONG>(sizeof(EVENT_CONTEXT)) + kLargeWriteSize;
  EXPECT_EQ(st->request_length.load(std::memory_order_acquire),
            kExpectedRequestLength);
  EXPECT_EQ(st->write_ok.load(std::memory_order_acquire), tc.expect_write_ok);
  EXPECT_EQ(st->write_err.load(std::memory_order_acquire), tc.expected_err);
  EXPECT_EQ(st->write_bytes.load(std::memory_order_acquire), tc.expected_bytes);
}

// Exercises STATUS_INSUFFICIENT_RESOURCES and STATUS_SUCCESS completions for a
// staged large write without FSCTL_EVENT_WRITE, verifying user-visible status
// and byte counts so any leaked staged EVENT_CONTEXT surfaces under Driver
// Verifier pool tracking.
TEST(IoctlSecurityAndBoundsSuite,
     StagedWriteCompletedWithoutEventWriteReturnsStatus) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunStagedWriteWithoutEventWriteCase(
      {"insufficient_resources", L"skip_ew_fail.bin",
       STATUS_INSUFFICIENT_RESOURCES, 0u, false,
       static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES), 0u},
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunStagedWriteWithoutEventWriteCase(
      {"success", L"skip_ew_ok.bin", STATUS_SUCCESS, kLargeWriteSize, true,
       ERROR_SUCCESS, kLargeWriteSize},
      timeout_ms));
}

struct GetAccessTokenOnReadState {
  std::atomic<bool> observed{false};
  std::atomic<bool> timed_out{false};
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  std::atomic<ULONG_PTR> information{0};
  std::atomic<bool> client_alloc_failed{false};
  std::atomic<bool> stop{false};
  std::atomic<bool> client_done{false};
};

void RunGetAccessTokenOnReadPump(
    const std::shared_ptr<GetAccessTokenOnReadState> &probe,
    fstest::core::UniqueHandle disk, HANDLE ready, DWORD timeout_ms) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0u);
  EVENT_INFORMATION reply{};
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  ::SetEvent(ready);
  while (!probe->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size, out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data());
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    reply = EVENT_INFORMATION{};
    reply.Length = sizeof(reply);
    reply.SerialNumber = ev->SerialNumber;
    reply.Status = STATUS_SUCCESS;
    if (ev->MajorFunction == kIrpMjCreate) {
      reply.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
      reply.Context = 1;
      reply.Operation.Create.Information = kFileOpened;
    } else if (ev->MajorFunction == kIrpMjRead &&
               !probe->observed.load(std::memory_order_relaxed)) {
      EVENT_INFORMATION req{};
      req.Length = sizeof(req);
      req.SerialNumber = ev->SerialNumber;
      EVENT_INFORMATION tok_out{};
      const FsctlOutcome tok =
          SendFsctlBounded(disk.get(), FSCTL_GET_ACCESS_TOKEN, &req,
                           static_cast<ULONG>(sizeof(req)), &tok_out,
                           static_cast<ULONG>(sizeof(tok_out)), timeout_ms);
      const ULONG64 raw_token = tok_out.Operation.AccessToken.Handle;
      if (tok.ok() && raw_token != 0 && raw_token != ~ULONG64{0}) {
        const HANDLE token_handle =
            reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(raw_token));
        if (token_handle != nullptr && token_handle != INVALID_HANDLE_VALUE) {
          ::CloseHandle(token_handle);
        }
      }
      probe->timed_out.store(tok.timed_out, std::memory_order_release);
      probe->status.store(tok.status, std::memory_order_release);
      probe->information.store(tok.information, std::memory_order_release);
      probe->observed.store(true, std::memory_order_release);
      reply.Status = STATUS_END_OF_FILE;
    }
    in_ptr = &reply;
    in_size = sizeof(reply);
  }
}

TEST(IoctlSecurityAndBoundsSuite, NonCreateSerialGetAccessTokenRejected) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto probe = std::make_shared<GetAccessTokenOnReadState>();
  ASSERT_NO_FATAL_FAILURE(RunRawSessionProbe(
      "read_serial_get_access_token", L"read_tok.bin", timeout_ms,
      std::shared_ptr<std::atomic<bool>>(probe, &probe->stop),
      std::shared_ptr<std::atomic<bool>>(probe, &probe->client_done),
      [probe, timeout_ms](fstest::core::UniqueHandle disk, HANDLE ready) {
        RunGetAccessTokenOnReadPump(probe, std::move(disk), ready, timeout_ms);
      },
      [probe, timeout_ms](const std::wstring &target) {
        VirtualBuffer buf(kBlockSize);
        if (buf.ptr == nullptr) {
          probe->client_alloc_failed.store(true, std::memory_order_release);
          probe->client_done.store(true, std::memory_order_release);
          return;
        }
        const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
        while (!probe->observed.load(std::memory_order_acquire) &&
               !probe->stop.load(std::memory_order_acquire) &&
               ::GetTickCount64() < deadline) {
          auto h = OpenNtObject(
              target, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
              FILE_SYNCHRONOUS_IO_NONALERT | FILE_NO_INTERMEDIATE_BUFFERING);
          if (h.ok()) {
            DWORD read_bytes = 0;
            static_cast<void>(::ReadFile(h.value->get(), buf.ptr, kBlockSize,
                                         &read_bytes, nullptr));
          }
          if (!probe->observed.load(std::memory_order_acquire)) {
            WaitBoundedMs(10);
          }
        }
        probe->client_done.store(true, std::memory_order_release);
      }));
  EXPECT_FALSE(probe->client_alloc_failed.load(std::memory_order_acquire));
  ASSERT_TRUE(probe->observed.load(std::memory_order_acquire))
      << "target IRP_MJ_READ never observed";
  EXPECT_FALSE(probe->timed_out.load(std::memory_order_acquire));
  const NTSTATUS got = probe->status.load(std::memory_order_acquire);
  EXPECT_EQ(got, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(got);
  EXPECT_EQ(probe->information.load(std::memory_order_acquire), 0u);
}

TEST(IoctlSecurityAndBoundsSuite, EventProcessNPullRejectsTrailingBytes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "trailing_bytes_batching_off", MalformedReplyTarget::kCreate,
      /*bad_buffer_length=*/0, STATUS_SUCCESS, timeout_ms, /*event_flags=*/0,
      /*extra_trailing_bytes=*/4));
}

TEST(IoctlSecurityAndBoundsSuite,
     EventProcessNPullRejectsTrailingBatchFragment) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunMalformedReplyCase(
      "trailing_fragment_batching_on", MalformedReplyTarget::kCreate,
      /*bad_buffer_length=*/0, STATUS_SUCCESS, timeout_ms,
      DOKAN_EVENT_ALLOW_IPC_BATCHING, /*extra_trailing_bytes=*/4));
}

bool IsDeviceNameAllZero(const EVENT_DRIVER_INFO &info) noexcept {
  return std::all_of(std::begin(info.DeviceName), std::end(info.DeviceName),
                     [](WCHAR ch) noexcept { return ch == L'\0'; });
}

TEST(IoctlSecurityAndBoundsSuite, EventStartRejectsInvalidMetadata) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  auto run_case =
      [&](const char *label,
          const std::function<void(RawEventStartParams *)> &mutate) {
        SCOPED_TRACE(label);
        RawEventStartParams params;
        mutate(&params);
        const std::vector<uint8_t> start_buf = PackEventStart(params);
        EVENT_DRIVER_INFO info{};
        std::memset(&info, kRejectPoisonByte, sizeof(info));
        const FsctlOutcome out = SendFsctlBounded(
            global.value->get(), FSCTL_EVENT_START, start_buf.data(),
            static_cast<ULONG>(start_buf.size()), &info, sizeof(info),
            timeout_ms);
        ASSERT_FALSE(out.timed_out);
        EXPECT_EQ(out.status, STATUS_SUCCESS)
            << fstest::core::FormatNtStatus(out.status);
        EXPECT_EQ(out.information, sizeof(EVENT_DRIVER_INFO));
        EXPECT_EQ(info.StructSize, DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE);
        EXPECT_EQ(info.DriverVersion, static_cast<ULONG>(DOKAN_DRIVER_VERSION));
        EXPECT_EQ(info.Status, static_cast<ULONG>(DOKAN_START_FAILED));
        EXPECT_EQ(info.DetailStatus, STATUS_REVISION_MISMATCH)
            << fstest::core::FormatNtStatus(info.DetailStatus);
        EXPECT_EQ(info.ActiveFeatures, 0ULL);
        EXPECT_EQ(info.Reserved0, 0u);
        EXPECT_EQ(info.Reserved1, 0u);
        EXPECT_EQ(info.ActualDriveLetter, L'\0');
        EXPECT_EQ(info.DeviceNumber, 0u);
        EXPECT_EQ(info.MountId, 0u);
        EXPECT_TRUE(IsDeviceNameAllZero(info));
        if (out.ok() && out.information >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
            info.Status == DOKAN_MOUNTED) {
          CleanupUnexpectedStartMount(L"", info, timeout_ms);
        }
      };

  // MountPoint and UNCName are length-delimited slices (embedded NUL and slice
  // bounds are checked in EventStartValidatesFramingAndMasksPrivateBits).
  run_case("mismatched_user_version_plus_1", [](RawEventStartParams *s) {
    s->user_version = DOKAN_DRIVER_VERSION + 1u;
  });
  run_case("mismatched_user_version_minus_1", [](RawEventStartParams *s) {
    s->user_version = DOKAN_DRIVER_VERSION - 1u;
  });
  run_case("mismatched_user_version_bit31",
           [](RawEventStartParams *s) { s->user_version = 0x80000001u; });
}

void RunEventStartBadSecurityDescriptorCase(
    const char *label,
    const std::function<void(RawEventStartParams *)> &populate_sd,
    DWORD timeout_ms) {
  SCOPED_TRACE(label);
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  RawEventStartParams params;
  params.flags = DOKAN_EVENT_CURRENT_SESSION;
  params.mount_point = slot.mount_point();
  populate_sd(&params);
  const std::vector<uint8_t> start_buf = PackEventStart(params);

  EVENT_DRIVER_INFO info{};
  const FsctlOutcome out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_START, start_buf.data(),
      static_cast<ULONG>(start_buf.size()), &info, sizeof(info), timeout_ms);
  ASSERT_FALSE(out.timed_out);
  const bool mounted = out.ok() && info.Status == DOKAN_MOUNTED;
  EXPECT_FALSE(mounted) << label << " unexpectedly mounted volume";
  if (mounted) {
    CleanupUnexpectedStartMount(slot.mount_point(), info, timeout_ms);
  }
  if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
    slot_guard.Disarm();
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartRejectsOversizedVolumeSecurityDescriptorLength) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  PSECURITY_DESCRIPTOR sd_raw = nullptr;
  ULONG sd_len = 0;
  ASSERT_NE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;BA)", SDDL_REVISION_1, &sd_raw, &sd_len),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueLocalMem<void> sd_guard(sd_raw);
  ASSERT_LE(sd_len, static_cast<ULONG>(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE));

  ASSERT_NO_FATAL_FAILURE(RunEventStartBadSecurityDescriptorCase(
      "oversized_sd_length",
      [sd_raw, sd_len](RawEventStartParams *s) {
        s->volume_security_descriptor.assign(
            VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE + 1u, 0u);
        std::memcpy(s->volume_security_descriptor.data(), sd_raw, sd_len);
      },
      timeout_ms));
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartRejectsMalformedVolumeSecurityDescriptor) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  PSECURITY_DESCRIPTOR sd_raw = nullptr;
  ULONG sd_len = 0;
  ASSERT_NE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;BA)", SDDL_REVISION_1, &sd_raw, &sd_len),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueLocalMem<void> sd_guard(sd_raw);
  ASSERT_GT(sd_len, static_cast<ULONG>(sizeof(SECURITY_DESCRIPTOR_RELATIVE)));
  ASSERT_LE(sd_len, static_cast<ULONG>(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE));

  // Truncate the self-relative SD right after the header (before its DACL) so
  // RtlValidRelativeSecurityDescriptor must reject it.
  ASSERT_NO_FATAL_FAILURE(RunEventStartBadSecurityDescriptorCase(
      "truncated_sd_length",
      [sd_raw](RawEventStartParams *s) {
        s->volume_security_descriptor.resize(
            sizeof(SECURITY_DESCRIPTOR_RELATIVE));
        std::memcpy(s->volume_security_descriptor.data(), sd_raw,
                    sizeof(SECURITY_DESCRIPTOR_RELATIVE));
      },
      timeout_ms));
}

void AssertShortFixedIoctl(HANDLE disk, ULONG code, ULONG full_size,
                           DWORD timeout_ms) {
  std::vector<uint8_t> buf(full_size > 1 ? full_size - 1u : 1u, 0u);
  const ULONG short_len = full_size > 0 ? full_size - 1u : 0u;
  const FsctlOutcome out = SendNtDeviceIoctlBounded(
      disk, code, nullptr, 0, short_len > 0 ? buf.data() : nullptr, short_len,
      timeout_ms);
  EXPECT_FALSE(out.timed_out);
  EXPECT_EQ(out.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(out.status);
}

void AssertMountDevVarQuery(HANDLE disk, ULONG code, size_t header_size,
                            size_t len_offset, std::wstring_view expected_wide,
                            DWORD timeout_ms) {
  const size_t expected_bytes = expected_wide.size() * sizeof(wchar_t);
  std::vector<uint8_t> buf(header_size + expected_bytes + 64u, 0u);
  AssertShortFixedIoctl(disk, code, static_cast<ULONG>(header_size),
                        timeout_ms);
  const FsctlOutcome hdr_only =
      SendNtDeviceIoctlBounded(disk, code, nullptr, 0, buf.data(),
                               static_cast<ULONG>(header_size), timeout_ms);
  EXPECT_FALSE(hdr_only.timed_out);
  EXPECT_EQ(hdr_only.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(hdr_only.status);
  EXPECT_EQ(hdr_only.information, header_size);
  USHORT reported_len = 0;
  std::memcpy(&reported_len, buf.data() + len_offset, sizeof(reported_len));
  EXPECT_EQ(reported_len, static_cast<USHORT>(expected_bytes));

  std::fill(buf.begin(), buf.end(), 0u);
  const FsctlOutcome full =
      SendNtDeviceIoctlBounded(disk, code, nullptr, 0, buf.data(),
                               static_cast<ULONG>(buf.size()), timeout_ms);
  EXPECT_FALSE(full.timed_out);
  EXPECT_EQ(full.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(full.status);
  EXPECT_EQ(full.information, header_size + expected_bytes);
  std::memcpy(&reported_len, buf.data() + len_offset, sizeof(reported_len));
  EXPECT_EQ(reported_len, static_cast<USHORT>(expected_bytes));
  if (full.information == header_size + expected_bytes) {
    EXPECT_EQ(std::memcmp(buf.data() + header_size, expected_wide.data(),
                          expected_bytes),
              0);
  }
}

void VerifyPartitionInfo(const PARTITION_INFORMATION &pi) {
  EXPECT_EQ(pi.RewritePartition, FALSE);
  EXPECT_EQ(pi.RecognizedPartition, FALSE);
  EXPECT_EQ(pi.PartitionType, PARTITION_ENTRY_UNUSED);
  EXPECT_EQ(pi.StartingOffset.QuadPart, 0);
  EXPECT_EQ(pi.PartitionLength.QuadPart,
            static_cast<LONGLONG>(DOKAN_DEFAULT_DISK_SIZE));
  EXPECT_EQ(pi.PartitionNumber, 0u);
}

void VerifyPartitionInfoEx(const PARTITION_INFORMATION_EX &pi) {
  EXPECT_EQ(pi.PartitionStyle, PARTITION_STYLE_MBR);
  EXPECT_EQ(pi.RewritePartition, FALSE);
  EXPECT_EQ(pi.Mbr.PartitionType, PARTITION_ENTRY_UNUSED);
  EXPECT_EQ(pi.StartingOffset.QuadPart, 0);
  EXPECT_EQ(pi.PartitionLength.QuadPart,
            static_cast<LONGLONG>(DOKAN_DEFAULT_DISK_SIZE));
  EXPECT_EQ(pi.PartitionNumber, 0u);
}

void VerifyFixedDiskIoctls(HANDLE disk, HANDLE vol_read, DWORD timeout_ms) {
  constexpr LONGLONG kExpectedCylinders =
      DOKAN_DEFAULT_DISK_SIZE / DOKAN_DEFAULT_SECTOR_SIZE / 32 / 2;

  AssertShortFixedIoctl(disk, IOCTL_DISK_GET_DRIVE_GEOMETRY,
                        sizeof(DISK_GEOMETRY), timeout_ms);
  DISK_GEOMETRY geom{};
  auto out =
      SendNtDeviceIoctlBounded(disk, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                               &geom, sizeof(geom), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(geom));
  EXPECT_EQ(geom.Cylinders.QuadPart, kExpectedCylinders);
  EXPECT_EQ(geom.MediaType, FixedMedia);
  EXPECT_EQ(geom.TracksPerCylinder, 2u);
  EXPECT_EQ(geom.SectorsPerTrack, 32u);
  EXPECT_EQ(geom.BytesPerSector, static_cast<DWORD>(DOKAN_DEFAULT_SECTOR_SIZE));

  // IOCTL_DISK_GET_DRIVE_LAYOUT requires FILE_READ_ACCESS in its CTL_CODE.
  AssertShortFixedIoctl(vol_read, IOCTL_DISK_GET_DRIVE_LAYOUT,
                        sizeof(DRIVE_LAYOUT_INFORMATION), timeout_ms);
  DRIVE_LAYOUT_INFORMATION layout{};
  out = SendNtDeviceIoctlBounded(vol_read, IOCTL_DISK_GET_DRIVE_LAYOUT, nullptr,
                                 0, &layout, sizeof(layout), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(layout));
  EXPECT_EQ(layout.PartitionCount, 1u);
  EXPECT_EQ(layout.Signature, 1u);
  VerifyPartitionInfo(layout.PartitionEntry[0]);

  AssertShortFixedIoctl(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX,
                        sizeof(DRIVE_LAYOUT_INFORMATION_EX), timeout_ms);
  DRIVE_LAYOUT_INFORMATION_EX layout_ex{};
  out = SendNtDeviceIoctlBounded(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr,
                                 0, &layout_ex, sizeof(layout_ex), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(layout_ex));
  EXPECT_EQ(layout_ex.PartitionStyle, static_cast<DWORD>(PARTITION_STYLE_MBR));
  EXPECT_EQ(layout_ex.PartitionCount, 1u);
  EXPECT_EQ(layout_ex.Mbr.Signature, 1u);
  VerifyPartitionInfoEx(layout_ex.PartitionEntry[0]);

  // IOCTL_DISK_GET_PARTITION_INFO requires FILE_READ_ACCESS in its CTL_CODE.
  AssertShortFixedIoctl(vol_read, IOCTL_DISK_GET_PARTITION_INFO,
                        sizeof(PARTITION_INFORMATION), timeout_ms);
  PARTITION_INFORMATION pi{};
  out = SendNtDeviceIoctlBounded(vol_read, IOCTL_DISK_GET_PARTITION_INFO,
                                 nullptr, 0, &pi, sizeof(pi), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(pi));
  VerifyPartitionInfo(pi);

  AssertShortFixedIoctl(disk, IOCTL_DISK_GET_PARTITION_INFO_EX,
                        sizeof(PARTITION_INFORMATION_EX), timeout_ms);
  PARTITION_INFORMATION_EX pi_ex{};
  out = SendNtDeviceIoctlBounded(disk, IOCTL_DISK_GET_PARTITION_INFO_EX,
                                 nullptr, 0, &pi_ex, sizeof(pi_ex), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(pi_ex));
  VerifyPartitionInfoEx(pi_ex);

  AssertShortFixedIoctl(disk, IOCTL_STORAGE_GET_HOTPLUG_INFO,
                        sizeof(STORAGE_HOTPLUG_INFO), timeout_ms);
  STORAGE_HOTPLUG_INFO hp{};
  out = SendNtDeviceIoctlBounded(disk, IOCTL_STORAGE_GET_HOTPLUG_INFO, nullptr,
                                 0, &hp, sizeof(hp), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(hp));
  EXPECT_EQ(hp.Size, sizeof(hp));
  EXPECT_EQ(hp.MediaRemovable, 1u);
  EXPECT_EQ(hp.MediaHotplug, 1u);
  EXPECT_EQ(hp.DeviceHotplug, 1u);
  EXPECT_EQ(hp.WriteCacheEnableOverride, 0u);

  AssertShortFixedIoctl(disk, IOCTL_VOLUME_GET_GPT_ATTRIBUTES,
                        sizeof(VOLUME_GET_GPT_ATTRIBUTES_INFORMATION),
                        timeout_ms);
  VOLUME_GET_GPT_ATTRIBUTES_INFORMATION gpt{};
  out = SendNtDeviceIoctlBounded(disk, IOCTL_VOLUME_GET_GPT_ATTRIBUTES, nullptr,
                                 0, &gpt, sizeof(gpt), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(gpt));
  EXPECT_EQ(gpt.GptAttributes, 0u);

  AssertShortFixedIoctl(disk, IOCTL_STORAGE_GET_MEDIA_TYPES_EX,
                        sizeof(GET_MEDIA_TYPES), timeout_ms);
  GET_MEDIA_TYPES mt{};
  out = SendNtDeviceIoctlBounded(disk, IOCTL_STORAGE_GET_MEDIA_TYPES_EX,
                                 nullptr, 0, &mt, sizeof(mt), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(mt));
  EXPECT_EQ(mt.DeviceType, static_cast<DWORD>(FILE_DEVICE_VIRTUAL_DISK));
  EXPECT_EQ(mt.MediaInfoCount, 1u);
  EXPECT_EQ(mt.MediaInfo[0].DeviceSpecific.DiskInfo.BytesPerSector,
            static_cast<DWORD>(DOKAN_DEFAULT_SECTOR_SIZE));
  EXPECT_EQ(mt.MediaInfo[0].DeviceSpecific.DiskInfo.Cylinders.QuadPart,
            kExpectedCylinders);

  AssertShortFixedIoctl(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER,
                        sizeof(STORAGE_DEVICE_NUMBER), timeout_ms);
  STORAGE_DEVICE_NUMBER sdn{};
  out = SendNtDeviceIoctlBounded(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr,
                                 0, &sdn, sizeof(sdn), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(sdn));
  EXPECT_EQ(sdn.DeviceNumber, 0u);
  EXPECT_EQ(sdn.PartitionNumber, static_cast<DWORD>(-1));
}

TEST(IoctlSecurityAndBoundsSuite, DiskDeviceControlBoundsAndOutput) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DiskIoctlVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kMountManagerDrive;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);
  auto disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);

  auto vol_rw = OpenNtObject(DriveVolumeNtPath(mount),
                             FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                             kShareAll, 0);
  ASSERT_TRUE(vol_rw.ok()) << fstest::core::FormatNtStatus(vol_rw.status);

  VerifyFixedDiskIoctls(disk.value->get(), vol_rw.value->get(), timeout_ms);

  const std::wstring dos_mp =
      std::wstring(L"\\DosDevices\\") +
      static_cast<wchar_t>(std::towupper(mount.mount_point()[0])) + L":";
  AssertMountDevVarQuery(disk.value->get(), kIoctlMountDevQueryDeviceName,
                         offsetof(MountDevName, name),
                         offsetof(MountDevName, name_length), disk_nt,
                         timeout_ms);
  AssertMountDevVarQuery(disk.value->get(), kIoctlMountDevQueryUniqueId,
                         offsetof(MountDevUniqueId, unique_id),
                         offsetof(MountDevUniqueId, unique_id_length), disk_nt,
                         timeout_ms);
  AssertMountDevVarQuery(
      disk.value->get(), kIoctlMountDevQuerySuggestedLinkName,
      offsetof(MountDevSuggestedLinkName, name),
      offsetof(MountDevSuggestedLinkName, name_length), dos_mp, timeout_ms);

  // User-mode callers of LINK_CREATED / LINK_DELETED are rejected with
  // STATUS_ACCESS_DENIED before MOUNTDEV_NAME input validation.
  MountDevName trunc{};
  trunc.name_length = 64;
  for (const DWORD code :
       {kIoctlMountDevLinkCreated, kIoctlMountDevLinkDeleted}) {
    const FsctlOutcome out =
        SendNtDeviceIoctlBounded(vol_rw.value->get(), code, &trunc,
                                 sizeof(trunc), nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(out.status);
  }
  vol_rw.value->reset();

  // Unsupported IOCTL_STORAGE_QUERY_PROPERTY combinations.
  STORAGE_PROPERTY_QUERY q{};
  q.PropertyId = StorageDeviceWriteCacheProperty;
  q.QueryType = PropertyExistsQuery;
  auto q_out =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), nullptr, 0, timeout_ms);
  EXPECT_EQ(q_out.status, STATUS_NOT_SUPPORTED);
  q.PropertyId = StorageAdapterProperty;
  q.QueryType = PropertyStandardQuery;
  q_out =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), nullptr, 0, timeout_ms);
  EXPECT_EQ(q_out.status, STATUS_NOT_SUPPORTED);

  disk.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // User-mode IOCTL_REDIR_QUERY_PATH(_EX) rejection on a network mount where
  // UNCName is populated (reaches the RequestorMode != KernelMode guard).
  auto net_fs = ControllableFs::Create(L"NetRedirVol");
  ScopedMount net_mount;
  MountConfig net_cfg;
  net_cfg.extra_options = DOKAN_OPTION_NETWORK;
  net_cfg.unc_name = MakeUniqueUncName(L"redir");
  ASSERT_TRUE(net_mount.Mount(net_fs, net_cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(net_fs, net_mount, timeout_ms, &error))
      << error;
  const std::wstring net_vol_nt = DriveVolumeNtPath(net_mount);
  auto net_vol = OpenNtObject(net_vol_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, 0);
  ASSERT_TRUE(net_vol.ok()) << fstest::core::FormatNtStatus(net_vol.status);
  for (const DWORD code : {kIoctlRedirQueryPath, kIoctlRedirQueryPathEx}) {
    const FsctlOutcome r = SendNtDeviceIoctlBounded(
        net_vol.value->get(), code, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_EQ(r.status, STATUS_INVALID_DEVICE_REQUEST)
        << fstest::core::FormatNtStatus(r.status);
  }
  net_vol.value->reset();
  ASSERT_TRUE(net_mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, DiskLengthInfoMatchesDefaultDiskSize) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"LenVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  // IOCTL_DISK_GET_LENGTH_INFO requires FILE_READ_ACCESS in its CTL_CODE.
  auto vol_read = OpenNtObject(
      DriveVolumeNtPath(mount),
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, 0);
  ASSERT_TRUE(vol_read.ok()) << fstest::core::FormatNtStatus(vol_read.status);
  AssertShortFixedIoctl(vol_read.value->get(), IOCTL_DISK_GET_LENGTH_INFO,
                        sizeof(GET_LENGTH_INFORMATION), timeout_ms);
  GET_LENGTH_INFORMATION gli{};
  const FsctlOutcome out = SendNtDeviceIoctlBounded(
      vol_read.value->get(), IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &gli,
      sizeof(gli), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(gli));
  EXPECT_EQ(gli.Length.QuadPart,
            static_cast<LONGLONG>(DOKAN_DEFAULT_DISK_SIZE));
  vol_read.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     VolumeDiskExtentsChecksBoundsAndPopulatesExtent) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"ExtVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  auto disk = OpenNtObject(KernelDeviceToNtPath(kernel_device),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);
  AssertShortFixedIoctl(disk.value->get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                        sizeof(VOLUME_DISK_EXTENTS), timeout_ms);
  VOLUME_DISK_EXTENTS ext{};
  const FsctlOutcome out = SendNtDeviceIoctlBounded(
      disk.value->get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &ext,
      sizeof(ext), timeout_ms);
  EXPECT_EQ(out.status, STATUS_SUCCESS);
  EXPECT_EQ(out.information, sizeof(ext));
  EXPECT_EQ(ext.NumberOfDiskExtents, 1u);
  EXPECT_EQ(ext.Extents[0].ExtentLength.QuadPart,
            static_cast<LONGLONG>(DOKAN_DEFAULT_DISK_SIZE));
  disk.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     StorageQueryPropertyValidatesOutputBufferAndPopulatesDescriptor) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PropVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  auto disk = OpenNtObject(KernelDeviceToNtPath(kernel_device),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);

  // Undersized input buffer must return STATUS_BUFFER_TOO_SMALL without
  // asserting even when both input and output lengths are 0.
  const FsctlOutcome zero_in =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_EQ(zero_in.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(zero_in.status);
  EXPECT_EQ(zero_in.information, 0u);

  // Oversized input paired with undersized output must still check output size.
  std::vector<uint8_t> padded_in(64u, 0u);
  auto *pq = reinterpret_cast<STORAGE_PROPERTY_QUERY *>(padded_in.data());
  pq->PropertyId = StorageDeviceProperty;
  pq->QueryType = PropertyStandardQuery;
  uint8_t tiny_out[4] = {};
  const FsctlOutcome short_out = SendNtDeviceIoctlBounded(
      disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY, padded_in.data(),
      static_cast<ULONG>(padded_in.size()), tiny_out, sizeof(tiny_out),
      timeout_ms);
  EXPECT_EQ(short_out.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(short_out.status);
  EXPECT_EQ(short_out.information, 0u);

  // 8-byte STORAGE_DESCRIPTOR_HEADER probe reports full descriptor size.
  STORAGE_PROPERTY_QUERY q{};
  q.PropertyId = StorageDeviceProperty;
  q.QueryType = PropertyStandardQuery;
  STORAGE_DESCRIPTOR_HEADER hdr{};
  const FsctlOutcome hdr_out =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), &hdr, sizeof(hdr), timeout_ms);
  EXPECT_EQ(hdr_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(hdr_out.status);
  EXPECT_EQ(hdr_out.information, sizeof(STORAGE_DESCRIPTOR_HEADER));
  EXPECT_EQ(hdr.Version, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(hdr.Size, sizeof(STORAGE_DEVICE_DESCRIPTOR));

  // Standard input size with full descriptor output must populate descriptor.
  STORAGE_DEVICE_DESCRIPTOR desc{};
  const FsctlOutcome full_out =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), &desc, sizeof(desc), timeout_ms);
  EXPECT_EQ(full_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(full_out.status);
  EXPECT_EQ(full_out.information, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(desc.Version, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(desc.Size, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(desc.BusType, BusTypeVirtual);
  EXPECT_EQ(desc.RemovableMedia, FALSE);

  // PropertyExistsQuery only requires STORAGE_PROPERTY_QUERY input size and
  // succeeds only for supported properties.
  q.PropertyId = StorageDeviceProperty;
  q.QueryType = PropertyExistsQuery;
  const FsctlOutcome exists_out =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), nullptr, 0, timeout_ms);
  EXPECT_EQ(exists_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(exists_out.status);
  EXPECT_EQ(exists_out.information, 0u);

  q.PropertyId = StorageDeviceUniqueIdProperty;
  q.QueryType = PropertyExistsQuery;
  const FsctlOutcome unsup_exists =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), nullptr, 0, timeout_ms);
  EXPECT_EQ(unsup_exists.status, STATUS_NOT_SUPPORTED)
      << fstest::core::FormatNtStatus(unsup_exists.status);

  // Unsupported property IDs and query types return STATUS_NOT_SUPPORTED.
  q.PropertyId = StorageDeviceUniqueIdProperty;
  q.QueryType = PropertyStandardQuery;
  const FsctlOutcome unsup_prop =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), &desc, sizeof(desc), timeout_ms);
  EXPECT_EQ(unsup_prop.status, STATUS_NOT_SUPPORTED)
      << fstest::core::FormatNtStatus(unsup_prop.status);

  q.PropertyId = StorageDeviceProperty;
  q.QueryType = PropertyMaskQuery;
  const FsctlOutcome unsup_type =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_STORAGE_QUERY_PROPERTY,
                               &q, sizeof(q), &desc, sizeof(desc), timeout_ms);
  EXPECT_EQ(unsup_type.status, STATUS_NOT_SUPPORTED)
      << fstest::core::FormatNtStatus(unsup_type.status);

  disk.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // Removable mount must reflect FILE_REMOVABLE_MEDIA in RemovableMedia
  // through the VPB volume handle path.
  auto rem_fs = ControllableFs::Create(L"RemProp");
  ScopedMount rem_mount;
  MountConfig rem_cfg;
  rem_cfg.extra_options = DOKAN_OPTION_REMOVABLE;
  ASSERT_TRUE(rem_mount.Mount(rem_fs, rem_cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(rem_fs, rem_mount, timeout_ms, &error))
      << error;
  auto rem_vol = OpenNtObject(
      DriveVolumeNtPath(rem_mount),
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, 0);
  ASSERT_TRUE(rem_vol.ok()) << fstest::core::FormatNtStatus(rem_vol.status);
  EXPECT_EQ(rem_vol.information, kFileOpened);
  q.PropertyId = StorageDeviceProperty;
  q.QueryType = PropertyStandardQuery;
  STORAGE_DEVICE_DESCRIPTOR rem_desc{};
  const FsctlOutcome rem_out = SendNtDeviceIoctlBounded(
      rem_vol.value->get(), IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
      &rem_desc, sizeof(rem_desc), timeout_ms);
  EXPECT_EQ(rem_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rem_out.status);
  EXPECT_EQ(rem_out.information, sizeof(STORAGE_DEVICE_DESCRIPTOR));
  EXPECT_EQ(rem_desc.RemovableMedia, TRUE);
  EXPECT_EQ(rem_desc.BusType, BusTypeVirtual);
  rem_vol.value->reset();
  ASSERT_TRUE(rem_mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, VolumeBaseIoctlsRouteOnlyOnVolumeHandles) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"VolRoute");
  fs->SeedFile(L"\\regular.txt", {'h', 'e', 'l', 'l', 'o'});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Include FILE_READ_DATA so I/O Manager traverses the VPB to
  // Vcb->DeviceObject (reaching VolumeDeviceControl) rather than opening
  // Dcb->DeviceObject directly.
  auto vol = OpenNtObject(DriveVolumeNtPath(mount),
                          FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, 0);
  ASSERT_TRUE(vol.ok()) << fstest::core::FormatNtStatus(vol.status);
  EXPECT_EQ(vol.information, kFileOpened);

  // Confirm VPB traversal: FSCTL_IS_VOLUME_MOUNTED succeeds only on Vcb
  // handles.
  const FsctlOutcome mounted =
      SendFsctlBounded(vol.value->get(), FSCTL_IS_VOLUME_MOUNTED, nullptr, 0,
                       nullptr, 0, timeout_ms);
  EXPECT_EQ(mounted.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(mounted.status);

  VOLUME_GET_GPT_ATTRIBUTES_INFORMATION gpt{};
  const FsctlOutcome vol_gpt = SendNtDeviceIoctlBounded(
      vol.value->get(), IOCTL_VOLUME_GET_GPT_ATTRIBUTES, nullptr, 0, &gpt,
      sizeof(gpt), timeout_ms);
  EXPECT_EQ(vol_gpt.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(vol_gpt.status);
  EXPECT_EQ(vol_gpt.information, sizeof(gpt));
  EXPECT_EQ(gpt.GptAttributes, 0u);

  VOLUME_DISK_EXTENTS ext{};
  const FsctlOutcome vol_ext = SendNtDeviceIoctlBounded(
      vol.value->get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &ext,
      sizeof(ext), timeout_ms);
  EXPECT_EQ(vol_ext.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(vol_ext.status);
  EXPECT_EQ(vol_ext.information, sizeof(ext));
  EXPECT_EQ(ext.NumberOfDiskExtents, 1u);
  EXPECT_EQ(ext.Extents[0].DiskNumber, 0u);
  EXPECT_EQ(ext.Extents[0].StartingOffset.QuadPart, 0);
  EXPECT_EQ(ext.Extents[0].ExtentLength.QuadPart,
            static_cast<LONGLONG>(DOKAN_DEFAULT_DISK_SIZE));

  // Regular file and directory handles must reject IOCTL_VOLUME_* with
  // STATUS_INVALID_PARAMETER.
  const std::wstring file_nt = DriveVolumeNtPath(mount) + L"\\regular.txt";
  auto file = OpenNtObject(file_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(file.ok()) << fstest::core::FormatNtStatus(file.status);

  const std::wstring dir_nt = DriveVolumeNtPath(mount) + L"\\";
  auto dir = OpenNtObject(dir_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                          FILE_DIRECTORY_FILE);
  ASSERT_TRUE(dir.ok()) << fstest::core::FormatNtStatus(dir.status);

  for (HANDLE non_vol : {file.value->get(), dir.value->get()}) {
    const FsctlOutcome non_vol_gpt =
        SendNtDeviceIoctlBounded(non_vol, IOCTL_VOLUME_GET_GPT_ATTRIBUTES,
                                 nullptr, 0, &gpt, sizeof(gpt), timeout_ms);
    EXPECT_EQ(non_vol_gpt.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(non_vol_gpt.status);

    const FsctlOutcome non_vol_ext =
        SendNtDeviceIoctlBounded(non_vol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                                 nullptr, 0, &ext, sizeof(ext), timeout_ms);
    EXPECT_EQ(non_vol_ext.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(non_vol_ext.status);
  }

  dir.value->reset();
  file.value->reset();
  vol.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     MediaTypesExAndDiskWritableReflectWriteProtectOption) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  for (const bool write_protect : {false, true}) {
    auto fs = ControllableFs::Create(write_protect ? L"RoMedia" : L"RwMedia");
    ScopedMount mount;
    MountConfig cfg;
    if (write_protect) {
      cfg.extra_options = DOKAN_OPTION_WRITE_PROTECT;
    }
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    auto vol = OpenNtObject(DriveVolumeNtPath(mount),
                            FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, 0);
    ASSERT_TRUE(vol.ok()) << fstest::core::FormatNtStatus(vol.status);
    EXPECT_EQ(vol.information, kFileOpened);

    const FsctlOutcome writable =
        SendNtDeviceIoctlBounded(vol.value->get(), IOCTL_DISK_IS_WRITABLE,
                                 nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_EQ(writable.status,
              write_protect ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(writable.status);

    GET_MEDIA_TYPES mt{};
    const FsctlOutcome media = SendNtDeviceIoctlBounded(
        vol.value->get(), IOCTL_STORAGE_GET_MEDIA_TYPES_EX, nullptr, 0, &mt,
        sizeof(mt), timeout_ms);
    EXPECT_EQ(media.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(media.status);
    EXPECT_EQ(media.information, sizeof(mt));
    const DWORD expected_chars =
        MEDIA_CURRENTLY_MOUNTED |
        (write_protect ? (MEDIA_READ_ONLY | MEDIA_WRITE_PROTECTED)
                       : MEDIA_READ_WRITE);
    EXPECT_EQ(mt.MediaInfo[0].DeviceSpecific.DiskInfo.MediaCharacteristics,
              expected_chars);

    VOLUME_GET_GPT_ATTRIBUTES_INFORMATION gpt{};
    const FsctlOutcome gpt_out = SendNtDeviceIoctlBounded(
        vol.value->get(), IOCTL_VOLUME_GET_GPT_ATTRIBUTES, nullptr, 0, &gpt,
        sizeof(gpt), timeout_ms);
    EXPECT_EQ(gpt_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(gpt_out.status);
    EXPECT_EQ(gpt.GptAttributes,
              write_protect ? GPT_BASIC_DATA_ATTRIBUTE_READ_ONLY : 0ULL);

    vol.value->reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

void AssertUserModeMountDevLinkDenied(HANDLE target,
                                      const std::vector<uint8_t> &valid_payload,
                                      DWORD timeout_ms) {
  std::vector<uint8_t> odd_payload(offsetof(MountDevName, name) + 4u, 0u);
  auto *odd = reinterpret_cast<MountDevName *>(odd_payload.data());
  odd->name_length = 3u;
  MountDevName trunc{};
  trunc.name_length = 64u;

  for (const DWORD code :
       {kIoctlMountDevLinkCreated, kIoctlMountDevLinkDeleted}) {
    const FsctlOutcome valid_out = SendNtDeviceIoctlBounded(
        target, code, valid_payload.data(),
        static_cast<ULONG>(valid_payload.size()), nullptr, 0, timeout_ms);
    EXPECT_FALSE(valid_out.timed_out);
    EXPECT_EQ(valid_out.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(valid_out.status);

    const FsctlOutcome odd_out = SendNtDeviceIoctlBounded(
        target, code, odd_payload.data(),
        static_cast<ULONG>(odd_payload.size()), nullptr, 0, timeout_ms);
    EXPECT_FALSE(odd_out.timed_out);
    EXPECT_EQ(odd_out.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(odd_out.status);

    const FsctlOutcome trunc_out = SendNtDeviceIoctlBounded(
        target, code, &trunc, sizeof(trunc), nullptr, 0, timeout_ms);
    EXPECT_FALSE(trunc_out.timed_out);
    EXPECT_EQ(trunc_out.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(trunc_out.status);
  }
}

TEST(IoctlSecurityAndBoundsSuite, MountDevLinkIoctlsRejectUserModeCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"LinkIoctlVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kMountManagerDrive;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::vector<uint8_t> non_dos =
      BuildMountDevNamePayload(L"\\Device\\DokanTestNonDosLink");

  auto vol_rw = OpenNtObject(DriveVolumeNtPath(mount),
                             FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                             kShareAll, 0);
  ASSERT_TRUE(vol_rw.ok()) << fstest::core::FormatNtStatus(vol_rw.status);
  AssertUserModeMountDevLinkDenied(vol_rw.value->get(), non_dos, timeout_ms);
  vol_rw.value->reset();

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  auto disk_rw = OpenNtObject(KernelDeviceToNtPath(kernel_device),
                              FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk_rw.ok()) << fstest::core::FormatNtStatus(disk_rw.status);
  AssertUserModeMountDevLinkDenied(disk_rw.value->get(), non_dos, timeout_ms);
  disk_rw.value->reset();

  std::wstring mount_root = mount.mount_point();
  if (!mount_root.empty() && mount_root.back() != L'\\') {
    mount_root.push_back(L'\\');
  }
  wchar_t volume_guid[64] = {};
  ASSERT_NE(::GetVolumeNameForVolumeMountPointW(
                mount_root.c_str(), volume_guid,
                static_cast<DWORD>(std::size(volume_guid))),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  std::wstring guid_nt(volume_guid);
  if (!guid_nt.empty() && guid_nt.back() == L'\\') {
    guid_nt.pop_back();
  }
  if (guid_nt.rfind(L"\\\\?\\", 0) == 0) {
    guid_nt.replace(0, 4, L"\\??\\");
  }
  auto guid_rw = OpenNtObject(
      guid_nt, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll, 0);
  ASSERT_TRUE(guid_rw.ok()) << fstest::core::FormatNtStatus(guid_rw.status);
  AssertUserModeMountDevLinkDenied(guid_rw.value->get(), non_dos, timeout_ms);
  guid_rw.value->reset();

  error.clear();
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

bool ValidateSuggestedLinkName(const std::vector<uint8_t> &buf,
                               const FsctlOutcome &out,
                               std::wstring_view expected_a,
                               std::wstring_view expected_b) noexcept {
  if (!out.succeeded_strict()) {
    return false;
  }
  constexpr size_t kHeaderSize = offsetof(MountDevSuggestedLinkName, name);
  if (out.information < kHeaderSize || out.information > buf.size()) {
    return false;
  }
  USHORT name_bytes = 0;
  std::memcpy(&name_bytes,
              buf.data() + offsetof(MountDevSuggestedLinkName, name_length),
              sizeof(name_bytes));
  if (out.information != kHeaderSize + name_bytes ||
      (name_bytes % sizeof(wchar_t)) != 0) {
    return false;
  }
  const std::wstring_view actual(
      reinterpret_cast<const wchar_t *>(buf.data() + kHeaderSize),
      name_bytes / sizeof(wchar_t));
  return actual == expected_a || actual == expected_b;
}

bool QueryDosDeviceFirstTarget(const std::wstring &dos_name,
                               std::wstring *target_out, DWORD *error_out) {
  constexpr DWORD kTargetBufChars = 512u;
  wchar_t buffer[kTargetBufChars]{};
  const DWORD chars =
      ::QueryDosDeviceW(dos_name.c_str(), buffer, kTargetBufChars);
  if (chars == 0u) {
    if (error_out != nullptr) {
      *error_out = ::GetLastError();
    }
    return false;
  }
  if (target_out != nullptr) {
    *target_out = buffer;
  }
  if (error_out != nullptr) {
    *error_out = ERROR_SUCCESS;
  }
  return true;
}

enum class DosTargetCheck { kMatches, kAbsentOrOther, kQueryFailed };

DosTargetCheck CheckDosLinkTarget(const std::wstring &dos_name,
                                  const std::wstring &target) {
  std::wstring current;
  DWORD err = ERROR_SUCCESS;
  if (!QueryDosDeviceFirstTarget(dos_name, &current, &err)) {
    return (err == ERROR_FILE_NOT_FOUND) ? DosTargetCheck::kAbsentOrOther
                                         : DosTargetCheck::kQueryFailed;
  }
  return (::_wcsicmp(current.c_str(), target.c_str()) == 0)
             ? DosTargetCheck::kMatches
             : DosTargetCheck::kAbsentOrOther;
}

NTSTATUS MountMgrCreatePoint(HANDLE mgr_handle, std::wstring_view symbolic_link,
                             std::wstring_view device_name, DWORD timeout_ms) {
  const size_t link_bytes = symbolic_link.size() * sizeof(wchar_t);
  const size_t dev_bytes = device_name.size() * sizeof(wchar_t);
  const size_t total =
      sizeof(MountMgrCreatePointInput) + link_bytes + dev_bytes;
  std::vector<uint8_t> buf(total, 0u);
  auto *in = reinterpret_cast<MountMgrCreatePointInput *>(buf.data());
  in->symbolic_link_name_offset =
      static_cast<USHORT>(sizeof(MountMgrCreatePointInput));
  in->symbolic_link_name_length = static_cast<USHORT>(link_bytes);
  in->device_name_offset =
      static_cast<USHORT>(sizeof(MountMgrCreatePointInput) + link_bytes);
  in->device_name_length = static_cast<USHORT>(dev_bytes);
  std::memcpy(buf.data() + in->symbolic_link_name_offset, symbolic_link.data(),
              link_bytes);
  std::memcpy(buf.data() + in->device_name_offset, device_name.data(),
              dev_bytes);
  const FsctlOutcome out = SendNtDeviceIoctlBounded(
      mgr_handle, kIoctlMountMgrCreatePoint, buf.data(),
      static_cast<ULONG>(buf.size()), nullptr, 0, timeout_ms);
  return out.timed_out ? STATUS_TIMEOUT : out.status;
}

NTSTATUS MountMgrDeletePoint(HANDLE mgr_handle, DWORD ioctl_code,
                             std::wstring_view symbolic_link,
                             std::wstring_view device_name, DWORD timeout_ms) {
  const size_t link_bytes = symbolic_link.size() * sizeof(wchar_t);
  const size_t dev_bytes = device_name.size() * sizeof(wchar_t);
  const size_t total = sizeof(MountMgrMountPoint) + link_bytes + dev_bytes;
  std::vector<uint8_t> in_buf(total, 0u);
  auto *in = reinterpret_cast<MountMgrMountPoint *>(in_buf.data());
  in->symbolic_link_name_offset =
      static_cast<ULONG>(sizeof(MountMgrMountPoint));
  in->symbolic_link_name_length = static_cast<USHORT>(link_bytes);
  in->device_name_offset =
      static_cast<ULONG>(sizeof(MountMgrMountPoint) + link_bytes);
  in->device_name_length = static_cast<USHORT>(dev_bytes);
  std::memcpy(in_buf.data() + in->symbolic_link_name_offset,
              symbolic_link.data(), link_bytes);
  std::memcpy(in_buf.data() + in->device_name_offset, device_name.data(),
              dev_bytes);
  std::vector<uint8_t> out_buf(4096u, 0u);
  const FsctlOutcome out = SendNtDeviceIoctlBounded(
      mgr_handle, ioctl_code, in_buf.data(), static_cast<ULONG>(in_buf.size()),
      out_buf.data(), static_cast<ULONG>(out_buf.size()), timeout_ms);
  return out.timed_out ? STATUS_TIMEOUT : out.status;
}

// Polls IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME until dokan3.sys reflects
// `expected_dos` (confirming HandleMountDevLinkCreated updated
// Dcb->MountPoint).
NTSTATUS WaitForSuggestedLinkName(HANDLE disk_handle,
                                  std::wstring_view expected_dos,
                                  DWORD timeout_ms) {
  std::vector<uint8_t> buf(256u, 0u);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    const FsctlOutcome out = SendNtDeviceIoctlBounded(
        disk_handle, kIoctlMountDevQuerySuggestedLinkName, nullptr, 0,
        buf.data(), static_cast<ULONG>(buf.size()), timeout_ms);
    if (ValidateSuggestedLinkName(buf, out, expected_dos, expected_dos)) {
      return STATUS_SUCCESS;
    }
    if (out.timed_out) {
      return STATUS_TIMEOUT;
    }
    WaitBoundedMs(5);
  }
  return STATUS_TIMEOUT;
}

// Reassigns a Mount Manager drive letter from `from_letter` to `to_letter`
// without triggering IOCTL_MOUNTDEV_LINK_DELETED unmount:
// 1. Delete `from_letter` from Mount Manager's DB (`DELETE_POINTS_DBONLY`) so
//    Mount Manager permits creating the replacement drive letter.
// 2. Create `to_letter` (`CREATE_POINT`), driving a real KernelMode
//    `IOCTL_MOUNTDEV_LINK_CREATED` notification to dokan3.sys, and wait until
//    `Dcb->MountPoint` reflects `to_letter`.
// 3. Delete `from_letter` via `IOCTL_MOUNTMGR_DELETE_POINTS`, removing it from
//    Mount Manager's in-memory link list and `\GLOBAL??\` (driving a real
//    KernelMode `IOCTL_MOUNTDEV_LINK_DELETED` that dokan3.sys safely ignores
//    because `Dcb->MountPoint` is already `to_letter`).
NTSTATUS ReassignMountMgrDriveLetter(HANDLE mgr_handle, HANDLE disk_handle,
                                     wchar_t from_letter, wchar_t to_letter,
                                     const std::wstring &disk_nt,
                                     DWORD timeout_ms,
                                     bool allow_missing_source,
                                     std::atomic<wchar_t> *active_letter) {
  const std::wstring to_dos =
      std::wstring(L"\\DosDevices\\") + to_letter + L":";
  if (from_letter != 0) {
    const std::wstring from_dos =
        std::wstring(L"\\DosDevices\\") + from_letter + L":";
    const NTSTATUS db_del =
        MountMgrDeletePoint(mgr_handle, kIoctlMountMgrDeletePointsDbOnly,
                            from_dos, disk_nt, timeout_ms);
    if (db_del != STATUS_SUCCESS &&
        (!allow_missing_source || db_del != STATUS_OBJECT_NAME_NOT_FOUND)) {
      return db_del;
    }
    if (db_del == STATUS_SUCCESS && active_letter != nullptr) {
      active_letter->store(0, std::memory_order_release);
    }
  }
  const NTSTATUS create_status =
      MountMgrCreatePoint(mgr_handle, to_dos, disk_nt, timeout_ms);
  if (create_status != STATUS_SUCCESS) {
    return create_status;
  }
  if (active_letter != nullptr) {
    active_letter->store(to_letter, std::memory_order_release);
  }
  const NTSTATUS observed =
      WaitForSuggestedLinkName(disk_handle, to_dos, timeout_ms);
  if (observed != STATUS_SUCCESS) {
    return observed;
  }
  if (from_letter != 0) {
    const std::wstring from_dos =
        std::wstring(L"\\DosDevices\\") + from_letter + L":";
    const NTSTATUS full_del = MountMgrDeletePoint(
        mgr_handle, kIoctlMountMgrDeletePoints, from_dos, disk_nt, timeout_ms);
    if (full_del != STATUS_SUCCESS &&
        (!allow_missing_source || full_del != STATUS_OBJECT_NAME_NOT_FOUND)) {
      return full_del;
    }
    const std::wstring from_drive = std::wstring(1, from_letter) + L":";
    if (CheckDosLinkTarget(from_drive, disk_nt) !=
        DosTargetCheck::kAbsentOrOther) {
      return STATUS_UNSUCCESSFUL;
    }
  }
  return STATUS_SUCCESS;
}

// Restores the original Mount Manager drive letter on scope exit so unmount
// deletes the expected symbolic link even if an assertion aborts a race test.
struct RestoreMountPointGuard {
  std::wstring disk_nt;
  wchar_t orig_letter = 0;
  wchar_t alt_letter = 0;
  std::shared_ptr<std::atomic<wchar_t>> active_letter;
  DWORD timeout = 0;
  bool armed = true;

  bool RestoreNow() {
    if (!armed || active_letter == nullptr) {
      return true;
    }
    armed = false;
    const wchar_t cur = active_letter->load(std::memory_order_acquire);
    if (cur == orig_letter) {
      return true;
    }
    auto mgr = OpenNtObject(L"\\Device\\MountPointManager",
                            FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    auto disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (!mgr.ok() || !disk.ok()) {
      if (disk.ok()) {
        (void)SendFsctlBounded(disk.value->get(), FSCTL_EVENT_RELEASE, nullptr,
                               0, nullptr, 0, timeout);
      }
      return false;
    }
    const NTSTATUS status = ReassignMountMgrDriveLetter(
        mgr.value->get(), disk.value->get(), cur, orig_letter, disk_nt, timeout,
        /*allow_missing_source=*/true, active_letter.get());
    if (status != STATUS_SUCCESS) {
      // Fall back to releasing via the immutable disk handle so a scoped
      // fixture never hangs waiting to unmount by a stale drive letter.
      (void)SendFsctlBounded(disk.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                             nullptr, 0, timeout);
      return false;
    }
    if (cur == 0 && alt_letter != 0) {
      const std::wstring alt_dos =
          std::wstring(L"\\DosDevices\\") + alt_letter + L":";
      (void)MountMgrDeletePoint(mgr.value->get(), kIoctlMountMgrDeletePoints,
                                alt_dos, disk_nt, timeout);
    }
    return true;
  }

  ~RestoreMountPointGuard() {
    if (!RestoreNow()) {
      ADD_FAILURE() << "RestoreMountPointGuard failed to restore drive letter";
    }
  }
};

struct RaceChannel {
  std::atomic<int> ops{0};
  std::atomic<int> errors{0};
  std::atomic<NTSTATUS> first_status{STATUS_SUCCESS};
};

void RecordRaceStatus(RaceChannel *channel, NTSTATUS status) noexcept {
  NTSTATUS expected = STATUS_SUCCESS;
  channel->first_status.compare_exchange_strong(expected, status,
                                                std::memory_order_acq_rel);
  channel->errors.fetch_add(1, std::memory_order_release);
}

NTSTATUS OutcomeFailureStatus(const FsctlOutcome &out) noexcept {
  if (out.timed_out) {
    return STATUS_TIMEOUT;
  }
  return (out.status != STATUS_SUCCESS) ? out.status : STATUS_UNSUCCESSFUL;
}

std::string FormatChannelStatus(const RaceChannel &channel) {
  return fstest::core::FormatNtStatus(
      channel.first_status.load(std::memory_order_acquire));
}

template <size_t N>
void WaitForChannelsWarm(const std::array<const RaceChannel *, N> &channels,
                         DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    bool all_warm = true;
    for (const RaceChannel *ch : channels) {
      if (ch->errors.load(std::memory_order_acquire) > 0) {
        return;
      }
      if (ch->ops.load(std::memory_order_acquire) == 0) {
        all_warm = false;
      }
    }
    if (all_warm) {
      return;
    }
    WaitBoundedMs(5);
  }
}

struct MountPointRaceState {
  std::atomic<bool> stop{false};
  std::shared_ptr<std::atomic<wchar_t>> active_letter;
  RaceChannel writer;
  RaceChannel query;
  RaceChannel del;
  RaceChannel list;
  RaceChannel create;
  std::atomic<DWORD> list_open_error{ERROR_SUCCESS};
  std::wstring disk_nt;
  std::wstring probe_nt;
  std::wstring orig_dos;
  std::wstring alt_dos;
  wchar_t orig_letter = 0;
  wchar_t alt_letter = 0;
  std::vector<uint8_t> non_matching_delete;
  DWORD timeout_ms = 0;
  int iterations = 0;
};

std::string FormatListError(const MountPointRaceState &state) {
  const DWORD open_err = state.list_open_error.load(std::memory_order_acquire);
  if (open_err != ERROR_SUCCESS) {
    return fstest::core::FormatWin32Error(open_err);
  }
  return FormatChannelStatus(state.list);
}

void RunMountMgrDriveLetterSwap(const std::wstring &disk_nt,
                                wchar_t orig_letter, wchar_t alt_letter,
                                DWORD timeout_ms, int iterations,
                                const std::atomic<bool> &stop,
                                std::atomic<wchar_t> *active_letter,
                                RaceChannel *channel) {
  auto mgr = OpenNtObject(L"\\Device\\MountPointManager",
                          FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!mgr.ok()) {
    RecordRaceStatus(channel, mgr.status);
    return;
  }
  auto disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!disk.ok()) {
    RecordRaceStatus(channel, disk.status);
    return;
  }
  wchar_t current = orig_letter;
  for (int i = 0; i < iterations && !stop.load(std::memory_order_acquire);
       ++i) {
    const wchar_t next = (current == orig_letter) ? alt_letter : orig_letter;
    const NTSTATUS status = ReassignMountMgrDriveLetter(
        mgr.value->get(), disk.value->get(), current, next, disk_nt, timeout_ms,
        /*allow_missing_source=*/false, active_letter);
    if (status != STATUS_SUCCESS) {
      RecordRaceStatus(channel, status);
      return;
    }
    current = next;
    channel->ops.fetch_add(1, std::memory_order_relaxed);
  }
  if (current != orig_letter) {
    const NTSTATUS status = ReassignMountMgrDriveLetter(
        mgr.value->get(), disk.value->get(), current, orig_letter, disk_nt,
        timeout_ms, /*allow_missing_source=*/false, active_letter);
    if (status != STATUS_SUCCESS) {
      RecordRaceStatus(channel, status);
    }
  }
}

void RunMountPointWriter(const std::shared_ptr<MountPointRaceState> &state) {
  RunMountMgrDriveLetterSwap(state->disk_nt, state->orig_letter,
                             state->alt_letter, state->timeout_ms,
                             state->iterations, state->stop,
                             state->active_letter.get(), &state->writer);
}

void RunMountPointQueryReader(
    const std::shared_ptr<MountPointRaceState> &state) {
  std::vector<uint8_t> buf(256u, 0u);
  auto h = OpenNtObject(state->disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!h.ok()) {
    RecordRaceStatus(&state->query, h.status);
    return;
  }
  while (!state->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome out = SendNtDeviceIoctlBounded(
        h.value->get(), kIoctlMountDevQuerySuggestedLinkName, nullptr, 0,
        buf.data(), static_cast<ULONG>(buf.size()), state->timeout_ms);
    if (!ValidateSuggestedLinkName(buf, out, state->orig_dos, state->alt_dos)) {
      RecordRaceStatus(&state->query, OutcomeFailureStatus(out));
      return;
    }
    state->query.ops.fetch_add(1, std::memory_order_release);
  }
}

void RunMountPointDeleteReader(
    const std::shared_ptr<MountPointRaceState> &state) {
  auto h = OpenNtObject(state->disk_nt,
                        FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!h.ok()) {
    RecordRaceStatus(&state->del, h.status);
    return;
  }
  while (!state->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome out = SendNtDeviceIoctlBounded(
        h.value->get(), kIoctlMountDevLinkDeleted,
        state->non_matching_delete.data(),
        static_cast<ULONG>(state->non_matching_delete.size()), nullptr, 0,
        state->timeout_ms);
    if (out.timed_out || out.status != STATUS_ACCESS_DENIED) {
      RecordRaceStatus(&state->del,
                       out.timed_out ? STATUS_TIMEOUT : out.status);
      return;
    }
    state->del.ops.fetch_add(1, std::memory_order_release);
  }
}

void RunMountPointCreateReader(
    const std::shared_ptr<MountPointRaceState> &state) {
  while (!state->stop.load(std::memory_order_acquire)) {
    auto h = OpenNtObject(state->probe_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, 0);
    if (!h.ok() && h.status != STATUS_OBJECT_NAME_NOT_FOUND) {
      RecordRaceStatus(&state->create, h.status);
      return;
    }
    state->create.ops.fetch_add(1, std::memory_order_release);
  }
}

void RunMountPointListReader(
    const std::shared_ptr<MountPointRaceState> &state) {
  std::vector<uint8_t> buf(64u * 1024u, 0u);
  auto global = OpenGlobalControlDevice(GENERIC_READ);
  if (!global.ok()) {
    DWORD expected = ERROR_SUCCESS;
    state->list_open_error.compare_exchange_strong(expected, global.error,
                                                   std::memory_order_acq_rel);
    state->list.errors.fetch_add(1, std::memory_order_release);
    return;
  }
  while (!state->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0,
        buf.data(), static_cast<ULONG>(buf.size()), state->timeout_ms);
    if (!out.succeeded_strict()) {
      RecordRaceStatus(&state->list, OutcomeFailureStatus(out));
      return;
    }
    state->list.ops.fetch_add(1, std::memory_order_release);
  }
}

void AssertReadersCleanAndWarm(const MountPointRaceState &state) {
  ASSERT_EQ(state.query.errors.load(std::memory_order_acquire), 0)
      << FormatChannelStatus(state.query);
  ASSERT_EQ(state.del.errors.load(std::memory_order_acquire), 0)
      << FormatChannelStatus(state.del);
  ASSERT_EQ(state.create.errors.load(std::memory_order_acquire), 0)
      << FormatChannelStatus(state.create);
  ASSERT_EQ(state.list.errors.load(std::memory_order_acquire), 0)
      << FormatListError(state);
  ASSERT_GT(state.query.ops.load(std::memory_order_acquire), 0);
  ASSERT_GT(state.del.ops.load(std::memory_order_acquire), 0);
  ASSERT_GT(state.create.ops.load(std::memory_order_acquire), 0);
  ASSERT_GT(state.list.ops.load(std::memory_order_acquire), 0);
}

// Regression test for #1572: real Mount Manager drive-letter reassignments
// (driving kernel-mode IOCTL_MOUNTDEV_LINK_CREATED replacements of
// dcb->MountPoint) racing IRP_MJ_CREATE,
// IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME, user-mode
// IOCTL_MOUNTDEV_LINK_DELETED rejection, and FSCTL_EVENT_MOUNTPOINT_LIST.
TEST(IoctlSecurityAndBoundsSuite, MountDevLinkCreatedRacesCreateAndQueries) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"LinkRaceVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kMountManagerDrive;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  MountSlot alt_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&alt_slot, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;

  const wchar_t orig_letter =
      static_cast<wchar_t>(std::towupper(mount.mount_point()[0]));
  const wchar_t alt_letter =
      static_cast<wchar_t>(std::towupper(alt_slot.drive_letter()));
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);
  const std::wstring orig_dos =
      std::wstring(L"\\DosDevices\\") + orig_letter + L":";
  const std::wstring alt_dos =
      std::wstring(L"\\DosDevices\\") + alt_letter + L":";

  const std::wstring orig_drive = std::wstring(1, orig_letter) + L":";
  ASSERT_EQ(CheckDosLinkTarget(orig_drive, disk_nt), DosTargetCheck::kMatches);

  auto active_letter = std::make_shared<std::atomic<wchar_t>>(orig_letter);
  RestoreMountPointGuard restore_guard{disk_nt, orig_letter, alt_letter,
                                       active_letter, timeout_ms};

  auto state = std::make_shared<MountPointRaceState>();
  state->active_letter = active_letter;
  state->disk_nt = disk_nt;
  state->probe_nt = disk_nt + L"\\dokan_link_race_probe.txt";
  state->orig_dos = orig_dos;
  state->alt_dos = alt_dos;
  state->orig_letter = orig_letter;
  state->alt_letter = alt_letter;
  state->non_matching_delete =
      BuildMountDevNamePayload(L"\\Device\\DokanTestNonMatchingLink");
  state->timeout_ms = timeout_ms;
  state->iterations = std::min(GetTestConfig().iterations, 20);

  {
    ScopedWorker query_worker(timeout_ms);
    ScopedWorker delete_worker(timeout_ms);
    ScopedWorker create_worker(timeout_ms);
    ScopedWorker list_worker(timeout_ms);
    ScopedWorker writer(timeout_ms);
    struct StopGuard {
      std::shared_ptr<MountPointRaceState> state;
      ~StopGuard() { state->stop.store(true, std::memory_order_release); }
    } stop_guard{state};

    ASSERT_TRUE(
        query_worker.Start([state]() { RunMountPointQueryReader(state); }));
    ASSERT_TRUE(
        delete_worker.Start([state]() { RunMountPointDeleteReader(state); }));
    ASSERT_TRUE(
        create_worker.Start([state]() { RunMountPointCreateReader(state); }));
    ASSERT_TRUE(
        list_worker.Start([state]() { RunMountPointListReader(state); }));
    WaitForChannelsWarm(
        std::array<const RaceChannel *, 4>{&state->query, &state->del,
                                           &state->create, &state->list},
        timeout_ms);
    ASSERT_NO_FATAL_FAILURE(AssertReadersCleanAndWarm(*state));

    ASSERT_TRUE(writer.Start([state]() { RunMountPointWriter(state); }));
    ASSERT_TRUE(writer.Join(timeout_ms * 2u));
    state->stop.store(true, std::memory_order_release);
    ASSERT_TRUE(query_worker.Join(timeout_ms));
    ASSERT_TRUE(delete_worker.Join(timeout_ms));
    ASSERT_TRUE(create_worker.Join(timeout_ms));
    ASSERT_TRUE(list_worker.Join(timeout_ms));
  }

  EXPECT_EQ(state->writer.ops.load(), state->iterations);
  EXPECT_GT(state->query.ops.load(), 0);
  EXPECT_GT(state->del.ops.load(), 0);
  EXPECT_GT(state->create.ops.load(), 0);
  EXPECT_GT(state->list.ops.load(), 0);
  ASSERT_EQ(state->writer.errors.load(), 0)
      << FormatChannelStatus(state->writer);
  EXPECT_EQ(state->query.errors.load(), 0) << FormatChannelStatus(state->query);
  EXPECT_EQ(state->del.errors.load(), 0) << FormatChannelStatus(state->del);
  EXPECT_EQ(state->list.errors.load(), 0) << FormatListError(*state);
  EXPECT_EQ(state->create.errors.load(), 0)
      << FormatChannelStatus(state->create);

  auto mgr = OpenNtObject(L"\\Device\\MountPointManager",
                          FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(mgr.ok()) << fstest::core::FormatNtStatus(mgr.status);
  auto disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);
  const NTSTATUS reassigned = ReassignMountMgrDriveLetter(
      mgr.value->get(), disk.value->get(), orig_letter, alt_letter, disk_nt,
      timeout_ms, /*allow_missing_source=*/false, active_letter.get());
  ASSERT_EQ(reassigned, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(reassigned);
  std::wstring updated_device;
  error.clear();
  EXPECT_TRUE(
      FindActiveMountPoint(alt_slot.mount_point(), &updated_device, &error))
      << error;
  EXPECT_EQ(updated_device, kernel_device);
  error.clear();
  EXPECT_FALSE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  EXPECT_TRUE(error.empty()) << error;

  const NTSTATUS restored = ReassignMountMgrDriveLetter(
      mgr.value->get(), disk.value->get(), alt_letter, orig_letter, disk_nt,
      timeout_ms, /*allow_missing_source=*/false, active_letter.get());
  ASSERT_EQ(restored, STATUS_SUCCESS) << fstest::core::FormatNtStatus(restored);
  disk.value->reset();
  mgr.value->reset();
  restore_guard.armed = false;

  std::wstring restored_device;
  error.clear();
  EXPECT_TRUE(
      FindActiveMountPoint(mount.mount_point(), &restored_device, &error))
      << error;
  EXPECT_EQ(restored_device, kernel_device);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct DebugLockGuidRaceState {
  std::atomic<bool> stop{false};
  std::shared_ptr<std::atomic<wchar_t>> active_letter;
  RaceChannel swap;
  RaceChannel metrics;
  std::wstring disk_nt;
  wchar_t orig_letter = 0;
  wchar_t alt_letter = 0;
  DWORD timeout_ms = 0;
  int iterations = 0;
};

void RunDiskSwapWorker(const std::shared_ptr<DebugLockGuidRaceState> &state) {
  RunMountMgrDriveLetterSwap(
      state->disk_nt, state->orig_letter, state->alt_letter, state->timeout_ms,
      state->iterations, state->stop, state->active_letter.get(), &state->swap);
}

void RunVolumeMetricsReader(
    const std::shared_ptr<DebugLockGuidRaceState> &state) {
  VOLUME_METRICS metrics{};
  auto h = OpenNtObject(state->disk_nt, FILE_READ_ATTRIBUTES,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!h.ok()) {
    RecordRaceStatus(&state->metrics, h.status);
    return;
  }
  while (!state->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome out =
        SendFsctlBounded(h.value->get(), FSCTL_GET_VOLUME_METRICS, nullptr, 0,
                         &metrics, sizeof(metrics), state->timeout_ms);
    if (!out.succeeded_strict()) {
      RecordRaceStatus(&state->metrics, OutcomeFailureStatus(out));
      return;
    }
    state->metrics.ops.fetch_add(1, std::memory_order_release);
  }
}

FsctlOutcome ArmRawSession(HANDLE disk, DWORD timeout_ms);
void ReplyToIncidentalEvent(HANDLE disk, const EVENT_CONTEXT *ev,
                            DWORD timeout_ms);
void ForEachPulledEvent(
    const std::vector<uint8_t> &buf, ULONG_PTR bytes,
    const std::function<void(const EVENT_CONTEXT *, ULONG)> &fn,
    size_t *broken_offset_out);

struct IncidentalPumpState {
  fstest::core::UniqueHandle disk;
  DWORD timeout_ms = 0;
  std::atomic<bool> stop{false};
};

// Answers incidental IRPs on an armed RawDriverSession so synchronous
// post-create filter queries (such as FltMgr volume queries) cannot stall
// data-access NtCreateFile opens until DOKAN_IRP_PENDING_TIMEOUT expires.
void RunIncidentalEventPump(const std::shared_ptr<IncidentalPumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 100;
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &pull_in, sizeof(pull_in),
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      return;
    }
    ForEachPulledEvent(
        out_buf, res.information,
        [&](const EVENT_CONTEXT *ev, ULONG) {
          ReplyToIncidentalEvent(st->disk.get(), ev, st->timeout_ms);
        },
        nullptr);
  }
}

// Stress test for #1572 covering Mount Manager PersistentSymbolicLinkName
// initialization (rejecting user-mode volume-GUID spoofing) and the uncontended
// DOKAN_EVENT_DEBUG_LOCK path of DokanVCBLockRO / DokanVCBUnlock while real
// Mount Manager drive-letter reassignments drive kernel-mode
// IOCTL_MOUNTDEV_LINK_CREATED swaps of MountPoint.
TEST(IoctlSecurityAndBoundsSuite,
     MountDevLinkCreatedRacesDebugLockAndVolumeGuid) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  MountSlot alt_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&alt_slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(),
                            DOKAN_EVENT_DEBUG_LOCK | DOKAN_EVENT_MOUNT_MANAGER,
                            0, timeout_ms, &error))
      << error;
  // Arm Vcb->HasEventWait so data-access opens on disk_nt pass through
  // SetFileObjectForVCB and satisfy IsVolumeOpen for MOUNTDEV IOCTLs.
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const FsctlOutcome armed = ArmRawSession(session.disk_handle(), timeout_ms);
  ASSERT_TRUE(armed.succeeded_strict())
      << fstest::core::FormatNtStatus(armed.status);
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  const wchar_t orig_letter =
      static_cast<wchar_t>(std::towupper(slot.drive_letter()));
  const wchar_t alt_letter =
      static_cast<wchar_t>(std::towupper(alt_slot.drive_letter()));
  auto active_letter = std::make_shared<std::atomic<wchar_t>>(orig_letter);

  auto pump_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);
  auto pump_state = std::make_shared<IncidentalPumpState>();
  pump_state->disk = std::move(*pump_disk.value);
  pump_state->timeout_ms = timeout_ms;

  auto state = std::make_shared<DebugLockGuidRaceState>();
  state->active_letter = active_letter;
  state->disk_nt = disk_nt;
  state->orig_letter = orig_letter;
  state->alt_letter = alt_letter;
  state->timeout_ms = timeout_ms;
  state->iterations = std::min(GetTestConfig().iterations, 20);

  {
    ScopedWorker pump(timeout_ms);
    RawSessionStopGuard session_stop_guard(
        &session,
        std::shared_ptr<std::atomic<bool>>(pump_state, &pump_state->stop),
        timeout_ms);
    ASSERT_TRUE(
        pump.Start([pump_state]() { RunIncidentalEventPump(pump_state); }));
    // Verify both Dokan's mount list and the DOS namespace map the reserved
    // slot letter to this disk device before swapping, so DB-only deletes never
    // touch an unrelated link.
    std::wstring assigned_device;
    ASSERT_TRUE(
        FindActiveMountPoint(slot.mount_point(), &assigned_device, &error))
        << error;
    ASSERT_EQ(KernelDeviceToNtPath(assigned_device), disk_nt);
    const std::wstring orig_drive = std::wstring(1, orig_letter) + L":";
    ASSERT_EQ(CheckDosLinkTarget(orig_drive, disk_nt),
              DosTargetCheck::kMatches);

    // Declared after session_stop_guard so early ASSERTs restore orig_letter
    // while the session and incidental-event pump are still running.
    RestoreMountPointGuard restore_guard{disk_nt, orig_letter, alt_letter,
                                         active_letter, timeout_ms};

    // User-mode IOCTL_MOUNTDEV_LINK_CREATED with a spoofed Volume GUID must
    // be rejected with STATUS_ACCESS_DENIED.
    const std::vector<uint8_t> spoofed_guid = BuildMountDevNamePayload(
        L"\\??\\Volume{11111111-1111-1111-1111-111111111111}");
    auto disk_rw =
        OpenNtObject(disk_nt, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    ASSERT_TRUE(disk_rw.ok()) << fstest::core::FormatNtStatus(disk_rw.status);
    const FsctlOutcome spoof_out = SendNtDeviceIoctlBounded(
        disk_rw.value->get(), kIoctlMountDevLinkCreated, spoofed_guid.data(),
        static_cast<ULONG>(spoofed_guid.size()), nullptr, 0, timeout_ms);
    EXPECT_FALSE(spoof_out.timed_out);
    EXPECT_EQ(spoof_out.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(spoof_out.status);
    disk_rw.value->reset();

    {
      ScopedWorker metrics_reader(timeout_ms);
      ScopedWorker swapper(timeout_ms);
      struct StopGuard {
        std::shared_ptr<DebugLockGuidRaceState> state;
        ~StopGuard() { state->stop.store(true, std::memory_order_release); }
      } stop_guard{state};
      ASSERT_TRUE(
          metrics_reader.Start([state]() { RunVolumeMetricsReader(state); }));
      WaitForChannelsWarm(std::array<const RaceChannel *, 1>{&state->metrics},
                          timeout_ms);
      ASSERT_EQ(state->metrics.errors.load(std::memory_order_acquire), 0)
          << FormatChannelStatus(state->metrics);
      ASSERT_GT(state->metrics.ops.load(std::memory_order_acquire), 0);

      ASSERT_TRUE(swapper.Start([state]() { RunDiskSwapWorker(state); }));
      ASSERT_TRUE(swapper.Join(timeout_ms * 2u));
      state->stop.store(true, std::memory_order_release);
      ASSERT_TRUE(metrics_reader.Join(timeout_ms));
    }

    EXPECT_EQ(state->swap.ops.load(), state->iterations);
    EXPECT_EQ(state->swap.errors.load(), 0) << FormatChannelStatus(state->swap);
    EXPECT_EQ(state->metrics.errors.load(), 0)
        << FormatChannelStatus(state->metrics);
    EXPECT_GT(state->metrics.ops.load(), 0);

    if (state->swap.errors.load() == 0 &&
        active_letter->load(std::memory_order_acquire) == orig_letter) {
      restore_guard.armed = false;
    } else {
      EXPECT_TRUE(restore_guard.RestoreNow());
    }

    session_stop_guard.ReleaseNow();
    EXPECT_TRUE(session_stop_guard.released);
    ASSERT_TRUE(pump.Join(timeout_ms));
  }
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

// Verifies that creating a mixed-case file through a Mount Manager directory
// reparse point preserves its casing (both on Windows 10 1803+ with
// g_FixFileNameForReparseMountPoint disabled and on older builds where it stays
// enabled), while also exercising the kernel directory reparse-point mount and
// unmount paths with Mount Manager notifications.
TEST(IoctlSecurityAndBoundsSuite,
     MountManagerJunctionPreservesMixedCaseCreateName) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"MmJuncCaseVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kJunction;
  cfg.extra_options = DOKAN_OPTION_MOUNT_MANAGER;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  constexpr wchar_t kLeafName[] = L"MiXeDCaSe.txt";
  const std::wstring file_path = mount.Path(kLeafName);
  {
    fstest::core::UniqueHandle file(
        ::CreateFileW(file_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(file.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  WIN32_FIND_DATAW find_data{};
  HANDLE find = ::FindFirstFileW(file_path.c_str(), &find_data);
  ASSERT_NE(find, INVALID_HANDLE_VALUE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ::FindClose(find);
  EXPECT_STREQ(find_data.cFileName, kLeafName);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies unauthorized callers cannot activate FSCTL_ACTIVATE_KEEPALIVE on an
// unactivated raw disk control handle (DOKAN_KEEPALIVE_FILE_NAME was removed;
// see FormerControlFileNamesDispatchNormally).
TEST(IoctlSecurityAndBoundsSuite,
     KeepaliveOpenAndActivateRejectUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  // Unactivated RawDriverSession: unauthorized callers must not activate a
  // keepalive handle (either via self-open or a pre-opened handle).
  auto check_raw_activate = [&](const char *label, HANDLE token,
                                bool is_primary, bool self_open_allowed) {
    SCOPED_TRACE(label);
    MountSlot slot;
    std::string err;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &err)) << err;
    SlotAbandonGuard slot_guard(&slot);
    RawDriverSession session;
    ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                              /*gc_interval_ms=*/2000, timeout_ms, &err))
        << err;
    const std::wstring ka_nt = KernelDeviceToNtPath(session.info().device_name);
    auto preopen =
        OpenNtObject(ka_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
    ASSERT_TRUE(preopen.ok()) << fstest::core::FormatNtStatus(preopen.status);
    auto pre_ptr =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*preopen.value));

    RunImpersonatedCheck(
        label, token, is_primary, timeout_ms,
        [ka_nt, pre_ptr, is_primary, self_open_allowed,
         timeout_ms](std::string *detail_out) {
          std::string failures;
          if (is_primary && self_open_allowed) {
            auto self_h =
                OpenNtObject(ka_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             /*create_options=*/0);
            if (self_h.ok()) {
              const FsctlOutcome act = SendFsctlBounded(
                  self_h.value->get(), FSCTL_ACTIVATE_KEEPALIVE, nullptr, 0,
                  nullptr, 0, timeout_ms);
              AppendFsctlMismatch(&failures, "self FSCTL_ACTIVATE_KEEPALIVE",
                                  act);
            } else if (self_h.status != STATUS_ACCESS_DENIED) {
              failures += "self disk open returned " +
                          fstest::core::FormatNtStatus(self_h.status);
            }
          }
          const FsctlOutcome act_pre =
              SendFsctlBounded(pre_ptr->get(), FSCTL_ACTIVATE_KEEPALIVE,
                               nullptr, 0, nullptr, 0, timeout_ms);
          AppendFsctlMismatch(&failures, "pre-opened FSCTL_ACTIVATE_KEEPALIVE",
                              act_pre);
          *detail_out = std::move(failures);
          return detail_out->empty();
        });
    pre_ptr->reset();
    if (WaitUntilMountAbsent(slot.mount_point(),
                             GetTestConfig().negative_wait_ms)) {
      session.MarkReleased();
      slot_guard.Disarm();
    } else {
      static_cast<void>(session.Release(timeout_ms));
      if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
        slot_guard.Disarm();
      }
    }
  };
  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        check_raw_activate(label, token, /*is_primary=*/true,
                           /*self_open_allowed=*/true);
      },
      check_raw_activate));
}

TEST(IoctlSecurityAndBoundsSuite, MountpointCleanupRejectsUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto pre_global =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  auto check_cleanup = [&](const char *label, HANDLE token, bool is_primary,
                           bool) {
    RunImpersonatedCheck(
        label, token, is_primary, timeout_ms,
        [pre_global, timeout_ms](std::string *detail_out) {
          const FsctlOutcome out =
              SendFsctlBounded(pre_global->get(), FSCTL_MOUNTPOINT_CLEANUP,
                               nullptr, 0, nullptr, 0, timeout_ms);
          if (!out.timed_out && out.status == STATUS_ACCESS_DENIED &&
              out.information == 0u) {
            return true;
          }
          *detail_out = "FSCTL_MOUNTPOINT_CLEANUP returned status=" +
                        fstest::core::FormatNtStatus(out.status) +
                        " info=" + std::to_string(out.information);
          return false;
        });
  };
  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        check_cleanup(label, token, /*is_primary=*/true,
                      /*self_open_allowed=*/true);
      },
      check_cleanup));
}

TEST(IoctlSecurityAndBoundsSuite,
     MountpointCleanupRejectsSandboxedAndIdentificationCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto pre_global =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  ASSERT_NO_FATAL_FAILURE(RunSandboxedTokenMatrix(
      [&](const char *label, HANDLE token, bool is_primary, bool) {
        RunImpersonatedCheck(
            label, token, is_primary, timeout_ms,
            [pre_global, timeout_ms](std::string *detail_out) {
              const FsctlOutcome out =
                  SendFsctlBounded(pre_global->get(), FSCTL_MOUNTPOINT_CLEANUP,
                                   nullptr, 0, nullptr, 0, timeout_ms);
              if (!out.timed_out && out.status == STATUS_ACCESS_DENIED &&
                  out.information == 0u) {
                return true;
              }
              *detail_out = "FSCTL_MOUNTPOINT_CLEANUP returned status=" +
                            fstest::core::FormatNtStatus(out.status) +
                            " info=" + std::to_string(out.information);
              return false;
            });
      }));
}

TEST(IoctlSecurityAndBoundsSuite,
     VolumeMetricsFsctlRejectsUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"MetricsAuthVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(kernel_device);
  auto disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);
  auto pre_disk =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*disk.value));

  auto check_metrics = [&](const char *label, HANDLE token, bool is_primary,
                           bool self_open_allowed) {
    RunImpersonatedCheck(
        label, token, is_primary, timeout_ms,
        [disk_nt, pre_disk, is_primary, self_open_allowed,
         timeout_ms](std::string *detail_out) {
          std::string failures;
          VOLUME_METRICS metrics{};
          if (is_primary && self_open_allowed) {
            auto sh = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
            if (sh.ok()) {
              AppendFsctlMismatch(
                  &failures, "self FSCTL_GET_VOLUME_METRICS",
                  SendFsctlBounded(sh.value->get(), FSCTL_GET_VOLUME_METRICS,
                                   nullptr, 0, &metrics, sizeof(metrics),
                                   timeout_ms));
            } else if (sh.status != STATUS_ACCESS_DENIED) {
              failures += "self disk open returned " +
                          fstest::core::FormatNtStatus(sh.status);
            }
          }
          AppendFsctlMismatch(
              &failures, "pre-opened FSCTL_GET_VOLUME_METRICS",
              SendFsctlBounded(pre_disk->get(), FSCTL_GET_VOLUME_METRICS,
                               nullptr, 0, &metrics, sizeof(metrics),
                               timeout_ms));
          *detail_out = std::move(failures);
          return detail_out->empty();
        });
  };
  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        check_metrics(label, token, /*is_primary=*/true,
                      /*self_open_allowed=*/true);
      },
      check_metrics));
  pre_disk->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     NetworkMountReleaseRejectsUnauthorizedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NetAuthVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = MakeUniqueUncName(L"auth");
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring vol_nt = DriveVolumeNtPath(mount);
  ASSERT_NO_FATAL_FAILURE(RunUnauthorizedTokenMatrix(
      [&](const char *label, HANDLE token) {
        RunHelperWithTokenExpectDenied(label, token, mount.mount_point(),
                                       vol_nt, timeout_ms);
      },
      [&](const char *label, HANDLE token, bool is_primary,
          bool self_open_allowed) {
        RunImpersonatedExpectDenied(label, token, is_primary, self_open_allowed,
                                    mount.mount_point(), vol_nt, timeout_ms);
      }));

  error.clear();
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartRejectsSandboxedAndIdentificationCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto pre_global =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  ASSERT_NO_FATAL_FAILURE(RunSandboxedTokenMatrix(
      [&](const char *label, HANDLE token, bool is_primary, bool) {
        MountSlot slot;
        std::string err;
        ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &err)) << err;
        SlotAbandonGuard slot_guard(&slot);
        auto started_info = std::make_shared<EVENT_DRIVER_INFO>();
        auto mounted_flag = std::make_shared<std::atomic<bool>>(false);
        const std::wstring mp = slot.mount_point();

        RunImpersonatedCheck(
            label, token, is_primary, timeout_ms,
            [pre_global, mp, started_info, mounted_flag,
             timeout_ms](std::string *detail_out) {
              RawEventStartParams params;
              params.flags = DOKAN_EVENT_CURRENT_SESSION;
              params.mount_point = mp;
              const std::vector<uint8_t> start_buf = PackEventStart(params);
              EVENT_DRIVER_INFO info{};
              const FsctlOutcome out = SendFsctlBounded(
                  pre_global->get(), FSCTL_EVENT_START, start_buf.data(),
                  static_cast<ULONG>(start_buf.size()), &info, sizeof(info),
                  timeout_ms);
              if (out.ok() && info.Status == DOKAN_MOUNTED) {
                *started_info = info;
                mounted_flag->store(true, std::memory_order_release);
              }
              if (!out.timed_out && out.status == STATUS_ACCESS_DENIED) {
                return true;
              }
              *detail_out = "FSCTL_EVENT_START returned status=" +
                            fstest::core::FormatNtStatus(out.status) +
                            " driver_status=" + std::to_string(info.Status);
              return false;
            });
        if (mounted_flag->load(std::memory_order_acquire)) {
          CleanupUnexpectedStartMount(mp, *started_info, timeout_ms);
        }
        if (WaitUntilMountAbsent(mp, timeout_ms)) {
          slot_guard.Disarm();
        }
      }));
}

TEST(IoctlSecurityAndBoundsSuite, NotifyPathRejectedOnRegularFileHandle) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyRegVol");
  fs->SeedFile(L"\\regular.txt", {'a'});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"regular.txt"));
  auto file = OpenNtObject(file_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(file.ok()) << fstest::core::FormatNtStatus(file.status);

  const std::vector<uint8_t> payload = BuildNotifyPathPayload(L"\\regular.txt");
  const FsctlOutcome out = SendFsctlBounded(
      file.value->get(), FSCTL_NOTIFY_PATH, payload.data(),
      static_cast<ULONG>(payload.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(out.timed_out);
  EXPECT_EQ(out.status, STATUS_INVALID_DEVICE_REQUEST)
      << fstest::core::FormatNtStatus(out.status);
  file.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, StandardLocalUserCanReleaseOwnSessionMount) {
  const TestConfig &cfg = GetTestConfig();
  if (cfg.unprivileged_user.empty()) {
    GTEST_SKIP() << "--unprivileged-user not configured";
  }
  const DWORD timeout_ms = cfg.timeout_ms;
  std::wstring password;
  ScopedWstringScrub wipe{&password};
  ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password))
      << "--unprivileged-user was set without a populated "
         "--unprivileged-password-env variable";
  fstest::core::UniqueHandle user_token;
  std::string error;
  ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                         &user_token, &error))
      << error;

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();
  auto started_info = std::make_shared<EVENT_DRIVER_INFO>();
  auto mounted_flag = std::make_shared<std::atomic<bool>>(false);

  RunImpersonatedCheck(
      "standard_local_user_own_mount", user_token.get(), /*is_primary=*/true,
      timeout_ms,
      [mp, started_info, mounted_flag, timeout_ms](std::string *detail_out) {
        auto global =
            OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
        if (!global.ok()) {
          *detail_out = "OpenGlobalControlDevice failed: " +
                        fstest::core::FormatWin32Error(global.error);
          return false;
        }
        RawEventStartParams params;
        params.flags = DOKAN_EVENT_CURRENT_SESSION;
        params.mount_point = mp;
        const std::vector<uint8_t> start_buf = PackEventStart(params);
        EVENT_DRIVER_INFO info{};
        const FsctlOutcome start_out = SendFsctlBounded(
            global.value->get(), FSCTL_EVENT_START, start_buf.data(),
            static_cast<ULONG>(start_buf.size()), &info, sizeof(info),
            timeout_ms);
        if (!start_out.ok() || info.Status != DOKAN_MOUNTED) {
          *detail_out = "FSCTL_EVENT_START failed: status=" +
                        fstest::core::FormatNtStatus(start_out.status) +
                        " driver_status=" + std::to_string(info.Status);
          return false;
        }
        *started_info = info;
        mounted_flag->store(true, std::memory_order_release);
        const FsctlOutcome rel_out =
            ReleaseMountByNameRaw(global.value->get(), mp, timeout_ms);
        if (rel_out.timed_out || !rel_out.ok()) {
          *detail_out = "own-mount FSCTL_EVENT_RELEASE failed: " +
                        fstest::core::FormatNtStatus(rel_out.status);
          return false;
        }
        return true;
      });

  if (WaitUntilMountAbsent(mp, timeout_ms)) {
    slot_guard.Disarm();
  } else if (mounted_flag->load(std::memory_order_acquire)) {
    CleanupUnexpectedStartMount(mp, *started_info, timeout_ms);
    if (WaitUntilMountAbsent(mp, timeout_ms)) {
      slot_guard.Disarm();
    }
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

TEST(IoctlSecurityAndBoundsSuite,
     KeepaliveTracksExactDiskHandleAndRejectsDuplicates) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);

  auto open_disk = [&] {
    return OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0);
  };
  auto disk_other = open_disk();
  auto disk_keepalive = open_disk();
  auto disk_third = open_disk();
  ASSERT_TRUE(disk_other.ok())
      << fstest::core::FormatNtStatus(disk_other.status);
  ASSERT_TRUE(disk_keepalive.ok())
      << fstest::core::FormatNtStatus(disk_keepalive.status);
  ASSERT_TRUE(disk_third.ok())
      << fstest::core::FormatNtStatus(disk_third.status);

  const FsctlOutcome activate =
      SendFsctlBounded(disk_keepalive.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_FALSE(activate.timed_out);
  ASSERT_EQ(activate.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(activate.status);

  // Re-activating on the same handle is idempotent.
  const FsctlOutcome reactivate =
      SendFsctlBounded(disk_keepalive.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(reactivate.timed_out);
  EXPECT_EQ(reactivate.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(reactivate.status);

  // Activating on a different disk handle is rejected.
  const FsctlOutcome duplicate =
      SendFsctlBounded(disk_other.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(duplicate.timed_out);
  EXPECT_EQ(duplicate.status, STATUS_INVALID_DEVICE_STATE)
      << fstest::core::FormatNtStatus(duplicate.status);

  // Closing an unactivated access-0 disk handle does not unmount the volume.
  disk_other.value->reset();
  WaitBoundedMs(200);
  EXPECT_TRUE(FindActiveMountPoint(slot.mount_point(), nullptr, &error))
      << error;

  // Closing the activated handle triggers unmount.
  disk_keepalive.value->reset();
  const bool unmounted = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(unmounted) << "Closing activated disk handle did not unmount";

  // Re-arming on a held disk handle after keepalive retirement/unmount fails.
  const FsctlOutcome rearm =
      SendFsctlBounded(disk_third.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(rearm.timed_out);
  EXPECT_TRUE(rearm.status == STATUS_NO_SUCH_DEVICE ||
              rearm.status == STATUS_INVALID_DEVICE_STATE)
      << fstest::core::FormatNtStatus(rearm.status);
  disk_third.value->reset();

  if (unmounted) {
    session.MarkReleased();
    slot_guard.Disarm();
  } else {
    EXPECT_TRUE(session.Release(timeout_ms));
    if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
      slot_guard.Disarm();
    }
  }
}

TEST(IoctlSecurityAndBoundsSuite, DiskControlFsctlsRouteOnlyToDiskHandle) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RouteVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  auto disk = OpenNtObject(KernelDeviceToNtPath(kernel_device),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           /*create_options=*/0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);

  const std::wstring vol_path = mount.VolumeDevicePath();
  fstest::core::UniqueHandle vol(
      ::CreateFileW(vol_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(vol.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  const std::vector<uint8_t> notify_buf =
      BuildNotifyPathPayload(L"\\disk_route_probe.txt");

  // Direct disk handle reaches DokanDiskUserFsRequest (0x812 with empty buffers
  // skips DokanCompleteIrp and returns STATUS_SUCCESS without blocking; 0x80F
  // sees the instance's already-active keepalive and returns
  // STATUS_INVALID_DEVICE_STATE).
  const FsctlOutcome disk_pull =
      SendFsctlBounded(disk.value->get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr,
                       0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(disk_pull.timed_out);
  EXPECT_EQ(disk_pull.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disk_pull.status);

  const FsctlOutcome disk_notify = SendFsctlBounded(
      disk.value->get(), FSCTL_NOTIFY_PATH, notify_buf.data(),
      static_cast<ULONG>(notify_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(disk_notify.timed_out);
  EXPECT_EQ(disk_notify.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disk_notify.status);

  const FsctlOutcome disk_keepalive =
      SendFsctlBounded(disk.value->get(), FSCTL_ACTIVATE_KEEPALIVE, nullptr, 0,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(disk_keepalive.timed_out);
  EXPECT_EQ(disk_keepalive.status, STATUS_INVALID_DEVICE_STATE)
      << fstest::core::FormatNtStatus(disk_keepalive.status);

  // Mounted volume handle routes to DokanVolumeUserFsRequest and rejects all
  // three disk-control codes.
  const FsctlOutcome vol_keepalive = SendFsctlBounded(
      vol.get(), FSCTL_ACTIVATE_KEEPALIVE, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(vol_keepalive.timed_out);
  EXPECT_EQ(vol_keepalive.status, STATUS_INVALID_DEVICE_REQUEST)
      << fstest::core::FormatNtStatus(vol_keepalive.status);

  const FsctlOutcome vol_pull =
      SendFsctlBounded(vol.get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(vol_pull.timed_out);
  EXPECT_EQ(vol_pull.status, STATUS_INVALID_DEVICE_REQUEST)
      << fstest::core::FormatNtStatus(vol_pull.status);

  const FsctlOutcome vol_notify = SendFsctlBounded(
      vol.get(), FSCTL_NOTIFY_PATH, notify_buf.data(),
      static_cast<ULONG>(notify_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(vol_notify.timed_out);
  EXPECT_EQ(vol_notify.status, STATUS_INVALID_DEVICE_REQUEST)
      << fstest::core::FormatNtStatus(vol_notify.status);

  vol.reset();
  disk.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, RawFsctlNotifyPathRejectsZeroAndOddLengths) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyLenVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  auto disk = OpenNtObject(KernelDeviceToNtPath(kernel_device),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           /*create_options=*/0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);

  const wchar_t sample[] = L"\\a";
  for (USHORT bad_len : {static_cast<USHORT>(0), static_cast<USHORT>(1),
                         static_cast<USHORT>(3)}) {
    const size_t total =
        std::max<size_t>(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE),
                         static_cast<size_t>(FIELD_OFFSET(
                             DOKAN_NOTIFY_PATH_INTERMEDIATE, Buffer)) +
                             bad_len);
    std::vector<uint8_t> buf(total, 0u);
    auto *req = reinterpret_cast<PDOKAN_NOTIFY_PATH_INTERMEDIATE>(buf.data());
    req->CompletionFilter = FILE_NOTIFY_CHANGE_FILE_NAME;
    req->Action = FILE_ACTION_ADDED;
    req->Length = bad_len;
    if (bad_len > 0) {
      std::memcpy(req->Buffer, sample, bad_len);
    }
    const FsctlOutcome out = SendFsctlBounded(
        disk.value->get(), FSCTL_NOTIFY_PATH, buf.data(),
        static_cast<ULONG>(buf.size()), nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out) << "bad_len=" << bad_len;
    EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
        << "bad_len=" << bad_len
        << " status=" << fstest::core::FormatNtStatus(out.status);
  }

  disk.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite,
     FsctlVolumeLabelReturnsDefaultLabelAndCountsSuccesses) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"VolLabelFsctl");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring vol_path = mount.VolumeDevicePath();
  fstest::core::UniqueHandle vol(
      ::CreateFileW(vol_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(vol.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  VolumeMetricsSnapshot before{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(kernel_device, &before, timeout_ms, &error))
      << error;

  constexpr wchar_t kExpectedLabel[] = L"DOKAN";
  constexpr ULONG kExpectedBytes = static_cast<ULONG>(sizeof(kExpectedLabel));
  static_assert(kExpectedBytes == 12u);

  const FsctlOutcome zero_out = SendFsctlBounded(
      vol.get(), FSCTL_VOLUME_LABEL, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(zero_out.timed_out);
  EXPECT_EQ(zero_out.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(zero_out.status);
  EXPECT_EQ(zero_out.information, 0u);

  std::array<uint8_t, kExpectedBytes - 1u> short_buf{};
  const FsctlOutcome short_out = SendFsctlBounded(
      vol.get(), FSCTL_VOLUME_LABEL, nullptr, 0, short_buf.data(),
      static_cast<ULONG>(short_buf.size()), timeout_ms);
  EXPECT_FALSE(short_out.timed_out);
  EXPECT_EQ(short_out.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(short_out.status);
  EXPECT_EQ(short_out.information, 0u);

  VolumeMetricsSnapshot after_short{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(kernel_device, &after_short, timeout_ms, &error))
      << error;
  EXPECT_EQ(after_short.fsctl_volume_label_count,
            before.fsctl_volume_label_count);

  std::array<wchar_t, 6> exact_buf{};
  const FsctlOutcome exact_out = SendFsctlBounded(
      vol.get(), FSCTL_VOLUME_LABEL, nullptr, 0, exact_buf.data(),
      static_cast<ULONG>(exact_buf.size() * sizeof(wchar_t)), timeout_ms);
  EXPECT_FALSE(exact_out.timed_out);
  EXPECT_EQ(exact_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(exact_out.status);
  EXPECT_EQ(exact_out.information, kExpectedBytes);
  EXPECT_EQ(std::memcmp(exact_buf.data(), kExpectedLabel, kExpectedBytes), 0);

  std::array<wchar_t, 16> large_buf{};
  const FsctlOutcome large_out = SendFsctlBounded(
      vol.get(), FSCTL_VOLUME_LABEL, nullptr, 0, large_buf.data(),
      static_cast<ULONG>(large_buf.size() * sizeof(wchar_t)), timeout_ms);
  EXPECT_FALSE(large_out.timed_out);
  EXPECT_EQ(large_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(large_out.status);
  EXPECT_EQ(large_out.information, kExpectedBytes);
  EXPECT_EQ(std::memcmp(large_buf.data(), kExpectedLabel, kExpectedBytes), 0);

  VolumeMetricsSnapshot after_ok{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(kernel_device, &after_ok, timeout_ms, &error))
      << error;
  EXPECT_EQ(after_ok.fsctl_volume_label_count,
            before.fsctl_volume_label_count + 2u);

  vol.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(IoctlSecurityAndBoundsSuite, FormerControlFileNamesDispatchNormally) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PlainNamesVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto mu = std::make_shared<std::mutex>();
  auto seen_paths = std::make_shared<std::vector<std::wstring>>();
  {
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kCreate,
                [mu, seen_paths](const OpContext &ctx, NTSTATUS *) {
                  std::lock_guard<std::mutex> lock(*mu);
                  seen_paths->push_back(ctx.normalized_path);
                  return false;
                });

    // Names formerly reserved by DOKAN_KEEPALIVE_FILE_NAME and
    // DOKAN_NOTIFICATION_FILE_NAME in sys/public.h.
    const std::array<std::pair<const wchar_t *, const wchar_t *>, 2> cases = {{
        {L"__drive_fs_keepalive", L"\\__DRIVE_FS_KEEPALIVE"},
        {L"drive_fs_notification", L"\\DRIVE_FS_NOTIFICATION"},
    }};
    for (const auto &[leaf, expected_norm] : cases) {
      SCOPED_TRACE(fstest::core::WideToUtf8(leaf));
      const std::wstring full = mount.Path(leaf);
      fstest::core::UniqueHandle h(
          ::CreateFileW(full.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      ASSERT_TRUE(h.valid())
          << fstest::core::FormatWin32Error(::GetLastError());
      constexpr char kPayload[] = "ok";
      DWORD written = 0;
      ASSERT_NE(::WriteFile(h.get(), kPayload, 2u, &written, nullptr), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      EXPECT_EQ(written, 2u);
      LARGE_INTEGER zero{};
      ASSERT_NE(::SetFilePointerEx(h.get(), zero, nullptr, FILE_BEGIN), FALSE);
      std::array<char, 2> read_buf{};
      DWORD read_bytes = 0;
      ASSERT_NE(::ReadFile(h.get(), read_buf.data(), 2u, &read_bytes, nullptr),
                FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      EXPECT_EQ(read_bytes, 2u);
      EXPECT_EQ(std::memcmp(read_buf.data(), kPayload, 2u), 0);

      std::lock_guard<std::mutex> lock(*mu);
      EXPECT_NE(
          std::find(seen_paths->begin(), seen_paths->end(), expected_norm),
          seen_paths->end());
    }
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

std::wstring ExtractDriverDeviceName(const EVENT_DRIVER_INFO &info) {
  size_t len = 0;
  const size_t max_chars = std::size(info.DeviceName);
  while (len < max_chars && info.DeviceName[len] != L'\0') {
    ++len;
  }
  return std::wstring(info.DeviceName, len);
}

void ReleaseDeviceByDriverInfo(const EVENT_DRIVER_INFO &info,
                               DWORD timeout_ms) {
  const std::wstring dev = ExtractDriverDeviceName(info);
  if (dev.empty()) {
    return;
  }
  auto disk = OpenNtObject(KernelDeviceToNtPath(dev),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (disk.ok()) {
    static_cast<void>(SendFsctlBounded(disk.value->get(), FSCTL_EVENT_RELEASE,
                                       nullptr, 0, nullptr, 0, timeout_ms));
  }
}

void ExpectEventDriverInfoHeader(const EVENT_DRIVER_INFO &info,
                                 ULONG expected_status) {
  EXPECT_EQ(info.StructSize, sizeof(EVENT_DRIVER_INFO));
  EXPECT_EQ(info.DriverVersion, static_cast<ULONG>(DOKAN_DRIVER_VERSION));
  EXPECT_EQ(info.MinorVersion, DOKAN_DRIVER_MINOR_VERSION);
  EXPECT_EQ(info.Status, expected_status);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.Reserved1, 0u);
  EXPECT_EQ(info.SupportedFeatures,
            DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS);
  if (expected_status == static_cast<ULONG>(DOKAN_START_FAILED)) {
    EXPECT_EQ(info.DeviceNumber, 0u);
    EXPECT_EQ(info.MountId, 0u);
    EXPECT_EQ(info.ActualDriveLetter, L'\0');
    EXPECT_EQ(info.ActiveFeatures, 0ULL);
    EXPECT_TRUE(IsDeviceNameAllZero(info));
  }
}

FsctlOutcome SendPackedEventStart(HANDLE global,
                                  const std::vector<uint8_t> &buf,
                                  EVENT_DRIVER_INFO *info_out,
                                  DWORD timeout_ms) {
  *info_out = EVENT_DRIVER_INFO{};
  return SendFsctlBounded(global, FSCTL_EVENT_START, buf.data(),
                          static_cast<ULONG>(buf.size()), info_out,
                          sizeof(*info_out), timeout_ms);
}

void ExpectEventStartStatus(const char *label, HANDLE global,
                            const std::vector<uint8_t> &buf,
                            NTSTATUS expected_status, DWORD timeout_ms) {
  SCOPED_TRACE(label);
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome out = SendPackedEventStart(global, buf, &info, timeout_ms);
  if (out.ok() && info.Status == DOKAN_MOUNTED) {
    ReleaseDeviceByDriverInfo(info, timeout_ms);
  }
  EXPECT_FALSE(out.timed_out);
  EXPECT_EQ(out.status, expected_status)
      << fstest::core::FormatNtStatus(out.status);
  if (!fstest::nt::NtSuccess(expected_status)) {
    EXPECT_EQ(out.information, 0u);
  }
}

void ExpectEventStartFailedInfo(const char *label, HANDLE global,
                                const std::vector<uint8_t> &buf,
                                NTSTATUS expected_detail, DWORD timeout_ms) {
  SCOPED_TRACE(label);
  EVENT_DRIVER_INFO info{};
  std::memset(&info, kRejectPoisonByte, sizeof(info));
  const FsctlOutcome out = SendFsctlBounded(
      global, FSCTL_EVENT_START, buf.data(), static_cast<ULONG>(buf.size()),
      &info, sizeof(info), timeout_ms);
  if (out.ok() && out.information >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
      info.Status == DOKAN_MOUNTED) {
    ReleaseDeviceByDriverInfo(info, timeout_ms);
  }
  EXPECT_FALSE(out.timed_out);
  ASSERT_EQ(out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(out.status);
  ASSERT_EQ(out.information, DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE);
  ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_START_FAILED));
  EXPECT_EQ(info.DetailStatus, expected_detail)
      << fstest::core::FormatNtStatus(info.DetailStatus);
}

EVENT_INFORMATION MakeSimpleReply(ULONG64 serial, NTSTATUS status,
                                  ULONG64 context = 0, ULONG create_info = 0,
                                  ULONG flags = 0) {
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.Flags = flags;
  reply.SerialNumber = serial;
  reply.Status = status;
  reply.Context = context;
  reply.Operation.Create.Information = create_info;
  return reply;
}

FsctlOutcome SendCreateReplyNoPull(HANDLE disk, EVENT_INFORMATION reply,
                                   DWORD timeout_ms,
                                   EVENT_CONTEXT *orphan_out = nullptr) {
  reply.Flags |= DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT local_orphan{};
  const bool need_out = reply.Status >= 0;
  EVENT_CONTEXT *dst = (orphan_out != nullptr) ? orphan_out : &local_orphan;
  return SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
      static_cast<ULONG>(sizeof(reply)), need_out ? dst : nullptr,
      need_out ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, timeout_ms);
}

EVENT_INFORMATION MakeNonBlockingProbe() {
  EVENT_INFORMATION probe{};
  probe.Length = sizeof(probe);
  probe.SerialNumber = 0;
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  return probe;
}

FsctlOutcome ArmRawSession(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                          sizeof(probe), nullptr, 0, timeout_ms);
}

void ReplyToIncidentalEvent(HANDLE disk, const EVENT_CONTEXT *ev,
                            DWORD timeout_ms) {
  if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
      ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return;
  }
  if (ev->MajorFunction == kIrpMjCreate) {
    static_cast<void>(SendCreateReplyNoPull(
        disk,
        MakeSimpleReply(ev->SerialNumber, STATUS_SUCCESS, 0u, kFileOpened),
        timeout_ms));
    return;
  }
  const NTSTATUS status = (ev->MajorFunction == kIrpMjCleanup)
                              ? STATUS_SUCCESS
                              : STATUS_NOT_IMPLEMENTED;
  const EVENT_INFORMATION reply =
      MakeSimpleReply(ev->SerialNumber, status, /*context=*/0u);
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                                     sizeof(reply), nullptr, 0, timeout_ms));
}

void AppendEventTrace(std::string *trace_out, size_t *logged_count,
                      const EVENT_CONTEXT *ev, ULONG ev_len) {
  if (trace_out == nullptr || *logged_count >= 32u) {
    return;
  }
  ++(*logged_count);
  char hdr[96]{};
  std::snprintf(hdr, sizeof(hdr), "[mj=0x%02x ser=%llu len=%lu",
                static_cast<unsigned int>(ev->MajorFunction),
                static_cast<unsigned long long>(ev->SerialNumber),
                static_cast<unsigned long>(ev_len));
  *trace_out += hdr;
  if (ev->MajorFunction == kIrpMjCreate) {
    const ULONG hdr_size = ev->HeaderSize;
    const ULONG name_len = ev->Operation.Create.FileNameLength;
    const ULONG name_off = ev->Operation.Create.FileNameOffset;
    if (hdr_size >= DOKAN_EVENT_CONTEXT_V3_0_SIZE && hdr_size <= ev_len &&
        (name_len % sizeof(WCHAR)) == 0 && name_len > 0 &&
        name_off >= hdr_size && name_off <= ev_len &&
        name_len <= ev_len - name_off) {
      std::wstring name(name_len / sizeof(WCHAR), L'\0');
      const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
      std::memcpy(name.data(), src, name_len);
      *trace_out += " name='" + fstest::core::WideToUtf8(name) + "'";
    }
  }
  *trace_out += "]";
}

void ForEachPulledEvent(
    const std::vector<uint8_t> &buf, ULONG_PTR bytes,
    const std::function<void(const EVENT_CONTEXT *, ULONG)> &fn,
    size_t *broken_offset_out = nullptr) {
  size_t off = 0;
  std::vector<uint8_t> aligned;
  while (off < bytes && bytes - off >= sizeof(EVENT_CONTEXT)) {
    ULONG ev_len = 0;
    std::memcpy(&ev_len, buf.data() + off + offsetof(EVENT_CONTEXT, Length),
                sizeof(ev_len));
    if (ev_len < sizeof(EVENT_CONTEXT) || ev_len > bytes - off) {
      if (broken_offset_out != nullptr) {
        *broken_offset_out = off;
      }
      break;
    }
    aligned.resize(ev_len);
    std::memcpy(aligned.data(), buf.data() + off, ev_len);
    fn(reinterpret_cast<const EVENT_CONTEXT *>(aligned.data()), ev_len);
    off += ev_len;
  }
}

struct CapturedEvent {
  ULONG64 serial = 0;
  USHORT header_size = 0;
  UCHAR reserved0 = 0xFFu;
  USHORT event_flags = 0xFFFFu;
};

bool PullUntilMatchingEvent(
    HANDLE disk, DWORD timeout_ms,
    const std::function<bool(const EVENT_CONTEXT *, ULONG)> &predicate,
    CapturedEvent *captured_out, std::string *trace_out = nullptr) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 4, 0);
  bool found = false;
  size_t polls = 0;
  size_t nonempty = 0;
  size_t logged = 0;
  size_t broken_off = std::string::npos;
  std::string events_log;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!found && ::GetTickCount64() < deadline) {
    ++polls;
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (!res.ok()) {
      if (trace_out != nullptr) {
        *trace_out = "polls=" + std::to_string(polls) +
                     " pull_err=" + fstest::core::FormatNtStatus(res.status) +
                     " timed_out=" + std::to_string(res.timed_out ? 1 : 0) +
                     " events=" + events_log;
      }
      return false;
    }
    if (res.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    ++nonempty;
    ForEachPulledEvent(
        out_buf, res.information,
        [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
          AppendEventTrace(trace_out != nullptr ? &events_log : nullptr,
                           &logged, ev, ev_len);
          if (!found && predicate(ev, ev_len)) {
            captured_out->serial = ev->SerialNumber;
            captured_out->header_size = ev->HeaderSize;
            captured_out->reserved0 = ev->Reserved0;
            captured_out->event_flags = ev->EventFlags;
            found = true;
            return;
          }
          ReplyToIncidentalEvent(disk, ev, timeout_ms);
        },
        &broken_off);
  }
  if (!found && trace_out != nullptr) {
    *trace_out = "polls=" + std::to_string(polls) +
                 " nonempty=" + std::to_string(nonempty) +
                 (broken_off != std::string::npos
                      ? " broken_off=" + std::to_string(broken_off)
                      : "") +
                 " events=" + events_log;
  }
  return found;
}

// Pumps incidental IRPs via non-blocking pull while waiting for a worker thread
// so synchronous post-create filter queries cannot stall NtCreateFile until the
// join timeout expires. Only call after every held IRP the worker waits on has
// already been replied to.
bool JoinWhilePumping(HANDLE disk, ScopedWorker *worker, DWORD timeout_ms,
                      std::string *trace_out = nullptr) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 4, 0);
  size_t logged = 0;
  std::string events_log;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    if (worker->Join(0)) {
      return true;
    }
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (res.ok() && res.information > 0) {
      ForEachPulledEvent(
          out_buf, res.information, [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
            AppendEventTrace(trace_out != nullptr ? &events_log : nullptr,
                             &logged, ev, ev_len);
            ReplyToIncidentalEvent(disk, ev, timeout_ms);
          });
      continue;
    }
    if (worker->Join(5)) {
      return true;
    }
  }
  if (worker->Join(0)) {
    return true;
  }
  if (trace_out != nullptr) {
    *trace_out = "pumped=" + events_log;
  }
  return false;
}

void RunInvalidReplyHeaderChecks(HANDLE disk, DWORD timeout_ms) {
  constexpr ULONG kMinHdr =
      static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer));
  struct FrameCase {
    const char *name;
    size_t buf_size;
    ULONG length;
    ULONG64 serial;
  };
  const std::array<FrameCase, 6> cases = {{
      {"length_zero", sizeof(EVENT_INFORMATION), 0u, 1u},
      {"length_below_min", sizeof(EVENT_INFORMATION), kMinHdr - 1u, 1u},
      {"length_past_remaining", sizeof(EVENT_INFORMATION),
       static_cast<ULONG>(sizeof(EVENT_INFORMATION) + 8u), 1u},
      {"unaligned_batch_overflow", 135u, 131u, 1u},
      {"serial_zero_trailing_min", sizeof(EVENT_INFORMATION), kMinHdr, 0u},
      {"serial_zero_trailing_two_frames", sizeof(EVENT_INFORMATION) * 2u,
       static_cast<ULONG>(sizeof(EVENT_INFORMATION)), 0u},
  }};
  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    std::vector<uint8_t> buf(tc.buf_size, 0);
    auto *hdr = reinterpret_cast<PEVENT_INFORMATION>(buf.data());
    hdr->Length = tc.length;
    hdr->SerialNumber = tc.serial;
    const FsctlOutcome out = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, buf.data(),
        static_cast<ULONG>(buf.size()), nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(out.status);
  }

  for (const ULONG bad_size :
       {ULONG{0}, kMinHdr - 1u,
        static_cast<ULONG>(sizeof(EVENT_INFORMATION) + 8u)}) {
    EVENT_INFORMATION req{};
    req.Length = bad_size;
    req.SerialNumber = 0xFFFFFFFFu;
    EVENT_INFORMATION tok_out{};
    const std::array<std::pair<const char *, ULONG>, 3> codes = {{
        {"FSCTL_EVENT_WRITE", FSCTL_EVENT_WRITE},
        {"FSCTL_RESET_TIMEOUT", FSCTL_RESET_TIMEOUT},
        {"FSCTL_GET_ACCESS_TOKEN", FSCTL_GET_ACCESS_TOKEN},
    }};
    for (const auto &[name, code] : codes) {
      SCOPED_TRACE(name);
      const bool needs_out = (code == FSCTL_GET_ACCESS_TOKEN);
      const FsctlOutcome out = SendFsctlBounded(
          disk, code, &req, static_cast<ULONG>(sizeof(req)),
          needs_out ? &tok_out : nullptr,
          needs_out ? static_cast<ULONG>(sizeof(tok_out)) : 0u, timeout_ms);
      EXPECT_FALSE(out.timed_out);
      EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(out.status);
    }
  }
}

void RunNonBatchingRejectionCheck(DWORD timeout_ms) {
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  std::array<EVENT_INFORMATION, 2> batch = {{
      MakeSimpleReply(100u, STATUS_SUCCESS),
      MakeSimpleReply(101u, STATUS_SUCCESS),
  }};
  const FsctlOutcome out = SendFsctlBounded(
      session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, batch.data(),
      static_cast<ULONG>(sizeof(batch)), nullptr, 0, timeout_ms);
  EXPECT_FALSE(out.timed_out);
  EXPECT_EQ(out.status, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(out.status);

  const bool released = session.Release(timeout_ms);
  if (released || WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

void ExpectCapturedEventContextHeader(const CapturedEvent &ev) {
  EXPECT_EQ(ev.header_size, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(ev.reserved0, 0u);
  EXPECT_EQ(ev.event_flags, 0u);
}

void CloseRawTokenHandleIfValid(ULONG64 raw_handle) {
  if (raw_handle == 0ULL || raw_handle == ~ULONG64{0}) {
    return;
  }
#ifndef _WIN64
  if (raw_handle > static_cast<ULONG64>(MAXULONG_PTR)) {
    return;
  }
#endif
  const HANDLE handle =
      reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(raw_handle));
  if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
    ::CloseHandle(handle);
  }
}

struct EventInfoMutation {
  const char *name;
  void (*apply)(EVENT_INFORMATION *);
};

std::vector<EventInfoMutation> BuildInvalidEventInfoMutations(
    bool include_frame0_only_fields, bool include_create_reply = false) {
  std::vector<EventInfoMutation> mutations = {
      {"flags_bit3", [](EVENT_INFORMATION *e) { e->Flags = 8u; }},
      {"flags_nonblocking_and_bit3",
       [](EVENT_INFORMATION *e) {
         e->Flags = DOKAN_EVENT_INFO_NONBLOCKING | 8u;
       }},
      {"flags_nonblocking_and_no_pull",
       [](EVENT_INFORMATION *e) {
         e->Flags = DOKAN_EVENT_INFO_NONBLOCKING | DOKAN_EVENT_INFO_NO_PULL;
       }},
      {"flags_all_three",
       [](EVENT_INFORMATION *e) {
         e->Flags = DOKAN_EVENT_INFO_NONBLOCKING |
                    DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
       }},
      {"flags_high_bit", [](EVENT_INFORMATION *e) { e->Flags = 0x80000000u; }},
      {"reserved0", [](EVENT_INFORMATION *e) { e->Reserved0 = 1u; }},
      {"metadata_offset",
       [](EVENT_INFORMATION *e) {
         e->MetadataOffset = DOKAN_EVENT_INFO_HEADER_SIZE;
       }},
      {"metadata_bytes", [](EVENT_INFORMATION *e) { e->MetadataBytes = 8u; }},
      {"reserved_0", [](EVENT_INFORMATION *e) { e->Reserved[0] = 1ULL; }},
      {"reserved_1", [](EVENT_INFORMATION *e) { e->Reserved[1] = 1ULL; }},
      {"reserved_2", [](EVENT_INFORMATION *e) { e->Reserved[2] = 1ULL; }},
      {"reserved_3", [](EVENT_INFORMATION *e) { e->Reserved[3] = 1ULL; }},
      {"reserved_4", [](EVENT_INFORMATION *e) { e->Reserved[4] = 1ULL; }},
      {"reserved_5", [](EVENT_INFORMATION *e) { e->Reserved[5] = 1ULL; }},
      {"reserved_5_high_bit",
       [](EVENT_INFORMATION *e) { e->Reserved[5] = 1ULL << 63; }},
  };
  if (include_frame0_only_fields) {
    mutations.push_back({"flags_nonblocking", [](EVENT_INFORMATION *e) {
                           e->Flags = DOKAN_EVENT_INFO_NONBLOCKING;
                         }});
    mutations.push_back({"flags_no_pull", [](EVENT_INFORMATION *e) {
                           e->Flags = DOKAN_EVENT_INFO_NO_PULL;
                         }});
    mutations.push_back(
        {"flags_no_pull_and_create_reply", [](EVENT_INFORMATION *e) {
           e->Flags = DOKAN_EVENT_INFO_NO_PULL | DOKAN_EVENT_INFO_CREATE_REPLY;
         }});
    mutations.push_back({"pull_timeout_1", [](EVENT_INFORMATION *e) {
                           e->PullEventTimeoutMs = 1u;
                         }});
    mutations.push_back({"pull_timeout_max", [](EVENT_INFORMATION *e) {
                           e->PullEventTimeoutMs = 0xFFFFFFFFu;
                         }});
  }
  if (include_create_reply) {
    mutations.push_back({"flags_create_reply", [](EVENT_INFORMATION *e) {
                           e->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
                         }});
    mutations.push_back(
        {"flags_nonblocking_and_create_reply", [](EVENT_INFORMATION *e) {
           e->Flags =
               DOKAN_EVENT_INFO_NONBLOCKING | DOKAN_EVENT_INFO_CREATE_REPLY;
         }});
  }
  return mutations;
}

void ExpectAccessTokenOutputLengths(HANDLE disk, ULONG64 live_serial,
                                    DWORD timeout_ms) {
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
  EVENT_INFORMATION tok_req{};
  tok_req.Length = kHdr;
  tok_req.SerialNumber = live_serial;
  // Seed an ignored input field so METHOD_BUFFERED output checks verify the
  // driver zeroes the shared 128-byte header in place.
  tok_req.Status = STATUS_UNSUCCESSFUL;

  // 127-byte output buffer must fail with STATUS_BUFFER_TOO_SMALL untouched.
  std::vector<uint8_t> short_out(kHdr - 1u, kRejectPoisonByte);
  const FsctlOutcome short_res = SendFsctlBounded(
      disk, FSCTL_GET_ACCESS_TOKEN, &tok_req, kHdr, short_out.data(),
      static_cast<ULONG>(short_out.size()), timeout_ms);
  EXPECT_FALSE(short_res.timed_out);
  EXPECT_EQ(short_res.status, STATUS_BUFFER_TOO_SMALL)
      << fstest::core::FormatNtStatus(short_res.status);
  EXPECT_EQ(short_res.information, 0u);
  EXPECT_TRUE(
      AllBytesEqual(short_out.data(), 0, short_out.size(), kRejectPoisonByte));

  // 128-byte, 136-byte, and larger output buffers return the exact zeroed
  // 128-byte header (Length == Information == 128) and leave trailing bytes
  // untouched.
  for (const ULONG out_len :
       {kHdr, static_cast<ULONG>(sizeof(EVENT_INFORMATION)), ULONG{256}}) {
    SCOPED_TRACE("access_token_out_len=" + std::to_string(out_len));
    std::vector<uint8_t> out(out_len, kRejectPoisonByte);
    const FsctlOutcome res =
        SendFsctlBounded(disk, FSCTL_GET_ACCESS_TOKEN, &tok_req, kHdr,
                         out.data(), out_len, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    if (!res.ok()) {
      continue;
    }
    EXPECT_EQ(res.information, kHdr);
    EVENT_INFORMATION parsed{};
    std::memcpy(&parsed, out.data(), kHdr);
    EXPECT_NE(parsed.Operation.AccessToken.Handle, 0ULL);
    EVENT_INFORMATION expected{};
    expected.Length = kHdr;
    expected.SerialNumber = live_serial;
    expected.Operation.AccessToken.Handle = parsed.Operation.AccessToken.Handle;
    EXPECT_EQ(std::memcmp(out.data(), &expected, kHdr), 0);
    EXPECT_TRUE(AllBytesEqual(out.data(), kHdr, out_len, kRejectPoisonByte));
    if (res.information >= kHdr) {
      CloseRawTokenHandleIfValid(parsed.Operation.AccessToken.Handle);
    }
  }
}

void ExpectControlFsctlBufferLengthRejections(HANDLE disk, ULONG64 live_serial,
                                              ULONG64 high_alias_serial,
                                              DWORD timeout_ms) {
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
  constexpr ULONG kFull = static_cast<ULONG>(sizeof(EVENT_INFORMATION));
  struct Case {
    ULONG frame_len;
    ULONG buf_len;
  };
  constexpr Case kCases[] = {
      {kHdr, 1u},  {kHdr, 0xFFFFFFFFu},  {kFull, 1u},
      {kFull, 8u}, {kFull, 0xFFFFFFFFu},
  };
  for (const auto &tc : kCases) {
    SCOPED_TRACE("frame_len=" + std::to_string(tc.frame_len) +
                 " buf_len=" + std::to_string(tc.buf_len));
    EVENT_INFORMATION req{};
    req.Length = tc.frame_len;
    req.SerialNumber = high_alias_serial;
    req.BufferLength = tc.buf_len;

    const FsctlOutcome w_res = SendFsctlBounded(
        disk, FSCTL_EVENT_WRITE, &req, tc.frame_len, nullptr, 0, timeout_ms);
    EXPECT_FALSE(w_res.timed_out);
    EXPECT_EQ(w_res.status, STATUS_INVALID_PARAMETER)
        << "FSCTL_EVENT_WRITE " << fstest::core::FormatNtStatus(w_res.status);
    EXPECT_EQ(w_res.information, 0u);

    const FsctlOutcome r_res = SendFsctlBounded(
        disk, FSCTL_RESET_TIMEOUT, &req, tc.frame_len, nullptr, 0, timeout_ms);
    EXPECT_FALSE(r_res.timed_out);
    EXPECT_EQ(r_res.status, STATUS_INVALID_PARAMETER)
        << "FSCTL_RESET_TIMEOUT " << fstest::core::FormatNtStatus(r_res.status);
    EXPECT_EQ(r_res.information, 0u);

    req.SerialNumber = live_serial;
    std::vector<uint8_t> tok_out(sizeof(EVENT_INFORMATION), kRejectPoisonByte);
    const FsctlOutcome t_res = SendFsctlBounded(
        disk, FSCTL_GET_ACCESS_TOKEN, &req, tc.frame_len, tok_out.data(),
        static_cast<ULONG>(tok_out.size()), timeout_ms);
    EXPECT_FALSE(t_res.timed_out);
    EXPECT_EQ(t_res.status, STATUS_INVALID_PARAMETER)
        << "FSCTL_GET_ACCESS_TOKEN "
        << fstest::core::FormatNtStatus(t_res.status);
    EXPECT_EQ(t_res.information, 0u);
    if (t_res.ok() && t_res.information >= kHdr) {
      EVENT_INFORMATION leaked{};
      std::memcpy(&leaked, tok_out.data(), kHdr);
      CloseRawTokenHandleIfValid(leaked.Operation.AccessToken.Handle);
    } else {
      EXPECT_TRUE(
          AllBytesEqual(tok_out.data(), 0, tok_out.size(), kRejectPoisonByte));
    }
  }

  for (const ULONG bad_reserved : {ULONG{1u}, ULONG{0x80000000u}}) {
    SCOPED_TRACE("reset_timeout_reserved0=" + std::to_string(bad_reserved));
    EVENT_INFORMATION req{};
    req.Length = kHdr;
    req.SerialNumber = high_alias_serial;
    req.Operation.ResetTimeout.Timeout = 1000u;
    req.Operation.ResetTimeout.Reserved0 = bad_reserved;
    const FsctlOutcome r_res = SendFsctlBounded(disk, FSCTL_RESET_TIMEOUT, &req,
                                                kHdr, nullptr, 0, timeout_ms);
    EXPECT_FALSE(r_res.timed_out);
    EXPECT_EQ(r_res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(r_res.status);
    EXPECT_EQ(r_res.information, 0u);
  }
}

void ExpectControlFsctlHeaderRejections(HANDLE disk, ULONG64 live_serial,
                                        DWORD timeout_ms) {
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
  // Shares the low 32 bits of the live pending IRP_MJ_CREATE to prove 64-bit
  // serial matching does not truncate to ULONG (a truncated 0x806 lookup would
  // hit IRP_MJ_CREATE and return STATUS_INVALID_PARAMETER instead of
  // STATUS_CANCELLED; a truncated 0x80C lookup would succeed).
  const ULONG64 high_alias_serial = live_serial | (1ULL << 32);

  EVENT_INFORMATION valid_req{};
  valid_req.Length = kHdr;
  valid_req.SerialNumber = high_alias_serial;
  const FsctlOutcome write_ctrl = SendFsctlBounded(
      disk, FSCTL_EVENT_WRITE, &valid_req, kHdr, nullptr, 0, timeout_ms);
  EXPECT_FALSE(write_ctrl.timed_out);
  EXPECT_EQ(write_ctrl.status, STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(write_ctrl.status);

  const FsctlOutcome reset_ctrl = SendFsctlBounded(
      disk, FSCTL_RESET_TIMEOUT, &valid_req, kHdr, nullptr, 0, timeout_ms);
  EXPECT_FALSE(reset_ctrl.timed_out);
  EXPECT_EQ(reset_ctrl.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(reset_ctrl.status);

  EVENT_INFORMATION alias_tok_out{};
  const FsctlOutcome tok_alias = SendFsctlBounded(
      disk, FSCTL_GET_ACCESS_TOKEN, &valid_req, kHdr, &alias_tok_out,
      static_cast<ULONG>(sizeof(alias_tok_out)), timeout_ms);
  EXPECT_FALSE(tok_alias.timed_out);
  EXPECT_EQ(tok_alias.status, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(tok_alias.status);
  if (tok_alias.ok()) {
    CloseRawTokenHandleIfValid(alias_tok_out.Operation.AccessToken.Handle);
  }

  const auto mutations = BuildInvalidEventInfoMutations(
      /*include_frame0_only_fields=*/true, /*include_create_reply=*/true);
  for (const auto &m : mutations) {
    SCOPED_TRACE(m.name);
    EVENT_INFORMATION req{};
    req.Length = kHdr;
    req.SerialNumber = high_alias_serial;
    m.apply(&req);

    const FsctlOutcome w_res = SendFsctlBounded(disk, FSCTL_EVENT_WRITE, &req,
                                                kHdr, nullptr, 0, timeout_ms);
    EXPECT_FALSE(w_res.timed_out);
    EXPECT_EQ(w_res.status, STATUS_INVALID_PARAMETER)
        << "FSCTL_EVENT_WRITE " << fstest::core::FormatNtStatus(w_res.status);
    EXPECT_EQ(w_res.information, 0u);

    const FsctlOutcome r_res = SendFsctlBounded(disk, FSCTL_RESET_TIMEOUT, &req,
                                                kHdr, nullptr, 0, timeout_ms);
    EXPECT_FALSE(r_res.timed_out);
    EXPECT_EQ(r_res.status, STATUS_INVALID_PARAMETER)
        << "FSCTL_RESET_TIMEOUT " << fstest::core::FormatNtStatus(r_res.status);
    EXPECT_EQ(r_res.information, 0u);

    // Probe FSCTL_GET_ACCESS_TOKEN against the live create serial so
    // STATUS_INVALID_PARAMETER proves header rejection, not a serial miss.
    req.SerialNumber = live_serial;
    std::vector<uint8_t> tok_out(sizeof(EVENT_INFORMATION), kRejectPoisonByte);
    const FsctlOutcome t_res = SendFsctlBounded(
        disk, FSCTL_GET_ACCESS_TOKEN, &req, kHdr, tok_out.data(),
        static_cast<ULONG>(tok_out.size()), timeout_ms);
    EXPECT_FALSE(t_res.timed_out);
    EXPECT_EQ(t_res.status, STATUS_INVALID_PARAMETER)
        << "FSCTL_GET_ACCESS_TOKEN "
        << fstest::core::FormatNtStatus(t_res.status);
    EXPECT_EQ(t_res.information, 0u);
    if (t_res.ok() && t_res.information >= kHdr) {
      EVENT_INFORMATION leaked{};
      std::memcpy(&leaked, tok_out.data(), kHdr);
      CloseRawTokenHandleIfValid(leaked.Operation.AccessToken.Handle);
    } else {
      EXPECT_TRUE(
          AllBytesEqual(tok_out.data(), 0, tok_out.size(), kRejectPoisonByte));
    }
  }
  ExpectControlFsctlBufferLengthRejections(disk, live_serial, high_alias_serial,
                                           timeout_ms);
}

void ExpectPullFrame0HeaderRejections(HANDLE disk, ULONG64 live_serial,
                                      DWORD timeout_ms) {
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
  // Frame 0 permits DOKAN_EVENT_INFO_NONBLOCKING and non-zero
  // PullEventTimeoutMs, including on a 128-byte header-only control frame.
  EVENT_INFORMATION valid_probe{};
  valid_probe.Length = kHdr;
  valid_probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  valid_probe.PullEventTimeoutMs = 1u;
  const FsctlOutcome probe_res =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &valid_probe, kHdr,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(probe_res.timed_out);
  EXPECT_EQ(probe_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(probe_res.status);
  EXPECT_EQ(probe_res.information, 0u);

  // Unmatched 64-bit serial sharing live_serial's low 32 bits must not match
  // or complete live_serial.
  EVENT_INFORMATION alias_reply = MakeSimpleReply(
      live_serial | (1ULL << 32), STATUS_ACCESS_DENIED, /*context=*/0u);
  alias_reply.Length = kHdr;
  const FsctlOutcome alias_res =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &alias_reply, kHdr,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(alias_res.timed_out);
  EXPECT_EQ(alias_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(alias_res.status);

  const auto mutations =
      BuildInvalidEventInfoMutations(/*include_frame0_only_fields=*/false);
  const ULONG64 kSerials[] = {0ULL, live_serial};
  for (const ULONG64 serial : kSerials) {
    for (const auto &m : mutations) {
      SCOPED_TRACE(std::string(m.name) + " serial=" + std::to_string(serial));
      EVENT_INFORMATION req = MakeSimpleReply(
          serial, STATUS_ACCESS_DENIED, /*context=*/0u, /*create_info=*/0u,
          serial != 0u ? DOKAN_EVENT_INFO_CREATE_REPLY : 0u);
      m.apply(&req);
      const FsctlOutcome res = SendFsctlBounded(
          disk, FSCTL_EVENT_PROCESS_N_PULL, &req,
          static_cast<ULONG>(sizeof(req)), nullptr, 0, timeout_ms);
      EXPECT_FALSE(res.timed_out);
      EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(res.status);
      EXPECT_EQ(res.information, 0u);
    }
  }

  // Standalone SerialNumber == 0 control frames must set BufferLength == 0
  // (even when in-bounds for a 136-byte frame), and rejection leaves the mount
  // active.
  for (const ULONG frame_len :
       {kHdr, static_cast<ULONG>(sizeof(EVENT_INFORMATION))}) {
    for (const ULONG buf_len : {ULONG{1u}, ULONG{8u}, ULONG{0xFFFFFFFFu}}) {
      SCOPED_TRACE("ctrl_frame_len=" + std::to_string(frame_len) +
                   " buf_len=" + std::to_string(buf_len));
      EVENT_INFORMATION req{};
      req.Length = frame_len;
      req.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
      req.BufferLength = buf_len;
      const FsctlOutcome res =
          SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &req, frame_len,
                           nullptr, 0, timeout_ms);
      EXPECT_FALSE(res.timed_out);
      EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(res.status);
      EXPECT_EQ(res.information, 0u);
    }
  }
  // Standalone SerialNumber == 0 control frames also reject CREATE_REPLY and
  // non-zero Context without unmounting, and accept NO_PULL below the 32 KiB
  // pull floor with Information == 0.
  for (const ULONG bad_flags :
       {ULONG{DOKAN_EVENT_INFO_CREATE_REPLY},
        ULONG{DOKAN_EVENT_INFO_NONBLOCKING | DOKAN_EVENT_INFO_CREATE_REPLY},
        ULONG{DOKAN_EVENT_INFO_NO_PULL | DOKAN_EVENT_INFO_CREATE_REPLY}}) {
    SCOPED_TRACE("ctrl_bad_flags=" + std::to_string(bad_flags));
    EVENT_INFORMATION req{};
    req.Length = kHdr;
    req.Flags = bad_flags;
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &req, kHdr, nullptr, 0, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
  }
  for (const ULONG ctrl_flags :
       {ULONG{DOKAN_EVENT_INFO_NONBLOCKING}, ULONG{DOKAN_EVENT_INFO_NO_PULL}}) {
    EVENT_INFORMATION req{};
    req.Length = kHdr;
    req.Flags = ctrl_flags;
    req.Context = 1u;
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &req, kHdr, nullptr, 0, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
  }
  {
    EVENT_INFORMATION no_pull_ctrl{};
    no_pull_ctrl.Length = kHdr;
    no_pull_ctrl.Flags = DOKAN_EVENT_INFO_NO_PULL;
    std::array<uint8_t, 64> small_out{};
    small_out.fill(kRejectPoisonByte);
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &no_pull_ctrl, kHdr, small_out.data(),
        static_cast<ULONG>(small_out.size()), timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
    EXPECT_TRUE(AllBytesEqual(small_out.data(), 0, small_out.size(),
                              kRejectPoisonByte));
  }
  const FsctlOutcome still_alive =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &valid_probe, kHdr,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(still_alive.timed_out);
  EXPECT_EQ(still_alive.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(still_alive.status);
}

void RunRejectedReplyBatchLeavesFrame0Pending(
    const char *label,
    const std::function<std::vector<EVENT_INFORMATION>(ULONG64)> &build_batch,
    DWORD timeout_ms) {
  SCOPED_TRACE(label);
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  auto opened = std::make_shared<fstest::core::UniqueHandle>();
  auto open_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto open_ok = std::make_shared<std::atomic<bool>>(false);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_EQ(ArmRawSession(session.disk_handle(), timeout_ms).status,
            STATUS_SUCCESS);

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\atomic_batch.txt";
  {
    ScopedWorker worker(timeout_ms);
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_TRUE(worker.Start([target, opened, open_status, open_ok] {
      auto r = OpenNtObject(target, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      open_status->store(r.status, std::memory_order_release);
      if (r.ok()) {
        *opened = std::move(*r.value);
        open_ok->store(true, std::memory_order_release);
      }
    }));

    CapturedEvent ev{};
    std::string trace;
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [](const EVENT_CONTEXT *ctx, ULONG len) {
          return ctx->MajorFunction == kIrpMjCreate &&
                 CreateEventMatchesSuffix(ctx, len, L"\\atomic_batch.txt");
        },
        &ev, &trace))
        << trace;
    ExpectCapturedEventContextHeader(ev);
    ASSERT_NE(ev.serial, 0ULL);

    const std::vector<EVENT_INFORMATION> batch = build_batch(ev.serial);
    ASSERT_GE(batch.size(), 2u);
    const FsctlOutcome res = SendFsctlBounded(
        session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, batch.data(),
        static_cast<ULONG>(batch.size() * sizeof(EVENT_INFORMATION)), nullptr,
        0, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);

    // Pre-lock batch rejection leaves frame 0's IRP queued and schedules a
    // deferred unmount; releasing the session (which may lose the race to the
    // deferred unmount) cancels the still-pending IRP with STATUS_CANCELLED
    // rather than frame 0's STATUS_ACCESS_DENIED.
    stop_guard.ReleaseNow();
    ASSERT_TRUE(worker.Join(timeout_ms));
  }
  opened->reset();
  EXPECT_FALSE(open_ok->load(std::memory_order_acquire));
  const NTSTATUS final_status = open_status->load(std::memory_order_acquire);
  EXPECT_EQ(final_status, STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(final_status);
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

std::wstring FormatGuidWithMountId(GUID base, ULONG mount_id) {
  const ULONG used_id = mount_id - 1u;
  base.Data2 = static_cast<unsigned short>((used_id & 0xFFFFu) ^ base.Data2);
  base.Data3 = static_cast<unsigned short>((used_id >> 16) ^ base.Data3);
  wchar_t buf[64]{};
  swprintf_s(buf, std::size(buf),
             L"{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
             static_cast<unsigned long>(base.Data1),
             static_cast<unsigned int>(base.Data2),
             static_cast<unsigned int>(base.Data3),
             static_cast<unsigned int>(base.Data4[0]),
             static_cast<unsigned int>(base.Data4[1]),
             static_cast<unsigned int>(base.Data4[2]),
             static_cast<unsigned int>(base.Data4[3]),
             static_cast<unsigned int>(base.Data4[4]),
             static_cast<unsigned int>(base.Data4[5]),
             static_cast<unsigned int>(base.Data4[6]),
             static_cast<unsigned int>(base.Data4[7]));
  return std::wstring(buf);
}

void VerifyDriveNormalizationVariant(HANDLE global, const MountSlot &slot,
                                     std::wstring_view primary,
                                     std::wstring_view duplicate_a,
                                     std::wstring_view duplicate_b,
                                     DWORD timeout_ms) {
  std::string error;
  RawDriverSession session;
  ASSERT_TRUE(session.Start(primary, /*event_flags=*/0, /*gc_interval_ms=*/2000,
                            timeout_ms, &error))
      << error;
  for (const std::wstring_view dup : {duplicate_a, duplicate_b}) {
    RawEventStartParams params;
    params.mount_point = std::wstring(dup);
    ExpectEventStartFailedInfo("duplicate_drive_spelling", global,
                               PackEventStart(params),
                               STATUS_OBJECT_NAME_COLLISION, timeout_ms);
  }
  ASSERT_TRUE(session.Release(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
}

struct FcbIdPumpState {
  fstest::core::UniqueHandle disk;
  DWORD timeout_ms = 0;
  std::atomic<bool> stop{false};
  std::mutex mu;
  std::vector<ULONG64> ids_a;
  std::vector<ULONG64> ids_b;
  std::vector<ULONG64> ids_c;
};

void RunFcbIdPump(const std::shared_ptr<FcbIdPumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 100;
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &pull_in, sizeof(pull_in),
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      return;
    }
    ForEachPulledEvent(
        out_buf, res.information, [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
          if (ev->MajorFunction == kIrpMjCreate) {
            std::lock_guard<std::mutex> lock(st->mu);
            if (CreateEventMatchesSuffix(ev, ev_len, L"\\fcb_id_a.txt")) {
              st->ids_a.push_back(ev->Operation.Create.FcbId);
            } else if (CreateEventMatchesSuffix(ev, ev_len,
                                                L"\\fcb_id_b.txt")) {
              st->ids_b.push_back(ev->Operation.Create.FcbId);
            } else if (CreateEventMatchesSuffix(ev, ev_len,
                                                L"\\fcb_id_c.txt")) {
              st->ids_c.push_back(ev->Operation.Create.FcbId);
            }
          }
          ReplyToIncidentalEvent(st->disk.get(), ev, st->timeout_ms);
        });
  }
}

std::vector<uint8_t> MakeRawRelativeSd(SECURITY_DESCRIPTOR_CONTROL control) {
  SECURITY_DESCRIPTOR_RELATIVE rel{};
  rel.Revision = SECURITY_DESCRIPTOR_REVISION;
  rel.Control = control;
  std::vector<uint8_t> bytes(sizeof(rel), 0u);
  std::memcpy(bytes.data(), &rel, sizeof(rel));
  return bytes;
}

bool SddlToBytes(const wchar_t *sddl, std::vector<uint8_t> *bytes_out,
                 std::string *error_out) {
  auto sd = fstest::core::SddlToSecurityDescriptor(sddl);
  if (!sd.ok()) {
    *error_out = fstest::core::FormatWin32Error(sd.error);
    return false;
  }
  const DWORD sd_len = ::GetSecurityDescriptorLength(sd.value->get());
  if (sd_len == 0u) {
    *error_out = "GetSecurityDescriptorLength returned 0";
    return false;
  }
  bytes_out->resize(sd_len);
  std::memcpy(bytes_out->data(), sd.value->get(), sd_len);
  return true;
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartRejectsInvalidVolumeSecurityDescriptors) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  SECURITY_DESCRIPTOR abs_sd{};
  ASSERT_NE(
      ::InitializeSecurityDescriptor(&abs_sd, SECURITY_DESCRIPTOR_REVISION),
      FALSE);
  ACL empty_dacl{};
  ASSERT_NE(::InitializeAcl(&empty_dacl, sizeof(empty_dacl), ACL_REVISION),
            FALSE);
  ASSERT_NE(::SetSecurityDescriptorDacl(&abs_sd, /*bDaclPresent=*/TRUE,
                                        &empty_dacl, /*bDaclDefaulted=*/FALSE),
            FALSE);
  std::vector<uint8_t> abs_bytes(sizeof(abs_sd), 0);
  std::memcpy(abs_bytes.data(), &abs_sd, sizeof(abs_sd));

  std::vector<uint8_t> owner_only_bytes;
  ASSERT_TRUE(SddlToBytes(L"O:BA", &owner_only_bytes, &error)) << error;
  ASSERT_GE(owner_only_bytes.size(), sizeof(SECURITY_DESCRIPTOR_RELATIVE));
  SECURITY_DESCRIPTOR_RELATIVE owner_only_hdr{};
  std::memcpy(&owner_only_hdr, owner_only_bytes.data(), sizeof(owner_only_hdr));
  ASSERT_EQ(owner_only_hdr.Control & SE_DACL_PRESENT, 0u);

  const std::array<std::pair<const char *, std::vector<uint8_t>>, 8> cases = {{
      {"too_short_1", std::vector<uint8_t>(1u, 0)},
      {"too_short_rel_minus_1",
       std::vector<uint8_t>(sizeof(SECURITY_DESCRIPTOR_RELATIVE) - 1u, 0)},
      {"malformed_ff",
       std::vector<uint8_t>(sizeof(SECURITY_DESCRIPTOR_RELATIVE), 0xFFu)},
      {"absolute_sd", abs_bytes},
      {"oversized_sd",
       std::vector<uint8_t>(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE + 8u, 0)},
      {"dacl_not_present", MakeRawRelativeSd(SE_SELF_RELATIVE)},
      {"dacl_present_zero_offset",
       MakeRawRelativeSd(SE_SELF_RELATIVE | SE_DACL_PRESENT)},
      {"owner_only_no_dacl", owner_only_bytes},
  }};
  for (const ULONG dev_type : {static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM),
                               static_cast<ULONG>(DOKAN_NETWORK_FILE_SYSTEM)}) {
    SCOPED_TRACE(dev_type);
    for (const auto &[name, sd_bytes] : cases) {
      RawEventStartParams params;
      params.device_type = dev_type;
      params.flags = DOKAN_EVENT_CURRENT_SESSION;
      params.mount_point = slot.mount_point();
      params.volume_security_descriptor = sd_bytes;
      ExpectEventStartStatus(name, global.value->get(), PackEventStart(params),
                             STATUS_INVALID_SECURITY_DESCR, timeout_ms);
    }
  }

  // Explicit permissive non-NULL DACL and SDs carrying Owner/Group/SACL
  // (accepted and ignored; DACL-only apply) mount and release cleanly.
  const std::array<const wchar_t *, 2> valid_sddls = {{
      L"D:(A;;GA;;;WD)",
      L"O:BAG:SYD:(A;;GA;;;WD)S:(AU;SAFA;GA;;;WD)",
  }};
  for (const ULONG dev_type : {static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM),
                               static_cast<ULONG>(DOKAN_NETWORK_FILE_SYSTEM)}) {
    SCOPED_TRACE(dev_type);
    for (const wchar_t *sddl : valid_sddls) {
      SCOPED_TRACE(fstest::core::WideToUtf8(sddl));
      std::vector<uint8_t> sd_bytes;
      ASSERT_TRUE(SddlToBytes(sddl, &sd_bytes, &error)) << error;
      RawEventStartParams params;
      params.device_type = dev_type;
      params.flags = DOKAN_EVENT_CURRENT_SESSION;
      params.mount_point = slot.mount_point();
      params.volume_security_descriptor = std::move(sd_bytes);
      EVENT_DRIVER_INFO info{};
      const FsctlOutcome out = SendPackedEventStart(
          global.value->get(), PackEventStart(params), &info, timeout_ms);
      const bool mounted =
          out.ok() && info.Status == static_cast<ULONG>(DOKAN_MOUNTED);
      if (mounted) {
        ReleaseDeviceByDriverInfo(info, timeout_ms);
      }
      ASSERT_FALSE(out.timed_out);
      ASSERT_EQ(out.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(out.status);
      ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_MOUNTED));
      EXPECT_EQ(info.DetailStatus, STATUS_SUCCESS);
      ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    }
  }
  slot_guard.Disarm();
}

void ExpectPrivateBitsMaskedInMountList(wchar_t drive_letter) {
  const auto &api = GetDokanApi();
  if (!api.loaded() || api.GetMountPointList == nullptr ||
      api.ReleaseMountPointList == nullptr) {
    return;
  }
  ULONG mp_count = 0;
  const DOKAN_MOUNT_POINT_INFO *mp_list =
      api.GetMountPointList(/*uncOnly=*/FALSE, &mp_count);
  EXPECT_NE(mp_list, nullptr);
  if (mp_list == nullptr) {
    return;
  }
  const std::wstring expected_mp =
      std::wstring(1u, static_cast<wchar_t>(::towupper(drive_letter))) + L":\\";
  bool found_mount = false;
  const DOKAN_MOUNT_POINT_INFO *entry = mp_list;
  for (ULONG i = 0; i < mp_count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    if (::_wcsicmp(entry->MountPoint, expected_mp.c_str()) != 0) {
      continue;
    }
    found_mount = true;
    EXPECT_EQ(entry->StructSize,
              static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
    EXPECT_EQ(entry->ReservedPtr, nullptr);
    EXPECT_EQ(entry->Type, static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM));
    EXPECT_EQ(entry->MountOptions & DOKAN_OPTION_PRIVATE_MASK, 0ULL);
    break;
  }
  EXPECT_TRUE(found_mount);
  api.ReleaseMountPointList(mp_list);
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartValidatesFramingAndMasksPrivateBits) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  auto make_raw_filled = [](size_t extra_bytes, uint8_t fill,
                            const std::function<void(PEVENT_START)> &mutate) {
    RawEventStartParams base;
    std::vector<uint8_t> buf = PackEventStart(base);
    buf.resize(sizeof(EVENT_START) + extra_bytes, fill);
    mutate(reinterpret_cast<PEVENT_START>(buf.data()));
    return buf;
  };
  auto make_raw = [&](size_t extra_bytes,
                      const std::function<void(PEVENT_START)> &mutate) {
    return make_raw_filled(extra_bytes, 0u, mutate);
  };
  constexpr ULONG kHdr = static_cast<ULONG>(sizeof(EVENT_START));
  const std::array<std::pair<const char *, std::vector<uint8_t>>, 17> bad = {{
      {"struct_size_zero",
       make_raw(0, [](PEVENT_START h) { h->StructSize = 0; })},
      {"struct_size_short",
       make_raw(0, [](PEVENT_START h) { h->StructSize = kHdr - 1u; })},
      {"struct_size_large",
       make_raw(0, [](PEVENT_START h) { h->StructSize = kHdr + 8u; })},
      {"struct_size_unaligned_100",
       make_raw(8, [](PEVENT_START h) { h->StructSize = kHdr + 4u; })},
      {"mp_empty_nonzero_offset",
       make_raw(8, [](PEVENT_START h) { h->MountPointOffset = kHdr; })},
      {"unc_empty_nonzero_offset",
       make_raw(8, [](PEVENT_START h) { h->UNCNameOffset = kHdr; })},
      {"sd_empty_nonzero_offset", make_raw(8,
                                           [](PEVENT_START h) {
                                             h->VolumeSecurityDescriptorOffset =
                                                 kHdr;
                                           })},
      {"mp_overlaps_header", make_raw(8,
                                      [](PEVENT_START h) {
                                        h->MountPointOffset = kHdr - 2u;
                                        h->MountPointLength = 2u;
                                      })},
      // Fill trailing bytes with 0x41 (non-NUL UTF-16LE U+4141) so overlap
      // cases cannot pass by tripping embedded-NUL or SD-content checks.
      {"mp_overlaps_extended_header",
       make_raw_filled(16, 0x41u,
                       [](PEVENT_START h) {
                         h->StructSize = kHdr + 8u;
                         h->MountPointOffset = kHdr + 4u;
                         h->MountPointLength = 4u;
                       })},
      {"mp_overlaps_unc", make_raw_filled(32, 0x41u,
                                          [](PEVENT_START h) {
                                            h->MountPointOffset = kHdr;
                                            h->MountPointLength = 8u;
                                            h->UNCNameOffset = kHdr + 6u;
                                            h->UNCNameLength = 8u;
                                          })},
      {"mp_overlaps_sd", make_raw_filled(64, 0x41u,
                                         [](PEVENT_START h) {
                                           h->MountPointOffset = kHdr;
                                           h->MountPointLength = 12u;
                                           h->VolumeSecurityDescriptorOffset =
                                               kHdr + 8u;
                                           h->VolumeSecurityDescriptorLength =
                                               24u;
                                         })},
      {"unc_overlaps_sd", make_raw_filled(64, 0x41u,
                                          [](PEVENT_START h) {
                                            h->UNCNameOffset = kHdr + 2u;
                                            h->UNCNameLength = 10u;
                                            h->VolumeSecurityDescriptorOffset =
                                                kHdr + 8u;
                                            h->VolumeSecurityDescriptorLength =
                                                24u;
                                          })},
      {"mp_past_end", make_raw(8,
                               [](PEVENT_START h) {
                                 h->MountPointOffset = kHdr;
                                 h->MountPointLength = 16u;
                               })},
      {"mp_wraparound", make_raw(8,
                                 [](PEVENT_START h) {
                                   h->MountPointOffset = 0xFFFFFFFCu;
                                   h->MountPointLength = 8u;
                                 })},
      {"sd_past_end_max", make_raw(8,
                                   [](PEVENT_START h) {
                                     h->VolumeSecurityDescriptorOffset = kHdr;
                                     h->VolumeSecurityDescriptorLength =
                                         0xFFFFFFFFu;
                                   })},
      {"mp_odd_bytes", make_raw(4,
                                [](PEVENT_START h) {
                                  h->MountPointOffset = kHdr;
                                  h->MountPointLength = 3u;
                                })},
      {"unc_odd_bytes", make_raw(2,
                                 [](PEVENT_START h) {
                                   h->UNCNameOffset = kHdr;
                                   h->UNCNameLength = 1u;
                                 })},
  }};
  for (const auto &[name, buf] : bad) {
    ExpectEventStartStatus(name, global.value->get(), buf,
                           STATUS_INVALID_PARAMETER, timeout_ms);
  }

  RawEventStartParams nul_mp;
  nul_mp.mount_point.assign(L"ab\0cd", 5);
  ExpectEventStartStatus("mp_embedded_nul", global.value->get(),
                         PackEventStart(nul_mp), STATUS_INVALID_PARAMETER,
                         timeout_ms);
  RawEventStartParams nul_unc;
  nul_unc.mount_point = slot.mount_point();
  nul_unc.unc_name.assign(L"\\s\0h", 4);
  ExpectEventStartStatus("unc_embedded_nul", global.value->get(),
                         PackEventStart(nul_unc), STATUS_INVALID_PARAMETER,
                         timeout_ms);

  // Embedded NULs in over-capacity slices are still rejected as Tier 1
  // STATUS_INVALID_PARAMETER, including NULs located past the 32754-WCHAR cap.
  for (const size_t nul_pos : {size_t{100u}, size_t{32760u}}) {
    RawEventStartParams long_nul_mp;
    long_nul_mp.mount_point.assign(32767u, L'a');
    long_nul_mp.mount_point[nul_pos] = L'\0';
    ExpectEventStartStatus(nul_pos == 100u ? "mp_over_capacity_embedded_nul"
                                           : "mp_over_capacity_embedded_nul_hi",
                           global.value->get(), PackEventStart(long_nul_mp),
                           STATUS_INVALID_PARAMETER, timeout_ms);
  }

  RawEventStartParams long_mp;
  long_mp.mount_point.assign(32767u, L'a');
  ExpectEventStartFailedInfo("mp_over_capacity", global.value->get(),
                             PackEventStart(long_mp), STATUS_NAME_TOO_LONG,
                             timeout_ms);
  // Raw directory paths above 32754 WCHARs exceed the NUL-terminated USHORT
  // UNICODE_STRING cap (32766 WCHARs + NUL = 65534 bytes) once the 12-WCHAR
  // "\DosDevices\" prefix is prepended.
  for (const size_t total_chars : {size_t{32755u}, size_t{32767u}}) {
    RawEventStartParams prefix_long_mp;
    prefix_long_mp.mount_point = L"C:\\" + std::wstring(total_chars - 3u, L'a');
    ExpectEventStartFailedInfo(total_chars == 32755u ? "mp_over_capacity_32755"
                                                     : "mp_over_capacity_32767",
                               global.value->get(),
                               PackEventStart(prefix_long_mp),
                               STATUS_NAME_TOO_LONG, timeout_ms);
  }
  for (const size_t total_chars :
       {size_t{244u}, size_t{300u}, size_t{32754u}}) {
    RawEventStartParams max_mp;
    max_mp.mount_point = L"C:\\" + std::wstring(total_chars - 3u, L'a');
    max_mp.flags = DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_MOUNT_MANAGER;
    const std::string label =
        "mp_within_capacity_" + std::to_string(total_chars) + "_not_too_long";
    ExpectEventStartFailedInfo(label.c_str(), global.value->get(),
                               PackEventStart(max_mp), STATUS_INVALID_PARAMETER,
                               timeout_ms);
  }
  RawEventStartParams long_unc;
  long_unc.mount_point = slot.mount_point();
  long_unc.unc_name = L"\\" + std::wstring(32766u, L'u');
  ExpectEventStartFailedInfo("unc_over_capacity", global.value->get(),
                             PackEventStart(long_unc), STATUS_NAME_TOO_LONG,
                             timeout_ms);
  long_unc.device_type = DOKAN_NETWORK_FILE_SYSTEM;
  ExpectEventStartFailedInfo("unc_over_capacity_network", global.value->get(),
                             PackEventStart(long_unc), STATUS_NAME_TOO_LONG,
                             timeout_ms);
  RawEventStartParams max_unc;
  max_unc.mount_point = slot.mount_point();
  max_unc.unc_name = L"\\" + std::wstring(32765u, L'u');
  ExpectEventStartFailedInfo("unc_at_capacity_32766_not_too_long",
                             global.value->get(), PackEventStart(max_unc),
                             STATUS_INVALID_PARAMETER, timeout_ms);
  for (const wchar_t *malformed : {L"1:", L"ab", L"Z/", L"Z:a"}) {
    RawEventStartParams short_bad;
    short_bad.mount_point = malformed;
    ExpectEventStartFailedInfo("malformed_short_mp", global.value->get(),
                               PackEventStart(short_bad),
                               STATUS_INVALID_PARAMETER, timeout_ms);
  }

  RawEventStartParams priv;
  priv.mount_point = slot.mount_point();
  priv.flags = DOKAN_EVENT_PRIVATE_MASK;
  priv.requested_features = DOKAN_FEATURE_PRIVATE_MASK;
  priv.required_features = DOKAN_FEATURE_PRIVATE_MASK;
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome ok = SendPackedEventStart(
      global.value->get(), PackEventStart(priv), &info, timeout_ms);
  ASSERT_FALSE(ok.timed_out);
  ASSERT_EQ(ok.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ok.status);
  ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_MOUNTED));
  EXPECT_EQ(info.SupportedFeatures & DOKAN_FEATURE_PRIVATE_MASK, 0ULL);
  EXPECT_EQ(info.ActiveFeatures, 0ULL);
  EXPECT_EQ(info.DetailStatus, STATUS_SUCCESS);
  ExpectPrivateBitsMaskedInMountList(slot.mount_point()[0]);
  ReleaseDeviceByDriverInfo(info, timeout_ms);
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

bool WaitForRawMountGone(const std::wstring &mount_point, bool has_optional,
                         DWORD timeout_ms) {
  if (has_optional) {
    return WaitUntilMountAbsent(mount_point, timeout_ms);
  }
  const std::wstring dos_name = std::wstring(1u, mount_point[0]) + L":";
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  std::array<wchar_t, 512> target{};
  for (;;) {
    ::SetLastError(ERROR_SUCCESS);
    if (::QueryDosDeviceW(dos_name.c_str(), target.data(),
                          static_cast<DWORD>(target.size())) == 0 &&
        ::GetLastError() == ERROR_FILE_NOT_FOUND) {
      return true;
    }
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    WaitBoundedMs(20u);
  }
}

// Verifies EVENT_DRIVER_INFO.SupportedFeatures matches the loaded driver's
// actual compile-time build gates (0x3 on {1,1}, 0x0 on {0,0}). Standard {1,1}
// CI runs also pin 0x3 unconditionally via ExpectEventDriverInfoHeader.
TEST(IoctlSecurityAndBoundsSuite, EventStartReportsSupportedFeaturesForBuild) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  ULONG version = 0u;
  const FsctlOutcome ver_out =
      SendFsctlBounded(global.value->get(), FSCTL_GET_VERSION, nullptr, 0,
                       &version, sizeof(version), timeout_ms);
  ASSERT_FALSE(ver_out.timed_out);
  bool has_optional = false;
  if (ver_out.status == STATUS_SUCCESS) {
    has_optional = true;
    EXPECT_EQ(ver_out.information, sizeof(version));
    EXPECT_EQ(version, static_cast<ULONG>(DOKAN_DRIVER_VERSION));
  } else {
    ASSERT_EQ(ver_out.status, STATUS_INVALID_DEVICE_REQUEST)
        << fstest::core::FormatNtStatus(ver_out.status);
  }

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawEventStartParams mismatch_params;
  mismatch_params.user_version = DOKAN_DRIVER_VERSION + 1u;
  mismatch_params.mount_point = slot.mount_point();
  EVENT_DRIVER_INFO mismatch_info{};
  const FsctlOutcome mismatch_out =
      SendPackedEventStart(global.value->get(), PackEventStart(mismatch_params),
                           &mismatch_info, timeout_ms);
  if (mismatch_out.ok() &&
      mismatch_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    ReleaseDeviceByDriverInfo(mismatch_info, timeout_ms);
  }
  ASSERT_FALSE(mismatch_out.timed_out);
  ASSERT_EQ(mismatch_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(mismatch_out.status);
  ASSERT_EQ(mismatch_out.information, sizeof(mismatch_info));
  EXPECT_EQ(mismatch_info.Status, static_cast<ULONG>(DOKAN_START_FAILED));
  EXPECT_EQ(mismatch_info.DriverVersion,
            static_cast<ULONG>(DOKAN_DRIVER_VERSION));
  EXPECT_EQ(mismatch_info.DetailStatus, STATUS_REVISION_MISMATCH)
      << fstest::core::FormatNtStatus(mismatch_info.DetailStatus);
  EXPECT_EQ(mismatch_info.ActiveFeatures, 0ULL);
  EXPECT_EQ(mismatch_info.Reserved0, 0u);
  EXPECT_EQ(mismatch_info.Reserved1, 0u);
  EXPECT_EQ(mismatch_info.ActualDriveLetter, L'\0');
  EXPECT_TRUE(IsDeviceNameAllZero(mismatch_info));

  RawEventStartParams net_params;
  net_params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
  net_params.flags = DOKAN_EVENT_CURRENT_SESSION;
  net_params.mount_point = slot.mount_point();
  EVENT_DRIVER_INFO net_info{};
  const FsctlOutcome net_out = SendPackedEventStart(
      global.value->get(), PackEventStart(net_params), &net_info, timeout_ms);
  const bool has_network =
      net_out.ok() && net_info.Status == static_cast<ULONG>(DOKAN_MOUNTED);
  if (has_network) {
    ReleaseDeviceByDriverInfo(net_info, timeout_ms);
  }
  ASSERT_FALSE(net_out.timed_out);
  ASSERT_EQ(net_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(net_out.status);
  ASSERT_EQ(net_out.information, sizeof(net_info));
  if (has_network) {
    EXPECT_EQ(net_info.DetailStatus, STATUS_SUCCESS);
    EXPECT_EQ(net_info.ActiveFeatures, 0ULL);
    ASSERT_TRUE(
        WaitForRawMountGone(slot.mount_point(), has_optional, timeout_ms));
  } else {
    EXPECT_EQ(net_info.Status, static_cast<ULONG>(DOKAN_START_FAILED));
    EXPECT_EQ(net_info.DetailStatus, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(net_info.DetailStatus);
    EXPECT_EQ(net_info.ActiveFeatures, 0ULL);
    EXPECT_TRUE(IsDeviceNameAllZero(net_info));

    RawEventStartParams req_net;
    req_net.device_type = DOKAN_DISK_FILE_SYSTEM;
    req_net.flags = DOKAN_EVENT_CURRENT_SESSION;
    req_net.mount_point = slot.mount_point();
    req_net.requested_features = DOKAN_FEATURE_NETWORK_FS;
    req_net.required_features = DOKAN_FEATURE_NETWORK_FS;
    EVENT_DRIVER_INFO req_net_info{};
    const FsctlOutcome req_net_out =
        SendPackedEventStart(global.value->get(), PackEventStart(req_net),
                             &req_net_info, timeout_ms);
    if (req_net_out.ok() &&
        req_net_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      ReleaseDeviceByDriverInfo(req_net_info, timeout_ms);
    }
    ASSERT_FALSE(req_net_out.timed_out);
    ASSERT_EQ(req_net_out.status, STATUS_SUCCESS);
    ASSERT_EQ(req_net_out.information, sizeof(req_net_info));
    EXPECT_EQ(req_net_info.Status, static_cast<ULONG>(DOKAN_START_FAILED));
    EXPECT_EQ(req_net_info.DetailStatus, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(req_net_info.DetailStatus);
    EXPECT_EQ(req_net_info.ActiveFeatures, 0ULL);
    EXPECT_TRUE(IsDeviceNameAllZero(req_net_info));
  }

  RawEventStartParams disk_params;
  disk_params.device_type = DOKAN_DISK_FILE_SYSTEM;
  disk_params.flags = DOKAN_EVENT_CURRENT_SESSION;
  disk_params.requested_features =
      DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS | (1ULL << 2u);
  disk_params.mount_point = slot.mount_point();
  EVENT_DRIVER_INFO disk_info{};
  const FsctlOutcome disk_out = SendPackedEventStart(
      global.value->get(), PackEventStart(disk_params), &disk_info, timeout_ms);
  const bool disk_mounted =
      disk_out.ok() && disk_info.Status == static_cast<ULONG>(DOKAN_MOUNTED);
  if (disk_mounted) {
    ReleaseDeviceByDriverInfo(disk_info, timeout_ms);
  }
  ASSERT_FALSE(disk_out.timed_out);
  ASSERT_EQ(disk_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disk_out.status);
  ASSERT_EQ(disk_out.information, sizeof(disk_info));
  ASSERT_TRUE(disk_mounted);
  ASSERT_TRUE(
      WaitForRawMountGone(slot.mount_point(), has_optional, timeout_ms));
  slot_guard.Disarm();

  const ULONG64 expected_features =
      (has_network ? DOKAN_FEATURE_NETWORK_FS : 0ULL) |
      (has_optional ? DOKAN_FEATURE_OPTIONAL_FSCTLS : 0ULL);
  std::printf(
      "[SupportedFeatures] observed=0x%llx expected=0x%llx "
      "(network=%d optional=%d)\n",
      static_cast<unsigned long long>(disk_info.SupportedFeatures),
      static_cast<unsigned long long>(expected_features), has_network ? 1 : 0,
      has_optional ? 1 : 0);
  EXPECT_EQ(mismatch_info.SupportedFeatures, expected_features);
  EXPECT_EQ(net_info.SupportedFeatures, expected_features);
  EXPECT_EQ(disk_info.SupportedFeatures, expected_features);
  EXPECT_EQ(disk_info.SupportedFeatures & DOKAN_FEATURE_PRIVATE_MASK, 0ULL);
  EXPECT_EQ(disk_info.ActiveFeatures, expected_features);
  EXPECT_EQ(disk_info.DetailStatus, STATUS_SUCCESS);
}

std::vector<uint8_t> BuildExtendedEventStart(const RawEventStartParams &params,
                                             ULONG struct_size,
                                             size_t leading_gap,
                                             size_t trailing_gap,
                                             uint8_t gap_byte) {
  const size_t mp_bytes = params.mount_point.size() * sizeof(WCHAR);
  const size_t mp_offset = struct_size + leading_gap;
  const size_t total = mp_offset + mp_bytes + trailing_gap;
  std::vector<uint8_t> buf(total, 0u);
  const std::vector<uint8_t> base = PackEventStart(params);
  std::memcpy(buf.data(), base.data(), sizeof(EVENT_START));
  auto *hdr = reinterpret_cast<PEVENT_START>(buf.data());
  hdr->StructSize = struct_size;
  if (leading_gap > 0u) {
    std::memset(buf.data() + struct_size, gap_byte, leading_gap);
  }
  if (mp_bytes > 0u) {
    hdr->MountPointOffset = static_cast<ULONG>(mp_offset);
    hdr->MountPointLength = static_cast<ULONG>(mp_bytes);
    std::memcpy(buf.data() + mp_offset, params.mount_point.data(), mp_bytes);
  } else {
    hdr->MountPointOffset = 0u;
    hdr->MountPointLength = 0u;
  }
  if (trailing_gap > 0u) {
    std::memset(buf.data() + mp_offset + mp_bytes, gap_byte, trailing_gap);
  }
  return buf;
}

void VerifyExtendedEventStartTailAndOutputPrefix(HANDLE global,
                                                 const std::wstring &drive_mp,
                                                 DWORD timeout_ms) {
  constexpr ULONG kOutLen = 256u;
  constexpr ULONG kV30Out = DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE;

  // StructSize = 104 with all-zero [96, 104), non-zero MinorVersion, and
  // unreferenced 0xEE gap bytes in [104, 120) plus a 12-byte trailing gap.
  RawEventStartParams ext;
  ext.minor_version = 0x12345678u;
  ext.flags = DOKAN_EVENT_CURRENT_SESSION | (1ULL << 56u);
  ext.requested_features =
      DOKAN_FEATURE_OPTIONAL_FSCTLS | (1ULL << 2u) | (1ULL << 56u);
  ext.required_features = DOKAN_FEATURE_OPTIONAL_FSCTLS | (1ULL << 63u);
  ext.mount_point = drive_mp;
  std::vector<uint8_t> in_buf =
      BuildExtendedEventStart(ext, /*struct_size=*/104u, /*leading_gap=*/16u,
                              /*trailing_gap=*/12u, /*gap_byte=*/0xEEu);
  std::vector<uint8_t> out_buf(kOutLen, kRejectPoisonByte);
  const FsctlOutcome ok = SendFsctlBounded(
      global, FSCTL_EVENT_START, in_buf.data(),
      static_cast<ULONG>(in_buf.size()), out_buf.data(), kOutLen, timeout_ms);
  EVENT_DRIVER_INFO info{};
  std::memcpy(&info, out_buf.data(), sizeof(info));
  if (ok.ok() && ok.information >= kV30Out &&
      info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    ReleaseDeviceByDriverInfo(info, timeout_ms);
  }
  ASSERT_FALSE(ok.timed_out);
  ASSERT_EQ(ok.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ok.status);
  ASSERT_EQ(ok.information, kV30Out);
  EXPECT_TRUE(
      AllBytesEqual(out_buf.data(), kV30Out, kOutLen, kRejectPoisonByte));
  ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_MOUNTED));
  EXPECT_EQ(info.ActiveFeatures, DOKAN_FEATURE_OPTIONAL_FSCTLS);
  EXPECT_EQ(info.DetailStatus, STATUS_SUCCESS);
  ASSERT_TRUE(WaitUntilMountAbsent(drive_mp, timeout_ms));

  // Private flag bit 63 and disjoint private feature bits are also accepted.
  RawEventStartParams priv63;
  priv63.flags = DOKAN_EVENT_CURRENT_SESSION | (1ULL << 63u);
  priv63.requested_features = 1ULL << 56u;
  priv63.required_features = 1ULL << 63u;
  priv63.mount_point = drive_mp;
  EVENT_DRIVER_INFO priv63_info{};
  const FsctlOutcome priv63_out = SendPackedEventStart(
      global, PackEventStart(priv63), &priv63_info, timeout_ms);
  if (priv63_out.ok() &&
      priv63_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    ReleaseDeviceByDriverInfo(priv63_info, timeout_ms);
  }
  ASSERT_FALSE(priv63_out.timed_out);
  ASSERT_EQ(priv63_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(priv63_out.status);
  ExpectEventDriverInfoHeader(priv63_info, static_cast<ULONG>(DOKAN_MOUNTED));
  EXPECT_EQ(priv63_info.ActiveFeatures, 0ULL);
  EXPECT_EQ(priv63_info.DetailStatus, STATUS_SUCCESS);
  ASSERT_TRUE(WaitUntilMountAbsent(drive_mp, timeout_ms));

  // Non-zero unknown tail byte at offsets 96 and 103 fails via Tier 2 with
  // STATUS_NOT_SUPPORTED while leaving out_buf[184..256) untouched.
  for (const size_t tail_off : {size_t{96u}, size_t{103u}}) {
    SCOPED_TRACE(tail_off);
    std::vector<uint8_t> bad_tail = in_buf;
    bad_tail[tail_off] = (tail_off == 96u) ? 0x01u : 0x80u;
    std::fill(out_buf.begin(), out_buf.end(), kRejectPoisonByte);
    const FsctlOutcome fail =
        SendFsctlBounded(global, FSCTL_EVENT_START, bad_tail.data(),
                         static_cast<ULONG>(bad_tail.size()), out_buf.data(),
                         kOutLen, timeout_ms);
    EVENT_DRIVER_INFO fail_info{};
    std::memcpy(&fail_info, out_buf.data(), sizeof(fail_info));
    if (fail.ok() && fail.information >= kV30Out &&
        fail_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      ReleaseDeviceByDriverInfo(fail_info, timeout_ms);
    }
    ASSERT_FALSE(fail.timed_out);
    ASSERT_EQ(fail.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(fail.status);
    ASSERT_EQ(fail.information, kV30Out);
    EXPECT_TRUE(
        AllBytesEqual(out_buf.data(), kV30Out, kOutLen, kRejectPoisonByte));
    ExpectEventDriverInfoHeader(fail_info,
                                static_cast<ULONG>(DOKAN_START_FAILED));
    EXPECT_EQ(fail_info.DetailStatus, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(fail_info.DetailStatus);
  }

  // Misaligned StructSize = 100 fails the IRP directly in Tier 1.
  const std::vector<uint8_t> unaligned =
      BuildExtendedEventStart(ext, /*struct_size=*/100u, /*leading_gap=*/0u,
                              /*trailing_gap=*/0u, /*gap_byte=*/0u);
  ExpectEventStartStatus("struct_size_100", global, unaligned,
                         STATUS_INVALID_PARAMETER, timeout_ms);
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartNegotiationTailFlagsAndOutputPrefix) {
  static_assert(sizeof(EVENT_START) == 96u);
  static_assert(alignof(EVENT_START) == 8u);
  static_assert(DOKAN_EVENT_START_V3_0_SIZE == 96u);
  static_assert(sizeof(EVENT_DRIVER_INFO) == 184u);
  static_assert(alignof(EVENT_DRIVER_INFO) == 8u);
  static_assert(DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE == 184u);
  static_assert(DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED == 64u);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  std::string error;
  MountSlot drive_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&drive_slot, &error)) << error;
  SlotAbandonGuard drive_guard(&drive_slot);
  MountSlot dir_slot;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);

  ASSERT_NO_FATAL_FAILURE(VerifyExtendedEventStartTailAndOutputPrefix(
      global.value->get(), drive_slot.mount_point(), timeout_ms));

  struct FailCase {
    const char *label;
    NTSTATUS expected_detail;
    std::function<void(RawEventStartParams *)> mutate;
  };
  const std::wstring drive_mp = drive_slot.mount_point();
  const std::wstring dir_mp = dir_slot.mount_point();
  const std::vector<FailCase> cases = {
      {"user_version_bit31", STATUS_REVISION_MISMATCH,
       [](RawEventStartParams *p) { p->user_version = 0x80000001u; }},
      {"device_type_2", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->device_type = 2u; }},
      {"device_type_max", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->device_type = 0xFFFFFFFFu; }},
      {"unknown_flag_14", STATUS_NOT_SUPPORTED,
       [](RawEventStartParams *p) { p->flags |= (1ULL << 14u); }},
      {"unknown_flag_20", STATUS_NOT_SUPPORTED,
       [](RawEventStartParams *p) { p->flags |= (1ULL << 20u); }},
      {"unknown_flag_55", STATUS_NOT_SUPPORTED,
       [](RawEventStartParams *p) { p->flags |= (1ULL << 55u); }},
      {"required_not_subset_empty", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->requested_features = 0ULL;
         p->required_features = DOKAN_FEATURE_OPTIONAL_FSCTLS;
       }},
      {"required_not_subset_partial", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->requested_features = DOKAN_FEATURE_NETWORK_FS;
         p->required_features =
             DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS;
       }},
      {"required_unmet_bit2", STATUS_NOT_SUPPORTED,
       [](RawEventStartParams *p) {
         p->requested_features = 1ULL << 2u;
         p->required_features = 1ULL << 2u;
       }},
      {"required_unmet_bit55", STATUS_NOT_SUPPORTED,
       [](RawEventStartParams *p) {
         p->requested_features = 1ULL << 55u;
         p->required_features = 1ULL << 55u;
       }},
      {"sector_size_256", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->sector_size = 256u; }},
      {"sector_size_1000", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->sector_size = 1000u; }},
      {"sector_size_65536", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->sector_size = 65536u; }},
      {"sector_size_max", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->sector_size = 0xFFFFFFFFu; }},
      {"alloc_unit_256", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->allocation_unit_size = 256u; }},
      {"alloc_unit_1000", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->allocation_unit_size = 1000u; }},
      {"alloc_unit_64mib", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->allocation_unit_size = 64u * 1024u * 1024u;
       }},
      {"alloc_unit_lt_sector_4096_512", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->sector_size = 4096u;
         p->allocation_unit_size = 512u;
       }},
      {"alloc_unit_lt_sector_32768_16384", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->sector_size = 32768u;
         p->allocation_unit_size = 16384u;
       }},
      {"empty_mp_disk_global", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->flags = 0ULL;
         p->mount_point.clear();
       }},
      {"empty_mp_disk_current_session", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->flags = DOKAN_EVENT_CURRENT_SESSION;
         p->mount_point.clear();
       }},
      {"empty_mp_disk_mount_manager", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->flags = DOKAN_EVENT_MOUNT_MANAGER;
         p->mount_point.clear();
       }},
      {"empty_mp_net_global", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->device_type = DOKAN_NETWORK_FILE_SYSTEM;
         p->flags = 0ULL;
         p->mount_point.clear();
       }},
      {"empty_mp_net_global_unc", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->device_type = DOKAN_NETWORK_FILE_SYSTEM;
         p->flags = 0ULL;
         p->mount_point.clear();
         p->unc_name = L"\\dokantest\\share";
       }},
      {"empty_mp_net_current_session", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->device_type = DOKAN_NETWORK_FILE_SYSTEM;
         p->flags = DOKAN_EVENT_CURRENT_SESSION;
         p->mount_point.clear();
       }},
      {"empty_mp_net_current_session_unc", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->device_type = DOKAN_NETWORK_FILE_SYSTEM;
         p->flags = DOKAN_EVENT_CURRENT_SESSION;
         p->mount_point.clear();
         p->unc_name = L"\\dokantest\\share";
       }},
      {"cs_and_mm_drive", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) {
         p->flags = DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_MOUNT_MANAGER;
       }},
      {"cs_and_mm_dir", STATUS_INVALID_PARAMETER,
       [&dir_mp](RawEventStartParams *p) {
         p->flags = DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_MOUNT_MANAGER;
         p->mount_point = dir_mp;
       }},
      {"disk_with_unc_drive", STATUS_INVALID_PARAMETER,
       [](RawEventStartParams *p) { p->unc_name = L"\\dokantest\\share"; }},
      {"disk_with_unc_dir", STATUS_INVALID_PARAMETER,
       [&dir_mp](RawEventStartParams *p) {
         p->flags = 0ULL;
         p->mount_point = dir_mp;
         p->unc_name = L"\\dokantest\\share";
       }},
  };
  for (const FailCase &tc : cases) {
    RawEventStartParams params;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    params.requested_features = DOKAN_FEATURE_OPTIONAL_FSCTLS;
    params.mount_point = drive_mp;
    tc.mutate(&params);
    ExpectEventStartFailedInfo(tc.label, global.value->get(),
                               PackEventStart(params), tc.expected_detail,
                               timeout_ms);
  }

  ASSERT_TRUE(WaitUntilMountAbsent(drive_mp, timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(dir_mp, timeout_ms));
  drive_guard.Disarm();
  dir_guard.Disarm();
}

bool QueryRawMountPointList(HANDLE global, DWORD timeout_ms,
                            std::vector<uint8_t> *raw_out, size_t *bytes_out) {
  ULONG cap = 16u * 1024u;
  for (;;) {
    raw_out->assign(cap, 0u);
    const FsctlOutcome res =
        SendFsctlBounded(global, FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0,
                         raw_out->data(), cap, timeout_ms);
    if (res.timed_out) {
      return false;
    }
    if (res.status == STATUS_SUCCESS) {
      if (res.information > raw_out->size()) {
        return false;
      }
      *bytes_out = res.information;
      return true;
    }
    if (res.status != STATUS_BUFFER_OVERFLOW || cap >= (4u * 1024u * 1024u)) {
      return false;
    }
    cap *= 2u;
  }
}

bool FindRawMountPointEntry(HANDLE global, const std::wstring &expected_mp,
                            DWORD timeout_ms, EVENT_MOUNT_POINT_INFO *out) {
  std::vector<uint8_t> raw;
  size_t total = 0u;
  if (!QueryRawMountPointList(global, timeout_ms, &raw, &total)) {
    return false;
  }
  size_t offset = 0u;
  while (total - offset >= DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE) {
    EVENT_MOUNT_POINT_INFO hdr{};
    std::memcpy(&hdr, raw.data() + offset,
                DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    const size_t remaining = total - offset;
    if (hdr.NextEntryOffset != 0u && (hdr.NextEntryOffset & 7u) != 0u) {
      return false;
    }
    const size_t limit =
        hdr.NextEntryOffset != 0u ? hdr.NextEntryOffset : remaining;
    if (limit > remaining ||
        hdr.StructSize < DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE ||
        hdr.StructSize > limit) {
      return false;
    }
    if (hdr.MountPointLength > 0u &&
        (hdr.MountPointLength % sizeof(WCHAR)) == 0u &&
        hdr.MountPointOffset >= hdr.StructSize &&
        hdr.MountPointOffset <= limit &&
        hdr.MountPointLength <= limit - hdr.MountPointOffset) {
      std::wstring mp(hdr.MountPointLength / sizeof(WCHAR), L'\0');
      std::memcpy(mp.data(), raw.data() + offset + hdr.MountPointOffset,
                  hdr.MountPointLength);
      if (::_wcsicmp(mp.c_str(), expected_mp.c_str()) == 0) {
        *out = hdr;
        return true;
      }
    }
    if (hdr.NextEntryOffset == 0u) {
      break;
    }
    offset += hdr.NextEntryOffset;
  }
  return false;
}

TEST(IoctlSecurityAndBoundsSuite, MountPointListEncodesNormalizedWireType) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  const std::array<ULONG, 2> kDeviceTypes = {DOKAN_DISK_FILE_SYSTEM,
                                             DOKAN_NETWORK_FILE_SYSTEM};
  for (const ULONG device_type : kDeviceTypes) {
    SCOPED_TRACE("device_type=" + std::to_string(device_type));
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    RawEventStartParams params;
    params.device_type = device_type;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    params.mount_point = slot.mount_point();
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome start_out = SendPackedEventStart(
        global.value->get(), PackEventStart(params), &info, timeout_ms);
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(start_out.status);
    ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED));

    const std::wstring expected_mp =
        std::wstring(L"\\DosDevices\\") +
        static_cast<wchar_t>(::towupper(slot.mount_point()[0])) + L":";
    EVENT_MOUNT_POINT_INFO wire_entry{};
    const bool found = FindRawMountPointEntry(global.value->get(), expected_mp,
                                              timeout_ms, &wire_entry);
    ReleaseDeviceByDriverInfo(info, timeout_ms);
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();

    ASSERT_TRUE(found) << fstest::core::WideToUtf8(expected_mp);
    EXPECT_EQ(wire_entry.StructSize, DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    EXPECT_EQ(wire_entry.Type, device_type);
  }
}

bool FindDecodedRawMountPoint(HANDLE global, const std::wstring &expected_mp,
                              DWORD timeout_ms, bool *found_out,
                              RawMountPointEntry *out) {
  return FindDecodedMountPointRaw(
      global, timeout_ms,
      [&expected_mp](const RawMountPointEntry &entry) {
        return entry.mount_point == expected_mp;
      },
      found_out, out);
}

bool WaitUntilRawMountPointAbsent(HANDLE global,
                                  const std::wstring &expected_mp,
                                  DWORD timeout_ms) {
  return WaitUntilRawMountAbsent(
      global, timeout_ms, [&expected_mp](const RawMountPointEntry &entry) {
        return entry.mount_point == expected_mp;
      });
}

std::wstring MakeLongMultiComponentDir(size_t total_chars) {
  std::wstring path = L"C:\\";
  path.reserve(total_chars);
  size_t seg_len = 0u;
  while (path.size() + 3u < total_chars) {
    if (seg_len == 80u) {
      path.push_back(L'\\');
      seg_len = 0u;
    } else {
      path.push_back(L'd');
      ++seg_len;
    }
  }
  path.append(L"END");
  return path;
}

std::wstring ToExtendedWin32Path(const std::wstring &path) {
  if (path.rfind(L"\\\\?\\", 0u) == 0u) {
    return path;
  }
  return L"\\\\?\\" + path;
}

struct LongRawMountCleanupGuard {
  HANDLE global = nullptr;
  EVENT_DRIVER_INFO info{};
  std::wstring raw_mp;
  std::wstring expected_wire_mp;
  DWORD timeout_ms = 0;
  MountSlot *host_slot = nullptr;
  bool *still_mounted_out = nullptr;
  bool armed = true;

  ~LongRawMountCleanupGuard() {
    if (!armed) {
      return;
    }
    ReleaseDeviceByDriverInfo(info, timeout_ms);
    bool absent =
        WaitUntilRawMountPointAbsent(global, expected_wire_mp, timeout_ms);
    if (!absent) {
      static_cast<void>(ReleaseMountByNameRaw(global, raw_mp, timeout_ms));
      absent =
          WaitUntilRawMountPointAbsent(global, expected_wire_mp, timeout_ms);
    }
    if (!absent) {
      MarkMountAbandoned();
      MarkHarnessLeaked();
      RecordFatalTeardownFailure();
      if (still_mounted_out != nullptr) {
        *still_mounted_out = true;
      }
      if (host_slot != nullptr) {
        host_slot->Abandon();
      }
    }
  }
};

struct ExtendedNestedDirsGuard {
  std::vector<std::wstring> dirs;
  const bool *keep = nullptr;
  MountSlot *host_slot = nullptr;

  ~ExtendedNestedDirsGuard() {
    if (keep != nullptr && *keep) {
      if (host_slot != nullptr) {
        host_slot->Abandon();
      }
      return;
    }
    for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
      const std::wstring ext = ToExtendedWin32Path(*it);
      const DWORD attrs = ::GetFileAttributesW(ext.c_str());
      if (attrs != INVALID_FILE_ATTRIBUTES &&
          (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        if (host_slot != nullptr) {
          host_slot->Abandon();
        }
        return;
      }
      static_cast<void>(::RemoveDirectoryW(ext.c_str()));
    }
  }
};

void ExpectSdkMountPointMatches(const std::wstring &expected_mount_point,
                                const std::wstring &expected_device_nt,
                                ULONG expected_type, ULONG64 expected_options) {
  const auto &api = GetDokanApi();
  ULONG count = 0;
  const DOKAN_MOUNT_POINT_INFO *list =
      api.GetMountPointList(/*uncOnly=*/FALSE, &count);
  ASSERT_NE(list, nullptr) << fstest::core::FormatWin32Error(::GetLastError());
  bool found = false;
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    if (expected_mount_point == entry->MountPoint) {
      found = true;
      EXPECT_EQ(entry->StructSize,
                static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
      EXPECT_EQ(entry->ReservedPtr, nullptr);
      EXPECT_EQ(entry->Type, expected_type);
      EXPECT_EQ(entry->MountOptions, expected_options);
      EXPECT_STREQ(entry->UNCName, L"");
      if (!expected_device_nt.empty()) {
        EXPECT_EQ(std::wstring(entry->DeviceName), expected_device_nt);
      }
      break;
    }
  }
  api.ReleaseMountPointList(list);
  EXPECT_TRUE(found) << "missing stripped mount point of length "
                     << expected_mount_point.size();
}

TEST(IoctlSecurityAndBoundsSuite,
     LongDirectoryMountPointRoundTripsAndReleases) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  // Subcase A: real NTFS directory > MAX_PATH (260 WCHARs) mounted via raw
  // FSCTL_EVENT_START + DOKAN_EVENT_MOUNT_MANAGER, round-tripped via raw
  // FSCTL_EVENT_MOUNTPOINT_LIST, collision-checked, and released by name.
  {
    SCOPED_TRACE("real_ntfs_long_dir_mount_manager");
    MountSlot dir_slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
    SlotAbandonGuard dir_guard(&dir_slot);

    std::wstring long_dir = dir_slot.mount_point();
    while (long_dir.size() > 3u && long_dir.back() == L'\\') {
      long_dir.pop_back();
    }
    ASSERT_GE(long_dir.size(), 3u);
    ASSERT_EQ(long_dir[1], L':');
    ASSERT_EQ(long_dir[2], L'\\');

    bool still_mounted = false;
    ExtendedNestedDirsGuard nested_guard;
    nested_guard.keep = &still_mounted;
    nested_guard.host_slot = &dir_slot;
    for (int seg = 0; long_dir.size() < 320u; ++seg) {
      long_dir.push_back(L'\\');
      long_dir += L"s" + std::to_wstring(seg) + L"_" +
                  std::wstring(77u, static_cast<wchar_t>(L'a' + (seg % 26)));
      const std::wstring ext = ToExtendedWin32Path(long_dir);
      ASSERT_NE(::CreateDirectoryW(ext.c_str(), nullptr), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      nested_guard.dirs.push_back(long_dir);
    }
    ASSERT_GT(long_dir.size(), size_t{MAX_PATH});
    const std::wstring ext_long_dir = ToExtendedWin32Path(long_dir);
    const std::wstring expected_mp = L"\\DosDevices\\" + long_dir;

    RawEventStartParams params;
    params.mount_point = long_dir;
    params.flags = DOKAN_EVENT_MOUNT_MANAGER;
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome start_out = SendPackedEventStart(
        global.value->get(), PackEventStart(params), &info, timeout_ms);
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(start_out.status);
    ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED))
        << "detail=" << fstest::core::FormatNtStatus(info.DetailStatus)
        << " flags=" << info.Flags;
    LongRawMountCleanupGuard mount_guard{
        global.value->get(), info,      long_dir,       expected_mp,
        timeout_ms,          &dir_slot, &still_mounted, true};

    const DWORD mounted_attrs = ::GetFileAttributesW(ext_long_dir.c_str());
    ASSERT_NE(mounted_attrs, INVALID_FILE_ATTRIBUTES)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_NE(mounted_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);

    bool found = false;
    RawMountPointEntry decoded;
    ASSERT_TRUE(FindDecodedRawMountPoint(global.value->get(), expected_mp,
                                         timeout_ms, &found, &decoded));
    ASSERT_TRUE(found);
    EXPECT_EQ(decoded.struct_size, DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    EXPECT_EQ(decoded.type, DOKAN_DISK_FILE_SYSTEM);
    EXPECT_EQ(decoded.mount_point_length,
              static_cast<ULONG>(expected_mp.size() * sizeof(WCHAR)));
    EXPECT_EQ(decoded.unc_name_length, 0u);
    EXPECT_EQ(decoded.mount_point, expected_mp);
    EXPECT_TRUE(decoded.unc_name.empty());
    EXPECT_EQ(decoded.device_name,
              KernelDeviceToNtPath(ExtractDriverDeviceName(info)));
    ExpectSdkMountPointMatches(
        long_dir, KernelDeviceToNtPath(ExtractDriverDeviceName(info)),
        static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM), DOKAN_OPTION_MOUNT_MANAGER);

    RawEventStartParams dup_params;
    dup_params.mount_point = long_dir;
    ExpectEventStartFailedInfo("duplicate_long_dir_mount", global.value->get(),
                               PackEventStart(dup_params),
                               STATUS_OBJECT_NAME_COLLISION, timeout_ms);

    const FsctlOutcome rel_out =
        ReleaseMountByNameRaw(global.value->get(), long_dir, timeout_ms);
    EXPECT_FALSE(rel_out.timed_out);
    EXPECT_EQ(rel_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(rel_out.status);
    ASSERT_TRUE(WaitUntilRawMountPointAbsent(global.value->get(), expected_mp,
                                             timeout_ms));
    mount_guard.armed = false;
    ASSERT_TRUE(WaitUntilMountAbsent(long_dir, timeout_ms));

    const DWORD after_attrs = ::GetFileAttributesW(ext_long_dir.c_str());
    ASSERT_NE(after_attrs, INVALID_FILE_ATTRIBUTES)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(after_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
    dir_guard.Disarm();
  }

  // Subcase B: exact maximum 32754-WCHAR raw directory mount point (32766
  // normalized WCHARs = 65532 bytes, 65534-byte MaximumLength with NUL) using
  // DOKAN_EVENT_CURRENT_SESSION (no Mount Manager / NTFS directory needed).
  {
    SCOPED_TRACE("max_32754_raw_dir_current_session");
    const std::wstring max_dir = MakeLongMultiComponentDir(32754u);
    ASSERT_EQ(max_dir.size(), 32754u);
    const std::wstring expected_mp = L"\\DosDevices\\" + max_dir;
    ASSERT_EQ(expected_mp.size(), 32766u);

    RawEventStartParams params;
    params.mount_point = max_dir;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome start_out = SendPackedEventStart(
        global.value->get(), PackEventStart(params), &info, timeout_ms);
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(start_out.status);
    ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED))
        << "detail=" << fstest::core::FormatNtStatus(info.DetailStatus);
    LongRawMountCleanupGuard mount_guard{
        global.value->get(), info,    max_dir, expected_mp,
        timeout_ms,          nullptr, nullptr, true};

    for (const ULONG small_cap : {ULONG{16u * 1024u}, ULONG{64u * 1024u}}) {
      std::vector<uint8_t> small_buf(small_cap, kRejectPoisonByte);
      const FsctlOutcome overflow_out =
          SendFsctlBounded(global.value->get(), FSCTL_EVENT_MOUNTPOINT_LIST,
                           nullptr, 0, small_buf.data(), small_cap, timeout_ms);
      EXPECT_FALSE(overflow_out.timed_out);
      EXPECT_EQ(overflow_out.status, STATUS_BUFFER_OVERFLOW)
          << "cap=" << small_cap << " "
          << fstest::core::FormatNtStatus(overflow_out.status);
      EXPECT_LE(overflow_out.information, small_cap);
      if (overflow_out.information <= small_cap) {
        EXPECT_TRUE(AllBytesEqual(small_buf.data(), overflow_out.information,
                                  small_cap, kRejectPoisonByte));
      }
    }

    bool found = false;
    RawMountPointEntry decoded;
    ASSERT_TRUE(FindDecodedRawMountPoint(global.value->get(), expected_mp,
                                         timeout_ms, &found, &decoded));
    ASSERT_TRUE(found);
    EXPECT_EQ(decoded.struct_size, DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    EXPECT_EQ(decoded.type, DOKAN_DISK_FILE_SYSTEM);
    EXPECT_EQ(decoded.mount_point_length, 65532u);
    EXPECT_EQ(decoded.unc_name_length, 0u);
    EXPECT_EQ(decoded.mount_point, expected_mp);
    EXPECT_TRUE(decoded.unc_name.empty());
    EXPECT_EQ(decoded.device_name,
              KernelDeviceToNtPath(ExtractDriverDeviceName(info)));
    // Exercises DokanGetMountPointList's 16 KiB -> 128 KiB ERROR_MORE_DATA
    // growth loop on a 65532-byte normalized wire MountPoint.
    ExpectSdkMountPointMatches(
        max_dir, KernelDeviceToNtPath(ExtractDriverDeviceName(info)),
        static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM),
        DOKAN_OPTION_CURRENT_SESSION);

    ExpectEventStartFailedInfo("duplicate_max_dir_mount", global.value->get(),
                               PackEventStart(params),
                               STATUS_OBJECT_NAME_COLLISION, timeout_ms);

    const FsctlOutcome rel_out =
        ReleaseMountByNameRaw(global.value->get(), max_dir, timeout_ms);
    EXPECT_FALSE(rel_out.timed_out);
    EXPECT_EQ(rel_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(rel_out.status);
    ASSERT_TRUE(WaitUntilRawMountPointAbsent(global.value->get(), expected_mp,
                                             timeout_ms));
    mount_guard.armed = false;
    ASSERT_TRUE(WaitUntilMountAbsent(max_dir, timeout_ms));
  }
}

// Verifies DokanCreateFileSystem, DokanGetMountPointList, DokanNotifyUpdate,
// and DokanRemoveMountPoint handle a real NTFS directory mount point exceeding
// MAX_PATH (260 WCHARs) both with and without DOKAN_OPTION_MOUNT_MANAGER.
TEST(IoctlSecurityAndBoundsSuite,
     SdkLongDirectoryMountPointRoundTripsAndUnmounts) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &api = GetDokanApi();

  MountSlot dir_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);

  std::wstring long_dir = dir_slot.mount_point();
  while (long_dir.size() > 3u && long_dir.back() == L'\\') {
    long_dir.pop_back();
  }
  bool still_mounted = false;
  ExtendedNestedDirsGuard nested_guard;
  nested_guard.keep = &still_mounted;
  nested_guard.host_slot = &dir_slot;
  for (int seg = 0; long_dir.size() < 320u; ++seg) {
    long_dir.push_back(L'\\');
    long_dir += L"u" + std::to_wstring(seg) + L"_" +
                std::wstring(77u, static_cast<wchar_t>(L'a' + (seg % 26)));
    const std::wstring ext = ToExtendedWin32Path(long_dir);
    ASSERT_NE(::CreateDirectoryW(ext.c_str(), nullptr), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    nested_guard.dirs.push_back(long_dir);
  }
  ASSERT_GT(long_dir.size(), size_t{MAX_PATH});
  const std::wstring ext_long_dir = ToExtendedWin32Path(long_dir);

  struct Case {
    const char *name;
    bool use_mount_manager;
    bool mount_trailing_slash;
    bool remove_with_slash;
  };
  const Case kCases[] = {
      {"mount_manager", true, false, false},
      {"legacy_junction", false, false, true},
      {"mount_manager_trailing_slash", true, true, true},
      {"legacy_junction_trailing_slash", false, true, true},
  };
  for (const Case &tc : kCases) {
    SCOPED_TRACE(tc.name);
    auto fs = ControllableFs::Create(L"SdkLongDir");
    const std::vector<uint8_t> payload = {'l', 'o', 'n', 'g', '!'};
    fs->SeedFile(L"\\hello.txt", payload);

    const std::wstring with_slash = long_dir + L"\\";
    MountConfig cfg;
    cfg.kind = MountKind::kJunction;
    cfg.explicit_mount_point = tc.mount_trailing_slash ? with_slash : long_dir;
    cfg.single_thread = true;
    cfg.extra_options =
        tc.use_mount_manager ? DOKAN_OPTION_MOUNT_MANAGER : 0ULL;

    ScopedMount mount;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    still_mounted = true;
    // Active mount-point name reported to Mounted is canonicalized without
    // trailing backslashes so it matches the kernel release lookup key.
    EXPECT_EQ(mount.mount_point(), long_dir);

    const DWORD mounted_attrs = ::GetFileAttributesW(ext_long_dir.c_str());
    EXPECT_NE(mounted_attrs, INVALID_FILE_ATTRIBUTES);
    if (mounted_attrs != INVALID_FILE_ATTRIBUTES) {
      EXPECT_NE(mounted_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
    }

    ExpectSdkMountPointMatches(long_dir, /*expected_device_nt=*/L"",
                               static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM),
                               cfg.extra_options);

    const std::wstring ext_file = ext_long_dir + L"\\hello.txt";
    fstest::core::UniqueHandle file_h(
        ::CreateFileW(ext_file.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(file_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    if (file_h.valid()) {
      std::array<char, 16> buf{};
      DWORD bytes_read = 0;
      EXPECT_NE(
          ::ReadFile(file_h.get(), buf.data(), static_cast<DWORD>(buf.size()),
                     &bytes_read, nullptr),
          FALSE);
      EXPECT_EQ(std::string_view(buf.data(), bytes_read), "long!");
      file_h.reset();
    }

    const std::wstring plain_file = long_dir + L"\\hello.txt";
    const std::wstring other_file = long_dir + L"2\\hello.txt";
    EXPECT_NE(api.NotifyUpdate(mount.dokan_handle(), plain_file.c_str()),
              FALSE);
    EXPECT_NE(api.NotifyUpdate(mount.dokan_handle(), ext_file.c_str()), FALSE);
    EXPECT_EQ(api.NotifyUpdate(mount.dokan_handle(), other_file.c_str()),
              FALSE);

    if (tc.remove_with_slash) {
      EXPECT_NE(api.RemoveMountPoint(with_slash.c_str()), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
    }
    const bool unmounted = mount.Unmount(timeout_ms, &error);
    ASSERT_TRUE(unmounted) << error;
    ASSERT_TRUE(WaitUntilMountAbsent(long_dir, timeout_ms));
    still_mounted = false;

    const DWORD after_attrs = ::GetFileAttributesW(ext_long_dir.c_str());
    ASSERT_NE(after_attrs, INVALID_FILE_ATTRIBUTES)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(after_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  }
  dir_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite, PackedReplyBatchFramingAndValidation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQuerySecurityObject, nullptr);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const FsctlOutcome armed = ArmRawSession(session.disk_handle(), timeout_ms);
  ASSERT_EQ(armed.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(armed.status);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  fstest::core::UniqueHandle h1;
  fstest::core::UniqueHandle h2;
  fstest::core::UniqueHandle h3;
  NTSTATUS sec_status = STATUS_UNSUCCESSFUL;
  ULONG sec_needed = 0;
  {
    ScopedWorker w1(timeout_ms);
    ScopedWorker w2(timeout_ms);
    ScopedWorker w_sec(timeout_ms);
    ScopedWorker w3(timeout_ms);
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);

    ASSERT_TRUE(w1.Start([&] {
      auto r = OpenNtObject(prefix + L"batch_1.txt",
                            FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                            FILE_SYNCHRONOUS_IO_NONALERT);
      if (r.ok()) {
        h1 = std::move(*r.value);
      }
    }));
    CapturedEvent ev1{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [](const EVENT_CONTEXT *ev, ULONG len) {
          return ev->MajorFunction == kIrpMjCreate &&
                 CreateEventMatchesSuffix(ev, len, L"\\batch_1.txt");
        },
        &ev1));
    ExpectCapturedEventContextHeader(ev1);
    ExpectAccessTokenOutputLengths(session.disk_handle(), ev1.serial,
                                   timeout_ms);
    ExpectControlFsctlHeaderRejections(session.disk_handle(), ev1.serial,
                                       timeout_ms);
    ExpectPullFrame0HeaderRejections(session.disk_handle(), ev1.serial,
                                     timeout_ms);
    const EVENT_INFORMATION r1 =
        MakeSimpleReply(ev1.serial, STATUS_SUCCESS, 1, kFileOpened);
    ASSERT_EQ(
        SendCreateReplyNoPull(session.disk_handle(), r1, timeout_ms).status,
        STATUS_SUCCESS);
    ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w1, timeout_ms));
    ASSERT_TRUE(h1.valid());

    // Missing (already-completed) first entry with unaligned Length padded
    // to 8 bytes must not stop the trailing live entry from completing.
    auto w2_done = std::make_shared<std::atomic<bool>>(false);
    auto w2_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
    ASSERT_TRUE(w2.Start([&, w2_done, w2_status] {
      auto r = OpenNtObject(prefix + L"batch_2.txt",
                            READ_CONTROL | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      w2_status->store(r.status, std::memory_order_release);
      if (r.ok()) {
        h2 = std::move(*r.value);
      }
      w2_done->store(true, std::memory_order_release);
    }));
    CapturedEvent ev2{};
    std::string ev2_trace;
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [](const EVENT_CONTEXT *ev, ULONG len) {
          return ev->MajorFunction == kIrpMjCreate &&
                 CreateEventMatchesSuffix(ev, len, L"\\batch_2.txt");
        },
        &ev2, &ev2_trace))
        << ev2_trace << " w2_done=" << w2_done->load(std::memory_order_acquire)
        << " w2_status="
        << fstest::core::FormatNtStatus(
               w2_status->load(std::memory_order_acquire));
    ExpectCapturedEventContextHeader(ev2);
    ASSERT_GT(ev2.serial, ev1.serial);
    constexpr size_t kUnalignedSize = sizeof(EVENT_INFORMATION) + 3u;
    constexpr size_t kAlignedStride = (kUnalignedSize + 7u) & ~size_t{7u};
    std::vector<uint8_t> batch_a(kAlignedStride + sizeof(EVENT_INFORMATION), 0);
    auto *stale = reinterpret_cast<PEVENT_INFORMATION>(batch_a.data());
    stale->Length = static_cast<ULONG>(kUnalignedSize);
    stale->Flags = DOKAN_EVENT_INFO_NO_PULL;
    stale->SerialNumber = ev1.serial;
    stale->Status = STATUS_SUCCESS;
    const EVENT_INFORMATION r2 =
        MakeSimpleReply(ev2.serial, STATUS_SUCCESS, 2, kFileOpened,
                        DOKAN_EVENT_INFO_CREATE_REPLY);
    std::memcpy(batch_a.data() + kAlignedStride, &r2, sizeof(r2));
    EVENT_CONTEXT orphan_a{};
    const FsctlOutcome batch_a_res =
        SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                         batch_a.data(), static_cast<ULONG>(batch_a.size()),
                         &orphan_a, DOKAN_EVENT_CONTEXT_V3_0_SIZE, timeout_ms);
    ASSERT_EQ(batch_a_res.status, STATUS_SUCCESS);
    EXPECT_EQ(batch_a_res.information, 0u);
    ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w2, timeout_ms));
    ASSERT_TRUE(h2.valid());

    // STATUS_BUFFER_OVERFLOW on IRP_MJ_QUERY_SECURITY followed by a live create
    // must complete both entries in one batch.
    ASSERT_TRUE(w_sec.Start([&] {
      sec_status = ntdll.NtQuerySecurityObject(
          h2.get(), OWNER_SECURITY_INFORMATION, nullptr, 0, &sec_needed);
    }));
    CapturedEvent ev_sec{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [](const EVENT_CONTEXT *ev, ULONG) {
          return ev->MajorFunction == kIrpMjQuerySecurity && ev->Context == 2;
        },
        &ev_sec));
    ASSERT_TRUE(w3.Start([&] {
      auto r = OpenNtObject(prefix + L"batch_3.txt",
                            FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                            FILE_SYNCHRONOUS_IO_NONALERT);
      if (r.ok()) {
        h3 = std::move(*r.value);
      }
    }));
    CapturedEvent ev3{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [](const EVENT_CONTEXT *ev, ULONG len) {
          return ev->MajorFunction == kIrpMjCreate &&
                 CreateEventMatchesSuffix(ev, len, L"\\batch_3.txt");
        },
        &ev3));
    ExpectCapturedEventContextHeader(ev_sec);
    ExpectCapturedEventContextHeader(ev3);
    ASSERT_GT(ev3.serial, ev_sec.serial);
    // Strictly increasing trailing non-matching 64-bit serials crossing
    // UINT32_MAX against a non-empty pending list must hit single-pass
    // exhaustion without stalling or disturbing the two live pending IRPs.
    {
      std::vector<EVENT_INFORMATION> misses(64);
      for (size_t i = 0; i < misses.size(); ++i) {
        misses[i] = MakeSimpleReply(0xFFFFFFE0ULL + static_cast<ULONG64>(i),
                                    STATUS_SUCCESS, /*context=*/0u);
      }
      const FsctlOutcome miss_res = SendFsctlBounded(
          session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, misses.data(),
          static_cast<ULONG>(misses.size() * sizeof(EVENT_INFORMATION)),
          nullptr, 0, timeout_ms);
      EXPECT_FALSE(miss_res.timed_out);
      EXPECT_EQ(miss_res.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(miss_res.status);
    }
    std::array<EVENT_INFORMATION, 2> batch_b = {{
        MakeSimpleReply(ev_sec.serial, STATUS_BUFFER_OVERFLOW, /*context=*/0u,
                        /*create_info=*/0u, DOKAN_EVENT_INFO_NO_PULL),
        MakeSimpleReply(ev3.serial, STATUS_SUCCESS, 3, kFileOpened,
                        DOKAN_EVENT_INFO_CREATE_REPLY),
    }};
    batch_b[0].Operation.Security.LengthNeeded = 256u;
    EVENT_CONTEXT orphan_b{};
    const FsctlOutcome batch_b_res =
        SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                         batch_b.data(), static_cast<ULONG>(sizeof(batch_b)),
                         &orphan_b, DOKAN_EVENT_CONTEXT_V3_0_SIZE, timeout_ms);
    ASSERT_EQ(batch_b_res.status, STATUS_SUCCESS);
    EXPECT_EQ(batch_b_res.information, 0u);
    ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w_sec, timeout_ms));
    ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w3, timeout_ms));
    EXPECT_EQ(sec_status, STATUS_BUFFER_TOO_SMALL)
        << fstest::core::FormatNtStatus(sec_status);
    EXPECT_EQ(sec_needed, 256u);
    EXPECT_TRUE(h3.valid());

    ASSERT_NO_FATAL_FAILURE(
        RunInvalidReplyHeaderChecks(session.disk_handle(), timeout_ms));
    stop_guard.ReleaseNow();
  }
  h3.reset();
  h2.reset();
  h1.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();

  ASSERT_NO_FATAL_FAILURE(RunNonBatchingRejectionCheck(timeout_ms));
}

TEST(IoctlSecurityAndBoundsSuite,
     ReplyBatchRejectsDuplicateSerialAndInvalidTrailingFrameBeforeApplying) {
  static_assert(sizeof(EVENT_CONTEXT) == DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  static_assert(sizeof(EVENT_CONTEXT) == 128u);
  static_assert(alignof(EVENT_CONTEXT) == 8u);
  static_assert(sizeof(EVENT_INFORMATION) == 136u);
  static_assert(alignof(EVENT_INFORMATION) == 8u);
  static_assert(offsetof(EVENT_INFORMATION, Buffer) ==
                DOKAN_EVENT_INFO_HEADER_SIZE);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
      "duplicate_live_serial",
      [](ULONG64 live_serial) {
        return std::vector<EVENT_INFORMATION>{
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
        };
      },
      timeout_ms));

  ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
      "duplicate_u64_trailing_serial",
      [](ULONG64 live_serial) {
        constexpr ULONG64 kHigh = 0x100000005ULL;
        return std::vector<EVENT_INFORMATION>{
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
            MakeSimpleReply(kHigh, STATUS_SUCCESS, /*context=*/0u),
            MakeSimpleReply(kHigh, STATUS_SUCCESS, /*context=*/0u),
        };
      },
      timeout_ms));

  ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
      "decreasing_u64_high_word_serial",
      [](ULONG64 live_serial) {
        return std::vector<EVENT_INFORMATION>{
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
            MakeSimpleReply((2ULL << 32) + 1ULL, STATUS_SUCCESS,
                            /*context=*/0u),
            MakeSimpleReply((1ULL << 32) + 9ULL, STATUS_SUCCESS,
                            /*context=*/0u),
        };
      },
      timeout_ms));

  const auto mutations =
      BuildInvalidEventInfoMutations(/*include_frame0_only_fields=*/true);
  for (const auto &m : mutations) {
    ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
        m.name,
        [&m](ULONG64 live_serial) {
          EVENT_INFORMATION frame1 = MakeSimpleReply(
              live_serial + 1ULL, STATUS_SUCCESS, /*context=*/0u);
          m.apply(&frame1);
          return std::vector<EVENT_INFORMATION>{
              MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED,
                              /*context=*/0u, /*create_info=*/0u,
                              DOKAN_EVENT_INFO_CREATE_REPLY),
              frame1,
          };
        },
        timeout_ms));
  }

  // Out-of-bounds BufferLength (> Length - 128) on a trailing frame is rejected
  // pre-lock before detaching frame 0, with no STATUS_BUFFER_OVERFLOW
  // exemption.
  struct OobTrailingCase {
    const char *name;
    NTSTATUS status;
    ULONG buf_len;
  };
  constexpr OobTrailingCase kOobCases[] = {
      {"trailing_oob_buflen_9", STATUS_SUCCESS, 9u},
      {"trailing_oob_buflen_u32max", STATUS_SUCCESS, 0xFFFFFFFFu},
      {"trailing_oob_overflow_buflen_128", STATUS_BUFFER_OVERFLOW, 128u},
  };
  for (const auto &tc : kOobCases) {
    ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
        tc.name,
        [&tc](ULONG64 live_serial) {
          EVENT_INFORMATION frame1 =
              MakeSimpleReply(live_serial + 1ULL, tc.status, /*context=*/0u);
          frame1.BufferLength = tc.buf_len;
          return std::vector<EVENT_INFORMATION>{
              MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED,
                              /*context=*/0u, /*create_info=*/0u,
                              DOKAN_EVENT_INFO_CREATE_REPLY),
              frame1,
          };
        },
        timeout_ms));
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     ProcessAndPullNonBlockingAndInputLengthContract) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const HANDLE disk = session.disk_handle();

  const FsctlOutcome arm = ArmRawSession(disk, timeout_ms);
  ASSERT_FALSE(arm.timed_out);
  ASSERT_EQ(arm.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(arm.status);
  EXPECT_EQ(arm.information, 0u);

  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> small_out(EVENT_CONTEXT_MAX_SIZE - 1u, 0);
  for (const ULONG out_len :
       {ULONG{1}, static_cast<ULONG>(sizeof(EVENT_CONTEXT) - 1u),
        static_cast<ULONG>(sizeof(EVENT_CONTEXT)),
        static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE - 1u)}) {
    const FsctlOutcome res =
        SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                         sizeof(probe), small_out.data(), out_len, timeout_ms);
    EXPECT_FALSE(res.timed_out) << "out_len=" << out_len;
    EXPECT_EQ(res.status, STATUS_BUFFER_TOO_SMALL)
        << "out_len=" << out_len << " "
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u) << "out_len=" << out_len;
  }

  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  bool saw_empty = false;
  for (int i = 0; i < 32 && !saw_empty; ++i) {
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    ASSERT_FALSE(res.timed_out);
    ASSERT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    if (res.information == 0) {
      saw_empty = true;
    } else {
      ForEachPulledEvent(out_buf, res.information,
                         [&](const EVENT_CONTEXT *ev, ULONG) {
                           ReplyToIncidentalEvent(disk, ev, timeout_ms);
                         });
    }
  }
  EXPECT_TRUE(saw_empty);

  const std::vector<uint8_t> zeros(offsetof(EVENT_INFORMATION, Buffer), 0);
  for (const ULONG in_len :
       {ULONG{1}, ULONG{64},
        static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer) - 1u)}) {
    const FsctlOutcome res =
        SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, zeros.data(), in_len,
                         nullptr, 0, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
  }

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  fstest::core::UniqueHandle h_drain;
  fstest::core::UniqueHandle h_zero;
  {
    ScopedWorker w_drain(timeout_ms);
    ScopedWorker w_zero(timeout_ms);
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);

    ASSERT_TRUE(w_drain.Start([&] {
      auto r = OpenNtObject(prefix + L"nb_drain.txt",
                            FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                            FILE_SYNCHRONOUS_IO_NONALERT);
      if (r.ok()) {
        h_drain = std::move(*r.value);
      }
    }));
    CapturedEvent drained{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        disk, timeout_ms,
        [](const EVENT_CONTEXT *ev, ULONG len) {
          return ev->MajorFunction == kIrpMjCreate &&
                 CreateEventMatchesSuffix(ev, len, L"\\nb_drain.txt");
        },
        &drained));
    // Non-blocking pull with a non-zero undersized output buffer must fail
    // with STATUS_BUFFER_TOO_SMALL before completing the attached reply (if
    // completed with STATUS_ACCESS_DENIED here, h_drain below would be
    // invalid).
    {
      EVENT_INFORMATION bad_nb_reply = MakeSimpleReply(
          drained.serial, STATUS_ACCESS_DENIED, /*context=*/0u,
          /*create_info=*/0u,
          DOKAN_EVENT_INFO_NONBLOCKING | DOKAN_EVENT_INFO_CREATE_REPLY);
      uint8_t tiny_out = 0;
      const FsctlOutcome bad_nb =
          SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &bad_nb_reply,
                           static_cast<ULONG>(sizeof(bad_nb_reply)), &tiny_out,
                           static_cast<ULONG>(sizeof(tiny_out)), timeout_ms);
      EXPECT_FALSE(bad_nb.timed_out);
      EXPECT_EQ(bad_nb.status, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(bad_nb.status);
      EXPECT_EQ(bad_nb.information, 0u);
    }
    const EVENT_INFORMATION reply =
        MakeSimpleReply(drained.serial, STATUS_SUCCESS, 1, kFileOpened);
    ASSERT_EQ(SendCreateReplyNoPull(disk, reply, timeout_ms).status,
              STATUS_SUCCESS);
    std::string drain_trace;
    ASSERT_TRUE(JoinWhilePumping(disk, &w_drain, timeout_ms, &drain_trace))
        << drain_trace << " serial=" << drained.serial;
    ASSERT_TRUE(h_drain.valid());

    // Zero-length input remains accepted on the blocking pull path.
    ASSERT_TRUE(w_zero.Start([&] {
      auto r = OpenNtObject(prefix + L"nb_zero_in.txt",
                            FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                            FILE_SYNCHRONOUS_IO_NONALERT);
      if (r.ok()) {
        h_zero = std::move(*r.value);
      }
    }));
    bool saw_zero_in = false;
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    while (!saw_zero_in && ::GetTickCount64() < deadline) {
      const FsctlOutcome res = SendFsctlBounded(
          disk, FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, out_buf.data(),
          static_cast<ULONG>(out_buf.size()), timeout_ms);
      ASSERT_FALSE(res.timed_out);
      ASSERT_EQ(res.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(res.status);
      ForEachPulledEvent(
          out_buf, res.information, [&](const EVENT_CONTEXT *ev, ULONG len) {
            if (ev->MajorFunction == kIrpMjCreate &&
                CreateEventMatchesSuffix(ev, len, L"\\nb_zero_in.txt")) {
              saw_zero_in = true;
            }
            ReplyToIncidentalEvent(disk, ev, timeout_ms);
          });
    }
    EXPECT_TRUE(saw_zero_in);
    ASSERT_TRUE(JoinWhilePumping(disk, &w_zero, timeout_ms));
    EXPECT_TRUE(h_zero.valid());
    stop_guard.ReleaseNow();
  }
  h_zero.reset();
  h_drain.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartNormalizesMountPointsAndEnforcesBaseVolumeGuid) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const wchar_t upper =
      static_cast<wchar_t>(std::towupper(slot.drive_letter()));
  const wchar_t lower =
      static_cast<wchar_t>(std::towlower(slot.drive_letter()));
  const std::wstring bare_lower(1, lower);
  const std::wstring bare_upper(1, upper);
  const std::wstring colon_lower = bare_lower + L":";
  const std::wstring colon_upper = bare_upper + L":";
  const std::wstring slash_lower = bare_lower + L":\\";

  ASSERT_NO_FATAL_FAILURE(
      VerifyDriveNormalizationVariant(global.value->get(), slot, bare_lower,
                                      colon_upper, slash_lower, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      VerifyDriveNormalizationVariant(global.value->get(), slot, colon_lower,
                                      bare_upper, slash_lower, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      VerifyDriveNormalizationVariant(global.value->get(), slot, slash_lower,
                                      bare_upper, colon_upper, timeout_ms));

  {
    MountSlot dir_slot;
    ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
    SlotAbandonGuard dir_guard(&dir_slot);
    RawEventStartParams dir_params;
    dir_params.mount_point = dir_slot.mount_point();
    EVENT_DRIVER_INFO dir_info{};
    const FsctlOutcome dir_out = SendPackedEventStart(
        global.value->get(), PackEventStart(dir_params), &dir_info, timeout_ms);
    ASSERT_FALSE(dir_out.timed_out);
    ASSERT_EQ(dir_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(dir_out.status);
    ExpectEventDriverInfoHeader(dir_info, static_cast<ULONG>(DOKAN_MOUNTED));
    EXPECT_EQ(dir_info.ActualDriveLetter, L'\0');
    ExpectEventStartFailedInfo("duplicate_dir_mount", global.value->get(),
                               PackEventStart(dir_params),
                               STATUS_OBJECT_NAME_COLLISION, timeout_ms);
    ReleaseDeviceByDriverInfo(dir_info, timeout_ms);
    ASSERT_TRUE(WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms));
    dir_guard.Disarm();
  }

  static constexpr GUID kCustomGuid = {
      0x11223344u,
      0x5566u,
      0x7788u,
      {0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x01u}};
  {
    RawEventStartParams custom_params;
    custom_params.mount_point = slot.mount_point();
    custom_params.base_volume_guid = kCustomGuid;
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome out = SendPackedEventStart(
        global.value->get(), PackEventStart(custom_params), &info, timeout_ms);
    ASSERT_FALSE(out.timed_out);
    ASSERT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_MOUNTED));
    const std::wstring expected_guid =
        FormatGuidWithMountId(kCustomGuid, info.MountId);
    const std::wstring dev_name = ExtractDriverDeviceName(info);
    EXPECT_NE(dev_name.find(expected_guid), std::wstring::npos)
        << "device=" << fstest::core::WideToUtf8(dev_name)
        << " expected_guid=" << fstest::core::WideToUtf8(expected_guid);
    ReleaseDeviceByDriverInfo(info, timeout_ms);
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  }

  fstest::core::UniqueHandle filtered;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;
  auto attr_global =
      OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(attr_global.ok())
      << fstest::core::FormatWin32Error(attr_global.error);
  auto preopen = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*attr_global.value));
  const std::wstring mp = slot.mount_point();
  struct PrivilegedStartCase {
    const char *label;
    GUID base_guid;
    ULONG64 flags;
  };
  // Include DOKAN_EVENT_CURRENT_SESSION so the non-MountManager global mount
  // privilege gate does not mask the BaseVolumeGuid and debug-flag gates.
  const std::array<PrivilegedStartCase, 3> privileged_cases = {{
      {"filtered_admin_custom_guid", kCustomGuid, DOKAN_EVENT_CURRENT_SESSION},
      {"filtered_admin_debug_lock", GUID{},
       DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_DEBUG_LOCK},
      {"filtered_admin_debug_oplocks", GUID{},
       DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_DEBUG_OPLOCKS},
  }};
  for (const auto &tc : privileged_cases) {
    RunImpersonatedCheck(
        tc.label, filtered.get(), /*is_primary=*/true, timeout_ms,
        [preopen, mp, tc, timeout_ms](std::string *detail_out) {
          RawEventStartParams params;
          params.mount_point = mp;
          params.base_volume_guid = tc.base_guid;
          params.flags = tc.flags;
          EVENT_DRIVER_INFO info{};
          const FsctlOutcome out = SendPackedEventStart(
              preopen->get(), PackEventStart(params), &info, timeout_ms);
          if (out.ok() && info.Status == DOKAN_MOUNTED) {
            ReleaseDeviceByDriverInfo(info, timeout_ms);
            WaitUntilMountAbsent(mp, timeout_ms);
          }
          if (out.timed_out || out.status != STATUS_ACCESS_DENIED) {
            *detail_out = "FSCTL_EVENT_START returned timed_out=" +
                          std::to_string(out.timed_out ? 1 : 0) +
                          " status=" + fstest::core::FormatNtStatus(out.status);
            return false;
          }
          return true;
        });
  }
  slot_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     CreateContextFcbIdIsNonZeroMonotonicAndSharedAcrossOpens) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_EQ(ArmRawSession(session.disk_handle(), timeout_ms).status,
            STATUS_SUCCESS);

  auto pump_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);
  auto st = std::make_shared<FcbIdPumpState>();
  st->disk = std::move(*pump_disk.value);
  st->timeout_ms = timeout_ms;

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  fstest::core::UniqueHandle h_a1;
  fstest::core::UniqueHandle h_a2;
  fstest::core::UniqueHandle h_b;
  fstest::core::UniqueHandle h_c;
  {
    ScopedWorker pump(timeout_ms);
    RawSessionStopGuard stop_guard(
        &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop),
        timeout_ms);
    ASSERT_TRUE(pump.Start([st] { RunFcbIdPump(st); }));

    auto open_one = [&](const wchar_t *name, fstest::core::UniqueHandle *out) {
      auto r = OpenNtObject(prefix + name, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      ASSERT_TRUE(r.ok()) << fstest::core::WideToUtf8(name) << ": "
                          << fstest::core::FormatNtStatus(r.status);
      *out = std::move(*r.value);
    };
    ASSERT_NO_FATAL_FAILURE(open_one(L"fcb_id_a.txt", &h_a1));
    ASSERT_NO_FATAL_FAILURE(open_one(L"fcb_id_a.txt", &h_a2));
    ASSERT_NO_FATAL_FAILURE(open_one(L"fcb_id_b.txt", &h_b));
    ASSERT_NO_FATAL_FAILURE(open_one(L"fcb_id_c.txt", &h_c));

    stop_guard.ReleaseNow();
    ASSERT_TRUE(pump.Join(timeout_ms));
  }
  h_c.reset();
  h_b.reset();
  h_a2.reset();
  h_a1.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();

  std::lock_guard<std::mutex> lock(st->mu);
  ASSERT_GE(st->ids_a.size(), 2u);
  ASSERT_GE(st->ids_b.size(), 1u);
  ASSERT_GE(st->ids_c.size(), 1u);
  EXPECT_GT(st->ids_a[0], 0ULL);
  for (const ULONG64 id : st->ids_a) {
    EXPECT_EQ(id, st->ids_a[0]);
  }
  EXPECT_GT(st->ids_b[0], st->ids_a[0]);
  EXPECT_GT(st->ids_c[0], st->ids_b[0]);
}

using SharedHandle = std::shared_ptr<fstest::core::UniqueHandle>;

void ReplyBatchRejectingCreate(HANDLE disk, const uint8_t *data, ULONG_PTR len,
                               DWORD timeout_ms) {
  std::vector<uint8_t> copy(data, data + len);
  ForEachPulledEvent(copy, len, [&](const EVENT_CONTEXT *ev, ULONG) {
    if (ev->MajorFunction == kIrpMjCreate) {
      // Fail CREATE so the probe opens no handle and emits no trailing
      // IRP_MJ_CLEANUP/IRP_MJ_CLOSE into subsequent subcases.
      const EVENT_INFORMATION reply = MakeSimpleReply(
          ev->SerialNumber, STATUS_OBJECT_NAME_NOT_FOUND, /*context=*/0u,
          /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY);
      static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL,
                                         &reply, sizeof(reply), nullptr, 0,
                                         timeout_ms));
      return;
    }
    ReplyToIncidentalEvent(disk, ev, timeout_ms);
  });
}

void DrainIncidentalRejectingCreate(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION nb = MakeNonBlockingProbe();
  std::vector<uint8_t> buf(EVENT_CONTEXT_MAX_SIZE, 0);
  for (int i = 0; i < 32; ++i) {
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &nb, sizeof(nb), buf.data(),
        static_cast<ULONG>(buf.size()), timeout_ms);
    if (!res.ok() || res.information == 0) {
      break;
    }
    ReplyBatchRejectingCreate(disk, buf.data(), res.information, timeout_ms);
  }
}

void CancelDrainAndReply(AsyncRequestGuard *guard, HANDLE disk,
                         DWORD timeout_ms) {
  const bool was_pending = guard->req != nullptr && guard->req->pending;
  guard->CancelAndDrain();
  if (!was_pending || guard->req == nullptr) {
    return;
  }
  DWORD got = 0;
  if (::GetOverlappedResult(guard->handle, &guard->req->ov, &got,
                            /*bWait=*/FALSE) &&
      got > 0) {
    ReplyBatchRejectingCreate(disk, guard->req->bytes(), got, timeout_ms);
  }
}

bool ParkInfiniteOverlappedPull(HANDLE handle, DWORD out_size,
                                AsyncRequestGuard *guard, DWORD *err_out) {
  guard->handle = handle;
  guard->req = std::make_unique<AsyncRequest>(out_size);
  if (!guard->req->valid()) {
    *err_out = ERROR_OUTOFMEMORY;
    return false;
  }
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 0;
  guard->req->Reset();
  if (::DeviceIoControl(handle, FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
                        sizeof(pull_in), guard->req->bytes(), out_size, nullptr,
                        &guard->req->ov)) {
    *err_out = ERROR_SUCCESS;
    return false;
  }
  const DWORD err = ::GetLastError();
  *err_out = err;
  if (err == ERROR_IO_PENDING) {
    guard->req->pending = true;
    return true;
  }
  return false;
}

bool ParkOrReplyOverlappedPull(HANDLE handle, DWORD out_size, HANDLE disk,
                               DWORD timeout_ms, AsyncRequestGuard *guard,
                               DWORD *err_out) {
  if (ParkInfiniteOverlappedPull(handle, out_size, guard, err_out)) {
    return true;
  }
  if (*err_out != ERROR_SUCCESS) {
    return false;
  }
  DWORD got = 0;
  if (::GetOverlappedResult(handle, &guard->req->ov, &got, /*bWait=*/TRUE) &&
      got > 0) {
    ReplyBatchRejectingCreate(disk, guard->req->bytes(), got, timeout_ms);
  }
  return false;
}

void StartProbeOpenWorker(const std::wstring &probe_nt,
                          std::vector<SharedHandle> *opened_handles,
                          ScopedWorker *worker, bool *started) {
  SharedHandle slot = std::make_shared<fstest::core::UniqueHandle>();
  opened_handles->push_back(slot);
  *started = worker->Start([probe_nt, slot] {
    auto r = OpenNtObject(probe_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    if (r.ok()) {
      *slot = std::move(*r.value);
    }
  });
}

bool OpenPreStartVolumeRoot(const std::wstring &device_nt_path,
                            fstest::core::UniqueHandle *handle_out,
                            std::string *error_out);

constexpr std::array<ULONG, 3> kUndersizedPullLengths = {
    ULONG{1},
    static_cast<ULONG>(sizeof(EVENT_CONTEXT)),
    static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE - 1u),
};

bool IsFilledWithByte(const std::vector<uint8_t> &buf, size_t len,
                      uint8_t expected) {
  return std::all_of(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(len),
                     [expected](uint8_t b) { return b == expected; });
}

void ExpectUndersizedPullCallRejected(HANDLE disk, const void *in_buf,
                                      ULONG in_len, ULONG out_len,
                                      const char *label, DWORD timeout_ms,
                                      std::vector<uint8_t> *scratch_out) {
  std::fill_n(scratch_out->begin(), out_len, kRejectPoisonByte);
  const FsctlOutcome res =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, in_buf, in_len,
                       scratch_out->data(), out_len, timeout_ms);
  EXPECT_FALSE(res.timed_out) << label << " out_len=" << out_len;
  EXPECT_EQ(res.status, STATUS_BUFFER_TOO_SMALL)
      << label << " out_len=" << out_len << " "
      << fstest::core::FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u) << label << " out_len=" << out_len;
  EXPECT_TRUE(IsFilledWithByte(*scratch_out, out_len, kRejectPoisonByte))
      << label << " out_len=" << out_len << " modified output buffer";
}

// Verifies every representative non-zero OutputBufferLength below
// EVENT_CONTEXT_MAX_SIZE fails with STATUS_BUFFER_TOO_SMALL (Information == 0)
// without waiting in non-blocking, blocking header-only, and blocking 0-byte
// input forms.
void ExpectUndersizedPurePullsRejected(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION nb = MakeNonBlockingProbe();
  EVENT_INFORMATION block_in{};
  block_in.Length = sizeof(block_in);
  block_in.PullEventTimeoutMs = 0u;  // Infinite; parking would time out.
  std::vector<uint8_t> small_out(EVENT_CONTEXT_MAX_SIZE - 1u,
                                 kRejectPoisonByte);
  for (const ULONG out_len : kUndersizedPullLengths) {
    ExpectUndersizedPullCallRejected(disk, &nb, static_cast<ULONG>(sizeof(nb)),
                                     out_len, "nonblocking_probe", timeout_ms,
                                     &small_out);
    ExpectUndersizedPullCallRejected(
        disk, &block_in, static_cast<ULONG>(sizeof(block_in)), out_len,
        "blocking_header", timeout_ms, &small_out);
    ExpectUndersizedPullCallRejected(disk, nullptr, 0u, out_len,
                                     "blocking_empty_in", timeout_ms,
                                     &small_out);
  }
}

struct FileFsSizeQueryState {
  SharedHandle vol;
  std::atomic<bool> done{false};
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  std::atomic<LONGLONG> total_units{0};
  std::atomic<ULONG> bytes_per_sector{0};
};

bool StartFileFsSizeQueryWorker(
    const std::shared_ptr<FileFsSizeQueryState> &state, ScopedWorker *worker) {
  return worker->Start([state] {
    fstest::nt::IoStatusBlock iosb{};
    fstest::nt::FileFsSizeInfo size_info{};
    const NTSTATUS st = fstest::core::Ntdll().NtQueryVolumeInformationFile(
        state->vol->get(), &iosb, &size_info,
        static_cast<ULONG>(sizeof(size_info)),
        fstest::nt::FsInfoClass::FileFsSizeInformation);
    state->total_units.store(size_info.total_allocation_units.QuadPart,
                             std::memory_order_release);
    state->bytes_per_sector.store(size_info.bytes_per_sector,
                                  std::memory_order_release);
    state->status.store(st, std::memory_order_release);
    state->done.store(true, std::memory_order_release);
  });
}

std::vector<uint8_t> BuildFileFsSizeReply(
    ULONG64 serial, const fstest::nt::FileFsSizeInfo &info, bool non_blocking) {
  constexpr size_t kHeaderBytes = offsetof(EVENT_INFORMATION, Buffer);
  std::vector<uint8_t> buf(kHeaderBytes + sizeof(info), 0u);
  EVENT_INFORMATION hdr{};
  hdr.Length = static_cast<ULONG>(buf.size());
  hdr.SerialNumber = serial;
  hdr.Status = STATUS_SUCCESS;
  hdr.Flags = non_blocking ? DOKAN_EVENT_INFO_NONBLOCKING : 0u;
  hdr.Context = 0u;
  hdr.BufferLength = static_cast<ULONG>(sizeof(info));
  std::memcpy(buf.data(), &hdr, kHeaderBytes);
  std::memcpy(buf.data() + kHeaderBytes, &info, sizeof(info));
  return buf;
}

// Subcase A: Non-zero OutputBufferLength below EVENT_CONTEXT_MAX_SIZE fails
// with STATUS_BUFFER_TOO_SMALL (Information == 0) before applying an attached
// non-create reply in both blocking and non-blocking modes; OutputBufferLength
// == 0 then applies the non-create reply and returns STATUS_SUCCESS.
void RunUndersizedReplyRejectionSubcase(RawDriverSession *session,
                                        const SharedHandle &vol_handle,
                                        bool final_non_blocking,
                                        LONGLONG sentinel_units,
                                        DWORD timeout_ms) {
  const HANDLE disk = session->disk_handle();
  auto state = std::make_shared<FileFsSizeQueryState>();
  state->vol = vol_handle;
  ScopedWorker worker(timeout_ms);
  RawSessionStopGuard stop_guard(session, /*stop_flag=*/nullptr, timeout_ms);
  ASSERT_TRUE(StartFileFsSizeQueryWorker(state, &worker));

  const ULONG self_pid = ::GetCurrentProcessId();
  constexpr ULONG kSizeClass =
      static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsSizeInformation);
  CapturedEvent captured{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [self_pid](const EVENT_CONTEXT *ev, ULONG) {
        return ev->MajorFunction == kIrpMjQueryVolumeInformation &&
               ev->Operation.Volume.FsInformationClass == kSizeClass &&
               ev->ProcessId == self_pid;
      },
      &captured, &trace))
      << trace;

  std::vector<uint8_t> small_out(EVENT_CONTEXT_MAX_SIZE - 1u,
                                 kRejectPoisonByte);
  for (const bool non_blocking : {false, true}) {
    EVENT_INFORMATION bad_reply =
        MakeSimpleReply(captured.serial, STATUS_ACCESS_DENIED, /*context=*/0u);
    bad_reply.Flags = non_blocking ? DOKAN_EVENT_INFO_NONBLOCKING : 0u;
    bad_reply.PullEventTimeoutMs = 0u;
    const char *label = non_blocking ? "nonblocking_reply" : "blocking_reply";
    for (const ULONG out_len : kUndersizedPullLengths) {
      ExpectUndersizedPullCallRejected(disk, &bad_reply,
                                       static_cast<ULONG>(sizeof(bad_reply)),
                                       out_len, label, timeout_ms, &small_out);
    }
  }
  EXPECT_FALSE(state->done.load(std::memory_order_acquire));

  fstest::nt::FileFsSizeInfo expected{};
  expected.total_allocation_units.QuadPart = sentinel_units;
  expected.available_allocation_units.QuadPart = sentinel_units / 2;
  expected.sectors_per_allocation_unit = 8u;
  expected.bytes_per_sector = 512u;
  const std::vector<uint8_t> good_reply =
      BuildFileFsSizeReply(captured.serial, expected, final_non_blocking);
  const FsctlOutcome good_res = SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, good_reply.data(),
      static_cast<ULONG>(good_reply.size()), nullptr, 0u, timeout_ms);
  ASSERT_TRUE(good_res.succeeded_strict())
      << "final_non_blocking=" << final_non_blocking << " "
      << fstest::core::FormatNtStatus(good_res.status);
  EXPECT_EQ(good_res.information, 0u);

  std::string join_trace;
  ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms, &join_trace))
      << join_trace;
  EXPECT_EQ(state->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             state->status.load(std::memory_order_acquire));
  EXPECT_EQ(state->total_units.load(std::memory_order_acquire), sentinel_units);
  EXPECT_EQ(state->bytes_per_sector.load(std::memory_order_acquire), 512u);
  stop_guard.released = true;
}

// Subcase B: Undersized overlapped pulls are rejected with
// ERROR_INSUFFICIENT_BUFFER without parking ahead of an already-parked exact
// EVENT_CONTEXT_MAX_SIZE pull, which still receives the next queued event.
void RunUndersizedDoesNotParkOverFittingPull(RawDriverSession *session,
                                             HANDLE h_fit, HANDLE h_tiny,
                                             const SharedHandle &vol_handle,
                                             DWORD timeout_ms) {
  const HANDLE disk = session->disk_handle();
  AsyncRequestGuard fit_guard;
  bool parked_fit = false;
  for (int attempt = 0; attempt < 8; ++attempt) {
    DrainIncidentalRejectingCreate(disk, timeout_ms);
    DWORD park_err = ERROR_SUCCESS;
    if (ParkOrReplyOverlappedPull(h_fit, EVENT_CONTEXT_MAX_SIZE, disk,
                                  timeout_ms, &fit_guard, &park_err)) {
      parked_fit = true;
      break;
    }
    ASSERT_EQ(park_err, static_cast<DWORD>(ERROR_SUCCESS))
        << "Failed to park fitting pull: "
        << fstest::core::FormatWin32Error(park_err);
  }
  ASSERT_TRUE(parked_fit);

  for (const ULONG out_len : kUndersizedPullLengths) {
    AsyncRequestGuard tiny_guard;
    DWORD tiny_err = ERROR_SUCCESS;
    DWORD tiny_bytes = 0;
    if (ParkInfiniteOverlappedPull(h_tiny, out_len, &tiny_guard, &tiny_err)) {
      // Driver Verifier Force Pending I/O (0x200) can return ERROR_IO_PENDING
      // on a synchronously rejected IRP; it must still complete immediately
      // without waiting for an outbound event.
      const auto wait_res = WaitOverlappedError(
          h_tiny, tiny_guard.req.get(), timeout_ms, &tiny_err, &tiny_bytes);
      if (!wait_res) {
        CancelDrainAndReply(&tiny_guard, disk, timeout_ms);
        CancelDrainAndReply(&fit_guard, disk, timeout_ms);
        FAIL() << "out_len=" << out_len << ": " << wait_res.message();
      }
    }
    EXPECT_EQ(tiny_err, static_cast<DWORD>(ERROR_INSUFFICIENT_BUFFER))
        << "out_len=" << out_len;
    EXPECT_EQ(tiny_bytes, 0u) << "out_len=" << out_len;
  }

  auto state = std::make_shared<FileFsSizeQueryState>();
  state->vol = vol_handle;
  ScopedWorker probe_worker(timeout_ms);
  RawSessionStopGuard stop_guard(session, /*stop_flag=*/nullptr, timeout_ms);
  if (!StartFileFsSizeQueryWorker(state, &probe_worker)) {
    CancelDrainAndReply(&fit_guard, disk, timeout_ms);
    FAIL() << "Failed to start FileFsSizeInformation probe worker";
  }

  DWORD fit_err = ERROR_SUCCESS;
  DWORD fit_bytes = 0;
  const auto fit_wait = WaitOverlappedError(h_fit, fit_guard.req.get(),
                                            timeout_ms, &fit_err, &fit_bytes);
  if (!fit_wait) {
    CancelDrainAndReply(&fit_guard, disk, timeout_ms);
    FAIL() << fit_wait.message();
  }
  EXPECT_EQ(fit_err, static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_GE(fit_bytes, static_cast<DWORD>(sizeof(EVENT_CONTEXT)));
  if (fit_bytes > 0) {
    ReplyBatchRejectingCreate(disk, fit_guard.req->bytes(), fit_bytes,
                              timeout_ms);
  }
  ASSERT_TRUE(JoinWhilePumping(disk, &probe_worker, timeout_ms));
  EXPECT_EQ(state->status.load(std::memory_order_acquire),
            STATUS_NOT_IMPLEMENTED);
  stop_guard.released = true;
}

TEST(IoctlSecurityAndBoundsSuite,
     PullUndersizedBufferReturnsTooSmallWithoutStarving) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryVolumeInformationFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  SharedHandle vol_handle = std::make_shared<fstest::core::UniqueHandle>();
  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const HANDLE disk = session.disk_handle();
  const std::wstring dev_nt = KernelDeviceToNtPath(session.info().device_name);
  ASSERT_TRUE(OpenPreStartVolumeRoot(dev_nt, vol_handle.get(), &error))
      << error;

  // Before arming, rejected undersized pulls (blocking and non-blocking) and a
  // 0-byte blocking call must not arm Vcb->HasEventWait.
  ExpectUndersizedPurePullsRejected(disk, timeout_ms);
  const FsctlOutcome noop = SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0u, nullptr, 0u, timeout_ms);
  EXPECT_TRUE(noop.succeeded_strict())
      << fstest::core::FormatNtStatus(noop.status);
  EXPECT_EQ(noop.information, 0u);
  {
    auto pre_arm_state = std::make_shared<FileFsSizeQueryState>();
    pre_arm_state->vol = vol_handle;
    ScopedWorker pre_arm_worker(timeout_ms);
    RawSessionStopGuard stop_guard(&session, /*stop_flag=*/nullptr, timeout_ms);
    ASSERT_TRUE(StartFileFsSizeQueryWorker(pre_arm_state, &pre_arm_worker));
    ASSERT_TRUE(pre_arm_worker.Join(timeout_ms))
        << "Pre-arm FileFsSizeInformation blocked; undersized pull armed "
           "HasEventWait";
    EXPECT_EQ(pre_arm_state->status.load(std::memory_order_acquire),
              STATUS_SUCCESS);
    stop_guard.released = true;
  }

  const FsctlOutcome arm = ArmRawSession(disk, timeout_ms);
  ASSERT_TRUE(arm.succeeded_strict())
      << fstest::core::FormatNtStatus(arm.status);
  EXPECT_EQ(arm.information, 0u);

  ASSERT_NO_FATAL_FAILURE(RunUndersizedReplyRejectionSubcase(
      &session, vol_handle, /*final_non_blocking=*/false, 0x1234, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUndersizedReplyRejectionSubcase(
      &session, vol_handle, /*final_non_blocking=*/true, 0x5678, timeout_ms));

  const std::wstring disk_win32 = L"\\\\?\\GLOBALROOT" + dev_nt;
  fstest::core::UniqueHandle h_fit(
      ::CreateFileW(disk_win32.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  fstest::core::UniqueHandle h_tiny(
      ::CreateFileW(disk_win32.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h_fit.valid());
  ASSERT_TRUE(h_tiny.valid());
  ASSERT_NO_FATAL_FAILURE(RunUndersizedDoesNotParkOverFittingPull(
      &session, h_fit.get(), h_tiny.get(), vol_handle, timeout_ms));

  h_tiny.reset();
  h_fit.reset();
  vol_handle->reset();
  ASSERT_TRUE(session.Release(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

struct PulledCreateSummary {
  std::wstring name;
  ULONG64 serial = 0;
  ULONG frame_length = 0;
};

std::vector<PulledCreateSummary> ExtractCreateEventsFromBatch(
    const uint8_t *buf, ULONG_PTR bytes) {
  std::vector<PulledCreateSummary> events;
  size_t offset = 0;
  while (offset < bytes && bytes - offset >= sizeof(EVENT_CONTEXT)) {
    EVENT_CONTEXT ctx{};
    std::memcpy(&ctx, buf + offset, sizeof(ctx));
    if (ctx.Length < sizeof(EVENT_CONTEXT) || ctx.Length > bytes - offset) {
      break;
    }
    if (ctx.MajorFunction == kIrpMjCreate) {
      const ULONG hdr_size = ctx.HeaderSize;
      const ULONG name_len = ctx.Operation.Create.FileNameLength;
      const ULONG name_off = ctx.Operation.Create.FileNameOffset;
      if (hdr_size >= DOKAN_EVENT_CONTEXT_V3_0_SIZE && hdr_size <= ctx.Length &&
          name_len > 0 && (name_len & 1u) == 0 && name_off >= hdr_size &&
          name_off <= ctx.Length && name_len <= ctx.Length - name_off) {
        std::wstring name(name_len / sizeof(wchar_t), L'\0');
        std::memcpy(name.data(), buf + offset + name_off, name_len);
        events.push_back({std::move(name), ctx.SerialNumber, ctx.Length});
      }
    }
    offset += ctx.Length;
  }
  return events;
}

const PulledCreateSummary *FindCreateByName(
    const std::vector<PulledCreateSummary> &events, const std::wstring &name,
    size_t *out_index = nullptr) {
  for (size_t i = 0; i < events.size(); ++i) {
    if (events[i].name == name) {
      if (out_index != nullptr) {
        *out_index = i;
      }
      return &events[i];
    }
  }
  return nullptr;
}

bool MeasureCreateFrameLength(RawDriverSession *session,
                              const std::wstring &full_nt_path,
                              const std::wstring &expected_name,
                              DWORD timeout_ms,
                              std::vector<SharedHandle> *opened_handles,
                              ULONG *out_frame_length) {
  HANDLE disk = session->disk_handle();
  DrainIncidentalRejectingCreate(disk, timeout_ms);
  auto stop = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker worker(timeout_ms);
  RawSessionStopGuard stop_guard(session, stop, timeout_ms);
  bool started = false;
  StartProbeOpenWorker(full_nt_path, opened_handles, &worker, &started);
  if (!started) {
    return false;
  }
  ULONG measured = 0;
  std::vector<uint8_t> buf(EVENT_CONTEXT_MAX_SIZE, 0);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (measured == 0 && ::GetTickCount64() < deadline) {
    const FsctlOutcome pull = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, buf.data(),
        static_cast<ULONG>(buf.size()), timeout_ms);
    if (!pull.ok() || pull.information == 0) {
      break;
    }
    const auto pulled =
        ExtractCreateEventsFromBatch(buf.data(), pull.information);
    ReplyBatchRejectingCreate(disk, buf.data(), pull.information, timeout_ms);
    if (const auto *found = FindCreateByName(pulled, expected_name)) {
      measured = found->frame_length;
    }
  }
  if (!JoinWhilePumping(disk, &worker, timeout_ms)) {
    return false;
  }
  stop_guard.released = true;
  if (measured == 0) {
    return false;
  }
  *out_frame_length = measured;
  return true;
}

std::wstring MakeSegmentedCreatePath(size_t segments, wchar_t fill) {
  constexpr size_t kComponentChars = 255u;
  std::wstring path;
  path.reserve(segments * (kComponentChars + 1u));
  for (size_t i = 0; i < segments; ++i) {
    path.push_back(L'\\');
    path.append(kComponentChars, fill);
  }
  return path;
}

enum class BatchFairnessOutcome { kVerified, kRetry, kFailed };

BatchFairnessOutcome EvaluateBatchFairness(
    const std::vector<PulledCreateSummary> &first_events,
    ULONG_PTR first_pull_bytes,
    const std::vector<PulledCreateSummary> &second_events,
    const std::wstring &lead_a, const std::wstring &long_mid,
    const std::wstring &short_b, ULONG bounded_size) {
  const auto *ev_a = FindCreateByName(first_events, lead_a);
  const auto *ev_b_first = FindCreateByName(first_events, short_b);
  size_t mid_idx = 0;
  size_t b_idx = 0;
  const auto *ev_mid = FindCreateByName(second_events, long_mid, &mid_idx);
  const auto *ev_b_second = FindCreateByName(second_events, short_b, &b_idx);

  if (ev_a != nullptr && ev_mid != nullptr && ev_b_first != nullptr &&
      ev_a->serial < ev_mid->serial && ev_mid->serial < ev_b_first->serial) {
    ADD_FAILURE() << "short_b (serial " << ev_b_first->serial
                  << ") overtook oversized long_mid (serial " << ev_mid->serial
                  << ") in bounded batch pull";
    return BatchFairnessOutcome::kFailed;
  }
  if (ev_a != nullptr && ev_mid != nullptr && ev_b_second != nullptr &&
      ev_a->serial < ev_mid->serial && ev_mid->serial < ev_b_second->serial) {
    if (first_pull_bytes > bounded_size ||
        ev_b_second->frame_length > bounded_size - first_pull_bytes) {
      // Incidental events consumed the slack that short_b would have used.
      return BatchFairnessOutcome::kRetry;
    }
    EXPECT_LE(ev_a->frame_length + ev_b_second->frame_length, bounded_size);
    EXPECT_GT(ev_a->frame_length + ev_mid->frame_length, bounded_size);
    EXPECT_LT(mid_idx, b_idx)
        << "long_mid was rotated behind short_b instead of staying at head";
    return BatchFairnessOutcome::kVerified;
  }
  return BatchFairnessOutcome::kRetry;
}

BatchFairnessOutcome RunBatchFairnessAttempt(
    RawDriverSession *session, const std::wstring &prefix,
    const std::wstring &lead_a, const std::wstring &long_mid,
    const std::wstring &short_b, ULONG bounded_size, DWORD timeout_ms,
    std::vector<SharedHandle> *opened_handles) {
  HANDLE disk = session->disk_handle();
  DrainIncidentalRejectingCreate(disk, timeout_ms);
  auto stop = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker w1(timeout_ms);
  ScopedWorker w2(timeout_ms);
  ScopedWorker w3(timeout_ms);
  RawSessionStopGuard stop_guard(session, stop, timeout_ms);
  bool s1 = false;
  bool s2 = false;
  bool s3 = false;
  StartProbeOpenWorker(prefix + lead_a, opened_handles, &w1, &s1);
  if (!s1) {
    ADD_FAILURE() << "Failed to start lead_a probe worker";
    return BatchFairnessOutcome::kFailed;
  }
  WaitBoundedMs(40);
  StartProbeOpenWorker(prefix + long_mid, opened_handles, &w2, &s2);
  if (!s2) {
    ADD_FAILURE() << "Failed to start long_mid probe worker";
    return BatchFairnessOutcome::kFailed;
  }
  WaitBoundedMs(40);
  StartProbeOpenWorker(prefix + short_b, opened_handles, &w3, &s3);
  if (!s3) {
    ADD_FAILURE() << "Failed to start short_b probe worker";
    return BatchFairnessOutcome::kFailed;
  }
  WaitBoundedMs(60);

  BatchFairnessOutcome outcome = BatchFairnessOutcome::kRetry;
  const EVENT_INFORMATION nb = MakeNonBlockingProbe();
  std::vector<uint8_t> small_buf(bounded_size, 0);
  const FsctlOutcome first_pull =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &nb, sizeof(nb),
                       small_buf.data(), bounded_size, timeout_ms);
  EXPECT_FALSE(first_pull.timed_out);
  EXPECT_EQ(first_pull.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(first_pull.status);
  if (first_pull.status == STATUS_SUCCESS && first_pull.information > 0) {
    const auto first_events =
        ExtractCreateEventsFromBatch(small_buf.data(), first_pull.information);
    ReplyBatchRejectingCreate(disk, small_buf.data(), first_pull.information,
                              timeout_ms);

    std::vector<uint8_t> full_buf(EVENT_CONTEXT_MAX_SIZE * 2u, 0);
    const FsctlOutcome second_pull = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &nb, sizeof(nb), full_buf.data(),
        static_cast<ULONG>(full_buf.size()), timeout_ms);
    EXPECT_FALSE(second_pull.timed_out);
    EXPECT_EQ(second_pull.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(second_pull.status);
    std::vector<PulledCreateSummary> second_events;
    if (second_pull.status == STATUS_SUCCESS && second_pull.information > 0) {
      second_events = ExtractCreateEventsFromBatch(full_buf.data(),
                                                   second_pull.information);
      ReplyBatchRejectingCreate(disk, full_buf.data(), second_pull.information,
                                timeout_ms);
    }
    outcome = EvaluateBatchFairness(first_events, first_pull.information,
                                    second_events, lead_a, long_mid, short_b,
                                    bounded_size);
  }

  const bool j1 = JoinWhilePumping(disk, &w1, timeout_ms);
  const bool j2 = JoinWhilePumping(disk, &w2, timeout_ms);
  const bool j3 = JoinWhilePumping(disk, &w3, timeout_ms);
  EXPECT_TRUE(j1);
  EXPECT_TRUE(j2);
  EXPECT_TRUE(j3);
  if (!j1 || !j2 || !j3) {
    return BatchFairnessOutcome::kFailed;
  }
  stop_guard.released = true;
  return outcome;
}

TEST(IoctlSecurityAndBoundsSuite,
     PullBatchFairnessDoesNotOvertakeOversizedEvent) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  std::vector<SharedHandle> opened_handles;
  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const FsctlOutcome arm = ArmRawSession(session.disk_handle(), timeout_ms);
  ASSERT_TRUE(arm.ok()) << fstest::core::FormatNtStatus(arm.status);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  const std::wstring short_b = L"\\fair_b.txt";
  // Measure per-segment CREATE frame growth (256 WCHARs per segment, staying
  // within the 255-WCHAR component limit) so lead_a (~18 KiB) and long_mid
  // (~22 KiB) each fit in EVENT_CONTEXT_MAX_SIZE even if AccessState.ObjectName
  // also carries the path, while lead_a + long_mid exceeds it.
  const std::wstring probe_1 = MakeSegmentedCreatePath(1u, L'p');
  const std::wstring probe_5 = MakeSegmentedCreatePath(5u, L'p');
  ULONG short_b_len = 0;
  ULONG probe_1_len = 0;
  ULONG probe_5_len = 0;
  ASSERT_TRUE(MeasureCreateFrameLength(&session, prefix + short_b, short_b,
                                       timeout_ms, &opened_handles,
                                       &short_b_len));
  ASSERT_TRUE(MeasureCreateFrameLength(&session, prefix + probe_1, probe_1,
                                       timeout_ms, &opened_handles,
                                       &probe_1_len));
  ASSERT_TRUE(MeasureCreateFrameLength(&session, prefix + probe_5, probe_5,
                                       timeout_ms, &opened_handles,
                                       &probe_5_len));
  ASSERT_GT(probe_5_len, probe_1_len);
  const size_t seg_bytes = static_cast<size_t>(probe_5_len - probe_1_len) / 4u;
  ASSERT_GE(seg_bytes, 512u);

  const std::wstring lead_a = MakeSegmentedCreatePath(18000u / seg_bytes, L'a');
  const std::wstring long_mid =
      MakeSegmentedCreatePath(22000u / seg_bytes, L'm');
  ULONG lead_len = 0;
  ULONG long_len = 0;
  ASSERT_TRUE(MeasureCreateFrameLength(&session, prefix + lead_a, lead_a,
                                       timeout_ms, &opened_handles, &lead_len));
  ASSERT_TRUE(MeasureCreateFrameLength(&session, prefix + long_mid, long_mid,
                                       timeout_ms, &opened_handles, &long_len));

  // Minimum legal non-zero pull buffer: fits lead_a + short_b with headroom,
  // yet is strictly smaller than lead_a + long_mid, so tail rotation would pack
  // short_b ahead of long_mid while strict FIFO stops at long_mid.
  constexpr ULONG kBoundedSize = static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE);
  ASSERT_LE(lead_len, kBoundedSize);
  ASSERT_LE(long_len, kBoundedSize);
  ASSERT_GT(long_len, short_b_len + 64u);
  ASSERT_LE(lead_len + short_b_len, kBoundedSize);
  ASSERT_GT(lead_len + long_len, kBoundedSize);

  bool verified = false;
  for (int attempt = 0; attempt < 6; ++attempt) {
    const BatchFairnessOutcome outcome =
        RunBatchFairnessAttempt(&session, prefix, lead_a, long_mid, short_b,
                                kBoundedSize, timeout_ms, &opened_handles);
    if (outcome == BatchFairnessOutcome::kVerified) {
      verified = true;
      break;
    }
    if (outcome == BatchFairnessOutcome::kFailed) {
      break;
    }
  }
  EXPECT_TRUE(verified);

  ASSERT_TRUE(session.Release(timeout_ms));
  opened_handles.clear();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void VerifyCreateTargetPadding(const uint8_t *frame, const EVENT_CONTEXT *ctx,
                               const std::array<std::wstring, 3> &targets,
                               std::array<bool, 3> *matched,
                               bool *matched_padded_target) {
  if (ctx->MajorFunction != kIrpMjCreate) {
    return;
  }
  const ULONG name_len = ctx->Operation.Create.FileNameLength;
  const ULONG name_off = ctx->Operation.Create.FileNameOffset;
  ASSERT_GE(ctx->HeaderSize, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  ASSERT_LE(ctx->HeaderSize, ctx->Length);
  ASSERT_EQ(name_len % sizeof(wchar_t), 0u);
  std::wstring name(name_len / sizeof(wchar_t), L'\0');
  if (name_len == 0) {
    ASSERT_EQ(name_off, 0u);
  } else {
    ASSERT_GE(name_off, ctx->HeaderSize);
    ASSERT_LE(name_off, ctx->Length);
    ASSERT_LE(name_len, ctx->Length - name_off);
    std::memcpy(name.data(), frame + name_off, name_len);
  }
  for (size_t i = 0; i < targets.size(); ++i) {
    if (name != targets[i]) {
      continue;
    }
    EXPECT_EQ(name_len, targets[i].size() * sizeof(wchar_t));
    const size_t unpadded_end = static_cast<size_t>(name_off) + name_len;
    // DokanDispatchCreate appends a trailing NUL WCHAR after FileName; prove
    // alignment padding strictly beyond that NUL is present and zeroed.
    EXPECT_GT(ctx->Length, unpadded_end + sizeof(wchar_t));
    for (size_t pad = unpadded_end; pad < ctx->Length; ++pad) {
      EXPECT_EQ(frame[pad], 0u) << "Non-zero padding byte at offset " << pad;
    }
    (*matched)[i] = true;
    *matched_padded_target = true;
  }
}

void VerifyAlignedEventBatch(const uint8_t *buf, ULONG_PTR bytes,
                             const std::array<std::wstring, 3> &targets,
                             std::array<bool, 3> *matched,
                             size_t *batch_frames_out,
                             bool *saw_padded_nonfinal_out) {
  EXPECT_EQ(bytes % 8u, 0u);
  size_t offset = 0;
  size_t batch_frames = 0;
  while (offset < bytes) {
    ASSERT_EQ(offset % 8u, 0u);
    ASSERT_GE(bytes - offset, sizeof(EVENT_CONTEXT));
    const auto *ctx = reinterpret_cast<const EVENT_CONTEXT *>(buf + offset);
    ASSERT_GE(ctx->Length, sizeof(EVENT_CONTEXT));
    ASSERT_LE(ctx->Length, bytes - offset);
    ASSERT_EQ(ctx->Length % 8u, 0u);
    ++batch_frames;
    bool matched_padded_target = false;
    ASSERT_NO_FATAL_FAILURE(VerifyCreateTargetPadding(
        buf + offset, ctx, targets, matched, &matched_padded_target));
    offset += ctx->Length;
    if (matched_padded_target && offset < bytes) {
      *saw_padded_nonfinal_out = true;
    }
  }
  *batch_frames_out = batch_frames;
}

bool RunAlignedCreateBatchAttempt(RawDriverSession *session,
                                  const std::wstring &prefix,
                                  const std::array<std::wstring, 3> &targets,
                                  DWORD timeout_ms,
                                  std::vector<SharedHandle> *opened_handles,
                                  std::array<bool, 3> *matched,
                                  bool *saw_padded_nonfinal_in_multiframe) {
  HANDLE disk = session->disk_handle();
  DrainIncidentalRejectingCreate(disk, timeout_ms);
  auto stop = std::make_shared<std::atomic<bool>>(false);
  std::array<ScopedWorker, 3> workers = {
      ScopedWorker(timeout_ms),
      ScopedWorker(timeout_ms),
      ScopedWorker(timeout_ms),
  };
  RawSessionStopGuard stop_guard(session, stop, timeout_ms);

  for (size_t i = 0; i < targets.size(); ++i) {
    bool started = false;
    StartProbeOpenWorker(prefix + targets[i], opened_handles, &workers[i],
                         &started);
    if (!started) {
      return false;
    }
  }
  // Allow all three CREATE IRPs to queue before pulling so they batch together.
  WaitBoundedMs(50);

  std::array<bool, 3> attempt_matched = {false, false, false};
  std::vector<uint8_t> buf(EVENT_CONTEXT_MAX_SIZE * 4u, 0xCCu);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!(attempt_matched[0] && attempt_matched[1] && attempt_matched[2]) &&
         ::GetTickCount64() < deadline) {
    std::fill(buf.begin(), buf.end(), static_cast<uint8_t>(0xCCu));
    const FsctlOutcome pull = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, buf.data(),
        static_cast<ULONG>(buf.size()), timeout_ms);
    if (!pull.ok()) {
      ADD_FAILURE() << fstest::core::FormatNtStatus(pull.status);
      return false;
    }
    if (pull.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    size_t batch_frames = 0;
    bool saw_padded_nonfinal = false;
    VerifyAlignedEventBatch(buf.data(), pull.information, targets,
                            &attempt_matched, &batch_frames,
                            &saw_padded_nonfinal);
    if (batch_frames >= 2u && saw_padded_nonfinal) {
      *saw_padded_nonfinal_in_multiframe = true;
    }
    ReplyBatchRejectingCreate(disk, buf.data(), pull.information, timeout_ms);
  }

  for (size_t i = 0; i < targets.size(); ++i) {
    (*matched)[i] = (*matched)[i] || attempt_matched[i];
    if (!JoinWhilePumping(disk, &workers[i], timeout_ms)) {
      return false;
    }
  }
  stop_guard.released = true;
  return true;
}

// Verifies that outbound batched EVENT_CONTEXT frames are padded to 8-byte
// boundaries (with zeroed trailing padding) while preserving exact unpadded
// payload lengths such as Create.FileNameLength across multi-frame pulls.
TEST(IoctlSecurityAndBoundsSuite,
     OutboundEventContextFramesAreEightByteAligned) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  std::vector<SharedHandle> opened_handles;

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const FsctlOutcome arm = ArmRawSession(session.disk_handle(), timeout_ms);
  ASSERT_TRUE(arm.ok()) << fstest::core::FormatNtStatus(arm.status);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  // Including the driver's trailing NUL WCHAR (2 bytes), these 2/4/5-WCHAR
  // names yield unpadded lengths with residues 6, 2, and 4 mod 8 (requiring
  // 2, 6, and 4 bytes of alignment padding respectively).
  const std::array<std::wstring, 3> targets = {L"\\a", L"\\abc", L"\\abcd"};

  std::array<bool, 3> matched = {false, false, false};
  bool saw_padded_nonfinal_in_multiframe = false;
  for (int attempt = 0; attempt < 6; ++attempt) {
    ASSERT_TRUE(RunAlignedCreateBatchAttempt(
        &session, prefix, targets, timeout_ms, &opened_handles, &matched,
        &saw_padded_nonfinal_in_multiframe));
    if (matched[0] && matched[1] && matched[2] &&
        saw_padded_nonfinal_in_multiframe) {
      break;
    }
  }

  EXPECT_TRUE(matched[0]);
  EXPECT_TRUE(matched[1]);
  EXPECT_TRUE(matched[2]);
  EXPECT_TRUE(saw_padded_nonfinal_in_multiframe);

  ASSERT_TRUE(session.Release(timeout_ms));
  opened_handles.clear();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void WriteAndVerifyOddSizedFile(const ScopedMount &mount, const wchar_t *name,
                                size_t length, uint8_t seed) {
  SCOPED_TRACE(fstest::core::WideToUtf8(name));
  std::vector<uint8_t> expected(length);
  for (size_t i = 0; i < expected.size(); ++i) {
    expected[i] = static_cast<uint8_t>((seed + i) & 0xFFu);
  }
  const std::wstring path = mount.Path(name);
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  DWORD written = 0;
  ASSERT_NE(::WriteFile(h.get(), expected.data(),
                        static_cast<DWORD>(expected.size()), &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(written, expected.size());
  h.reset();

  auto read_back = fstest::core::ReadFileContents(path);
  ASSERT_TRUE(read_back.ok())
      << fstest::core::FormatWin32Error(read_back.error);
  ASSERT_EQ(read_back.value->size(), expected.size());
  EXPECT_EQ(
      std::memcmp(read_back.value->data(), expected.data(), expected.size()),
      0);
}

struct ConcurrentOddWriteState {
  static constexpr size_t kCount = 20u;
  std::array<std::wstring, kCount> names;
  std::array<fstest::core::UniqueHandle, kCount> handles;
  std::array<std::vector<uint8_t>, kCount> payloads;
  std::array<DWORD, kCount> offsets{};
  std::array<DWORD, kCount> errors{};
  std::array<DWORD, kCount> bytes_written{};
};

void VerifyConcurrentOddWriteResults(const ScopedMount &mount,
                                     ConcurrentOddWriteState *state) {
  for (size_t i = 0; i < ConcurrentOddWriteState::kCount; ++i) {
    EXPECT_EQ(state->errors[i], ERROR_SUCCESS);
    EXPECT_EQ(state->bytes_written[i], state->payloads[i].size());
    state->handles[i].reset();
    auto read_back =
        fstest::core::ReadFileContents(mount.Path(state->names[i]));
    ASSERT_TRUE(read_back.ok())
        << fstest::core::FormatWin32Error(read_back.error);
    const size_t expected_size =
        static_cast<size_t>(state->offsets[i]) + state->payloads[i].size();
    ASSERT_EQ(read_back.value->size(), expected_size);
    for (size_t z = 0; z < state->offsets[i]; ++z) {
      EXPECT_EQ(static_cast<uint8_t>((*read_back.value)[z]), 0u);
    }
    EXPECT_EQ(std::memcmp(read_back.value->data() + state->offsets[i],
                          state->payloads[i].data(), state->payloads[i].size()),
              0);
  }
}

void RunConcurrentOddInlineWrites(const std::shared_ptr<ControllableFs> &fs,
                                  const ScopedMount &mount, DWORD timeout_ms) {
  // Exceed DOKAN_MAIN_PULL_THREAD_COUNT_MAX (16) while gating FsOp::kWrite so
  // every main pull thread blocks in WriteFile and remaining writes queue into
  // NotifyEvent, deterministically producing a multi-frame DOKAN_IO_BATCH once
  // the gate releases.
  auto state = std::make_shared<ConcurrentOddWriteState>();
  for (size_t i = 0; i < ConcurrentOddWriteState::kCount; ++i) {
    state->names[i] = L"cw_" + std::to_wstring(i) + L".bin";
    state->offsets[i] = static_cast<DWORD>((i + 1u) * 16u);
    const size_t len = 1u + (i % 7u) * 2u;  // 1, 3, 5, 7, 9, 11, 13 (all odd)
    state->payloads[i].resize(len);
    for (size_t j = 0; j < len; ++j) {
      state->payloads[i][j] =
          static_cast<uint8_t>((0x51u + i * 11u + j) & 0xFFu);
    }
    const std::wstring path = mount.Path(state->names[i]);
    state->handles[i].reset(
        ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(state->handles[i].valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(state->offsets[i]);
    ASSERT_NE(
        ::SetFilePointerEx(state->handles[i].get(), pos, nullptr, FILE_BEGIN),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(FsOp::kWrite, [gate](const OpContext &, NTSTATUS *) {
    gate->Enter();
    return false;
  });

  auto barrier = std::make_shared<SyncBarrier>(
      static_cast<int>(ConcurrentOddWriteState::kCount));
  std::vector<ScopedWorker> workers;
  workers.reserve(ConcurrentOddWriteState::kCount);
  // Declare guards after workers so scope unwind releases the gate and aborts
  // the barrier before ScopedWorker destructors join.
  GateReleaseGuard gate_guard(gate);
  BarrierAbortGuard barrier_guard(barrier);

  for (size_t i = 0; i < ConcurrentOddWriteState::kCount; ++i) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, barrier, i]() {
      if (!barrier->ArriveAndWait()) {
        state->errors[i] = ERROR_OPERATION_ABORTED;
        return;
      }
      if (::WriteFile(state->handles[i].get(), state->payloads[i].data(),
                      static_cast<DWORD>(state->payloads[i].size()),
                      &state->bytes_written[i], nullptr) == FALSE) {
        state->errors[i] = ::GetLastError();
      }
    }));
  }

  ASSERT_TRUE(gate->WaitForEntries(2, timeout_ms));
  // Allow remaining pull threads to park in the gate and excess writes to queue
  // in NotifyEvent before releasing all parked callbacks.
  WaitBoundedMs(80);
  fs->ClearHooks();
  gate->ReleaseAll();

  for (auto &w : workers) {
    ASSERT_TRUE(w.Join(timeout_ms));
  }
  ASSERT_NO_FATAL_FAILURE(VerifyConcurrentOddWriteResults(mount, state.get()));
}

// Verifies dokan3.dll batched event dispatch, inline DispatchWrite frame
// selection, and FSCTL_EVENT_WRITE handling for odd-byte inline writes
// (including the EVENT_CONTEXT_MAX_SIZE - 1 boundary and gated multi-frame
// batches) and an odd-byte large write exceeding EVENT_CONTEXT_MAX_SIZE.
TEST(IoctlSecurityAndBoundsSuite,
     BatchedOddSizedAndLargeOddWritesPreserveExactPayload) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"AlignBatchVol");
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_ALLOW_IPC_BATCHING;

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct WriteCase {
    const wchar_t *name;
    size_t length;
    uint8_t seed;
  };
  constexpr size_t kMaxInlineOddWrite =
      static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE) - sizeof(EVENT_CONTEXT) - 1u;
  const std::array<WriteCase, 5> cases = {{
      {L"w1", 1u, 0x11u},
      {L"w33", 3u, 0x22u},
      {L"w5555", 5u, 0x33u},
      {L"wmaxinline", kMaxInlineOddWrite, 0x55u},
      {L"wbig3", static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE) + 3u, 0x44u},
  }};
  for (const auto &tc : cases) {
    ASSERT_NO_FATAL_FAILURE(
        WriteAndVerifyOddSizedFile(mount, tc.name, tc.length, tc.seed));
  }
  ASSERT_NO_FATAL_FAILURE(RunConcurrentOddInlineWrites(fs, mount, timeout_ms));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr DWORD kIoctlMountMgrQueryAutoMount =
    CTL_CODE(kMountMgrControlType, 15, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlMountMgrSetAutoMount =
    CTL_CODE(kMountMgrControlType, 16, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);

struct MountPointReparseBufferLayout {
  ULONG ReparseTag;
  USHORT ReparseDataLength;
  USHORT Reserved;
  USHORT SubstituteNameOffset;
  USHORT SubstituteNameLength;
  USHORT PrintNameOffset;
  USHORT PrintNameLength;
  WCHAR PathBuffer[1];
};

bool ApplySddlDaclToPath(const std::wstring &path, const wchar_t *sddl,
                         std::string *error_out) {
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl, SDDL_REVISION_1, &sd, nullptr) == FALSE) {
    *error_out =
        "ConvertStringSecurityDescriptorToSecurityDescriptorW failed: " +
        fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  BOOL dacl_present = FALSE;
  PACL dacl = nullptr;
  BOOL dacl_defaulted = FALSE;
  const BOOL got_dacl =
      ::GetSecurityDescriptorDacl(sd, &dacl_present, &dacl, &dacl_defaulted);
  if (got_dacl == FALSE || dacl_present == FALSE) {
    const DWORD err = ::GetLastError();
    ::LocalFree(sd);
    *error_out = "GetSecurityDescriptorDacl failed: " +
                 fstest::core::FormatWin32Error(err);
    return false;
  }
  const DWORD set_err = ::SetNamedSecurityInfoW(
      const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
      nullptr, dacl, nullptr);
  ::LocalFree(sd);
  if (set_err != ERROR_SUCCESS) {
    *error_out = "SetNamedSecurityInfoW failed: " +
                 fstest::core::FormatWin32Error(set_err);
    return false;
  }
  return true;
}

bool SetNtfsDirectoryJunction(const std::wstring &junction_dir,
                              const std::wstring &target_nt_path,
                              std::string *error_out) {
  fstest::core::UniqueHandle dir_handle(::CreateFileW(
      junction_dir.c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr));
  if (!dir_handle.valid()) {
    *error_out = "CreateFileW(junction_dir) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const size_t target_bytes = target_nt_path.size() * sizeof(WCHAR);
  const size_t path_buf_off =
      offsetof(MountPointReparseBufferLayout, PathBuffer);
  const size_t total_bytes = path_buf_off + target_bytes + 2 * sizeof(WCHAR);
  std::vector<BYTE> buf(total_bytes, 0);
  auto *rp = reinterpret_cast<MountPointReparseBufferLayout *>(buf.data());
  rp->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
  rp->ReparseDataLength = static_cast<USHORT>(total_bytes - 8u);
  rp->SubstituteNameOffset = 0;
  rp->SubstituteNameLength = static_cast<USHORT>(target_bytes);
  rp->PrintNameOffset = static_cast<USHORT>(target_bytes + sizeof(WCHAR));
  rp->PrintNameLength = 0;
  std::memcpy(buf.data() + path_buf_off, target_nt_path.data(), target_bytes);

  DWORD bytes_returned = 0;
  if (::DeviceIoControl(dir_handle.get(), FSCTL_SET_REPARSE_POINT, buf.data(),
                        static_cast<DWORD>(buf.size()), nullptr, 0,
                        &bytes_returned, nullptr) == FALSE) {
    *error_out = "FSCTL_SET_REPARSE_POINT failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

bool ReadNtfsJunctionSubstituteName(const std::wstring &junction_dir,
                                    std::wstring *target_out,
                                    std::string *error_out) {
  fstest::core::UniqueHandle dir_handle(::CreateFileW(
      junction_dir.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr));
  if (!dir_handle.valid()) {
    *error_out = "CreateFileW(read junction) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::vector<BYTE> buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE, 0);
  DWORD bytes_returned = 0;
  if (::DeviceIoControl(dir_handle.get(), FSCTL_GET_REPARSE_POINT, nullptr, 0,
                        buf.data(), static_cast<DWORD>(buf.size()),
                        &bytes_returned, nullptr) == FALSE) {
    *error_out = "FSCTL_GET_REPARSE_POINT failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const size_t path_buf_off =
      offsetof(MountPointReparseBufferLayout, PathBuffer);
  if (bytes_returned < path_buf_off) {
    *error_out = "FSCTL_GET_REPARSE_POINT returned truncated header";
    return false;
  }
  const auto *rp =
      reinterpret_cast<const MountPointReparseBufferLayout *>(buf.data());
  if (rp->ReparseTag != IO_REPARSE_TAG_MOUNT_POINT) {
    *error_out = "Unexpected reparse tag";
    return false;
  }
  const size_t start = path_buf_off + rp->SubstituteNameOffset;
  if (start + rp->SubstituteNameLength > bytes_returned ||
      (rp->SubstituteNameLength % sizeof(WCHAR)) != 0) {
    *error_out = "SubstituteName bounds invalid";
    return false;
  }
  target_out->assign(reinterpret_cast<const WCHAR *>(buf.data() + start),
                     rp->SubstituteNameLength / sizeof(WCHAR));
  return true;
}

void DeleteNtfsDirectoryJunctionBestEffort(const std::wstring &junction_dir) {
  fstest::core::UniqueHandle dir_handle(::CreateFileW(
      junction_dir.c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr));
  if (!dir_handle.valid()) {
    return;
  }
  REPARSE_GUID_DATA_BUFFER del_req{};
  del_req.ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
  DWORD bytes_returned = 0;
  ::DeviceIoControl(dir_handle.get(), FSCTL_DELETE_REPARSE_POINT, &del_req,
                    REPARSE_GUID_DATA_BUFFER_HEADER_SIZE, nullptr, 0,
                    &bytes_returned, nullptr);
}

bool QueryMountMgrAutoMount(HANDLE mgr_handle, bool *enabled_out,
                            std::string *error_out) {
  // MOUNTMGR_QUERY_AUTO_MOUNT wraps MOUNTMGR_AUTO_MOUNT_STATE (4-byte enum).
  DWORD state = 0;
  static_assert(sizeof(state) == 4u, "MOUNTMGR_AUTO_MOUNT_STATE is 4 bytes");
  DWORD bytes_returned = 0;
  if (::DeviceIoControl(mgr_handle, kIoctlMountMgrQueryAutoMount, nullptr, 0,
                        &state, sizeof(state), &bytes_returned,
                        nullptr) == FALSE) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_AUTO_MOUNT failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (bytes_returned != sizeof(state)) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_AUTO_MOUNT returned " +
                 std::to_string(bytes_returned) + " bytes, expected 4";
    return false;
  }
  *enabled_out = (state != 0u);
  return true;
}

bool SetMountMgrAutoMount(HANDLE mgr_handle, bool enabled,
                          std::string *error_out) {
  // MOUNTMGR_SET_AUTO_MOUNT wraps MOUNTMGR_AUTO_MOUNT_STATE (4-byte enum).
  DWORD state = enabled ? 1u : 0u;
  static_assert(sizeof(state) == 4u, "MOUNTMGR_AUTO_MOUNT_STATE is 4 bytes");
  DWORD bytes_returned = 0;
  if (::DeviceIoControl(mgr_handle, kIoctlMountMgrSetAutoMount, &state,
                        sizeof(state), nullptr, 0, &bytes_returned,
                        nullptr) == FALSE) {
    *error_out = "IOCTL_MOUNTMGR_SET_AUTO_MOUNT failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

struct ScopedDriverInfoRelease {
  EVENT_DRIVER_INFO info{};
  std::wstring mount_point;
  DWORD timeout_ms = 0;
  bool active = false;

  void ReleaseNow() {
    if (!active) {
      return;
    }
    active = false;
    ReleaseDeviceByDriverInfo(info, timeout_ms);
    if (!mount_point.empty()) {
      WaitUntilMountAbsent(mount_point, timeout_ms);
    }
  }

  ~ScopedDriverInfoRelease() { ReleaseNow(); }
};

TEST(IoctlSecurityAndBoundsSuite, DirectoryReparseMountEnforcesCallerDacl) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot readonly_slot;
  MountSlot writable_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&readonly_slot, &error)) << error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&writable_slot, &error)) << error;
  SlotAbandonGuard readonly_guard(&readonly_slot);
  SlotAbandonGuard writable_guard(&writable_slot);

  // Omit SY Full Access so a filtered token under LocalSystem is also denied.
  ASSERT_TRUE(ApplySddlDaclToPath(readonly_slot.mount_point(),
                                  L"D:P(A;;FA;;;BA)(A;;FR;;;WD)", &error))
      << error;
  ASSERT_TRUE(ApplySddlDaclToPath(writable_slot.mount_point(),
                                  L"D:P(A;;FA;;;BA)(A;;FA;;;SY)(A;;FA;;;WD)",
                                  &error))
      << error;

  fstest::core::UniqueHandle filtered;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto preopen =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  const std::wstring readonly_mp = readonly_slot.mount_point();
  RunImpersonatedCheck(
      "filtered_admin_readonly_dir_reparse", filtered.get(),
      /*is_primary=*/true, timeout_ms,
      [preopen, readonly_mp, timeout_ms](std::string *detail_out) {
        RawEventStartParams params;
        params.mount_point = readonly_mp;
        params.flags = DOKAN_EVENT_MOUNT_MANAGER;
        EVENT_DRIVER_INFO info{};
        const FsctlOutcome out = SendPackedEventStart(
            preopen->get(), PackEventStart(params), &info, timeout_ms);
        if (out.ok() && info.Status == DOKAN_MOUNTED) {
          ReleaseDeviceByDriverInfo(info, timeout_ms);
          WaitUntilMountAbsent(readonly_mp, timeout_ms);
        }
        if (out.timed_out || !out.ok() || info.Status != DOKAN_START_FAILED ||
            (info.Flags & DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED) == 0 ||
            (info.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED) == 0) {
          *detail_out =
              "Expected DOKAN_START_FAILED with "
              "SET_REPARSE_POINT_FAILED, got timed_out=" +
              std::to_string(out.timed_out ? 1 : 0) +
              " nt=" + fstest::core::FormatNtStatus(out.status) +
              " status=" + std::to_string(info.Status) +
              " flags=" + std::to_string(info.Flags);
          return false;
        }
        return true;
      });
  const DWORD ro_attrs = ::GetFileAttributesW(readonly_mp.c_str());
  ASSERT_NE(ro_attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(ro_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);

  const std::wstring writable_mp = writable_slot.mount_point();
  RunImpersonatedCheck(
      "filtered_admin_writable_dir_reparse", filtered.get(),
      /*is_primary=*/true, timeout_ms,
      [preopen, writable_mp, timeout_ms](std::string *detail_out) {
        RawEventStartParams params;
        params.mount_point = writable_mp;
        params.flags = DOKAN_EVENT_MOUNT_MANAGER;
        EVENT_DRIVER_INFO info{};
        const FsctlOutcome out = SendPackedEventStart(
            preopen->get(), PackEventStart(params), &info, timeout_ms);
        if (out.timed_out || !out.ok() || info.Status != DOKAN_MOUNTED) {
          *detail_out = "Expected DOKAN_MOUNTED on writable dir, got nt=" +
                        fstest::core::FormatNtStatus(out.status) +
                        " status=" + std::to_string(info.Status) +
                        " flags=" + std::to_string(info.Flags);
          return false;
        }
        const DWORD mounted_attrs = ::GetFileAttributesW(writable_mp.c_str());
        ReleaseDeviceByDriverInfo(info, timeout_ms);
        const bool absent = WaitUntilMountAbsent(writable_mp, timeout_ms);
        if (mounted_attrs == INVALID_FILE_ATTRIBUTES ||
            (mounted_attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
          *detail_out = "Writable directory mount missing reparse attribute";
          return false;
        }
        if (!absent) {
          *detail_out = "Failed to release writable directory mount cleanly";
          return false;
        }
        return true;
      });
  const DWORD post_attrs = ::GetFileAttributesW(writable_mp.c_str());
  ASSERT_NE(post_attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(post_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);

  readonly_guard.Disarm();
  writable_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     DirectoryReparseMountRollbackPreservesPreExistingJunction) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot junction_slot;
  MountSlot target_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&junction_slot, &error)) << error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&target_slot, &error)) << error;
  SlotAbandonGuard junction_guard(&junction_slot);
  SlotAbandonGuard target_guard(&target_slot);

  const std::wstring target_nt = L"\\??\\" + target_slot.mount_point();
  ASSERT_TRUE(
      SetNtfsDirectoryJunction(junction_slot.mount_point(), target_nt, &error))
      << error;
  struct JunctionCleanupGuard {
    std::wstring path;
    ~JunctionCleanupGuard() { DeleteNtfsDirectoryJunctionBestEffort(path); }
  } cleanup_guard{junction_slot.mount_point()};

  std::wstring initial_target;
  ASSERT_TRUE(ReadNtfsJunctionSubstituteName(junction_slot.mount_point(),
                                             &initial_target, &error))
      << error;
  ASSERT_EQ(initial_target, target_nt);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  RawEventStartParams params;
  params.mount_point = junction_slot.mount_point();
  params.flags = DOKAN_EVENT_MOUNT_MANAGER;
  params.requested_features = DOKAN_FEATURE_OPTIONAL_FSCTLS;
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome out = SendPackedEventStart(
      global.value->get(), PackEventStart(params), &info, timeout_ms);
  if (out.ok() && info.Status == DOKAN_MOUNTED) {
    ReleaseDeviceByDriverInfo(info, timeout_ms);
    ASSERT_TRUE(WaitUntilMountAbsent(junction_slot.mount_point(), timeout_ms));
  }
  ASSERT_FALSE(out.timed_out);
  ASSERT_EQ(out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(out.status);
  ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_START_FAILED));
  EXPECT_NE(info.Flags & DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED, 0u);
  EXPECT_NE(info.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED, 0u);
  EXPECT_FALSE(fstest::nt::NtSuccess(info.DetailStatus))
      << fstest::core::FormatNtStatus(info.DetailStatus);

  // Pre-existing junction must remain intact with its original target.
  const DWORD attrs = ::GetFileAttributesW(junction_slot.mount_point().c_str());
  ASSERT_NE(attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_NE(attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  std::wstring after_target;
  ASSERT_TRUE(ReadNtfsJunctionSubstituteName(junction_slot.mount_point(),
                                             &after_target, &error))
      << error;
  EXPECT_EQ(after_target, target_nt);

  junction_guard.Disarm();
  target_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     DirectoryReparseTeardownSkipsRetargetedJunction) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot mount_slot;
  MountSlot alt_target_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&mount_slot, &error)) << error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&alt_target_slot, &error)) << error;
  SlotAbandonGuard mount_guard(&mount_slot);
  SlotAbandonGuard alt_guard(&alt_target_slot);

  struct JunctionCleanupGuard {
    std::wstring path;
    ~JunctionCleanupGuard() { DeleteNtfsDirectoryJunctionBestEffort(path); }
  } cleanup_guard{mount_slot.mount_point()};

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  RawEventStartParams params;
  params.mount_point = mount_slot.mount_point();
  params.flags = DOKAN_EVENT_MOUNT_MANAGER;
  ScopedDriverInfoRelease mount_release{
      {}, mount_slot.mount_point(), timeout_ms, false};
  const FsctlOutcome out =
      SendPackedEventStart(global.value->get(), PackEventStart(params),
                           &mount_release.info, timeout_ms);
  ASSERT_FALSE(out.timed_out);
  ASSERT_EQ(out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(out.status);
  if (mount_release.info.Status == DOKAN_MOUNTED) {
    mount_release.active = true;
  }
  ASSERT_EQ(mount_release.info.Status, static_cast<ULONG>(DOKAN_MOUNTED));

  // Retarget the mounted directory junction in-place to a different directory;
  // teardown must verify target ownership and skip deleting the swapped target.
  const std::wstring alt_nt = L"\\??\\" + alt_target_slot.mount_point();
  ASSERT_TRUE(
      SetNtfsDirectoryJunction(mount_slot.mount_point(), alt_nt, &error))
      << error;

  mount_release.ReleaseNow();
  ASSERT_TRUE(WaitUntilMountAbsent(mount_slot.mount_point(), timeout_ms));

  const DWORD attrs = ::GetFileAttributesW(mount_slot.mount_point().c_str());
  ASSERT_NE(attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_NE(attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  std::wstring after_target;
  ASSERT_TRUE(ReadNtfsJunctionSubstituteName(mount_slot.mount_point(),
                                             &after_target, &error))
      << error;
  EXPECT_EQ(after_target, alt_nt);

  // Also verify teardown succeeds cleanly if the reparse point was already
  // deleted before unmount (STATUS_NOT_A_REPARSE_POINT path).
  DeleteNtfsDirectoryJunctionBestEffort(mount_slot.mount_point());
  ScopedDriverInfoRelease second_release{
      {}, mount_slot.mount_point(), timeout_ms, false};
  const FsctlOutcome out2 =
      SendPackedEventStart(global.value->get(), PackEventStart(params),
                           &second_release.info, timeout_ms);
  ASSERT_FALSE(out2.timed_out);
  ASSERT_EQ(out2.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(out2.status);
  if (second_release.info.Status == DOKAN_MOUNTED) {
    second_release.active = true;
  }
  ASSERT_EQ(second_release.info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
  DeleteNtfsDirectoryJunctionBestEffort(mount_slot.mount_point());
  const DWORD pre_release_attrs =
      ::GetFileAttributesW(mount_slot.mount_point().c_str());
  ASSERT_NE(pre_release_attrs, INVALID_FILE_ATTRIBUTES);
  ASSERT_EQ(pre_release_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  second_release.ReleaseNow();
  ASSERT_TRUE(WaitUntilMountAbsent(mount_slot.mount_point(), timeout_ms));

  mount_guard.Disarm();
  alt_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     DirectoryReparseMountPreservesAutoMountAndRejectsEmptyMountPoint) {
  // Temporarily toggles machine-wide Mount Manager AutoMount (disposable VM
  // recommended) to guard the happy-path save/restore across directory mounts.
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  fstest::core::UniqueHandle mgr_handle(
      ::CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(mgr_handle.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  bool initial_auto_mount = true;
  std::string error;
  ASSERT_TRUE(
      QueryMountMgrAutoMount(mgr_handle.get(), &initial_auto_mount, &error))
      << error;
  struct AutoMountRestoreGuard {
    HANDLE handle;
    bool initial_state;
    bool restored = false;
    ~AutoMountRestoreGuard() {
      if (!restored) {
        std::string restore_err;
        if (!SetMountMgrAutoMount(handle, initial_state, &restore_err)) {
          ADD_FAILURE() << "AutoMount restore in guard failed: " << restore_err;
        }
      }
    }
  } restore_guard{mgr_handle.get(), initial_auto_mount};

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  for (const bool desired_state : {false, true}) {
    ASSERT_TRUE(SetMountMgrAutoMount(mgr_handle.get(), desired_state, &error))
        << error;
    MountSlot dir_slot;
    ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
    SlotAbandonGuard dir_guard(&dir_slot);

    RawEventStartParams params;
    params.mount_point = dir_slot.mount_point();
    params.flags = DOKAN_EVENT_MOUNT_MANAGER;
    ScopedDriverInfoRelease mount_release{
        {}, dir_slot.mount_point(), timeout_ms, false};
    const FsctlOutcome out =
        SendPackedEventStart(global.value->get(), PackEventStart(params),
                             &mount_release.info, timeout_ms);
    ASSERT_FALSE(out.timed_out);
    ASSERT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    if (mount_release.info.Status == DOKAN_MOUNTED) {
      mount_release.active = true;
    }
    ExpectEventDriverInfoHeader(mount_release.info,
                                static_cast<ULONG>(DOKAN_MOUNTED));

    bool observed_state = !desired_state;
    EXPECT_TRUE(
        QueryMountMgrAutoMount(mgr_handle.get(), &observed_state, &error))
        << error;
    EXPECT_EQ(observed_state, desired_state);

    mount_release.ReleaseNow();
    ASSERT_TRUE(WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms));
    dir_guard.Disarm();
  }

  // Restore AutoMount immediately after the directory subtest, then verify an
  // empty MountPoint with DOKAN_EVENT_MOUNT_MANAGER is rejected without
  // altering AutoMount before disarming the fallback restore guard.
  ASSERT_TRUE(
      SetMountMgrAutoMount(mgr_handle.get(), initial_auto_mount, &error))
      << error;
  bool verified_restored = !initial_auto_mount;
  ASSERT_TRUE(
      QueryMountMgrAutoMount(mgr_handle.get(), &verified_restored, &error))
      << error;
  ASSERT_EQ(verified_restored, initial_auto_mount);

  RawEventStartParams empty_params;
  empty_params.flags = DOKAN_EVENT_MOUNT_MANAGER;
  ExpectEventStartFailedInfo("empty_mp_mount_manager", global.value->get(),
                             PackEventStart(empty_params),
                             STATUS_INVALID_PARAMETER, timeout_ms);

  bool verified_final = !initial_auto_mount;
  ASSERT_TRUE(QueryMountMgrAutoMount(mgr_handle.get(), &verified_final, &error))
      << error;
  ASSERT_EQ(verified_final, initial_auto_mount);
  restore_guard.restored = true;
}

std::vector<uint8_t> PackGlobalReleaseName(const wchar_t *chars,
                                           size_t char_count) {
  const USHORT byte_len = static_cast<USHORT>(char_count * sizeof(WCHAR));
  const USHORT max_len =
      static_cast<USHORT>(byte_len + static_cast<USHORT>(sizeof(WCHAR)));
  std::vector<uint8_t> buf(
      FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) + max_len, 0);
  auto *str = reinterpret_cast<PDOKAN_UNICODE_STRING_INTERMEDIATE>(buf.data());
  str->Length = byte_len;
  str->MaximumLength = max_len;
  if (byte_len > 0) {
    std::memcpy(str->Buffer, chars, byte_len);
  }
  return buf;
}

bool MountPointListContains(const std::vector<uint8_t> &raw, ULONG bytes,
                            const std::wstring &expected_dos_mount) {
  ULONG offset = 0;
  while (offset + sizeof(EVENT_MOUNT_POINT_INFO) <= bytes) {
    const auto *entry =
        reinterpret_cast<const EVENT_MOUNT_POINT_INFO *>(raw.data() + offset);
    if (entry->StructSize < sizeof(EVENT_MOUNT_POINT_INFO) ||
        entry->StructSize > bytes - offset) {
      break;
    }
    if (entry->MountPointLength > 0 &&
        (entry->MountPointLength % sizeof(WCHAR)) == 0 &&
        entry->MountPointOffset >= entry->StructSize &&
        entry->MountPointOffset <= bytes - offset &&
        entry->MountPointLength <= bytes - offset - entry->MountPointOffset) {
      const auto *mp = reinterpret_cast<const wchar_t *>(
          raw.data() + offset + entry->MountPointOffset);
      std::wstring current(mp, entry->MountPointLength / sizeof(WCHAR));
      if (::_wcsicmp(current.c_str(), expected_dos_mount.c_str()) == 0) {
        return true;
      }
    }
    if (entry->NextEntryOffset == 0 ||
        entry->NextEntryOffset > bytes - offset) {
      break;
    }
    offset += entry->NextEntryOffset;
  }
  return false;
}

bool HasGlobalSymbolicLinkTarget(const std::wstring &dos_name,
                                 const std::wstring &expected_target,
                                 std::string *error_out) {
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(L"\\GLOBAL??", &entries, error_out)) {
    return false;
  }
  const std::wstring expected_entry = dos_name + L" -> " + expected_target;
  for (const auto &entry : entries) {
    if (::_wcsicmp(entry.c_str(), expected_entry.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

bool CheckGlobalSymbolicLinkAbsent(const std::wstring &dos_name,
                                   std::string *error_out) {
  error_out->clear();
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(L"\\GLOBAL??", &entries, error_out)) {
    return false;
  }
  const std::wstring prefix = dos_name + L" -> ";
  for (const auto &entry : entries) {
    if (::_wcsicmp(entry.c_str(), dos_name.c_str()) == 0 ||
        (entry.size() >= prefix.size() &&
         ::_wcsnicmp(entry.c_str(), prefix.c_str(), prefix.size()) == 0)) {
      *error_out = "unexpected entry: " + fstest::core::WideToUtf8(entry);
      return false;
    }
  }
  return true;
}

bool RunSession0ScheduledTaskHelper(const std::string &principal_sid,
                                    const std::wstring &task_tag,
                                    const std::wstring &helper_mode,
                                    const std::wstring &extra_args,
                                    DWORD timeout_ms, std::string *detail_out);

bool DeleteVerifiedGlobalNtSymbolicLink(const std::wstring &dos_name,
                                        const std::wstring &expected_target,
                                        bool ok_if_absent,
                                        std::string *error_out) {
  using NtOpenSymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, fstest::nt::ObjectAttributes *);
  using NtQuerySymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(HANDLE, fstest::nt::UnicodeString *, PULONG);
  using NtMakeTemporaryObjectFn = NTSTATUS(NTAPI *)(HANDLE);
  constexpr ACCESS_MASK kSymbolicLinkQuery = 0x0001u;

  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    *error_out = "GetModuleHandleW(ntdll.dll) failed";
    return false;
  }
  const FARPROC open_raw = ::GetProcAddress(ntdll, "NtOpenSymbolicLinkObject");
  const FARPROC query_raw =
      ::GetProcAddress(ntdll, "NtQuerySymbolicLinkObject");
  const FARPROC temp_raw = ::GetProcAddress(ntdll, "NtMakeTemporaryObject");
  if (open_raw == nullptr || query_raw == nullptr || temp_raw == nullptr) {
    *error_out = "Failed to resolve Nt*SymbolicLinkObject APIs";
    return false;
  }
  NtOpenSymbolicLinkObjectFn open_fn = nullptr;
  NtQuerySymbolicLinkObjectFn query_fn = nullptr;
  NtMakeTemporaryObjectFn temp_fn = nullptr;
  static_assert(sizeof(open_fn) == sizeof(FARPROC));
  static_assert(sizeof(query_fn) == sizeof(FARPROC));
  static_assert(sizeof(temp_fn) == sizeof(FARPROC));
  std::memcpy(&open_fn, &open_raw, sizeof(open_fn));
  std::memcpy(&query_fn, &query_raw, sizeof(query_fn));
  std::memcpy(&temp_fn, &temp_raw, sizeof(temp_fn));

  std::wstring nt_name = L"\\GLOBAL??\\" + dos_name;
  fstest::nt::UnicodeString us =
      fstest::nt::MakeUnicodeString(nt_name.data(), nt_name.size());
  fstest::nt::ObjectAttributes oa{};
  oa.object_name = &us;
  oa.attributes = fstest::nt::kObjCaseInsensitive;
  HANDLE raw_handle = nullptr;
  const NTSTATUS open_st =
      open_fn(&raw_handle, kSymbolicLinkQuery | DELETE, &oa);
  if (open_st == STATUS_OBJECT_NAME_NOT_FOUND) {
    if (ok_if_absent) {
      return true;
    }
    *error_out =
        "NtOpenSymbolicLinkObject returned STATUS_OBJECT_NAME_NOT_FOUND";
    return false;
  }
  if (!fstest::nt::NtSuccess(open_st)) {
    *error_out = "NtOpenSymbolicLinkObject failed: " +
                 fstest::core::FormatNtStatus(open_st);
    return false;
  }
  fstest::core::UniqueHandle handle(raw_handle);

  std::vector<wchar_t> target_buf(512, L'\0');
  fstest::nt::UnicodeString link_target{};
  link_target.length = 0;
  link_target.maximum_length =
      static_cast<USHORT>(target_buf.size() * sizeof(wchar_t));
  link_target.buffer = target_buf.data();
  const NTSTATUS query_st = query_fn(handle.get(), &link_target, nullptr);
  if (!fstest::nt::NtSuccess(query_st)) {
    *error_out = "NtQuerySymbolicLinkObject failed: " +
                 fstest::core::FormatNtStatus(query_st);
    return false;
  }
  std::wstring actual_target(link_target.buffer,
                             link_target.length / sizeof(wchar_t));
  if (::_wcsicmp(actual_target.c_str(), expected_target.c_str()) != 0) {
    *error_out = "Target mismatch on \\GLOBAL??\\" +
                 fstest::core::WideToUtf8(dos_name) + ": actual='" +
                 fstest::core::WideToUtf8(actual_target) + "' expected='" +
                 fstest::core::WideToUtf8(expected_target) + "'";
    return false;
  }

  const NTSTATUS temp_st = temp_fn(handle.get());
  if (!fstest::nt::NtSuccess(temp_st)) {
    *error_out = "NtMakeTemporaryObject failed: " +
                 fstest::core::FormatNtStatus(temp_st);
    return false;
  }
  return true;
}

bool IsCurrentProcessLocalSystem() {
  BYTE sid_buf[SECURITY_MAX_SID_SIZE] = {};
  DWORD sid_size = sizeof(sid_buf);
  if (::CreateWellKnownSid(WinLocalSystemSid, nullptr, sid_buf, &sid_size) ==
      FALSE) {
    return false;
  }
  BOOL is_member = FALSE;
  if (::CheckTokenMembership(nullptr, sid_buf, &is_member) == FALSE) {
    return false;
  }
  return is_member != FALSE;
}

bool CreatePermanentGlobalDosLink(const std::wstring &dos_name,
                                  const std::wstring &target, DWORD timeout_ms,
                                  std::string *error_out) {
  if (IsCurrentProcessLocalSystem()) {
    if (::DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM,
                           dos_name.c_str(), target.c_str()) == FALSE) {
      *error_out = "DefineDosDeviceW failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    return HasGlobalSymbolicLinkTarget(dos_name, target, error_out);
  }
  const std::wstring args = L"--dos-name=" + dos_name + L" --target=" + target;
  if (!RunSession0ScheduledTaskHelper("S-1-5-18", L"mklink",
                                      L"create-global-symlink", args,
                                      timeout_ms, error_out)) {
    return false;
  }
  return HasGlobalSymbolicLinkTarget(dos_name, target, error_out);
}

struct ScopedGlobalDosLink {
  std::wstring dos_name;
  std::wstring expected_target;
  bool active = false;
  ~ScopedGlobalDosLink() {
    std::string err;
    if (!RemoveNow(&err)) {
      ADD_FAILURE() << "Failed to clean up \\GLOBAL??\\"
                    << fstest::core::WideToUtf8(dos_name) << ": " << err;
    }
  }
  bool RemoveNow(std::string *error_out) {
    if (!active) {
      return true;
    }
    if (!DeleteVerifiedGlobalNtSymbolicLink(dos_name, expected_target,
                                            /*ok_if_absent=*/true, error_out)) {
      return false;
    }
    active = false;
    return true;
  }
};

bool CreateNonAdminImpersonateToken(fstest::core::UniqueHandle *token_out,
                                    std::string *error_out,
                                    const DWORD *target_session_id = nullptr,
                                    bool keep_change_notify = false) {
  fstest::core::UniqueHandle base;
  if (!::OpenProcessToken(::GetCurrentProcess(),
                          TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                              TOKEN_ADJUST_PRIVILEGES | TOKEN_ADJUST_SESSIONID,
                          base.put())) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  HANDLE source_token = base.get();
  fstest::core::UniqueHandle session_dup;
  if (target_session_id != nullptr) {
    if (!::DuplicateTokenEx(base.get(),
                            TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE |
                                TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES |
                                TOKEN_ADJUST_SESSIONID | TOKEN_ADJUST_DEFAULT,
                            nullptr, SecurityImpersonation, TokenPrimary,
                            session_dup.put())) {
      *error_out = "DuplicateTokenEx(session_dup) failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    DWORD sid_val = *target_session_id;
    if (!::SetTokenInformation(session_dup.get(), TokenSessionId, &sid_val,
                               sizeof(sid_val))) {
      *error_out = "SetTokenInformation(session_dup, TokenSessionId) failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    source_token = session_dup.get();
  }
  LUID imp_luid{};
  if (!::LookupPrivilegeValueW(nullptr, SE_IMPERSONATE_NAME, &imp_luid)) {
    *error_out = "LookupPrivilegeValueW(SeImpersonatePrivilege) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  LUID change_notify_luid{};
  if (keep_change_notify &&
      !::LookupPrivilegeValueW(nullptr, SE_CHANGE_NOTIFY_NAME,
                               &change_notify_luid)) {
    *error_out = "LookupPrivilegeValueW(SeChangeNotifyPrivilege) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  DWORD priv_size = 0;
  ::GetTokenInformation(source_token, TokenPrivileges, nullptr, 0, &priv_size);
  if (priv_size == 0) {
    *error_out = "GetTokenInformation(TokenPrivileges) size failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::vector<BYTE> priv_buf(priv_size, 0);
  if (!::GetTokenInformation(source_token, TokenPrivileges, priv_buf.data(),
                             priv_size, &priv_size)) {
    *error_out = "GetTokenInformation(TokenPrivileges) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const auto *privs =
      reinterpret_cast<const TOKEN_PRIVILEGES *>(priv_buf.data());
  std::vector<LUID_AND_ATTRIBUTES> to_delete;
  for (DWORD i = 0; i < privs->PrivilegeCount; ++i) {
    const LUID &cur = privs->Privileges[i].Luid;
    const bool keep =
        LuidEqual(cur, imp_luid) ||
        (keep_change_notify && LuidEqual(cur, change_notify_luid));
    if (!keep) {
      to_delete.push_back({cur, 0});
    }
  }
  BYTE admin_sid_buf[SECURITY_MAX_SID_SIZE] = {};
  DWORD sid_size = sizeof(admin_sid_buf);
  if (!::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid_buf,
                            &sid_size)) {
    *error_out = "CreateWellKnownSid(Administrators) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  SID_AND_ATTRIBUTES deny_sids[1] = {{admin_sid_buf, 0}};
  HANDLE restricted_raw = nullptr;
  if (!::CreateRestrictedToken(source_token, /*Flags=*/0, /*DisableSidCount=*/1,
                               deny_sids, static_cast<DWORD>(to_delete.size()),
                               to_delete.empty() ? nullptr : to_delete.data(),
                               /*RestrictedSidCount=*/0, nullptr,
                               &restricted_raw)) {
    *error_out = "CreateRestrictedToken(non-admin SeImpersonate) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle restricted(restricted_raw);
  TOKEN_PRIVILEGES enable_imp{};
  enable_imp.PrivilegeCount = 1;
  enable_imp.Privileges[0].Luid = imp_luid;
  enable_imp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  if (::AdjustTokenPrivileges(restricted.get(), FALSE, &enable_imp,
                              sizeof(enable_imp), nullptr, nullptr) == FALSE ||
      ::GetLastError() != ERROR_SUCCESS) {
    *error_out = "AdjustTokenPrivileges(SeImpersonatePrivilege) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *token_out = std::move(restricted);
  return true;
}

TEST(IoctlSecurityAndBoundsSuite,
     GlobalEventReleaseRejectsMalformedNamesAndAllowsValidRelease) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  auto fs = ControllableFs::Create(L"ReleaseNormVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::array<const wchar_t *, 8> malformed_names = {{
      L"1:",
      L"ab",
      L"Z/",
      L"Z:a",
      L"XYZ",
      L"Global\\C:",
      L"\\Device\\X",
      L"C:\\..\\foo",
  }};
  for (const wchar_t *bad : malformed_names) {
    SCOPED_TRACE(fstest::core::WideToUtf8(bad));
    const std::vector<uint8_t> buf =
        PackGlobalReleaseName(bad, std::wcslen(bad));
    const FsctlOutcome out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_RELEASE, buf.data(),
        static_cast<ULONG>(buf.size()), nullptr, 0, timeout_ms);
    EXPECT_FALSE(out.timed_out);
    EXPECT_EQ(out.status, STATUS_BUFFER_OVERFLOW)
        << fstest::core::FormatNtStatus(out.status);
  }

  const wchar_t emb_nul[] = {mount.mount_point()[0], L'\0', L':'};
  const std::vector<uint8_t> nul_buf = PackGlobalReleaseName(emb_nul, 3);
  const FsctlOutcome nul_out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, nul_buf.data(),
      static_cast<ULONG>(nul_buf.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(nul_out.timed_out);
  EXPECT_EQ(nul_out.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(nul_out.status);
  EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &error))
      << error;

  // Valid lowercase bare drive letter releases the active drive mount.
  const wchar_t lower_letter =
      static_cast<wchar_t>(std::towlower(mount.mount_point()[0]));
  const std::vector<uint8_t> valid_drv =
      PackGlobalReleaseName(&lower_letter, 1);
  const FsctlOutcome rel_drv = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, valid_drv.data(),
      static_cast<ULONG>(valid_drv.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(rel_drv.timed_out);
  EXPECT_EQ(rel_drv.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rel_drv.status);
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // Valid directory release parity.
  MountSlot dir_slot;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);
  RawEventStartParams dir_params;
  dir_params.mount_point = dir_slot.mount_point();
  dir_params.flags = DOKAN_EVENT_MOUNT_MANAGER;
  ScopedDriverInfoRelease dir_release{
      {}, dir_slot.mount_point(), timeout_ms, false};
  const FsctlOutcome start_out =
      SendPackedEventStart(global.value->get(), PackEventStart(dir_params),
                           &dir_release.info, timeout_ms);
  ASSERT_FALSE(start_out.timed_out);
  ASSERT_EQ(start_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(start_out.status);
  if (dir_release.info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    dir_release.active = true;
  }
  ASSERT_EQ(dir_release.info.Status, static_cast<ULONG>(DOKAN_MOUNTED));

  const std::vector<uint8_t> valid_dir = PackGlobalReleaseName(
      dir_slot.mount_point().c_str(), dir_slot.mount_point().size());
  const FsctlOutcome rel_dir = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_RELEASE, valid_dir.data(),
      static_cast<ULONG>(valid_dir.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(rel_dir.timed_out);
  EXPECT_EQ(rel_dir.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rel_dir.status);
  ASSERT_TRUE(WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms));
  dir_release.active = false;
  dir_guard.Disarm();
}

void VerifyLegacyGlobalCleanAndRetargetedTeardown(HANDLE global_handle,
                                                  DWORD timeout_ms) {
  constexpr wchar_t kSentinelTarget[] = L"\\Device\\Null";

  // Subcase A: Clean legacy global drive mount creates \GLOBAL??\<X>: pointing
  // to the Dokan disk device and removes it completely on release.
  {
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";

    RawEventStartParams params;
    params.mount_point = slot.mount_point();
    params.flags = 0ULL;
    ScopedDriverInfoRelease mount_release{
        {}, slot.mount_point(), timeout_ms, false};
    const FsctlOutcome out = SendPackedEventStart(
        global_handle, PackEventStart(params), &mount_release.info, timeout_ms);
    ASSERT_FALSE(out.timed_out);
    ASSERT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    if (mount_release.info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      mount_release.active = true;
    }
    ASSERT_EQ(mount_release.info.Status, static_cast<ULONG>(DOKAN_MOUNTED));

    const std::wstring disk_nt =
        KernelDeviceToNtPath(ExtractDriverDeviceName(mount_release.info));
    EXPECT_TRUE(HasGlobalSymbolicLinkTarget(dos_name, disk_nt, &error))
        << "Expected \\GLOBAL??\\" << fstest::core::WideToUtf8(dos_name)
        << " -> " << fstest::core::WideToUtf8(disk_nt) << " err=" << error;

    mount_release.ReleaseNow();
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error))
        << "Legacy global symlink survived clean release or enumeration "
           "failed: "
        << error;
    slot_guard.Disarm();
  }

  // Subcase B: When MountPointLinkCreated is TRUE and \GLOBAL??\<X>: is
  // retargeted before teardown, DeleteVerifiedSymbolicLink preserves the
  // retargeted link instead of deleting an unrelated target.
  {
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";

    RawEventStartParams params;
    params.mount_point = slot.mount_point();
    params.flags = 0ULL;
    ScopedDriverInfoRelease mount_release{
        {}, slot.mount_point(), timeout_ms, false};
    const FsctlOutcome out = SendPackedEventStart(
        global_handle, PackEventStart(params), &mount_release.info, timeout_ms);
    ASSERT_FALSE(out.timed_out);
    ASSERT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    if (mount_release.info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      mount_release.active = true;
    }
    ASSERT_EQ(mount_release.info.Status, static_cast<ULONG>(DOKAN_MOUNTED));

    const std::wstring disk_nt =
        KernelDeviceToNtPath(ExtractDriverDeviceName(mount_release.info));
    ASSERT_TRUE(HasGlobalSymbolicLinkTarget(dos_name, disk_nt, &error))
        << error;
    ASSERT_TRUE(DeleteVerifiedGlobalNtSymbolicLink(
        dos_name, disk_nt, /*ok_if_absent=*/false, &error))
        << error;
    // Arm target-verified cleanup guard before creation so partial failures
    // (e.g., helper result-file error or verification failure) still remove our
    // sentinel without touching unrelated targets.
    ScopedGlobalDosLink sentinel_guard{dos_name, kSentinelTarget, true};
    ASSERT_TRUE(CreatePermanentGlobalDosLink(dos_name, kSentinelTarget,
                                             timeout_ms, &error))
        << error;

    mount_release.ReleaseNow();
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    EXPECT_TRUE(HasGlobalSymbolicLinkTarget(dos_name, kSentinelTarget, &error))
        << "Retargeted \\GLOBAL?? symlink was deleted during teardown: "
        << error;
    EXPECT_TRUE(sentinel_guard.RemoveNow(&error)) << error;
    slot_guard.Disarm();
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     LegacyGlobalMountSymlinkOwnershipAndPrivilegeGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  // Part 1: Legacy non-MountManager global mount colliding with a pre-existing
  // disposable global drive symlink fails with DOKAN_START_FAILED +
  // DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED and preserves the symlink.
  {
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";
    constexpr wchar_t kSentinelTarget[] = L"\\Device\\Null";
    ScopedGlobalDosLink link_guard{dos_name, kSentinelTarget, true};
    ASSERT_TRUE(CreatePermanentGlobalDosLink(dos_name, kSentinelTarget,
                                             timeout_ms, &error))
        << "Sentinel symlink was not created in \\GLOBAL??: " << error;

    RawEventStartParams params;
    params.mount_point = slot.mount_point();
    params.flags = 0ULL;
    params.requested_features = DOKAN_FEATURE_OPTIONAL_FSCTLS;
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome out = SendPackedEventStart(
        global.value->get(), PackEventStart(params), &info, timeout_ms);
    ASSERT_FALSE(out.timed_out);
    ASSERT_EQ(out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(out.status);
    ExpectEventDriverInfoHeader(info, static_cast<ULONG>(DOKAN_START_FAILED));
    EXPECT_NE(info.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED, 0u);
    EXPECT_FALSE(fstest::nt::NtSuccess(info.DetailStatus))
        << fstest::core::FormatNtStatus(info.DetailStatus);
    if (info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      ReleaseDeviceByDriverInfo(info, timeout_ms);
    }
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));

    EXPECT_TRUE(HasGlobalSymbolicLinkTarget(dos_name, kSentinelTarget, &error))
        << "Pre-existing \\GLOBAL?? sentinel symlink was lost or altered: "
        << error;
    slot_guard.Disarm();
  }

  ASSERT_NO_FATAL_FAILURE(VerifyLegacyGlobalCleanAndRetargetedTeardown(
      global.value->get(), timeout_ms));

  // Part 2: Non-privileged (filtered-admin) callers are rejected with
  // STATUS_ACCESS_DENIED for global legacy mounts (flags = 0), while
  // DOKAN_EVENT_CURRENT_SESSION continues to succeed.
  {
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    fstest::core::UniqueHandle filtered;
    ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;
    auto attr_global =
        OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    ASSERT_TRUE(attr_global.ok())
        << fstest::core::FormatWin32Error(attr_global.error);
    auto preopen = std::make_shared<fstest::core::UniqueHandle>(
        std::move(*attr_global.value));
    const std::wstring mp = slot.mount_point();

    RunImpersonatedCheck(
        "filtered_admin_legacy_global_denied", filtered.get(),
        /*is_primary=*/true, timeout_ms,
        [preopen, mp, timeout_ms](std::string *detail_out) {
          RawEventStartParams params;
          params.mount_point = mp;
          params.flags = 0ULL;
          EVENT_DRIVER_INFO info{};
          const FsctlOutcome out = SendPackedEventStart(
              preopen->get(), PackEventStart(params), &info, timeout_ms);
          if (out.ok() && info.Status == DOKAN_MOUNTED) {
            ReleaseDeviceByDriverInfo(info, timeout_ms);
            WaitUntilMountAbsent(mp, timeout_ms);
          }
          if (out.timed_out || out.status != STATUS_ACCESS_DENIED) {
            *detail_out = "Expected STATUS_ACCESS_DENIED, got timed_out=" +
                          std::to_string(out.timed_out ? 1 : 0) +
                          " status=" + fstest::core::FormatNtStatus(out.status);
            return false;
          }
          return true;
        });

    RunImpersonatedCheck(
        "filtered_admin_current_session_allowed", filtered.get(),
        /*is_primary=*/true, timeout_ms,
        [preopen, mp, timeout_ms](std::string *detail_out) {
          RawEventStartParams params;
          params.mount_point = mp;
          params.flags = DOKAN_EVENT_CURRENT_SESSION;
          EVENT_DRIVER_INFO info{};
          const FsctlOutcome out = SendPackedEventStart(
              preopen->get(), PackEventStart(params), &info, timeout_ms);
          if (out.timed_out || !out.ok() || info.Status != DOKAN_MOUNTED) {
            *detail_out =
                "Expected DOKAN_MOUNTED for CURRENT_SESSION, got nt=" +
                fstest::core::FormatNtStatus(out.status) +
                " status=" + std::to_string(info.Status);
            return false;
          }
          ReleaseDeviceByDriverInfo(info, timeout_ms);
          if (!WaitUntilMountAbsent(mp, timeout_ms)) {
            *detail_out = "Failed to release CURRENT_SESSION mount cleanly";
            return false;
          }
          return true;
        });
    if (WaitUntilMountAbsent(mp, timeout_ms)) {
      slot_guard.Disarm();
    }
  }
}

void WriteHelperResultFile(const std::wstring &path, const std::string &line) {
  if (path.empty()) {
    return;
  }
  HANDLE file =
      ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return;
  }
  DWORD written = 0;
  ::WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written,
              nullptr);
  ::CloseHandle(file);
}

bool TryEnableCurrentProcessPrivilege(const wchar_t *privilege_name,
                                      TOKEN_PRIVILEGES *previous_out,
                                      bool *changed_out) {
  *changed_out = false;
  fstest::core::UniqueHandle token;
  if (!::OpenProcessToken(::GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, token.put())) {
    return false;
  }
  LUID luid{};
  if (!::LookupPrivilegeValueW(nullptr, privilege_name, &luid)) {
    return false;
  }
  TOKEN_PRIVILEGES req{};
  req.PrivilegeCount = 1;
  req.Privileges[0].Luid = luid;
  req.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  DWORD prev_len = sizeof(TOKEN_PRIVILEGES);
  if (!::AdjustTokenPrivileges(token.get(), FALSE, &req, sizeof(req),
                               previous_out, &prev_len) ||
      ::GetLastError() != ERROR_SUCCESS) {
    return false;
  }
  *changed_out = (previous_out->PrivilegeCount > 0);
  return true;
}

void RestoreCurrentProcessPrivilege(const TOKEN_PRIVILEGES &previous,
                                    bool changed) {
  if (!changed) {
    return;
  }
  fstest::core::UniqueHandle token;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES,
                         token.put())) {
    TOKEN_PRIVILEGES copy = previous;
    ::AdjustTokenPrivileges(token.get(), FALSE, &copy, sizeof(copy), nullptr,
                            nullptr);
  }
}

int RunMountPointListCheckHelper(const std::vector<std::wstring> &args) {
  std::wstring expect_present;
  std::wstring expect_absent;
  std::wstring result_file;
  std::wstring parent_session_str;
  if (!GetHelperArgValue(args, L"expect-present", &expect_present)) {
    return 10;
  }
  (void)GetHelperArgValue(args, L"expect-absent", &expect_absent);
  (void)GetHelperArgValue(args, L"result-file", &result_file);
  (void)GetHelperArgValue(args, L"expect-different-session",
                          &parent_session_str);
  const bool require_seimpersonate =
      std::find(args.begin(), args.end(), L"--require-seimpersonate") !=
      args.end();
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);

  auto finish = [&](int code, const std::string &msg) {
    if (code != 0) {
      std::fprintf(stderr, "[check-mountpoint-list] %s\n", msg.c_str());
    }
    WriteHelperResultFile(result_file,
                          (code == 0 ? "OK\n" : "ERR:" + msg + "\n"));
    return code;
  };

  if (require_seimpersonate) {
    TOKEN_PRIVILEGES prev{};
    bool changed = false;
    if (!TryEnableCurrentProcessPrivilege(SE_IMPERSONATE_NAME, &prev,
                                          &changed)) {
      return finish(15, "SeImpersonatePrivilege unavailable");
    }
  }
  if (!parent_session_str.empty()) {
    DWORD actual_session = 0;
    const DWORD parent_session = static_cast<DWORD>(
        std::wcstoul(parent_session_str.c_str(), nullptr, 10));
    if (!::ProcessIdToSessionId(::GetCurrentProcessId(), &actual_session) ||
        actual_session == parent_session) {
      return finish(16, "helper did not execute in a different session");
    }
  }

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  if (!global.ok()) {
    return finish(
        11, "open failed: " + fstest::core::FormatWin32Error(global.error));
  }
  std::vector<uint8_t> out_buf(32768, 0);
  const FsctlOutcome out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0,
      out_buf.data(), static_cast<ULONG>(out_buf.size()), timeout_ms);
  if (out.timed_out || !out.ok()) {
    return finish(12,
                  "fsctl failed: " + fstest::core::FormatNtStatus(out.status));
  }
  const ULONG bytes = static_cast<ULONG>(out.information);
  if (!MountPointListContains(out_buf, bytes, expect_present)) {
    return finish(13, "missing expected mount");
  }
  if (!expect_absent.empty() &&
      MountPointListContains(out_buf, bytes, expect_absent)) {
    return finish(14, "leaked other-session mount");
  }
  return finish(0, "ok");
}

const ScopedHelperRegistration kRegisterMountPointListCheck(
    L"check-mountpoint-list", &RunMountPointListCheckHelper);

void VerifyMountPointListInContext(HANDLE preopen, HANDLE token,
                                   const char *label,
                                   const std::wstring &expected_global,
                                   const std::wstring &expected_session,
                                   DWORD timeout_ms) {
  RunImpersonatedCheck(
      label, token, /*is_primary=*/true, timeout_ms,
      [preopen, expected_global, expected_session,
       timeout_ms](std::string *detail_out) {
        std::vector<uint8_t> out_buf(32768, 0);
        const FsctlOutcome out = SendFsctlBounded(
            preopen, FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0, out_buf.data(),
            static_cast<ULONG>(out_buf.size()), timeout_ms);
        if (out.timed_out || !out.ok()) {
          *detail_out = "FSCTL_EVENT_MOUNTPOINT_LIST failed: " +
                        fstest::core::FormatNtStatus(out.status);
          return false;
        }
        const ULONG bytes = static_cast<ULONG>(out.information);
        if (!MountPointListContains(out_buf, bytes, expected_global) ||
            !MountPointListContains(out_buf, bytes, expected_session)) {
          *detail_out = "Same-session non-admin missing expected mount entry";
          return false;
        }
        return true;
      });
}

int RunCreateGlobalSymlinkHelper(const std::vector<std::wstring> &args) {
  std::wstring dos_name;
  std::wstring target;
  std::wstring result_file;
  if (!GetHelperArgValue(args, L"dos-name", &dos_name) ||
      !GetHelperArgValue(args, L"target", &target)) {
    return 10;
  }
  (void)GetHelperArgValue(args, L"result-file", &result_file);
  if (::DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM,
                         dos_name.c_str(), target.c_str()) == FALSE) {
    const std::string msg = "DefineDosDeviceW failed: " +
                            fstest::core::FormatWin32Error(::GetLastError());
    WriteHelperResultFile(result_file, "ERR:" + msg + "\n");
    return 11;
  }
  WriteHelperResultFile(result_file, "OK\n");
  return 0;
}

const ScopedHelperRegistration kRegisterCreateGlobalSymlink(
    L"create-global-symlink", &RunCreateGlobalSymlinkHelper);

std::wstring EscapeXmlWide(const std::wstring &input) {
  std::wstring out;
  out.reserve(input.size());
  for (const wchar_t ch : input) {
    if (ch == L'&') {
      out += L"&amp;";
    } else if (ch == L'<') {
      out += L"&lt;";
    } else if (ch == L'>') {
      out += L"&gt;";
    } else if (ch == L'"') {
      out += L"&quot;";
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

bool WriteScheduledTaskXml(const std::wstring &xml_path,
                           const std::string &principal_sid,
                           const std::wstring &exe_path,
                           const std::wstring &arguments,
                           std::string *error_out) {
  std::wstring sid_wide(principal_sid.begin(), principal_sid.end());
  const std::wstring xml =
      L"\xFEFF<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
      L"<Task version=\"1.2\" "
      L"xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
      L"  <Triggers />\r\n"
      L"  <Principals>\r\n"
      L"    <Principal id=\"Author\">\r\n"
      L"      <UserId>" +
      EscapeXmlWide(sid_wide) +
      L"</UserId>\r\n"
      L"    </Principal>\r\n"
      L"  </Principals>\r\n"
      L"  <Settings>\r\n"
      L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
      L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
      L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
      L"    <ExecutionTimeLimit>PT5M</ExecutionTimeLimit>\r\n"
      L"    <Enabled>true</Enabled>\r\n"
      L"  </Settings>\r\n"
      L"  <Actions Context=\"Author\">\r\n"
      L"    <Exec>\r\n"
      L"      <Command>" +
      EscapeXmlWide(exe_path) +
      L"</Command>\r\n"
      L"      <Arguments>" +
      EscapeXmlWide(arguments) +
      L"</Arguments>\r\n"
      L"    </Exec>\r\n"
      L"  </Actions>\r\n"
      L"</Task>\r\n";
  HANDLE file =
      ::CreateFileW(xml_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    *error_out = "CreateFileW(task xml) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const DWORD byte_len = static_cast<DWORD>(xml.size() * sizeof(wchar_t));
  DWORD written = 0;
  const BOOL ok = ::WriteFile(file, xml.data(), byte_len, &written, nullptr);
  const DWORD err = ::GetLastError();
  ::CloseHandle(file);
  if (!ok || written != byte_len) {
    *error_out =
        "WriteFile(task xml) failed: " + fstest::core::FormatWin32Error(err);
    return false;
  }
  return true;
}

std::string WaitForHelperResultLine(const std::wstring &result_file,
                                    DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  std::string content;
  while (::GetTickCount64() < deadline) {
    HANDLE f = ::CreateFileW(result_file.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      char buf[512] = {};
      DWORD read = 0;
      if (::ReadFile(f, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
        content.assign(buf, read);
      }
      ::CloseHandle(f);
      if (content.find('\n') != std::string::npos) {
        break;
      }
    }
    ::Sleep(50);
  }
  return content;
}

bool RunSession0ScheduledTaskHelper(const std::string &principal_sid,
                                    const std::wstring &task_tag,
                                    const std::wstring &helper_mode,
                                    const std::wstring &extra_args,
                                    DWORD timeout_ms, std::string *detail_out) {
  wchar_t sys_dir[MAX_PATH] = {};
  const UINT sys_len =
      ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
  if (sys_len == 0 || sys_len >= std::size(sys_dir)) {
    *detail_out = "GetSystemDirectoryW failed";
    return false;
  }
  const std::wstring schtasks_exe =
      std::wstring(sys_dir, sys_len) + L"\\schtasks.exe";

  wchar_t exe_path[MAX_PATH] = {};
  const DWORD exe_len = ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  if (exe_len == 0 || exe_len >= MAX_PATH) {
    *detail_out = "GetModuleFileNameW failed";
    return false;
  }
  const bool drive_ok = sys_len >= 3 &&
                        ((sys_dir[0] >= L'A' && sys_dir[0] <= L'Z') ||
                         (sys_dir[0] >= L'a' && sys_dir[0] <= L'z')) &&
                        sys_dir[1] == L':' && sys_dir[2] == L'\\';
  if (!drive_ok) {
    *detail_out = "GetSystemDirectoryW returned unexpected drive prefix";
    return false;
  }
  const std::wstring base_dir = std::wstring(sys_dir, 3) + L"ProgramData";
  const std::wstring work_dir = base_dir + L"\\dokan_dt_" + task_tag + L"_" +
                                std::to_wstring(::GetCurrentProcessId()) +
                                L"_" + std::to_wstring(::GetTickCount64());

  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)", SDDL_REVISION_1, &sd,
          nullptr)) {
    *detail_out = "ConvertStringSecurityDescriptorToSecurityDescriptorW failed";
    return false;
  }
  SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
  const BOOL dir_ok = ::CreateDirectoryW(work_dir.c_str(), &sa);
  ::LocalFree(sd);
  if (!dir_ok) {
    *detail_out = "CreateDirectoryW failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const std::wstring result_file = work_dir + L"\\result.txt";
  const std::wstring xml_path = work_dir + L"\\task.xml";
  const std::wstring task_name = L"DokanDtCs_" + task_tag + L"_" +
                                 std::to_wstring(::GetCurrentProcessId());

  struct TaskCleanupGuard {
    std::wstring schtasks;
    std::wstring task;
    std::wstring xml;
    std::wstring file;
    std::wstring dir;
    DWORD timeout;
    ~TaskCleanupGuard() {
      DWORD ec = 0;
      std::string out;
      std::string err;
      RunConsoleCommand(schtasks,
                        L"\"schtasks.exe\" /End /TN \"" + task + L"\"", timeout,
                        &ec, &out, &err);
      RunConsoleCommand(schtasks,
                        L"\"schtasks.exe\" /Delete /TN \"" + task + L"\" /F",
                        timeout, &ec, &out, &err);
      ::DeleteFileW(xml.c_str());
      ::DeleteFileW(file.c_str());
      ::RemoveDirectoryW(dir.c_str());
    }
  } guard{schtasks_exe, task_name, xml_path, result_file, work_dir, timeout_ms};

  const std::wstring helper_args =
      L"--helper=" + helper_mode + L" " + extra_args + L" \"--result-file=" +
      result_file + L"\" --timeout-ms=" + std::to_wstring(timeout_ms);
  if (!WriteScheduledTaskXml(xml_path, principal_sid, exe_path, helper_args,
                             detail_out)) {
    return false;
  }

  DWORD ec = 1;
  std::string cmd_out;
  std::string cmd_err;
  const std::wstring create_cmd = L"\"schtasks.exe\" /Create /XML \"" +
                                  xml_path + L"\" /TN \"" + task_name +
                                  L"\" /F";
  if (!RunConsoleCommand(schtasks_exe, create_cmd, timeout_ms, &ec, &cmd_out,
                         &cmd_err) ||
      ec != 0) {
    *detail_out = "schtasks /Create failed ec=" + std::to_string(ec) +
                  " out=" + cmd_out + " err=" + cmd_err;
    return false;
  }
  const std::wstring run_cmd =
      L"\"schtasks.exe\" /Run /TN \"" + task_name + L"\"";
  if (!RunConsoleCommand(schtasks_exe, run_cmd, timeout_ms, &ec, &cmd_out,
                         &cmd_err) ||
      ec != 0) {
    *detail_out = "schtasks /Run failed ec=" + std::to_string(ec) +
                  " out=" + cmd_out + " err=" + cmd_err;
    return false;
  }

  const std::string content = WaitForHelperResultLine(result_file, timeout_ms);
  if (content.rfind("OK", 0) != 0) {
    *detail_out =
        "Session 0 helper (" + principal_sid + ") result='" + content + "'";
    return false;
  }
  return true;
}

bool RunCrossSessionChildrenWithTcb(DWORD cur_session_id,
                                    DWORD other_session_id,
                                    const std::wstring &expected_global,
                                    const std::wstring &expected_session,
                                    DWORD timeout_ms, std::string *detail_out) {
  fstest::core::UniqueHandle non_admin_other;
  if (!CreateNonAdminImpersonateToken(&non_admin_other, detail_out,
                                      &other_session_id)) {
    return false;
  }
  ChildHelperProcess child;
  std::string launch_err;
  const std::vector<std::wstring> helper_args = {
      L"--expect-present=" + expected_global,
      L"--expect-absent=" + expected_session,
      L"--require-seimpersonate",
      L"--expect-different-session=" + std::to_wstring(cur_session_id),
      L"--timeout-ms=" + std::to_wstring(timeout_ms),
  };
  if (!child.Launch(L"check-mountpoint-list", helper_args, &launch_err,
                    non_admin_other.get())) {
    *detail_out = "non-admin cross-session Launch failed: " + launch_err;
    return false;
  }
  DWORD exit_code = 1;
  if (!child.Wait(timeout_ms, &exit_code) || exit_code != 0u) {
    *detail_out = "non-admin SeImpersonate cross-session exit_code=" +
                  std::to_string(exit_code);
    return false;
  }

  // Positive control: elevated token in other_session_id sees cur_session_id's
  // per-session mount.
  fstest::core::UniqueHandle base;
  fstest::core::UniqueHandle priv_other;
  if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY,
                          base.put()) ||
      !::DuplicateTokenEx(base.get(),
                          TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                              TOKEN_ADJUST_SESSIONID | TOKEN_ADJUST_DEFAULT,
                          nullptr, SecurityImpersonation, TokenPrimary,
                          priv_other.put())) {
    *detail_out = "DuplicateTokenEx(privileged) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (!::SetTokenInformation(priv_other.get(), TokenSessionId,
                             &other_session_id, sizeof(other_session_id))) {
    *detail_out = "SetTokenInformation(priv_other, TokenSessionId) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  ChildHelperProcess priv_child;
  const std::vector<std::wstring> priv_args = {
      L"--expect-present=" + expected_session,
      L"--expect-different-session=" + std::to_wstring(cur_session_id),
      L"--timeout-ms=" + std::to_wstring(timeout_ms),
  };
  if (!priv_child.Launch(L"check-mountpoint-list", priv_args, &launch_err,
                         priv_other.get())) {
    *detail_out = "privileged cross-session Launch failed: " + launch_err;
    return false;
  }
  exit_code = 1;
  if (!priv_child.Wait(timeout_ms, &exit_code) || exit_code != 0u) {
    *detail_out =
        "privileged cross-session exit_code=" + std::to_string(exit_code);
    return false;
  }
  return true;
}

int RunCrossSessionSystemBridgeHelper(const std::vector<std::wstring> &args) {
  std::wstring expected_global;
  std::wstring expected_session;
  std::wstring cur_session_str;
  std::wstring other_session_str;
  std::wstring result_file;
  if (!GetHelperArgValue(args, L"expect-present", &expected_global) ||
      !GetHelperArgValue(args, L"expect-absent", &expected_session) ||
      !GetHelperArgValue(args, L"cur-session", &cur_session_str) ||
      !GetHelperArgValue(args, L"other-session", &other_session_str)) {
    return 10;
  }
  (void)GetHelperArgValue(args, L"result-file", &result_file);
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);

  auto finish = [&](int code, const std::string &msg) {
    WriteHelperResultFile(result_file,
                          (code == 0 ? "OK\n" : "ERR:" + msg + "\n"));
    return code;
  };

  wchar_t *cur_end = nullptr;
  wchar_t *other_end = nullptr;
  const unsigned long cur_val =
      std::wcstoul(cur_session_str.c_str(), &cur_end, 10);
  const unsigned long other_val =
      std::wcstoul(other_session_str.c_str(), &other_end, 10);
  if (cur_end == cur_session_str.c_str() || *cur_end != L'\0' ||
      other_end == other_session_str.c_str() || *other_end != L'\0' ||
      cur_val == other_val) {
    return finish(12, "invalid session arguments");
  }

  TOKEN_PRIVILEGES prev_tcb{};
  bool tcb_changed = false;
  if (!TryEnableCurrentProcessPrivilege(SE_TCB_NAME, &prev_tcb, &tcb_changed)) {
    return finish(11, "SeTcbPrivilege unavailable in SYSTEM bridge");
  }
  const DWORD child_timeout_ms = std::max<DWORD>(timeout_ms / 2u, 1000u);
  std::string err;
  if (!RunCrossSessionChildrenWithTcb(
          static_cast<DWORD>(cur_val), static_cast<DWORD>(other_val),
          expected_global, expected_session, child_timeout_ms, &err)) {
    return finish(13, err);
  }
  return finish(0, "ok");
}

const ScopedHelperRegistration kRegisterCrossSessionSystemBridge(
    L"cross-session-mountpoint-list", &RunCrossSessionSystemBridgeHelper);

void VerifyCrossSessionMountPointList(const std::wstring &expected_global,
                                      const std::wstring &expected_session,
                                      DWORD timeout_ms) {
  DWORD cur_session_id = 0;
  ASSERT_TRUE(::ProcessIdToSessionId(::GetCurrentProcessId(), &cur_session_id))
      << fstest::core::FormatWin32Error(::GetLastError());
  const DWORD other_session_id = (cur_session_id == 0) ? 1u : 0u;

  TOKEN_PRIVILEGES prev_tcb{};
  bool tcb_changed = false;
  const bool has_tcb =
      TryEnableCurrentProcessPrivilege(SE_TCB_NAME, &prev_tcb, &tcb_changed);
  struct TcbRestoreGuard {
    TOKEN_PRIVILEGES prev;
    bool changed;
    ~TcbRestoreGuard() { RestoreCurrentProcessPrivilege(prev, changed); }
  } tcb_guard{prev_tcb, tcb_changed};

  if (has_tcb) {
    ::testing::Test::RecordProperty("cross_session_mountpoint_list_tested",
                                    "1");
    std::string detail;
    EXPECT_TRUE(RunCrossSessionChildrenWithTcb(
        cur_session_id, other_session_id, expected_global, expected_session,
        timeout_ms, &detail))
        << detail;
    return;
  }

  // Without SeTcbPrivilege (both Session 0 and interactive Session 1+),
  // bridge via a one-shot S-1-5-18 (SYSTEM) task that holds SeTcbPrivilege and
  // SeImpersonatePrivilege and launches the cross-session non-admin and
  // privileged helpers in other_session_id.
  ::testing::Test::RecordProperty("cross_session_mountpoint_list_tested", "1");
  std::string detail;
  const DWORD bridge_timeout_ms =
      timeout_ms <= 150000u ? timeout_ms * 2u : 300000u;
  const std::wstring bridge_args =
      L"--expect-present=" + expected_global + L" --expect-absent=" +
      expected_session + L" --cur-session=" + std::to_wstring(cur_session_id) +
      L" --other-session=" + std::to_wstring(other_session_id);
  EXPECT_TRUE(RunSession0ScheduledTaskHelper(
      "S-1-5-18", L"cs", L"cross-session-mountpoint-list", bridge_args,
      bridge_timeout_ms, &detail))
      << detail;
}

TEST(IoctlSecurityAndBoundsSuite,
     MountPointListEnforcesPrivilegeAndRejectsSandboxedCallers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto attr_global =
      OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(attr_global.ok())
      << fstest::core::FormatWin32Error(attr_global.error);
  auto preopen = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*attr_global.value));

  // Part 1: Sandboxed and sub-SecurityImpersonation tokens are rejected with
  // STATUS_ACCESS_DENIED.
  ASSERT_NO_FATAL_FAILURE(RunSandboxedTokenMatrix(
      [&](const char *label, HANDLE token, bool is_primary, bool) {
        RunImpersonatedCheck(
            label, token, is_primary, timeout_ms,
            [preopen, timeout_ms](std::string *detail_out) {
              std::vector<uint8_t> out_buf(16384, 0);
              const FsctlOutcome out = SendFsctlBounded(
                  preopen->get(), FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0,
                  out_buf.data(), static_cast<ULONG>(out_buf.size()),
                  timeout_ms);
              if (out.timed_out || out.status != STATUS_ACCESS_DENIED) {
                *detail_out =
                    "Expected STATUS_ACCESS_DENIED for sandboxed caller, got "
                    "status=" +
                    fstest::core::FormatNtStatus(out.status);
                return false;
              }
              return true;
            });
      }));

  // Part 2: Start a global mount and a per-session mount, then verify
  // non-admin (including SeImpersonatePrivilege) visibility rules.
  MountSlot global_slot;
  MountSlot session_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&global_slot, &error)) << error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&session_slot, &error)) << error;
  SlotAbandonGuard global_guard(&global_slot);
  SlotAbandonGuard session_guard(&session_slot);

  RawDriverSession global_sess;
  ASSERT_TRUE(global_sess.Start(global_slot.mount_point(),
                                DOKAN_EVENT_MOUNT_MANAGER,
                                /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;
  RawDriverSession session_sess;
  ASSERT_TRUE(session_sess.Start(session_slot.mount_point(),
                                 DOKAN_EVENT_CURRENT_SESSION,
                                 /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;

  const std::wstring expected_global =
      std::wstring(L"\\DosDevices\\") +
      static_cast<wchar_t>(::towupper(global_slot.drive_letter())) + L":";
  const std::wstring expected_session =
      std::wstring(L"\\DosDevices\\") +
      static_cast<wchar_t>(::towupper(session_slot.drive_letter())) + L":";

  fstest::core::UniqueHandle non_admin_imp;
  ASSERT_TRUE(CreateNonAdminImpersonateToken(&non_admin_imp, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(VerifyMountPointListInContext(
      preopen->get(), non_admin_imp.get(), "non_admin_same_session_list",
      expected_global, expected_session, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(VerifyCrossSessionMountPointList(
      expected_global, expected_session, timeout_ms));

  EXPECT_TRUE(session_sess.Release(timeout_ms));
  EXPECT_TRUE(global_sess.Release(timeout_ms));
  EXPECT_TRUE(WaitUntilMountAbsent(session_slot.mount_point(), timeout_ms));
  EXPECT_TRUE(WaitUntilMountAbsent(global_slot.mount_point(), timeout_ms));
  session_guard.Disarm();
  global_guard.Disarm();
}

constexpr ULONG64 kPendingReplyIncidentalContext = 1u;
constexpr ULONG64 kPendingReplyTargetContext = 2u;

struct PendingReplyProbeState {
  fstest::core::UniqueHandle disk;
  std::wstring target;
  std::wstring pending_create_target;
  DWORD timeout_ms = 10000;
  std::atomic<bool> stop{false};
  std::atomic<bool> arm_ok{false};
  std::atomic<bool> client_done{false};
  std::atomic<bool> client_finished_before_stop{false};
  std::atomic<int> create_pending_sent{0};
  std::atomic<int> read_pending_sent{0};
  std::atomic<int> flush_pending_sent{0};
  std::atomic<int> cleanup_pending_sent{0};
  std::atomic<NTSTATUS> pending_create_status{STATUS_SUCCESS};
  std::atomic<bool> open_ok{false};
  std::atomic<NTSTATUS> read_status{STATUS_SUCCESS};
  std::atomic<bool> read_buf_poisoned{true};
  std::atomic<bool> flush_ok{true};
  std::atomic<DWORD> flush_err{ERROR_SUCCESS};
  std::atomic<bool> close_ok{false};
};

bool BuildPendingReply(const std::shared_ptr<PendingReplyProbeState> &st,
                       const EVENT_CONTEXT *ev, ULONG ev_bytes,
                       EVENT_INFORMATION *reply) {
  *reply = EVENT_INFORMATION{};
  reply->Length = sizeof(*reply);
  reply->SerialNumber = ev->SerialNumber;
  reply->Status = STATUS_SUCCESS;
  if (ev->MajorFunction == kIrpMjCreate) {
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Context = kPendingReplyIncidentalContext;
    reply->Operation.Create.Information = kFileOpened;
    if (CreateEventMatchesSuffix(ev, ev_bytes, L"\\pending_create.bin")) {
      reply->Status = STATUS_PENDING;
      st->create_pending_sent.fetch_add(1, std::memory_order_acq_rel);
    } else if (CreateEventMatchesSuffix(ev, ev_bytes, L"\\pending_reply.bin")) {
      reply->Context = kPendingReplyTargetContext;
    }
    return true;
  }
  if (ev->Context != kPendingReplyTargetContext) {
    return true;
  }
  if (ev->MajorFunction == kIrpMjRead) {
    reply->Status = STATUS_PENDING;
    reply->BufferLength = 4u;
    std::memset(reply->Buffer, 0x5Au, 4u);
    st->read_pending_sent.fetch_add(1, std::memory_order_acq_rel);
    return true;
  }
  if (ev->MajorFunction == kIrpMjFlushBuffers) {
    reply->Status = STATUS_PENDING;
    st->flush_pending_sent.fetch_add(1, std::memory_order_acq_rel);
    return true;
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    reply->Status = STATUS_PENDING;
    // Submit the target cleanup reply immediately with zero output buffer so
    // it is sent before teardown and cannot be rescued by unmount.
    const FsctlOutcome sent =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply,
                         sizeof(*reply), nullptr, 0, st->timeout_ms);
    if (sent.ok()) {
      st->cleanup_pending_sent.fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  }
  return true;
}

void RunPendingReplyPump(const std::shared_ptr<PendingReplyProbeState> &st,
                         HANDLE ready) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION reply{};
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  // Publish Vcb->HasEventWait before releasing the client so the very first
  // CREATE cannot hit the pre-start dummy handle path.
  const FsctlOutcome armed = ArmRawSession(st->disk.get(), st->timeout_ms);
  st->arm_ok.store(armed.ok(), std::memory_order_release);
  ::SetEvent(ready);
  if (!armed.ok()) {
    return;
  }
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
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    if (BuildPendingReply(st, ev, static_cast<ULONG>(res.information),
                          &reply)) {
      in_ptr = &reply;
      in_size = sizeof(reply);
    }
  }
}

void RunPendingReplyClient(const std::shared_ptr<PendingReplyProbeState> &st) {
  const auto &ntdll = fstest::core::Ntdll();
  if (!st->arm_ok.load(std::memory_order_acquire) ||
      ntdll.NtCreateFile == nullptr || ntdll.NtReadFile == nullptr) {
    st->client_done.store(true, std::memory_order_release);
    return;
  }
  const ULONGLONG deadline = ::GetTickCount64() + st->timeout_ms;
  while (!st->stop.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    // Subcase 1: CREATE reply with STATUS_PENDING and FILE_OPENED must fail
    // with STATUS_INVALID_PARAMETER (user IOSB.Information is not populated on
    // NT_ERROR by IoCreateFile, so assert status only).
    fstest::nt::IoStatusBlock create_iosb{};
    std::wstring create_path = st->pending_create_target;
    auto create_us =
        fstest::nt::MakeUnicodeString(create_path.data(), create_path.size());
    auto create_oa = fstest::nt::MakeObjectAttributes(
        &create_us, fstest::nt::kObjCaseInsensitive);
    HANDLE create_raw = nullptr;
    const NTSTATUS create_st = ntdll.NtCreateFile(
        &create_raw, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &create_oa,
        &create_iosb, nullptr, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileOpen, FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    if (create_raw != nullptr) {
      ::CloseHandle(create_raw);
    }
    st->pending_create_status.store(create_st, std::memory_order_release);

    // Subcase 2: READ, FLUSH, and CLEANUP replies with STATUS_PENDING.
    auto opened = OpenNtObject(
        st->target, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NO_INTERMEDIATE_BUFFERING);
    if (!opened.ok()) {
      WaitBoundedMs(20);
      continue;
    }
    st->open_ok.store(true, std::memory_order_release);
    HANDLE h = opened.value->get();
    VirtualBuffer buf(kBlockSize);
    if (buf.ptr != nullptr) {
      std::memset(buf.ptr, 0xCCu, kBlockSize);
      fstest::nt::IoStatusBlock read_iosb{};
      LARGE_INTEGER offset{};
      const NTSTATUS read_st =
          ntdll.NtReadFile(h, nullptr, nullptr, nullptr, &read_iosb, buf.ptr,
                           kBlockSize, &offset, nullptr);
      st->read_status.store(read_st, std::memory_order_release);
      const auto *bytes = static_cast<const uint8_t *>(buf.ptr);
      const bool poisoned = bytes[0] == 0x5Au || bytes[1] == 0x5Au ||
                            bytes[2] == 0x5Au || bytes[3] == 0x5Au;
      st->read_buf_poisoned.store(poisoned, std::memory_order_release);
    }
    ::SetLastError(ERROR_SUCCESS);
    const BOOL flush_ok = ::FlushFileBuffers(h);
    st->flush_ok.store(flush_ok != FALSE, std::memory_order_release);
    st->flush_err.store(flush_ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                        std::memory_order_release);

    // Liveness check: CloseHandle must complete promptly when CLEANUP replies
    // STATUS_PENDING instead of stranding the detached IRP.
    const HANDLE raw = opened.value->release();
    const BOOL close_ok = ::CloseHandle(raw);
    st->close_ok.store(close_ok != FALSE, std::memory_order_release);
    st->client_finished_before_stop.store(
        !st->stop.load(std::memory_order_acquire), std::memory_order_release);
    st->client_done.store(true, std::memory_order_release);
    return;
  }
  st->client_done.store(true, std::memory_order_release);
}

TEST(IoctlSecurityAndBoundsSuite,
     ReplyStatusPendingIsSanitizedForReadFlushAndCleanup) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto st = std::make_shared<PendingReplyProbeState>();
  st->timeout_ms = timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunRawSessionProbe(
      "status_pending_reply", L"pending_reply.bin", timeout_ms,
      std::shared_ptr<std::atomic<bool>>(st, &st->stop),
      std::shared_ptr<std::atomic<bool>>(st, &st->client_done),
      [st](fstest::core::UniqueHandle disk, HANDLE ready) {
        st->disk = std::move(disk);
        RunPendingReplyPump(st, ready);
      },
      [st](const std::wstring &target) {
        st->target = target;
        const size_t slash = target.rfind(L'\\');
        st->pending_create_target =
            target.substr(0, slash + 1) + L"pending_create.bin";
        RunPendingReplyClient(st);
      }));

  ASSERT_TRUE(st->arm_ok.load(std::memory_order_acquire))
      << "ArmRawSession failed";
  ASSERT_TRUE(st->client_finished_before_stop.load(std::memory_order_acquire))
      << "Client did not finish before forced session teardown";
  EXPECT_GE(st->create_pending_sent.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->pending_create_status.load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER);
  ASSERT_TRUE(st->open_ok.load(std::memory_order_acquire));
  EXPECT_GE(st->read_pending_sent.load(std::memory_order_acquire), 1);
  EXPECT_GE(st->flush_pending_sent.load(std::memory_order_acquire), 1);
  EXPECT_GE(st->cleanup_pending_sent.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->read_status.load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER);
  EXPECT_FALSE(st->read_buf_poisoned.load(std::memory_order_acquire));
  EXPECT_FALSE(st->flush_ok.load(std::memory_order_acquire));
  EXPECT_EQ(st->flush_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  EXPECT_TRUE(st->close_ok.load(std::memory_order_acquire));
}

bool QueryCurrentProcessUserSidString(std::vector<uint8_t> *sid_bytes_out,
                                      std::wstring *sid_string_out,
                                      std::string *error_out) {
  HANDLE raw_tok = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &raw_tok) ==
      FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle tok(raw_tok);
  if (!QueryTokenUserSidBytes(tok.get(), sid_bytes_out)) {
    *error_out = "QueryTokenUserSidBytes failed";
    return false;
  }
  LPWSTR sid_str = nullptr;
  if (::ConvertSidToStringSidW(sid_bytes_out->data(), &sid_str) == FALSE ||
      sid_str == nullptr) {
    *error_out = "ConvertSidToStringSidW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *sid_string_out = sid_str;
  ::LocalFree(sid_str);
  return true;
}

void VerifyDeviceDaclMatchesSystemAndOwner(
    const std::wstring &device_nt, const std::vector<uint8_t> &owner_sid,
    const std::vector<uint8_t> &sys_sid, bool owner_is_system) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQuerySecurityObject, nullptr);

  auto dev = OpenNtObject(device_nt, READ_CONTROL | SYNCHRONIZE, kShareAll,
                          FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(dev.ok()) << "OpenNtObject(" << device_nt.size()
                        << " chars) failed: "
                        << fstest::core::FormatNtStatus(dev.status);

  ULONG needed = 0;
  NTSTATUS st = ntdll.NtQuerySecurityObject(
      dev.value->get(), DACL_SECURITY_INFORMATION, nullptr, 0, &needed);
  ASSERT_EQ(st, STATUS_BUFFER_TOO_SMALL) << fstest::core::FormatNtStatus(st);
  ASSERT_GT(needed, 0u);

  std::vector<uint8_t> sd_buf(needed, 0u);
  st = ntdll.NtQuerySecurityObject(dev.value->get(), DACL_SECURITY_INFORMATION,
                                   sd_buf.data(), needed, &needed);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);

  BOOL dacl_present = FALSE;
  BOOL dacl_defaulted = FALSE;
  PACL dacl = nullptr;
  ASSERT_NE(::GetSecurityDescriptorDacl(sd_buf.data(), &dacl_present, &dacl,
                                        &dacl_defaulted),
            FALSE);
  ASSERT_NE(dacl_present, FALSE);
  ASSERT_NE(dacl, nullptr);
  const DWORD expected_aces = owner_is_system ? 1u : 2u;
  ASSERT_EQ(dacl->AceCount, expected_aces)
      << "Expected custom DACL (SYSTEM + owner) on network volume device";

  bool saw_system = false;
  bool saw_owner = false;
  for (DWORD i = 0; i < dacl->AceCount; ++i) {
    PVOID ace_raw = nullptr;
    ASSERT_NE(::GetAce(dacl, i, &ace_raw), FALSE);
    const auto *hdr = static_cast<const ACE_HEADER *>(ace_raw);
    ASSERT_EQ(hdr->AceType, ACCESS_ALLOWED_ACE_TYPE);
    const auto *ace = static_cast<const ACCESS_ALLOWED_ACE *>(ace_raw);
    PSID ace_sid = const_cast<DWORD *>(&ace->SidStart);
    ASSERT_NE(::IsValidSid(ace_sid), FALSE);
    const DWORD ace_sid_len = ::GetLengthSid(ace_sid);
    std::vector<uint8_t> ace_sid_bytes(
        reinterpret_cast<const uint8_t *>(ace_sid),
        reinterpret_cast<const uint8_t *>(ace_sid) + ace_sid_len);
    const bool is_sys = SidBytesEqual(ace_sid_bytes, sys_sid);
    const bool is_owner = SidBytesEqual(ace_sid_bytes, owner_sid);
    if (is_sys) {
      saw_system = true;
    }
    if (is_owner) {
      saw_owner = true;
    }
    if (!is_sys && !is_owner) {
      ADD_FAILURE() << "Unexpected SID in network volume device DACL";
    }
  }
  EXPECT_TRUE(saw_system);
  EXPECT_TRUE(saw_owner);
}

bool BuildAliasedAndPaddedSelfRelativeSd(const std::vector<uint8_t> &owner_sid,
                                         const void *source_sd,
                                         std::vector<uint8_t> *out_sd) {
  BOOL dacl_present = FALSE;
  BOOL dacl_defaulted = FALSE;
  PACL dacl = nullptr;
  if (::GetSecurityDescriptorDacl(const_cast<void *>(source_sd), &dacl_present,
                                  &dacl, &dacl_defaulted) == FALSE ||
      !dacl_present || dacl == nullptr) {
    return false;
  }
  const DWORD sid_len = static_cast<DWORD>(owner_sid.size());
  const DWORD dacl_len = dacl->AclSize;
  const DWORD owner_off = sizeof(SECURITY_DESCRIPTOR_RELATIVE);
  // Intentionally alias Owner == Group and add 8 bytes of padding before Dacl.
  const DWORD dacl_off = ((owner_off + sid_len + 7u) & ~7u) + 8u;
  const DWORD total_len = dacl_off + dacl_len;
  out_sd->assign(total_len, 0u);
  auto *hdr = reinterpret_cast<SECURITY_DESCRIPTOR_RELATIVE *>(out_sd->data());
  hdr->Revision = SECURITY_DESCRIPTOR_REVISION;
  hdr->Control = SE_SELF_RELATIVE | SE_DACL_PRESENT | SE_DACL_PROTECTED;
  hdr->Owner = owner_off;
  hdr->Group = owner_off;
  hdr->Dacl = dacl_off;
  std::memcpy(out_sd->data() + owner_off, owner_sid.data(), sid_len);
  std::memcpy(out_sd->data() + dacl_off, dacl, dacl_len);
  return ::IsValidSecurityDescriptor(out_sd->data()) != FALSE;
}

bool ExpectNtOpenAccessDenied(const std::wstring &nt_path, const char *what,
                              std::string *detail_out) {
  auto res = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  if (res.ok()) {
    *detail_out = std::string(what) + " open unexpectedly succeeded";
    return false;
  }
  if (res.status != STATUS_ACCESS_DENIED) {
    *detail_out = std::string(what) + " open returned " +
                  fstest::core::FormatNtStatus(res.status) +
                  " instead of STATUS_ACCESS_DENIED";
    return false;
  }
  return true;
}

void VerifyPrincipalDeniedOnNetworkVolume(const char *label, HANDLE token,
                                          const std::wstring &device_nt,
                                          const std::wstring &drive_file_nt,
                                          const std::wstring &unc_file_nt,
                                          DWORD timeout_ms) {
  RunImpersonatedCheck(
      label, token, /*is_primary=*/true, timeout_ms,
      [device_nt, drive_file_nt, unc_file_nt](std::string *detail_out) {
        return ExpectNtOpenAccessDenied(device_nt, "network volume device",
                                        detail_out) &&
               ExpectNtOpenAccessDenied(drive_file_nt, "drive-letter file",
                                        detail_out) &&
               ExpectNtOpenAccessDenied(unc_file_nt, "UNC/MUP file",
                                        detail_out);
      });
}

// Verifies VolumeSecurityDescriptor on DOKAN_NETWORK_FILE_SYSTEM mounts is
// applied to the named \Device\DokanRedirector3{GUID} volume device object
// before publication, allowing owner/MUP access while denying disallowed
// secondary principals.
TEST(IoctlSecurityAndBoundsSuite,
     NetworkVolumeAppliesCustomVolumeSecurityDescriptor) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::vector<uint8_t> owner_sid;
  std::wstring owner_sid_str;
  std::string error;
  ASSERT_TRUE(
      QueryCurrentProcessUserSidString(&owner_sid, &owner_sid_str, &error))
      << error;

  std::array<BYTE, SECURITY_MAX_SID_SIZE> sys_sid_buf{};
  DWORD sys_sid_len = static_cast<DWORD>(sys_sid_buf.size());
  ASSERT_NE(::CreateWellKnownSid(WinLocalSystemSid, nullptr, sys_sid_buf.data(),
                                 &sys_sid_len),
            FALSE);
  std::vector<uint8_t> sys_sid(sys_sid_buf.begin(),
                               sys_sid_buf.begin() + sys_sid_len);
  const bool owner_is_system = SidBytesEqual(owner_sid, sys_sid);

  const std::wstring sddl =
      owner_is_system ? std::wstring(L"D:P(A;;GA;;;SY)")
                      : (L"D:P(A;;GA;;;SY)(A;;GA;;;" + owner_sid_str + L")");
  auto sd = fstest::core::SddlToSecurityDescriptor(sddl);
  ASSERT_TRUE(sd.ok()) << fstest::core::FormatWin32Error(sd.error);
  const DWORD sd_len = ::GetSecurityDescriptorLength(sd.value->get());
  ASSERT_GT(sd_len, 0u);

  auto fs = ControllableFs::Create(L"NetDaclVol");
  const std::string kPayload = "network-volume-dacl-ok";
  fs->SeedFile(L"\\net_sec_probe.txt",
               std::vector<uint8_t>(kPayload.begin(), kPayload.end()));

  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = MakeUniqueUncName(L"netdacl");
  cfg.volume_security_descriptor.resize(sd_len);
  std::memcpy(cfg.volume_security_descriptor.data(), sd.value->get(), sd_len);

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  ASSERT_NE(kernel_device.find(L"DokanRedirector"), std::wstring::npos);
  const std::wstring device_nt = KernelDeviceToNtPath(kernel_device);

  ASSERT_NO_FATAL_FAILURE(VerifyDeviceDaclMatchesSystemAndOwner(
      device_nt, owner_sid, sys_sid, owner_is_system));

  // Owner file operations succeed via both drive-letter and MUP/UNC paths.
  const std::wstring drive_file = mount.Path(L"net_sec_probe.txt");
  auto drive_read = fstest::core::ReadFileContents(drive_file);
  ASSERT_TRUE(drive_read.ok())
      << fstest::core::FormatWin32Error(drive_read.error);
  EXPECT_EQ(*drive_read.value, kPayload);

  const std::wstring unc_file = L"\\" + cfg.unc_name + L"\\net_sec_probe.txt";
  auto unc_read = fstest::core::ReadFileContents(unc_file);
  ASSERT_TRUE(unc_read.ok()) << fstest::core::FormatWin32Error(unc_read.error);
  EXPECT_EQ(*unc_read.value, kPayload);

  const std::wstring drive_file_nt = fstest::core::VerbatimToNtPath(drive_file);
  const std::wstring unc_file_nt =
      L"\\??\\UNC" + cfg.unc_name + L"\\net_sec_probe.txt";

  // Restricted token whose restricting SIDs (BA/WD/BU/RC) omit SYSTEM and the
  // owner SID must receive STATUS_ACCESS_DENIED on the device and file paths.
  {
    fstest::core::UniqueHandle restricted;
    ASSERT_TRUE(CreateTrueRestrictedToken(&restricted, &error)) << error;
    ASSERT_NO_FATAL_FAILURE(VerifyPrincipalDeniedOnNetworkVolume(
        "restricted_token_network_dacl", restricted.get(), device_nt,
        drive_file_nt, unc_file_nt, timeout_ms));
  }

  // Distinct unprivileged local user (when configured) must also be denied.
  const TestConfig &test_cfg = GetTestConfig();
  if (!test_cfg.unprivileged_user.empty()) {
    std::wstring password;
    ScopedWstringScrub wipe{&password};
    ASSERT_TRUE(ReadUnprivilegedPassword(test_cfg, &password));
    fstest::core::UniqueHandle user_tok;
    ASSERT_TRUE(LogonLocalUserPrimaryToken(test_cfg.unprivileged_user, password,
                                           &user_tok, &error))
        << error;
    std::vector<uint8_t> user_sid;
    ASSERT_TRUE(QueryTokenUserSidBytes(user_tok.get(), &user_sid));
    ASSERT_FALSE(SidBytesEqual(user_sid, owner_sid));
    ASSERT_NO_FATAL_FAILURE(VerifyPrincipalDeniedOnNetworkVolume(
        "unprivileged_user_network_dacl", user_tok.get(), device_nt,
        drive_file_nt, unc_file_nt, timeout_ms));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // Verify a self-relative SD with aliased Owner/Group offsets and internal
  // padding before the DACL is transferred intact without re-sizing or OOB
  // reads.
  MountConfig aliased_cfg;
  aliased_cfg.kind = MountKind::kDriveLetter;
  aliased_cfg.extra_options = DOKAN_OPTION_NETWORK;
  aliased_cfg.unc_name = MakeUniqueUncName(L"netdacl_alias");
  ASSERT_TRUE(BuildAliasedAndPaddedSelfRelativeSd(
      owner_sid, sd.value->get(), &aliased_cfg.volume_security_descriptor));

  auto aliased_fs = ControllableFs::Create(L"NetDaclAliasVol");
  ScopedMount aliased_mount;
  ASSERT_TRUE(aliased_mount.Mount(aliased_fs, aliased_cfg, &error)) << error;
  ASSERT_TRUE(
      WaitForDispatchReady(aliased_fs, aliased_mount, timeout_ms, &error))
      << error;
  std::wstring aliased_dev;
  ASSERT_TRUE(
      FindActiveMountPoint(aliased_mount.mount_point(), &aliased_dev, &error))
      << error;
  ASSERT_NO_FATAL_FAILURE(VerifyDeviceDaclMatchesSystemAndOwner(
      KernelDeviceToNtPath(aliased_dev), owner_sid, sys_sid, owner_is_system));
  ASSERT_TRUE(aliased_mount.Unmount(timeout_ms, &error)) << error;
}

void VerifyRequestOplockRejectsShortBuffers(HANDLE handle, DWORD timeout_ms) {
  REQUEST_OPLOCK_INPUT_BUFFER valid_in{};
  valid_in.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  valid_in.StructureLength = sizeof(valid_in);
  valid_in.RequestedOplockLevel = OPLOCK_LEVEL_CACHE_READ;
  valid_in.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;

  std::array<uint8_t, sizeof(REQUEST_OPLOCK_INPUT_BUFFER) - 1u> short_in{};
  std::memcpy(short_in.data(), &valid_in, short_in.size());
  std::array<uint8_t, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)> full_out{};
  std::array<uint8_t, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER) - 1u> short_out{};

  struct BufferCase {
    const char *label;
    const void *in_ptr;
    ULONG in_len;
    void *out_ptr;
    ULONG out_len;
  };
  const std::array<BufferCase, 5> cases = {{
      {"zero_in_zero_out", nullptr, 0u, nullptr, 0u},
      {"zero_in_full_out", nullptr, 0u, full_out.data(),
       static_cast<ULONG>(full_out.size())},
      {"short_in_full_out", short_in.data(),
       static_cast<ULONG>(short_in.size()), full_out.data(),
       static_cast<ULONG>(full_out.size())},
      {"valid_in_zero_out", &valid_in, static_cast<ULONG>(sizeof(valid_in)),
       nullptr, 0u},
      {"valid_in_short_out", &valid_in, static_cast<ULONG>(sizeof(valid_in)),
       short_out.data(), static_cast<ULONG>(short_out.size())},
  }};

  for (const BufferCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    full_out.fill(0xA5u);
    short_out.fill(0xA5u);
    const FsctlOutcome res =
        SendFsctlBounded(handle, FSCTL_REQUEST_OPLOCK, tc.in_ptr, tc.in_len,
                         tc.out_ptr, tc.out_len, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_BUFFER_TOO_SMALL)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
    EXPECT_TRUE(std::all_of(full_out.begin(), full_out.end(),
                            [](uint8_t b) { return b == 0xA5u; }));
    EXPECT_TRUE(std::all_of(short_out.begin(), short_out.end(),
                            [](uint8_t b) { return b == 0xA5u; }));
  }
}

// Verifies FSCTL_REQUEST_OPLOCK rejects 0-byte and undersized input/output
// buffers with STATUS_BUFFER_TOO_SMALL (including on Debug builds without
// triggering a NULL SystemBuffer assertion) on both file and directory handles.
TEST(IoctlSecurityAndBoundsSuite,
     RequestOplockRejectsZeroAndUndersizedBuffers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"OplockBoundsVol");
  fs->SeedFile(L"\\oplock_file.bin", {'a', 'b', 'c'});
  fs->SeedDirectory(L"\\oplock_dir");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  constexpr DWORD kShare =
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  {
    SCOPED_TRACE("file");
    fstest::core::UniqueHandle file_h(::CreateFileW(
        mount.Path(L"oplock_file.bin").c_str(), GENERIC_READ, kShare, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(file_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    VerifyRequestOplockRejectsShortBuffers(file_h.get(), timeout_ms);
  }
  {
    SCOPED_TRACE("directory");
    fstest::core::UniqueHandle dir_h(::CreateFileW(
        mount.Path(L"oplock_dir").c_str(), FILE_READ_ATTRIBUTES, kShare,
        nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(dir_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    VerifyRequestOplockRejectsShortBuffers(dir_h.get(), timeout_ms);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr UCHAR kIrpMnQueryDirectory = 0x01;
constexpr ULONG64 kOddPatDirContextBase = 0x5100u;

bool CreateMatchesExactName(const EVENT_CONTEXT *ev, ULONG ev_len,
                            std::wstring_view expected) {
  if (ev->MajorFunction != kIrpMjCreate) {
    return false;
  }
  const ULONG hdr_size = ev->HeaderSize;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > ev_len ||
      name_len != expected.size() * sizeof(wchar_t)) {
    return false;
  }
  if (name_len == 0u) {
    return name_off == 0u;
  }
  if (name_off < hdr_size || name_off > ev_len ||
      name_len > ev_len - name_off) {
    return false;
  }
  const auto *raw = reinterpret_cast<const uint8_t *>(ev);
  return std::memcmp(raw + name_off, expected.data(), name_len) == 0;
}

bool OpenRawDirWhilePumping(RawDriverSession *session,
                            const std::wstring &nt_prefix,
                            const std::wstring &rel_name, ULONG64 dir_ctx,
                            DWORD timeout_ms, SharedHandle *out_handle) {
  HANDLE disk = session->disk_handle();
  auto opened = std::make_shared<fstest::core::UniqueHandle>();
  auto status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
  auto stop = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker worker(timeout_ms);
  RawSessionStopGuard stop_guard(session, stop, timeout_ms);
  const std::wstring full_path = nt_prefix + rel_name;
  if (!worker.Start([full_path, opened, status] {
        auto res =
            OpenNtObject(full_path, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
        status->store(res.status, std::memory_order_release);
        if (res.ok()) {
          *opened = std::move(*res.value);
        }
      })) {
    return false;
  }

  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> buf(EVENT_CONTEXT_MAX_SIZE * 2u, 0u);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    if (worker.Join(0)) {
      stop_guard.released = true;
      *out_handle = opened;
      return fstest::nt::NtSuccess(status->load(std::memory_order_acquire));
    }
    const FsctlOutcome pull = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), buf.data(),
        static_cast<ULONG>(buf.size()), timeout_ms);
    if (!pull.ok()) {
      return false;
    }
    if (pull.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    ForEachPulledEvent(
        buf, pull.information, [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
          if (CreateMatchesExactName(ev, ev_len, rel_name)) {
            EVENT_INFORMATION reply = MakeSimpleReply(
                ev->SerialNumber, STATUS_SUCCESS, dir_ctx, kFileOpened);
            reply.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
            static_cast<void>(SendCreateReplyNoPull(disk, reply, timeout_ms));
            return;
          }
          ReplyToIncidentalEvent(disk, ev, timeout_ms);
        });
  }
  return false;
}

void VerifyDirPatternFramePadding(const uint8_t *frame,
                                  const EVENT_CONTEXT *ctx,
                                  const std::array<std::wstring, 3> &patterns,
                                  std::array<bool, 3> *matched,
                                  bool *matched_padded) {
  if (ctx->MajorFunction != kIrpMjDirectoryControl ||
      ctx->MinorFunction != kIrpMnQueryDirectory ||
      ctx->Context < kOddPatDirContextBase ||
      ctx->Context >= kOddPatDirContextBase + patterns.size()) {
    return;
  }
  const size_t idx = static_cast<size_t>(ctx->Context - kOddPatDirContextBase);
  const std::wstring &expected = patterns[idx];
  const ULONG pat_off = ctx->Operation.Directory.SearchPatternOffset;
  const ULONG pat_len = ctx->Operation.Directory.SearchPatternLength;
  ASSERT_GE(ctx->HeaderSize, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  ASSERT_LE(ctx->HeaderSize, ctx->Length);
  EXPECT_EQ(ctx->FileFlags & ~DOKAN_EVENT_FILE_FLAGS_MASK, 0u);
  EXPECT_EQ(ctx->Operation.Directory.Flags, 0u);
  EXPECT_EQ(pat_off, static_cast<ULONG>(sizeof(EVENT_CONTEXT)));
  ASSERT_GE(pat_off, ctx->HeaderSize);
  ASSERT_LE(pat_off, ctx->Length);
  ASSERT_LE(pat_len, ctx->Length - pat_off);
  ASSERT_EQ(pat_len, expected.size() * sizeof(wchar_t));
  EXPECT_EQ(std::memcmp(frame + pat_off, expected.data(), pat_len), 0);

  constexpr size_t kDirEnd =
      offsetof(EVENT_CONTEXT, Operation.Directory) + sizeof(DIRECTORY_CONTEXT);
  for (size_t pad = kDirEnd; pad < sizeof(EVENT_CONTEXT); ++pad) {
    EXPECT_EQ(frame[pad], 0u) << "Non-zero union tail byte at offset " << pad;
  }
  const size_t unpadded_alloc = sizeof(EVENT_CONTEXT) + pat_len;
  EXPECT_NE(unpadded_alloc % 8u, 0u);
  EXPECT_EQ(ctx->Length, (unpadded_alloc + 7u) & ~size_t{7u});
  for (size_t pad = static_cast<size_t>(pat_off) + pat_len; pad < ctx->Length;
       ++pad) {
    EXPECT_EQ(frame[pad], 0u) << "Non-zero padding byte at offset " << pad;
  }
  (*matched)[idx] = true;
  *matched_padded = true;
}

void VerifyDirPatternBatch(const std::vector<uint8_t> &buf, ULONG_PTR bytes,
                           const std::array<std::wstring, 3> &patterns,
                           std::array<bool, 3> *matched,
                           bool *saw_padded_nonfinal_in_multiframe) {
  EXPECT_EQ(bytes % 8u, 0u);
  size_t offset = 0;
  size_t batch_frames = 0;
  bool saw_padded_nonfinal = false;
  while (offset < bytes) {
    ASSERT_EQ(offset % 8u, 0u);
    ASSERT_GE(bytes - offset, sizeof(EVENT_CONTEXT));
    const auto *ctx =
        reinterpret_cast<const EVENT_CONTEXT *>(buf.data() + offset);
    ASSERT_GE(ctx->Length, sizeof(EVENT_CONTEXT));
    ASSERT_LE(ctx->Length, bytes - offset);
    ASSERT_EQ(ctx->Length % 8u, 0u);
    ++batch_frames;
    bool matched_padded = false;
    VerifyDirPatternFramePadding(buf.data() + offset, ctx, patterns, matched,
                                 &matched_padded);
    offset += ctx->Length;
    if (matched_padded && offset < bytes) {
      saw_padded_nonfinal = true;
    }
  }
  if (batch_frames >= 2u && saw_padded_nonfinal) {
    *saw_padded_nonfinal_in_multiframe = true;
  }
}

void ReplyDirPatternBatch(HANDLE disk, const std::vector<uint8_t> &buf,
                          ULONG_PTR bytes, DWORD timeout_ms) {
  ForEachPulledEvent(buf, bytes, [&](const EVENT_CONTEXT *ev, ULONG) {
    if (ev->MajorFunction == kIrpMjDirectoryControl) {
      const EVENT_INFORMATION reply = MakeSimpleReply(
          ev->SerialNumber, STATUS_NO_MORE_FILES, /*context=*/0u, 0);
      static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL,
                                         &reply, sizeof(reply), nullptr, 0,
                                         timeout_ms));
      return;
    }
    if (ev->MajorFunction == kIrpMjCreate) {
      const EVENT_INFORMATION reply =
          MakeSimpleReply(ev->SerialNumber, STATUS_OBJECT_NAME_NOT_FOUND,
                          /*context=*/0u, 0, DOKAN_EVENT_INFO_CREATE_REPLY);
      static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL,
                                         &reply, sizeof(reply), nullptr, 0,
                                         timeout_ms));
      return;
    }
    ReplyToIncidentalEvent(disk, ev, timeout_ms);
  });
}

bool RunAlignedDirPatternBatchAttempt(
    RawDriverSession *session, const std::array<SharedHandle, 3> &dir_handles,
    const std::array<std::wstring, 3> &patterns, DWORD timeout_ms,
    std::array<bool, 3> *matched, bool *saw_padded_nonfinal_in_multiframe) {
  HANDLE disk = session->disk_handle();
  DrainIncidentalRejectingCreate(disk, timeout_ms);
  auto stop = std::make_shared<std::atomic<bool>>(false);
  std::array<ScopedWorker, 3> workers = {
      ScopedWorker(timeout_ms),
      ScopedWorker(timeout_ms),
      ScopedWorker(timeout_ms),
  };
  RawSessionStopGuard stop_guard(session, stop, timeout_ms);

  for (size_t i = 0; i < patterns.size(); ++i) {
    const SharedHandle handle = dir_handles[i];
    const std::wstring pattern = patterns[i];
    if (!workers[i].Start([handle, pattern] {
          std::wstring pat_copy = pattern;
          fstest::nt::UnicodeString pat_us =
              fstest::nt::MakeUnicodeString(pat_copy.data(), pat_copy.size());
          alignas(uint64_t) uint8_t out[256] = {};
          fstest::nt::IoStatusBlock iosb{};
          static_cast<void>(fstest::core::Ntdll().NtQueryDirectoryFile(
              handle->get(), nullptr, nullptr, nullptr, &iosb, out,
              static_cast<ULONG>(sizeof(out)),
              fstest::nt::FileInfoClass::FileBothDirectoryInformation,
              /*return_single_entry=*/TRUE, &pat_us, /*restart_scan=*/TRUE));
        })) {
      return false;
    }
  }
  // Allow all three IRP_MN_QUERY_DIRECTORY events to queue before pulling.
  WaitBoundedMs(50);

  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::array<bool, 3> attempt_matched = {false, false, false};
  std::vector<uint8_t> buf(EVENT_CONTEXT_MAX_SIZE * 4u, 0xCCu);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!(attempt_matched[0] && attempt_matched[1] && attempt_matched[2]) &&
         ::GetTickCount64() < deadline) {
    std::fill(buf.begin(), buf.end(), static_cast<uint8_t>(0xCCu));
    const FsctlOutcome pull = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), buf.data(),
        static_cast<ULONG>(buf.size()), timeout_ms);
    if (!pull.ok()) {
      ADD_FAILURE() << fstest::core::FormatNtStatus(pull.status);
      return false;
    }
    if (pull.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    VerifyDirPatternBatch(buf, pull.information, patterns, &attempt_matched,
                          saw_padded_nonfinal_in_multiframe);
    ReplyDirPatternBatch(disk, buf, pull.information, timeout_ms);
    if (::testing::Test::HasFatalFailure()) {
      return false;
    }
  }

  for (size_t i = 0; i < patterns.size(); ++i) {
    (*matched)[i] = (*matched)[i] || attempt_matched[i];
    if (!JoinWhilePumping(disk, &workers[i], timeout_ms)) {
      return false;
    }
  }
  stop_guard.released = true;
  return true;
}

void RunConcurrentOddSearchPatternQueries(DWORD timeout_ms) {
  static constexpr std::array<const wchar_t *, 20> kOddNames = {
      L"a",       L"b",       L"c",       L"d",       L"e",
      L"f01",     L"f02",     L"f03",     L"f04",     L"f05",
      L"g0001",   L"g0002",   L"g0003",   L"g0004",   L"g0005",
      L"h000001", L"h000002", L"h000003", L"h000004", L"h000005",
  };
  auto fs = ControllableFs::Create(L"OddPatBatchVol");
  fs->SeedDirectory(L"\\pat_dir");
  fs->SeedFile(L"\\pat_dir\\decoy_other.txt", {'x'});
  for (const wchar_t *name : kOddNames) {
    fs->SeedFile(std::wstring(L"\\pat_dir\\") + name, {'k'});
  }

  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_ALLOW_IPC_BATCHING;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct QueryState {
    std::array<fstest::core::UniqueHandle, 20> handles;
    std::array<NTSTATUS, 20> statuses{};
    std::array<ULONG, 20> next_offsets{};
    std::array<std::wstring, 20> matched_names;
  };
  auto state = std::make_shared<QueryState>();
  const std::wstring dir_path = mount.Path(L"pat_dir");
  for (size_t i = 0; i < kOddNames.size(); ++i) {
    state->statuses[i] = STATUS_UNSUCCESSFUL;
    state->handles[i].reset(::CreateFileW(
        dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(state->handles[i].valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  // Exceed DOKAN_MAIN_PULL_THREAD_COUNT_MAX (16) while gating FsOp::kFindFiles
  // so remaining odd-pattern queries queue into NotifyEvent and dispatch in a
  // multi-frame batch through dokan3.dll.
  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(FsOp::kFindFiles, [gate](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\PAT_DIR") {
      gate->Enter();
    }
    return false;
  });

  auto barrier =
      std::make_shared<SyncBarrier>(static_cast<int>(kOddNames.size()));
  std::vector<ScopedWorker> workers;
  workers.reserve(kOddNames.size());
  GateReleaseGuard gate_guard(gate);
  BarrierAbortGuard barrier_guard(barrier);

  for (size_t i = 0; i < kOddNames.size(); ++i) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, barrier, i] {
      if (!barrier->ArriveAndWait()) {
        state->statuses[i] = STATUS_CANCELLED;
        return;
      }
      std::wstring pat(kOddNames[i]);
      fstest::nt::UnicodeString pat_us =
          fstest::nt::MakeUnicodeString(pat.data(), pat.size());
      alignas(uint64_t) uint8_t buf[512] = {};
      fstest::nt::IoStatusBlock iosb{};
      const NTSTATUS st = fstest::core::Ntdll().NtQueryDirectoryFile(
          state->handles[i].get(), nullptr, nullptr, nullptr, &iosb, buf,
          static_cast<ULONG>(sizeof(buf)),
          fstest::nt::FileInfoClass::FileBothDirectoryInformation,
          /*return_single_entry=*/FALSE, &pat_us, /*restart_scan=*/TRUE);
      state->statuses[i] = st;
      constexpr size_t kNameOff =
          offsetof(fstest::nt::FileBothDirInfo, file_name);
      if (st == STATUS_SUCCESS && iosb.information >= kNameOff) {
        const auto *info =
            reinterpret_cast<const fstest::nt::FileBothDirInfo *>(buf);
        state->next_offsets[i] = info->next_entry_offset;
        const size_t avail = iosb.information - kNameOff;
        const size_t copy_bytes =
            (std::min)(static_cast<size_t>(info->file_name_length), avail);
        state->matched_names[i].assign(
            reinterpret_cast<const wchar_t *>(buf + kNameOff),
            copy_bytes / sizeof(wchar_t));
      }
    }));
  }

  ASSERT_TRUE(gate->WaitForEntries(ComputePullThreadCount(), timeout_ms));
  WaitBoundedMs(80);
  fs->ClearHooks();
  gate->ReleaseAll();

  for (auto &w : workers) {
    ASSERT_TRUE(w.Join(timeout_ms));
  }
  for (size_t i = 0; i < kOddNames.size(); ++i) {
    SCOPED_TRACE(fstest::core::WideToUtf8(kOddNames[i]));
    EXPECT_EQ(state->statuses[i], STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(state->statuses[i]);
    EXPECT_EQ(state->next_offsets[i], 0u);
    EXPECT_EQ(state->matched_names[i], kOddNames[i]);
    state->handles[i].reset();
  }
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies batched IRP_MN_QUERY_DIRECTORY frames carrying odd-WCHAR
// SearchPattern payloads (1, 3, and 5 WCHARs) are 8-byte aligned with zeroed
// trailing padding and exact SearchPatternLength on the raw wire, and match
// exact filenames end-to-end through dokan3.dll under concurrent batching.
TEST(IoctlSecurityAndBoundsSuite,
     BatchedOddSearchPatternFramesAreAlignedAndExact) {
  static_assert(sizeof(EVENT_CONTEXT) % 8u == 0u);
  ASSERT_NE(fstest::core::Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  {
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    // Declare handles before session so session.Release() runs first and
    // closing handles never blocks waiting for a stopped raw pump.
    std::array<SharedHandle, 3> dir_handles;

    RawDriverSession session;
    ASSERT_TRUE(session.Start(slot.mount_point(),
                              DOKAN_EVENT_ALLOW_IPC_BATCHING,
                              /*gc_interval_ms=*/2000, timeout_ms, &error))
        << error;
    ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
    const FsctlOutcome arm = ArmRawSession(session.disk_handle(), timeout_ms);
    ASSERT_TRUE(arm.ok()) << fstest::core::FormatNtStatus(arm.status);

    const std::wstring prefix =
        L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
    const std::array<std::wstring, 3> dir_names = {
        L"\\pat_dir_0", L"\\pat_dir_1", L"\\pat_dir_2"};
    for (size_t i = 0; i < dir_names.size(); ++i) {
      ASSERT_TRUE(OpenRawDirWhilePumping(&session, prefix, dir_names[i],
                                         kOddPatDirContextBase + i, timeout_ms,
                                         &dir_handles[i]));
    }

    const std::array<std::wstring, 3> patterns = {L"a", L"abc", L"abcde"};
    std::array<bool, 3> matched = {false, false, false};
    bool saw_padded_nonfinal_in_multiframe = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
      ASSERT_TRUE(RunAlignedDirPatternBatchAttempt(
          &session, dir_handles, patterns, timeout_ms, &matched,
          &saw_padded_nonfinal_in_multiframe));
      if (matched[0] && matched[1] && matched[2] &&
          saw_padded_nonfinal_in_multiframe) {
        break;
      }
    }

    EXPECT_TRUE(matched[0]);
    EXPECT_TRUE(matched[1]);
    EXPECT_TRUE(matched[2]);
    EXPECT_TRUE(saw_padded_nonfinal_in_multiframe);

    ASSERT_TRUE(session.Release(timeout_ms));
    for (auto &h : dir_handles) {
      h.reset();
    }
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();
  }

  ASSERT_NO_FATAL_FAILURE(RunConcurrentOddSearchPatternQueries(timeout_ms));
}

constexpr std::array<const wchar_t *, 4> kGlobalControlOpenTargets = {
    L"\\Device\\Dokan_" DOKAN_MAJOR_API_VERSION,
    L"\\Device\\DokanFs" DOKAN_MAJOR_API_VERSION,
    L"\\Device\\DokanCdFs" DOKAN_MAJOR_API_VERSION,
    L"\\??\\Dokan_" DOKAN_MAJOR_API_VERSION,
};

struct AccessRightCase {
  ACCESS_MASK mask;
  const char *name;
};

constexpr std::array<AccessRightCase, 4> kDefaultSddlDisallowedRights = {{
    {DELETE, "DELETE"},
    {WRITE_DAC, "WRITE_DAC"},
    {WRITE_OWNER, "WRITE_OWNER"},
    {GENERIC_ALL, "GENERIC_ALL"},
}};

struct NamedPrimaryToken {
  const char *label = nullptr;
  fstest::core::UniqueHandle token;
};

// Creates a Medium-IL primary token restricted solely to a single well-known
// SID with DISABLE_MAX_PRIVILEGE (retaining only SeChangeNotifyPrivilege).
bool CreateSingleSidRestrictedToken(WELL_KNOWN_SID_TYPE sid_type,
                                    const char *label,
                                    fstest::core::UniqueHandle *token_out,
                                    std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (::OpenProcessToken(::GetCurrentProcess(),
                         TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY |
                             TOKEN_ADJUST_DEFAULT,
                         base.put()) == FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::vector<uint8_t> restrict_sid;
  if (!MakeWellKnownSidBytes(sid_type, &restrict_sid)) {
    *error_out = std::string("CreateWellKnownSid(") + label + ") failed";
    return false;
  }
  SID_AND_ATTRIBUTES restrict_sids[1] = {{restrict_sid.data(), 0}};
  HANDLE raw = nullptr;
  if (::CreateRestrictedToken(base.get(), DISABLE_MAX_PRIVILEGE,
                              /*DisableSidCount=*/0, nullptr,
                              /*DeletePrivilegeCount=*/0, nullptr,
                              /*RestrictedSidCount=*/1, restrict_sids,
                              &raw) == FALSE) {
    *error_out = std::string("CreateRestrictedToken(") + label + ") failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle restricted(raw);
  if (!SetTokenIntegritySid(restricted.get(), L"S-1-16-8192", error_out)) {
    return false;
  }
  *token_out = std::move(restricted);
  return true;
}

// Creates a Medium-IL primary token restricted solely to Everyone (S-1-1-0)
// so default-SDDL (WD = GRGWGX) checks remain non-vacuous even if the test
// runner executes as NT AUTHORITY\SYSTEM.
bool CreateWorldOnlyRestrictedToken(fstest::core::UniqueHandle *token_out,
                                    std::string *error_out) {
  return CreateSingleSidRestrictedToken(WinWorldSid, "world-only", token_out,
                                        error_out);
}

void AppendConfiguredUnprivilegedUserToken(
    std::vector<NamedPrimaryToken> *tokens_out) {
  const TestConfig &cfg = GetTestConfig();
  if (cfg.unprivileged_user.empty()) {
    return;
  }
  std::wstring password;
  ScopedWstringScrub wipe{&password};
  ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password))
      << "--unprivileged-user was set without a populated "
         "--unprivileged-password-env variable";
  fstest::core::UniqueHandle user_token;
  std::string error;
  ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                         &user_token, &error))
      << error;
  tokens_out->push_back({"standard_local_user", std::move(user_token)});
}

void BuildNonPrivilegedCallerTokens(
    std::vector<NamedPrimaryToken> *tokens_out) {
  tokens_out->clear();
  std::string error;

  if (!IsCurrentProcessLocalSystem()) {
    fstest::core::UniqueHandle filtered;
    ASSERT_TRUE(
        CreateFilteredAdminTokenWithIl(L"S-1-16-8192", &filtered, &error))
        << error;
    tokens_out->push_back({"filtered_admin_medium_il", std::move(filtered)});
  }

  fstest::core::UniqueHandle world_only;
  ASSERT_TRUE(CreateWorldOnlyRestrictedToken(&world_only, &error)) << error;
  tokens_out->push_back({"world_only_restricted", std::move(world_only)});

  ASSERT_NO_FATAL_FAILURE(AppendConfiguredUnprivilegedUserToken(tokens_out));
}

bool CheckNtCreateStatus(std::wstring_view path, HANDLE root_dir,
                         ACCESS_MASK desired_access, ULONG disposition,
                         NTSTATUS expected_status, const std::string &what,
                         std::string *detail_out) {
  auto res = fstest::core::NtCreateFilePath(
      path, desired_access, /*file_attributes=*/0u, kShareAll, disposition,
      /*create_options=*/0u, root_dir);
  if (res.status != expected_status) {
    *detail_out = what + " returned " +
                  fstest::core::FormatNtStatus(res.status) + ", expected " +
                  fstest::core::FormatNtStatus(expected_status);
    return false;
  }
  return true;
}

bool CheckGlobalCdoDisallowedRight(const std::wstring &dev_path,
                                   const std::string &dev_utf8,
                                   HANDLE bare_handle,
                                   const AccessRightCase &right,
                                   std::string *detail_out) {
  const std::string prefix = dev_utf8 + " [" + right.name + "]";
  return CheckNtCreateStatus(dev_path, nullptr, right.mask,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " bare", detail_out) &&
         CheckNtCreateStatus(dev_path + L"\\sub", nullptr, right.mask,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " trailing \\sub", detail_out) &&
         CheckNtCreateStatus(L"", bare_handle, right.mask,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " relative empty", detail_out) &&
         CheckNtCreateStatus(L"sub", bare_handle, right.mask,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " relative sub", detail_out);
}

bool CheckGlobalCdoTargetForNonPrivilegedCaller(const wchar_t *target,
                                                std::string *detail_out) {
  const std::wstring dev_path(target);
  const std::string dev_utf8 = fstest::core::WideToUtf8(dev_path);
  constexpr ACCESS_MASK kReadAttrs = FILE_READ_ATTRIBUTES | SYNCHRONIZE;

  auto bare = fstest::core::NtCreateFilePath(
      dev_path, kReadAttrs, 0u, kShareAll, fstest::nt::kFileOpen, 0u);
  if (!bare.ok() || bare.information != fstest::nt::kFileOpened) {
    *detail_out = dev_utf8 + " bare open failed: status=" +
                  fstest::core::FormatNtStatus(bare.status) +
                  " info=" + std::to_string(bare.information);
    return false;
  }

  // Allowed rights pass the device SD check and reach DokanDispatchCreate.
  if (!CheckNtCreateStatus(dev_path + L"\\sub", nullptr, kReadAttrs,
                           fstest::nt::kFileOpen, STATUS_OBJECT_NAME_INVALID,
                           dev_utf8 + " allowed trailing \\sub", detail_out) ||
      !CheckNtCreateStatus(L"", bare.value->get(), kReadAttrs,
                           fstest::nt::kFileOpen, STATUS_INVALID_PARAMETER,
                           dev_utf8 + " allowed relative empty", detail_out) ||
      !CheckNtCreateStatus(L"sub", bare.value->get(), kReadAttrs,
                           fstest::nt::kFileOpen, STATUS_OBJECT_NAME_INVALID,
                           dev_utf8 + " allowed relative sub", detail_out)) {
    return false;
  }

  // Disallowed rights must be rejected with STATUS_ACCESS_DENIED by the I/O
  // Manager via FILE_DEVICE_SECURE_OPEN before IRP_MJ_CREATE runs.
  for (const AccessRightCase &right : kDefaultSddlDisallowedRights) {
    if (!CheckGlobalCdoDisallowedRight(dev_path, dev_utf8, bare.value->get(),
                                       right, detail_out)) {
      return false;
    }
  }
  return true;
}

bool CheckWin32GlobalSymlinkSubpathDenied(std::string *detail_out) {
  const std::wstring win32_sub =
      std::wstring(kDokanGlobalDevicePath) + L"\\sub";
  for (const AccessRightCase &right : kDefaultSddlDisallowedRights) {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(::CreateFileW(
        win32_sub.c_str(), right.mask, kShareAll, nullptr, OPEN_EXISTING,
        /*dwFlagsAndAttributes=*/0u, nullptr));
    const DWORD err = ::GetLastError();
    if (h.valid() || err != ERROR_ACCESS_DENIED) {
      *detail_out = "CreateFileW(" + fstest::core::WideToUtf8(win32_sub) +
                    ", " + right.name +
                    ") got valid=" + (h.valid() ? "true" : "false") +
                    " err=" + fstest::core::FormatWin32Error(err);
      return false;
    }
  }
  return true;
}

bool CheckGlobalCdoReadAttrsOnly(const wchar_t *target, const char *il_label,
                                 fstest::core::UniqueHandle *bare_out,
                                 std::string *detail_out) {
  constexpr ACCESS_MASK kReadAttrs = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  const std::wstring dev_path(target);
  const std::string dev_utf8 = fstest::core::WideToUtf8(dev_path);
  auto bare = fstest::core::NtCreateFilePath(
      dev_path, kReadAttrs, 0u, kShareAll, fstest::nt::kFileOpen, 0u);
  if (!bare.ok() || bare.information != fstest::nt::kFileOpened) {
    *detail_out = dev_utf8 + " " + il_label + " bare read failed: status=" +
                  fstest::core::FormatNtStatus(bare.status) +
                  " info=" + std::to_string(bare.information);
    return false;
  }
  if (!CheckNtCreateStatus(dev_path + L"\\sub", nullptr, kReadAttrs,
                           fstest::nt::kFileOpen, STATUS_OBJECT_NAME_INVALID,
                           dev_utf8 + " " + il_label + " trailing read",
                           detail_out)) {
    return false;
  }
  if (bare_out != nullptr) {
    *bare_out = std::move(*bare.value);
  }
  return true;
}

bool CheckGlobalCdoWriteUpDenied(std::span<const wchar_t *const> targets,
                                 const char *il_label,
                                 std::string *detail_out) {
  const AccessRightCase write_right{GENERIC_WRITE, "GENERIC_WRITE"};
  for (const wchar_t *target : targets) {
    fstest::core::UniqueHandle bare;
    if (!CheckGlobalCdoReadAttrsOnly(target, il_label, &bare, detail_out)) {
      return false;
    }
    const std::wstring dev_path(target);
    if (!CheckGlobalCdoDisallowedRight(dev_path,
                                       fstest::core::WideToUtf8(dev_path),
                                       bare.get(), write_right, detail_out)) {
      return false;
    }
  }
  return true;
}

// Verifies FILE_DEVICE_SECURE_OPEN and bare-open-only IRP_MJ_CREATE handling on
// all three global control device objects (\Device\Dokan_3, \Device\DokanFs3,
// \Device\DokanCdFs3) and the \??\Dokan_3 symbolic link.
TEST(IoctlSecurityAndBoundsSuite,
     GlobalControlDevicesRejectTrailingNameAndRelativeOpens) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr ACCESS_MASK kReadAttrs = FILE_READ_ATTRIBUTES | SYNCHRONIZE;

  std::array<SharedHandle, kGlobalControlOpenTargets.size()> preopened;
  for (size_t i = 0; i < kGlobalControlOpenTargets.size(); ++i) {
    const std::wstring dev_path(kGlobalControlOpenTargets[i]);
    const std::string dev_utf8 = fstest::core::WideToUtf8(dev_path);
    SCOPED_TRACE(dev_utf8);

    auto bare = fstest::core::NtCreateFilePath(
        dev_path, kReadAttrs, 0u, kShareAll, fstest::nt::kFileOpen, 0u);
    ASSERT_EQ(bare.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(bare.status);
    ASSERT_TRUE(bare.value.has_value());
    EXPECT_EQ(bare.information, fstest::nt::kFileOpened);

    auto bare_rw = fstest::core::NtCreateFilePath(
        dev_path, GENERIC_READ | GENERIC_WRITE, 0u, kShareAll,
        fstest::nt::kFileOpen, 0u);
    EXPECT_EQ(bare_rw.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(bare_rw.status);
    EXPECT_EQ(bare_rw.information, fstest::nt::kFileOpened);

    std::string detail;
    for (const wchar_t *suffix : {L"\\", L"\\sub", L"\\sub\\nested"}) {
      EXPECT_TRUE(CheckNtCreateStatus(
          dev_path + suffix, nullptr, kReadAttrs, fstest::nt::kFileOpen,
          STATUS_OBJECT_NAME_INVALID,
          dev_utf8 + fstest::core::WideToUtf8(suffix), &detail))
          << detail;
    }
    EXPECT_TRUE(CheckNtCreateStatus(
        dev_path + L"\\sub", nullptr, kReadAttrs, fstest::nt::kFileOpenIf,
        STATUS_OBJECT_NAME_INVALID, dev_utf8 + "\\sub OPEN_IF", &detail))
        << detail;
    EXPECT_TRUE(CheckNtCreateStatus(
        L"", bare.value->get(), kReadAttrs, fstest::nt::kFileOpen,
        STATUS_INVALID_PARAMETER, dev_utf8 + " relative empty", &detail))
        << detail;
    for (const wchar_t *rel : {L"sub", L"\\sub"}) {
      EXPECT_TRUE(CheckNtCreateStatus(
          rel, bare.value->get(), kReadAttrs, fstest::nt::kFileOpen,
          STATUS_OBJECT_NAME_INVALID,
          dev_utf8 + " relative " + fstest::core::WideToUtf8(rel), &detail))
          << detail;
    }

    preopened[i] =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*bare.value));
  }

  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");
  for (const NamedPrimaryToken &caller : callers) {
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        caller.label, caller.token.get(), /*is_primary=*/true, timeout_ms,
        [](std::string *detail_out) {
          for (const wchar_t *target : kGlobalControlOpenTargets) {
            if (!CheckGlobalCdoTargetForNonPrivilegedCaller(target,
                                                            detail_out)) {
              return false;
            }
          }
          return CheckWin32GlobalSymlinkSubpathDenied(detail_out);
        }));
  }

  // DokanApplyDefaultDeviceOwnerAndLabel sets an explicit S:(ML;;NW;;;ME)
  // mandatory label on all three global control devices. Verify both Low-IL and
  // Untrusted-IL callers retain FILE_READ_ATTRIBUTES access while GENERIC_WRITE
  // is denied on all four global targets across bare, trailing-name, and
  // relative opens via FILE_DEVICE_SECURE_OPEN.
  std::string error;
  fstest::core::UniqueHandle low_il;
  ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "low_il_global_cdo", low_il.get(), /*is_primary=*/true, timeout_ms,
      [](std::string *detail_out) {
        return CheckGlobalCdoWriteUpDenied(kGlobalControlOpenTargets, "low-IL",
                                           detail_out);
      }));

  fstest::core::UniqueHandle untrusted_il;
  ASSERT_TRUE(CreateUntrustedIntegrityToken(&untrusted_il, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "untrusted_il_global_cdo", untrusted_il.get(), /*is_primary=*/true,
      timeout_ms, [](std::string *detail_out) {
        return CheckGlobalCdoWriteUpDenied(kGlobalControlOpenTargets,
                                           "untrusted-IL", detail_out);
      }));

  // The default SDDL omits ALL APPLICATION PACKAGES (AC), so AppContainer
  // callers must be denied on bare, trailing-name, and relative opens alike.
  fstest::core::UniqueHandle appcontainer;
  ASSERT_TRUE(CreateAppContainerToken(&appcontainer, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "appcontainer_global_cdo", appcontainer.get(), /*is_primary=*/true,
      timeout_ms, [preopened](std::string *detail_out) {
        const AccessRightCase read_right{FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                         "FILE_READ_ATTRIBUTES|SYNCHRONIZE"};
        for (size_t i = 0; i < kGlobalControlOpenTargets.size(); ++i) {
          const std::wstring dev_path(kGlobalControlOpenTargets[i]);
          if (!CheckGlobalCdoDisallowedRight(
                  dev_path, fstest::core::WideToUtf8(dev_path),
                  preopened[i]->get(), read_right, detail_out)) {
            return false;
          }
        }
        return true;
      }));
}

struct ExpectedAllowedAce {
  std::vector<uint8_t> sid;
  ACCESS_MASK mask = 0;
};

struct DeviceSdExpectations {
  std::vector<uint8_t> sys_sid;
  std::vector<uint8_t> medium_sid;
  std::vector<ExpectedAllowedAce> default_dacl;
  std::vector<ExpectedAllowedAce> custom_dacl;
};

std::string FormatSdSummary(SECURITY_DESCRIPTOR_CONTROL control,
                            const std::string &sddl_utf8) {
  char ctrl_hex[16] = {};
  std::snprintf(ctrl_hex, sizeof(ctrl_hex), "0x%04x",
                static_cast<unsigned>(control));
  return std::string("control=") + ctrl_hex + " sddl=" + sddl_utf8;
}

bool SidMatchesBytes(PSID sid, const std::vector<uint8_t> &expected) {
  if (sid == nullptr || expected.empty() || ::IsValidSid(sid) == FALSE) {
    return false;
  }
  const DWORD len = ::GetLengthSid(sid);
  if (len != expected.size()) {
    return false;
  }
  const auto *raw = static_cast<const uint8_t *>(sid);
  return SidBytesEqual(std::vector<uint8_t>(raw, raw + len), expected);
}

bool CheckSingleAllowedAce(PACL dacl, size_t index,
                           const ExpectedAllowedAce &expected,
                           const std::string &sd_summary,
                           std::string *detail_out) {
  PVOID ace_raw = nullptr;
  if (::GetAce(dacl, static_cast<DWORD>(index), &ace_raw) == FALSE ||
      ace_raw == nullptr) {
    *detail_out = "GetAce(" + std::to_string(index) + ") failed; " + sd_summary;
    return false;
  }
  const auto *ace = static_cast<const ACCESS_ALLOWED_ACE *>(ace_raw);
  constexpr size_t kSidOffset = offsetof(ACCESS_ALLOWED_ACE, SidStart);
  if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
      ace->Header.AceFlags != 0u ||
      ace->Header.AceSize != kSidOffset + expected.sid.size() ||
      ace->Mask != expected.mask) {
    const std::string mask_str = (ace->Header.AceSize >= kSidOffset)
                                     ? std::to_string(ace->Mask)
                                     : "<truncated>";
    *detail_out =
        "unexpected DACL ACE[" + std::to_string(index) +
        "] type=" + std::to_string(ace->Header.AceType) +
        " flags=" + std::to_string(ace->Header.AceFlags) +
        " size=" + std::to_string(ace->Header.AceSize) + " mask=" + mask_str +
        " (expected mask=" + std::to_string(expected.mask) + "); " + sd_summary;
    return false;
  }
  auto *ace_sid = static_cast<uint8_t *>(ace_raw) + kSidOffset;
  if (!SidMatchesBytes(ace_sid, expected.sid)) {
    *detail_out =
        "unexpected DACL ACE[" + std::to_string(index) + "] SID; " + sd_summary;
    return false;
  }
  return true;
}

bool CheckExpectedDacl(PSECURITY_DESCRIPTOR sd,
                       std::span<const ExpectedAllowedAce> expected_aces,
                       const std::string &sd_summary, std::string *detail_out) {
  BOOL dacl_present = FALSE;
  BOOL dacl_defaulted = FALSE;
  PACL dacl = nullptr;
  if (::GetSecurityDescriptorDacl(sd, &dacl_present, &dacl, &dacl_defaulted) ==
          FALSE ||
      dacl_present == FALSE || dacl == nullptr || dacl_defaulted != FALSE ||
      dacl->AceCount != expected_aces.size()) {
    const std::string count_str =
        (dacl != nullptr) ? std::to_string(dacl->AceCount) : "<null>";
    *detail_out = "unexpected DACL present=" + std::to_string(dacl_present) +
                  " defaulted=" + std::to_string(dacl_defaulted) +
                  " ace_count=" + count_str + " (expected " +
                  std::to_string(expected_aces.size()) + "); " + sd_summary;
    return false;
  }
  for (size_t i = 0; i < expected_aces.size(); ++i) {
    if (!CheckSingleAllowedAce(dacl, i, expected_aces[i], sd_summary,
                               detail_out)) {
      return false;
    }
  }
  return true;
}

bool CheckMediumMandatoryLabelSacl(PSECURITY_DESCRIPTOR sd,
                                   const std::vector<uint8_t> &medium_sid,
                                   const std::string &sd_summary,
                                   std::string *detail_out) {
  BOOL sacl_present = FALSE;
  BOOL sacl_defaulted = FALSE;
  PACL sacl = nullptr;
  if (::GetSecurityDescriptorSacl(sd, &sacl_present, &sacl, &sacl_defaulted) ==
          FALSE ||
      sacl_present == FALSE || sacl == nullptr) {
    *detail_out = "missing mandatory-label SACL; " + sd_summary;
    return false;
  }
  if (sacl_defaulted != FALSE || sacl->AceCount != 1u) {
    *detail_out =
        "unexpected SACL defaulted=" + std::to_string(sacl_defaulted) +
        " ace_count=" + std::to_string(sacl->AceCount) + "; " + sd_summary;
    return false;
  }
  PVOID ace_raw = nullptr;
  if (::GetAce(sacl, 0u, &ace_raw) == FALSE || ace_raw == nullptr) {
    *detail_out = "GetAce(0) failed; " + sd_summary;
    return false;
  }
  const auto *ace = static_cast<const SYSTEM_MANDATORY_LABEL_ACE *>(ace_raw);
  constexpr size_t kSidOffset = offsetof(SYSTEM_MANDATORY_LABEL_ACE, SidStart);
  if (ace->Header.AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE ||
      ace->Header.AceFlags != 0u ||
      ace->Header.AceSize != kSidOffset + medium_sid.size() ||
      ace->Mask != SYSTEM_MANDATORY_LABEL_NO_WRITE_UP) {
    const std::string mask_str = (ace->Header.AceSize >= kSidOffset)
                                     ? std::to_string(ace->Mask)
                                     : "<truncated>";
    *detail_out = "unexpected mandatory label ACE type=" +
                  std::to_string(ace->Header.AceType) +
                  " flags=" + std::to_string(ace->Header.AceFlags) +
                  " size=" + std::to_string(ace->Header.AceSize) +
                  " mask=" + mask_str + "; " + sd_summary;
    return false;
  }
  auto *ace_sid = static_cast<uint8_t *>(ace_raw) + kSidOffset;
  if (!SidMatchesBytes(ace_sid, medium_sid)) {
    *detail_out = "mandatory label SID is not S-1-16-8192; " + sd_summary;
    return false;
  }
  return true;
}

bool CheckDeviceOwnerGroupAndMediumLabel(
    const std::wstring &device_nt,
    std::span<const ExpectedAllowedAce> expected_dacl,
    const DeviceSdExpectations &exp, std::string *detail_out) {
  constexpr SECURITY_INFORMATION kQueryInfo =
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
      DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION;
  static_assert(kQueryInfo == 0x17u);

  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtQuerySecurityObject == nullptr) {
    *detail_out = "NtQuerySecurityObject unavailable";
    return false;
  }
  auto dev = OpenNtObject(device_nt, READ_CONTROL | SYNCHRONIZE, kShareAll,
                          FILE_SYNCHRONOUS_IO_NONALERT);
  if (!dev.ok()) {
    *detail_out = "OpenNtObject(READ_CONTROL) failed: " +
                  fstest::core::FormatNtStatus(dev.status);
    return false;
  }

  ULONG needed = 0;
  NTSTATUS st = ntdll.NtQuerySecurityObject(dev.value->get(), kQueryInfo,
                                            nullptr, 0, &needed);
  if (st != STATUS_BUFFER_TOO_SMALL || needed == 0u) {
    *detail_out = "NtQuerySecurityObject(size) returned " +
                  fstest::core::FormatNtStatus(st) +
                  " needed=" + std::to_string(needed);
    return false;
  }
  std::vector<uint8_t> sd_buf(needed, 0u);
  st = ntdll.NtQuerySecurityObject(dev.value->get(), kQueryInfo, sd_buf.data(),
                                   needed, &needed);
  if (st != STATUS_SUCCESS) {
    *detail_out = "NtQuerySecurityObject(0x17) failed: " +
                  fstest::core::FormatNtStatus(st);
    return false;
  }

  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  if (::GetSecurityDescriptorControl(sd_buf.data(), &control, &revision) ==
      FALSE) {
    *detail_out = "GetSecurityDescriptorControl failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const auto sddl_res =
      fstest::core::SecurityDescriptorToSddl(sd_buf.data(), kQueryInfo);
  const std::string sddl_utf8 =
      sddl_res.ok()
          ? fstest::core::WideToUtf8(*sddl_res.value)
          : ("<err:" + fstest::core::FormatWin32Error(sddl_res.error) + ">");
  const std::string sd_summary = FormatSdSummary(control, sddl_utf8);

  if ((control & SE_DACL_PROTECTED) == 0u ||
      (control & (SE_SACL_AUTO_INHERITED | SE_SACL_PROTECTED)) != 0u) {
    *detail_out = "unexpected SD control flags; " + sd_summary;
    return false;
  }

  PSID owner = nullptr;
  BOOL owner_defaulted = FALSE;
  if (::GetSecurityDescriptorOwner(sd_buf.data(), &owner, &owner_defaulted) ==
          FALSE ||
      owner_defaulted != FALSE || !SidMatchesBytes(owner, exp.sys_sid)) {
    *detail_out = "owner is not explicit S-1-5-18; " + sd_summary;
    return false;
  }
  PSID group = nullptr;
  BOOL group_defaulted = FALSE;
  if (::GetSecurityDescriptorGroup(sd_buf.data(), &group, &group_defaulted) ==
          FALSE ||
      group_defaulted != FALSE || !SidMatchesBytes(group, exp.sys_sid)) {
    *detail_out = "group is not explicit S-1-5-18; " + sd_summary;
    return false;
  }
  return CheckExpectedDacl(sd_buf.data(), expected_dacl, sd_summary,
                           detail_out) &&
         CheckMediumMandatoryLabelSacl(sd_buf.data(), exp.medium_sid,
                                       sd_summary, detail_out);
}

bool CheckBareReadAndEmptyRelativeWriteDenied(const std::wstring &device_nt,
                                              const std::string &prefix,
                                              bool check_write_data,
                                              std::string *detail_out) {
  auto bare = fstest::core::NtCreateFilePath(
      device_nt, GENERIC_READ, /*file_attributes=*/0u, kShareAll,
      fstest::nt::kFileOpen, /*create_options=*/0u);
  if (!bare.ok()) {
    *detail_out = prefix + " GENERIC_READ returned " +
                  fstest::core::FormatNtStatus(bare.status) +
                  ", expected STATUS_SUCCESS";
    return false;
  }
  if (check_write_data &&
      !CheckNtCreateStatus(L"", bare.value->get(), FILE_WRITE_DATA,
                           fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                           prefix + " relative-empty FILE_WRITE_DATA",
                           detail_out)) {
    return false;
  }
  return CheckNtCreateStatus(L"", bare.value->get(), WRITE_DAC,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " relative-empty WRITE_DAC",
                             detail_out) &&
         CheckNtCreateStatus(L"", bare.value->get(), WRITE_OWNER,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " relative-empty WRITE_OWNER",
                             detail_out);
}

bool CheckCustomSdTrailingPaths(std::span<const std::wstring> file_nts,
                                const char *caller_tag, bool check_write_dac,
                                std::string *detail_out) {
  // Custom-SD mounts set FILE_DEVICE_SECURE_OPEN, so the device DACL and
  // S:(ML;;NW;;;ME) also govern trailing file-path opens (including MUP/UNC).
  for (const std::wstring &file_nt : file_nts) {
    const std::string prefix =
        fstest::core::WideToUtf8(file_nt) + " " + caller_tag;
    if (!CheckNtCreateStatus(file_nt, nullptr, FILE_READ_DATA | SYNCHRONIZE,
                             fstest::nt::kFileOpen, STATUS_SUCCESS,
                             prefix + " trailing read", detail_out) ||
        !CheckNtCreateStatus(file_nt, nullptr, FILE_WRITE_DATA | SYNCHRONIZE,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             prefix + " trailing FILE_WRITE_DATA",
                             detail_out)) {
      return false;
    }
    if (check_write_dac &&
        !CheckNtCreateStatus(file_nt, nullptr, WRITE_DAC, fstest::nt::kFileOpen,
                             STATUS_ACCESS_DENIED,
                             prefix + " trailing WRITE_DAC", detail_out)) {
      return false;
    }
  }
  return true;
}

void VerifyDeviceLowIlAndRcAccess(
    const std::wstring &device_nt,
    std::span<const std::wstring> custom_sd_file_nts, HANDLE low_il,
    HANDLE rc_only, DWORD timeout_ms) {
  const std::string dev_utf8 = fstest::core::WideToUtf8(device_nt);
  const std::vector<std::wstring> trailing_files(custom_sd_file_nts.begin(),
                                                 custom_sd_file_nts.end());
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "low_il_device_access", low_il, /*is_primary=*/true, timeout_ms,
      [device_nt, dev_utf8, trailing_files](std::string *detail_out) {
        return CheckNtCreateStatus(
                   device_nt, nullptr, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   fstest::nt::kFileOpen, STATUS_SUCCESS,
                   dev_utf8 + " low-IL read-attrs", detail_out) &&
               CheckNtCreateStatus(
                   device_nt, nullptr, READ_CONTROL | SYNCHRONIZE,
                   fstest::nt::kFileOpen, STATUS_SUCCESS,
                   dev_utf8 + " low-IL READ_CONTROL", detail_out) &&
               CheckBareReadAndEmptyRelativeWriteDenied(
                   device_nt, dev_utf8 + " low-IL", /*check_write_data=*/true,
                   detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, FILE_WRITE_DATA,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " low-IL FILE_WRITE_DATA",
                                   detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, GENERIC_WRITE,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " low-IL GENERIC_WRITE",
                                   detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, WRITE_DAC,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " low-IL WRITE_DAC",
                                   detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, WRITE_OWNER,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " low-IL WRITE_OWNER",
                                   detail_out) &&
               CheckCustomSdTrailingPaths(trailing_files, "low-IL",
                                          /*check_write_dac=*/true, detail_out);
      }));

  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "rc_only_device_access", rc_only, /*is_primary=*/true, timeout_ms,
      [device_nt, dev_utf8, trailing_files](std::string *detail_out) {
        return CheckNtCreateStatus(device_nt, nullptr,
                                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   fstest::nt::kFileOpen, STATUS_SUCCESS,
                                   dev_utf8 + " RC read-attrs", detail_out) &&
               CheckBareReadAndEmptyRelativeWriteDenied(
                   device_nt, dev_utf8 + " RC", /*check_write_data=*/true,
                   detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, FILE_WRITE_DATA,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " RC FILE_WRITE_DATA",
                                   detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, WRITE_DAC,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " RC WRITE_DAC", detail_out) &&
               CheckNtCreateStatus(device_nt, nullptr, WRITE_OWNER,
                                   fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                                   dev_utf8 + " RC WRITE_OWNER", detail_out) &&
               CheckCustomSdTrailingPaths(trailing_files, "RC",
                                          /*check_write_dac=*/false,
                                          detail_out);
      }));
}

// Gives RunImpersonatedCheck enough join headroom for up to two sequential
// timeout_ms-bounded FSCTLs (plus cancel drain) or an unexpected-mount
// WaitForFileSystemClosed so the outer join does not preempt *detail_out or
// skip the caller's elevated fallback release.
DWORD ImpersonatedStartJoinTimeoutMs(DWORD timeout_ms) noexcept {
  const uint64_t total =
      static_cast<uint64_t>(ClampGateSafetyTimeoutMs(timeout_ms)) +
      static_cast<uint64_t>(kCancelDrainTimeoutMs) * 2u;
  return (total < static_cast<uint64_t>(INFINITE)) ? static_cast<DWORD>(total)
                                                   : (INFINITE - 1u);
}

// Builds unsandboxed non-privileged primary tokens that pass
// DokanCaptureStartAuthContext (no restricting SIDs, not AppContainer, Medium
// IL) while failing DokanIsCallerPrivileged, so FSCTL_EVENT_START tests reach
// the flag-specific checks rather than being masked by the sandbox gate.
// Unlike BuildNonPrivilegedCallerTokens (which tests SDDL SY ACEs),
// filtered_admin_medium_il is kept even under LocalSystem because
// DokanIsCallerPrivileged checks SeTokenIsAdmin and SeLoadDriverPrivilege,
// both disabled by CreateFilteredAdminTokenWithIl.
void BuildUnsandboxedNonPrivilegedCallerTokens(
    std::vector<NamedPrimaryToken> *tokens_out) {
  tokens_out->clear();
  std::string error;

  fstest::core::UniqueHandle filtered;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-8192", &filtered, &error))
      << error;
  tokens_out->push_back({"filtered_admin_medium_il", std::move(filtered)});

  ASSERT_NO_FATAL_FAILURE(AppendConfiguredUnprivilegedUserToken(tokens_out));
}

bool CheckSessionMountDeviceSd(const EVENT_DRIVER_INFO &info, bool is_network,
                               bool expect_creator_write_denied,
                               const DeviceSdExpectations &exp,
                               std::string *detail_out) {
  const std::wstring dev_name =
      ExtractFixedWideStr(info.DeviceName, std::size(info.DeviceName));
  const std::wstring dev_nt = KernelDeviceToNtPath(dev_name);
  const std::string dev_utf8 = fstest::core::WideToUtf8(dev_nt);
  const wchar_t *expected_substr = is_network ? L"DokanRedirector" : L"Volume{";
  if (dev_nt.find(expected_substr) == std::wstring::npos) {
    *detail_out = "unexpected device name: " + dev_utf8;
    return false;
  }
  if (!CheckDeviceOwnerGroupAndMediumLabel(dev_nt, exp.default_dacl, exp,
                                           detail_out)) {
    return false;
  }
  if (!expect_creator_write_denied) {
    return true;
  }
  // Check both bare opens and empty-name relative reopens before the first
  // IOCTL_EVENT_WAIT so the pre-start create path is covered as well.
  return CheckNtCreateStatus(dev_nt, nullptr, WRITE_DAC, fstest::nt::kFileOpen,
                             STATUS_ACCESS_DENIED,
                             dev_utf8 + " creator WRITE_DAC", detail_out) &&
         CheckNtCreateStatus(dev_nt, nullptr, WRITE_OWNER,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             dev_utf8 + " creator WRITE_OWNER", detail_out) &&
         CheckBareReadAndEmptyRelativeWriteDenied(dev_nt, dev_utf8 + " creator",
                                                  /*check_write_data=*/false,
                                                  detail_out);
}

void VerifyNonPrivilegedSessionMountOwnerAndLabel(
    const char *caller_label, HANDLE caller_token, bool is_network,
    bool expect_creator_write_denied, const DeviceSdExpectations &exp,
    DWORD timeout_ms) {
  const std::string case_label =
      std::string(caller_label) + (is_network ? "_net" : "_disk");
  SCOPED_TRACE(case_label);
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();
  auto started_info = std::make_shared<EVENT_DRIVER_INFO>();
  auto mounted_flag = std::make_shared<std::atomic<bool>>(false);

  RunImpersonatedCheck(
      case_label.c_str(), caller_token, /*is_primary=*/true,
      ImpersonatedStartJoinTimeoutMs(timeout_ms),
      [is_network, expect_creator_write_denied, mp, exp, started_info,
       mounted_flag, timeout_ms](std::string *detail_out) {
        auto global =
            OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
        if (!global.ok()) {
          *detail_out = "OpenGlobalControlDevice failed: " +
                        fstest::core::FormatWin32Error(global.error);
          return false;
        }
        RawEventStartParams params;
        params.device_type =
            is_network ? DOKAN_NETWORK_FILE_SYSTEM : DOKAN_DISK_FILE_SYSTEM;
        params.flags = DOKAN_EVENT_CURRENT_SESSION;
        params.mount_point = mp;
        const std::vector<uint8_t> start_buf = PackEventStart(params);
        EVENT_DRIVER_INFO info{};
        const FsctlOutcome start_out = SendFsctlBounded(
            global.value->get(), FSCTL_EVENT_START, start_buf.data(),
            static_cast<ULONG>(start_buf.size()), &info, sizeof(info),
            timeout_ms);
        if (!start_out.ok() || info.Status != DOKAN_MOUNTED) {
          *detail_out = "FSCTL_EVENT_START failed: status=" +
                        fstest::core::FormatNtStatus(start_out.status) +
                        " driver_status=" + std::to_string(info.Status);
          return false;
        }
        *started_info = info;
        mounted_flag->store(true, std::memory_order_release);

        bool ok = CheckSessionMountDeviceSd(
            info, is_network, expect_creator_write_denied, exp, detail_out);
        const FsctlOutcome rel_out =
            ReleaseMountByNameRaw(global.value->get(), mp, timeout_ms);
        if (rel_out.timed_out || !rel_out.ok()) {
          *detail_out += (detail_out->empty() ? "" : "; ");
          *detail_out += "FSCTL_EVENT_RELEASE failed: " +
                         fstest::core::FormatNtStatus(rel_out.status);
          ok = false;
        }
        return ok;
      });

  if (WaitUntilMountAbsent(mp, timeout_ms)) {
    slot_guard.Disarm();
  } else if (mounted_flag->load(std::memory_order_acquire)) {
    CleanupUnexpectedStartMount(mp, *started_info, timeout_ms);
    if (WaitUntilMountAbsent(mp, timeout_ms)) {
      slot_guard.Disarm();
    }
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

struct DeviceSdMountCase {
  const char *label;
  bool is_network;
  bool use_custom_sd;
};

void VerifyMountedDeviceOwnerAndLabel(const DeviceSdMountCase &mc,
                                      std::span<const uint8_t> custom_sd_bytes,
                                      const DeviceSdExpectations &exp,
                                      HANDLE low_il, HANDLE rc_only,
                                      DWORD timeout_ms) {
  SCOPED_TRACE(mc.label);
  auto fs = ControllableFs::Create(L"DevSdVol");
  fs->SeedFile(L"\\sd_probe.txt", {'o', 'k'});
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  if (mc.is_network) {
    cfg.extra_options = DOKAN_OPTION_NETWORK;
    cfg.unc_name = MakeUniqueUncName(mc.use_custom_sd ? L"devsd_c" : L"devsd");
  }
  if (mc.use_custom_sd) {
    cfg.volume_security_descriptor.assign(custom_sd_bytes.begin(),
                                          custom_sd_bytes.end());
  }
  std::string error;
  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const wchar_t *expected_substr =
      mc.is_network ? L"DokanRedirector" : L"Volume{";
  ASSERT_NE(kernel_device.find(expected_substr), std::wstring::npos);
  const std::wstring dev_nt = KernelDeviceToNtPath(kernel_device);

  std::string detail;
  const auto &expected_dacl =
      mc.use_custom_sd ? exp.custom_dacl : exp.default_dacl;
  EXPECT_TRUE(
      CheckDeviceOwnerGroupAndMediumLabel(dev_nt, expected_dacl, exp, &detail))
      << detail;

  std::vector<std::wstring> custom_file_nts;
  if (mc.use_custom_sd) {
    custom_file_nts.push_back(dev_nt + L"\\sd_probe.txt");
    if (mc.is_network) {
      custom_file_nts.push_back(L"\\??\\UNC" + cfg.unc_name +
                                L"\\sd_probe.txt");
    }
  }
  VerifyDeviceLowIlAndRcAccess(dev_nt, custom_file_nts, low_il, rc_only,
                               timeout_ms);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
}

// Verifies all five named IoCreateDeviceSecure device objects carry explicit
// O:SY, G:SY, and S:(ML;;NW;;;ME), preserve their expected DACL and RC/Low-IL
// read-only opens, and deny Low-IL write-up (including WRITE_DAC, bare
// FILE_WRITE_DATA, and empty-name relative reopens).
TEST(IoctlSecurityAndBoundsSuite,
     NamedDevicesHaveSystemOwnerAndMediumMandatoryLabel) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  DeviceSdExpectations exp;
  std::vector<uint8_t> ba_sid;
  std::vector<uint8_t> wd_sid;
  std::vector<uint8_t> rc_sid;
  ASSERT_TRUE(MakeWellKnownSidBytes(WinLocalSystemSid, &exp.sys_sid));
  ASSERT_TRUE(MakeWellKnownSidBytes(WinMediumLabelSid, &exp.medium_sid));
  ASSERT_TRUE(MakeWellKnownSidBytes(WinBuiltinAdministratorsSid, &ba_sid));
  ASSERT_TRUE(MakeWellKnownSidBytes(WinWorldSid, &wd_sid));
  ASSERT_TRUE(MakeWellKnownSidBytes(WinRestrictedCodeSid, &rc_sid));

  constexpr ACCESS_MASK kGrGwGx =
      FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE;
  constexpr ACCESS_MASK kGrGx = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
  exp.default_dacl = {
      {exp.sys_sid, FILE_ALL_ACCESS},
      {ba_sid, kGrGwGx},
      {wd_sid, kGrGwGx},
      {rc_sid, kGrGx},
  };
  exp.custom_dacl = {
      {exp.sys_sid, FILE_ALL_ACCESS},
      {wd_sid, FILE_ALL_ACCESS},
      {rc_sid, kGrGx},
  };

  std::string error;
  fstest::core::UniqueHandle low_il;
  ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
  fstest::core::UniqueHandle rc_only;
  ASSERT_TRUE(CreateSingleSidRestrictedToken(WinRestrictedCodeSid, "rc-only",
                                             &rc_only, &error))
      << error;

  struct GlobalTarget {
    const char *label;
    const wchar_t *path;
  };
  constexpr std::array<GlobalTarget, 3> kGlobalDevices = {{
      {"global_cdo", L"\\Device\\Dokan_" DOKAN_MAJOR_API_VERSION},
      {"global_fs_disk", L"\\Device\\DokanFs" DOKAN_MAJOR_API_VERSION},
      {"global_fs_cd", L"\\Device\\DokanCdFs" DOKAN_MAJOR_API_VERSION},
  }};
  for (const GlobalTarget &target : kGlobalDevices) {
    SCOPED_TRACE(target.label);
    const std::wstring dev_nt(target.path);
    std::string detail;
    EXPECT_TRUE(CheckDeviceOwnerGroupAndMediumLabel(dev_nt, exp.default_dacl,
                                                    exp, &detail))
        << detail;
    VerifyDeviceLowIlAndRcAccess(dev_nt, /*custom_sd_file_nts=*/{},
                                 low_il.get(), rc_only.get(), timeout_ms);
  }

  // Include non-SYSTEM O:/G: and a Low-IL SACL in the custom SD to confirm
  // DokanSetVolumeSecurity applies only the 3-ACE DACL and preserves O:SY,
  // G:SY, and S:(ML;;NW;;;ME). Granting WD GA keeps Low-IL WRITE_DAC and
  // FILE_WRITE_DATA denials strictly governed by the mandatory label.
  auto custom_sd = fstest::core::SddlToSecurityDescriptor(
      L"O:BAG:BAD:P(A;;GA;;;SY)(A;;GA;;;WD)(A;;GRGX;;;RC)S:(ML;;NW;;;LW)");
  ASSERT_TRUE(custom_sd.ok())
      << fstest::core::FormatWin32Error(custom_sd.error);
  const DWORD custom_sd_len =
      ::GetSecurityDescriptorLength(custom_sd.value->get());
  ASSERT_GT(custom_sd_len, 0u);
  const std::span<const uint8_t> custom_sd_bytes(
      static_cast<const uint8_t *>(custom_sd.value->get()), custom_sd_len);

  constexpr std::array<DeviceSdMountCase, 4> kMountCases = {{
      {"disk_default_sd", false, false},
      {"disk_custom_sd", false, true},
      {"network_default_sd", true, false},
      {"network_custom_sd", true, true},
  }};
  for (const DeviceSdMountCase &mc : kMountCases) {
    ASSERT_NO_FATAL_FAILURE(VerifyMountedDeviceOwnerAndLabel(
        mc, custom_sd_bytes, exp, low_il.get(), rc_only.get(), timeout_ms));
  }

  // Confirm per-session mounts initiated by non-privileged callers (without
  // SeRestorePrivilege) also receive O:SY, G:SY, and S:(ML;;NW;;;ME). Under
  // LocalSystem, filtered_admin_medium_il still carries TokenUser S-1-5-18 and
  // matches (A;;GA;;;SY), so skip creator WRITE_DAC/WRITE_OWNER denial only
  // when the creator token user equals S-1-5-18.
  std::vector<NamedPrimaryToken> creators;
  ASSERT_NO_FATAL_FAILURE(BuildUnsandboxedNonPrivilegedCallerTokens(&creators));
  ASSERT_FALSE(creators.empty());
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");
  bool saw_non_system_creator = false;
  for (const NamedPrimaryToken &creator : creators) {
    std::vector<uint8_t> creator_sid;
    ASSERT_TRUE(QueryTokenUserSidBytes(creator.token.get(), &creator_sid))
        << creator.label;
    const bool expect_creator_write_denied =
        !SidBytesEqual(creator_sid, exp.sys_sid);
    saw_non_system_creator =
        saw_non_system_creator || expect_creator_write_denied;
    for (const bool is_network : {false, true}) {
      ASSERT_NO_FATAL_FAILURE(VerifyNonPrivilegedSessionMountOwnerAndLabel(
          creator.label, creator.token.get(), is_network,
          expect_creator_write_denied, exp, timeout_ms));
    }
  }
  ::testing::Test::RecordProperty("non_system_creator_tested",
                                  saw_non_system_creator ? "1" : "0");
}

bool CheckDiskDeviceOpensForNonPrivilegedCaller(const std::wstring &device_nt,
                                                std::string *detail_out) {
  constexpr ACCESS_MASK kReadAttrs = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  auto bare = fstest::core::NtCreateFilePath(
      device_nt, kReadAttrs, 0u, kShareAll, fstest::nt::kFileOpen, 0u);
  if (!bare.ok() || bare.information != fstest::nt::kFileOpened) {
    *detail_out = "disk bare open failed: status=" +
                  fstest::core::FormatNtStatus(bare.status) +
                  " info=" + std::to_string(bare.information);
    return false;
  }
  // IopParseDevice routes both empty and unrooted relative opens against an
  // FO_DIRECT_DEVICE_OPEN handle through the mounted VPB to volDeviceObject
  // (Vcb != NULL), where DokanResolveRelatedCreateFileName rejects both with
  // STATUS_INVALID_PARAMETER (including rights outside the default SDDL, since
  // FILE_DEVICE_SECURE_OPEN stays clear on default-SD disk devices).
  if (!CheckNtCreateStatus(L"", bare.value->get(), kReadAttrs,
                           fstest::nt::kFileOpen, STATUS_INVALID_PARAMETER,
                           "disk relative empty", detail_out) ||
      !CheckNtCreateStatus(L"sub", bare.value->get(), kReadAttrs,
                           fstest::nt::kFileOpen, STATUS_INVALID_PARAMETER,
                           "disk relative sub", detail_out)) {
    return false;
  }
  for (const AccessRightCase &right : kDefaultSddlDisallowedRights) {
    const std::string label = std::string("disk [") + right.name + "]";
    if (!CheckNtCreateStatus(device_nt, nullptr, right.mask,
                             fstest::nt::kFileOpen, STATUS_ACCESS_DENIED,
                             label + " bare", detail_out) ||
        !CheckNtCreateStatus(L"", bare.value->get(), right.mask,
                             fstest::nt::kFileOpen, STATUS_INVALID_PARAMETER,
                             label + " relative empty", detail_out)) {
      return false;
    }
  }
  return true;
}

// Verifies direct (FO_DIRECT_DEVICE_OPEN) bare opens of a per-mount
// diskDeviceObject report FILE_OPENED, and that relative and trailing-name
// opens against it never yield a direct diskDeviceObject handle. On a mounted
// FILE_DEVICE_DISK, IopParseDevice sets FO_DIRECT_DEVICE_OPEN only when
// RemainingName is empty and RelatedFileObject is NULL, routing empty/unrooted
// relative opens (rejected with STATUS_INVALID_PARAMETER by
// DokanResolveRelatedCreateFileName) as well as trailing-name and
// rooted-relative opens through the VPB to volDeviceObject (Vcb != NULL).
TEST(IoctlSecurityAndBoundsSuite,
     DiskDeviceRejectsTrailingNameAndRelativeOpens) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr ACCESS_MASK kReadAttrs = FILE_READ_ATTRIBUTES | SYNCHRONIZE;

  auto fs = ControllableFs::Create(L"DiskOpenVol");
  fs->SeedFile(L"\\existing.txt", {'o', 'k'});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto sub_creates = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kCreate, [sub_creates](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\SUB") {
      sub_creates->fetch_add(1, std::memory_order_relaxed);
    }
    return false;
  });

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(kernel_device);

  auto disk = fstest::core::NtCreateFilePath(
      device_nt, kReadAttrs, 0u, kShareAll, fstest::nt::kFileOpen, 0u);
  ASSERT_EQ(disk.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disk.status);
  ASSERT_TRUE(disk.value.has_value());
  EXPECT_EQ(disk.information, fstest::nt::kFileOpened);

  // Confirm the handle targets diskDeviceObject (Vcb == NULL) rather than
  // volDeviceObject, which rejects FSCTL_EVENT_PROCESS_N_PULL.
  const FsctlOutcome disk_pull =
      SendFsctlBounded(disk.value->get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr,
                       0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(disk_pull.timed_out);
  EXPECT_EQ(disk_pull.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disk_pull.status);

  auto disk_attr_only =
      fstest::core::NtCreateFilePath(device_nt, FILE_READ_ATTRIBUTES, 0u,
                                     kShareAll, fstest::nt::kFileOpen, 0u);
  EXPECT_EQ(disk_attr_only.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disk_attr_only.status);
  EXPECT_EQ(disk_attr_only.information, fstest::nt::kFileOpened);
  disk_attr_only.value.reset();

  // Both empty and unrooted relative opens route via the mounted VPB to
  // volDeviceObject (DokanResolveRelatedCreateFileName), so L"sub" returns
  // STATUS_INVALID_PARAMETER rather than DokanHandleNonVolumeCreate's
  // STATUS_OBJECT_NAME_INVALID. The Vcb == NULL rejection branches on
  // diskDeviceObject guard direct kernel/filter-built IRPs and are exercised
  // from user mode on the VPB-less global CDOs above.
  std::string detail;
  EXPECT_TRUE(CheckNtCreateStatus(
      L"", disk.value->get(), kReadAttrs, fstest::nt::kFileOpen,
      STATUS_INVALID_PARAMETER, "disk relative empty", &detail))
      << detail;
  EXPECT_TRUE(CheckNtCreateStatus(
      L"sub", disk.value->get(), kReadAttrs, fstest::nt::kFileOpen,
      STATUS_INVALID_PARAMETER, "disk relative sub", &detail))
      << detail;

  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");
  for (const NamedPrimaryToken &caller : callers) {
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        caller.label, caller.token.get(), /*is_primary=*/true, timeout_ms,
        [device_nt](std::string *detail_out) {
          return CheckDiskDeviceOpensForNonPrivilegedCaller(device_nt,
                                                            detail_out);
        }));
  }
  EXPECT_EQ(sub_creates->load(std::memory_order_relaxed), 0);

  // Trailing-name and rooted-relative opens likewise route through the mounted
  // VPB to volDeviceObject (Vcb != NULL); verify they never return a direct
  // diskDeviceObject handle.
  EXPECT_TRUE(CheckNtCreateStatus(
      device_nt + L"\\sub", nullptr, kReadAttrs, fstest::nt::kFileOpen,
      STATUS_OBJECT_NAME_NOT_FOUND, "disk trailing missing \\sub", &detail))
      << detail;
  EXPECT_GE(sub_creates->load(std::memory_order_relaxed), 1);

  for (const bool is_relative : {false, true}) {
    SCOPED_TRACE(is_relative ? "rooted_relative" : "trailing_existing");
    auto vol_file = fstest::core::NtCreateFilePath(
        is_relative ? std::wstring(L"\\existing.txt")
                    : (device_nt + L"\\existing.txt"),
        kReadAttrs, 0u, kShareAll, fstest::nt::kFileOpen, 0u,
        is_relative ? disk.value->get() : nullptr);
    ASSERT_EQ(vol_file.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(vol_file.status);
    ASSERT_TRUE(vol_file.value.has_value());
    const FsctlOutcome vol_pull =
        SendFsctlBounded(vol_file.value->get(), FSCTL_EVENT_PROCESS_N_PULL,
                         nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(vol_pull.timed_out);
    EXPECT_EQ(vol_pull.status, STATUS_INVALID_DEVICE_REQUEST)
        << fstest::core::FormatNtStatus(vol_pull.status);
  }

  disk.value.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
}

bool CheckFileOpenGrantsAccess(const std::wstring &nt_path,
                               ACCESS_MASK desired_access,
                               ACCESS_MASK required_granted, const char *what,
                               std::string *detail_out) {
  auto opened = fstest::core::NtCreateFilePath(
      nt_path, desired_access, 0u, kShareAll, fstest::nt::kFileOpen, 0u);
  if (!opened.ok()) {
    *detail_out = std::string(what) + " open failed: " +
                  fstest::core::FormatNtStatus(opened.status);
    return false;
  }
  const auto granted = QueryObjectGrantedAccess(opened.value->get());
  if (!granted.ok()) {
    *detail_out = std::string(what) + " QueryObjectGrantedAccess failed: " +
                  fstest::core::FormatNtStatus(granted.status);
    return false;
  }
  if ((*granted.value & required_granted) != required_granted) {
    *detail_out = std::string(what) + " missing expected granted bits (got " +
                  std::to_string(*granted.value) + ")";
    return false;
  }
  return true;
}

bool CheckDefaultSdFileDeleteAndWriteDac(const std::wstring &dac_nt_path,
                                         const std::wstring &del_nt_path,
                                         std::string *detail_out) {
  if (!CheckFileOpenGrantsAccess(dac_nt_path,
                                 WRITE_DAC | READ_CONTROL | SYNCHRONIZE,
                                 WRITE_DAC, "WRITE_DAC", detail_out) ||
      !CheckFileOpenGrantsAccess(dac_nt_path, WRITE_OWNER | SYNCHRONIZE,
                                 WRITE_OWNER, "WRITE_OWNER", detail_out) ||
      !CheckFileOpenGrantsAccess(dac_nt_path, GENERIC_ALL,
                                 DELETE | WRITE_DAC | WRITE_OWNER,
                                 "GENERIC_ALL", detail_out)) {
    return false;
  }

  auto del_h = fstest::core::NtCreateFilePath(
      del_nt_path, DELETE | SYNCHRONIZE, 0u, kShareAll, fstest::nt::kFileOpen,
      FILE_SYNCHRONOUS_IO_NONALERT);
  if (!del_h.ok()) {
    *detail_out =
        "DELETE open failed: " + fstest::core::FormatNtStatus(del_h.status);
    return false;
  }
  const auto granted = QueryObjectGrantedAccess(del_h.value->get());
  if (!granted.ok()) {
    *detail_out = "DELETE QueryObjectGrantedAccess failed: " +
                  fstest::core::FormatNtStatus(granted.status);
    return false;
  }
  if ((*granted.value & DELETE) != DELETE) {
    *detail_out = "DELETE handle did not retain DELETE access (got " +
                  std::to_string(*granted.value) + ")";
    return false;
  }
  const auto disp = fstest::core::SetDisposition(del_h.value->get(),
                                                 /*delete_file=*/true);
  if (!disp.ok()) {
    *detail_out = "SetDisposition(true) failed: " +
                  fstest::core::FormatNtStatus(disp.status);
    return false;
  }
  del_h.value.reset();

  return CheckNtCreateStatus(
      del_nt_path, nullptr, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      fstest::nt::kFileOpen, STATUS_OBJECT_NAME_NOT_FOUND, "post-delete reopen",
      detail_out);
}

// Confirms default-SD disk and network mounts (VolumeSecurityDescriptorLength
// == 0) keep FILE_DEVICE_SECURE_OPEN clear so non-elevated callers can still
// open files with DELETE, WRITE_DAC, WRITE_OWNER, and GENERIC_ALL. Post-open
// FSCTL_UNLOAD verification (ActiveControlHandles rollback on rejected global
// CDO opens, bare disk open/close releasing ActiveDiskDevices, and VPB-routed
// relative-open Vcb->OpenFileCount rollback) lives in
// UnloadSuite.RejectedNonVolumeOpensDoNotLeakUnloadRefs (and runs after this
// suite in full runs) so driver reloads stay confined to UnloadSuite.
TEST(IoctlSecurityAndBoundsSuite,
     DefaultSdMountedVolumeStillAllowsDeleteAndWriteDac) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");

  for (const bool is_network : {false, true}) {
    SCOPED_TRACE(is_network ? "network" : "disk");
    auto fs =
        ControllableFs::Create(is_network ? L"DefSdNetVol" : L"DefSdDiskVol");
    fs->SeedFile(L"\\dac_probe.txt", {'d', 'a', 'c'});
    for (size_t i = 0; i < callers.size(); ++i) {
      fs->SeedFile(L"\\del_drv_" + std::to_wstring(i) + L".txt", {'x'});
      if (is_network) {
        fs->SeedFile(L"\\del_unc_" + std::to_wstring(i) + L".txt", {'y'});
      }
    }

    MountConfig cfg;
    cfg.kind = MountKind::kDriveLetter;
    if (is_network) {
      cfg.extra_options = DOKAN_OPTION_NETWORK;
      cfg.unc_name = MakeUniqueUncName(L"defsd");
    }
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring drv_dac =
        fstest::core::VerbatimToNtPath(mount.Path(L"dac_probe.txt"));
    const std::wstring unc_prefix = L"\\??\\UNC" + cfg.unc_name + L"\\";
    for (size_t i = 0; i < callers.size(); ++i) {
      const std::wstring drv_del = fstest::core::VerbatimToNtPath(
          mount.Path(L"del_drv_" + std::to_wstring(i) + L".txt"));
      const std::wstring unc_dac = unc_prefix + L"dac_probe.txt";
      const std::wstring unc_del =
          unc_prefix + L"del_unc_" + std::to_wstring(i) + L".txt";
      ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
          callers[i].label, callers[i].token.get(), /*is_primary=*/true,
          timeout_ms,
          [is_network, drv_dac, drv_del, unc_dac,
           unc_del](std::string *detail_out) {
            if (!CheckDefaultSdFileDeleteAndWriteDac(drv_dac, drv_del,
                                                     detail_out)) {
              *detail_out = "drive: " + *detail_out;
              return false;
            }
            if (is_network && !CheckDefaultSdFileDeleteAndWriteDac(
                                  unc_dac, unc_del, detail_out)) {
              *detail_out = "unc: " + *detail_out;
              return false;
            }
            return true;
          }));
    }

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
    EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
  }
}

struct MountEntrySnapshot {
  std::wstring device_name;
  std::wstring unc_name;
  ULONG type = 0;
  ULONG session_id = 0;
  ULONG64 mount_options = 0;
};

// Queries active Dokan mount entries (including empty-MountPoint mounts, or
// only entries with a non-empty UNCName when unc_only is true) using the
// current caller context, sorted by kernel DeviceName.
bool SnapshotMountEntries(bool unc_only,
                          std::vector<MountEntrySnapshot> *entries_out,
                          std::string *error_out) {
  entries_out->clear();
  const auto &api = GetDokanApi();
  ULONG count = 0;
  const DOKAN_MOUNT_POINT_INFO *list =
      api.GetMountPointList(static_cast<BOOL>(unc_only), &count);
  if (list == nullptr) {
    *error_out = "DokanGetMountPointList failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  entries_out->reserve(count);
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  ULONG walked = 0;
  for (; walked < count && entry != nullptr;
       ++walked, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    entries_out->push_back({entry->DeviceName, entry->UNCName, entry->Type,
                            entry->SessionId, entry->MountOptions});
  }
  const bool chain_ok = (walked == count) && (count == 0 || entry == nullptr);
  api.ReleaseMountPointList(list);
  if (!chain_ok) {
    entries_out->clear();
    *error_out = "DokanGetMountPointList NextEntryOffset chain mismatch";
    return false;
  }
  std::sort(entries_out->begin(), entries_out->end(),
            [](const MountEntrySnapshot &a, const MountEntrySnapshot &b) {
              return a.device_name < b.device_name;
            });
  return true;
}

bool SnapshotActiveMountEntries(std::vector<MountEntrySnapshot> *entries_out,
                                std::string *error_out) {
  return SnapshotMountEntries(/*unc_only=*/false, entries_out, error_out);
}

bool SnapshotActiveUncMountEntries(std::vector<MountEntrySnapshot> *entries_out,
                                   std::string *error_out) {
  return SnapshotMountEntries(/*unc_only=*/true, entries_out, error_out);
}

std::vector<std::wstring> ExtractDeviceNames(
    const std::vector<MountEntrySnapshot> &entries) {
  std::vector<std::wstring> names;
  names.reserve(entries.size());
  for (const auto &entry : entries) {
    names.push_back(entry.device_name);
  }
  return names;
}

bool ContainsDeviceName(const std::vector<std::wstring> &device_names,
                        const std::wstring &target) {
  return std::any_of(device_names.begin(), device_names.end(),
                     [&target](const std::wstring &name) {
                       return ::_wcsicmp(name.c_str(), target.c_str()) == 0;
                     });
}

const MountEntrySnapshot *FindMountEntryByDevice(
    const std::vector<MountEntrySnapshot> &entries,
    const std::wstring &device_nt_path) {
  for (const auto &entry : entries) {
    if (::_wcsicmp(entry.device_name.c_str(), device_nt_path.c_str()) == 0) {
      return &entry;
    }
  }
  return nullptr;
}

bool WaitUntilMountDeviceAbsent(const std::wstring &device_nt_path,
                                DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    std::vector<MountEntrySnapshot> entries;
    std::string error;
    if (SnapshotActiveMountEntries(&entries, &error) &&
        FindMountEntryByDevice(entries, device_nt_path) == nullptr) {
      return true;
    }
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    ::Sleep(25);
  }
}

void ReleaseDeviceByNtPath(const std::wstring &device_nt_path,
                           DWORD timeout_ms) {
  auto disk = OpenNtObject(device_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (disk.ok()) {
    static_cast<void>(SendFsctlBounded(disk.value->get(), FSCTL_EVENT_RELEASE,
                                       nullptr, 0, nullptr, 0, timeout_ms));
  }
}

bool CheckRawEventStartRejected(HANDLE global_handle,
                                const RawEventStartParams &params,
                                NTSTATUS expected_status, DWORD timeout_ms,
                                std::wstring *unexpected_device_out,
                                std::string *detail_out) {
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome out = SendPackedEventStart(
      global_handle, PackEventStart(params), &info, timeout_ms);
  if (out.ok() && info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    const std::wstring dev = ExtractDriverDeviceName(info);
    if (!dev.empty()) {
      *unexpected_device_out = KernelDeviceToNtPath(dev);
    }
    // Issue the release in the caller's context (so per-session symlink
    // removal uses the same device map); callers wait for absence and run the
    // elevated fallback outside RunImpersonatedCheck.
    ReleaseDeviceByDriverInfo(info, timeout_ms);
  }
  if (out.timed_out || out.status != expected_status || out.information != 0u) {
    *detail_out =
        "FSCTL_EVENT_START expected " +
        fstest::core::FormatNtStatus(expected_status) +
        " (info=0), got timed_out=" + std::to_string(out.timed_out ? 1 : 0) +
        " status=" + fstest::core::FormatNtStatus(out.status) +
        " info=" + std::to_string(out.information) +
        " driver_status=" + std::to_string(info.Status);
    return false;
  }
  return true;
}

bool CheckRawEventStartFailedInfo(HANDLE global_handle,
                                  const RawEventStartParams &params,
                                  NTSTATUS expected_detail, DWORD timeout_ms,
                                  std::wstring *unexpected_device_out,
                                  std::string *detail_out) {
  const std::vector<uint8_t> packed = PackEventStart(params);
  EVENT_DRIVER_INFO info{};
  std::memset(&info, kRejectPoisonByte, sizeof(info));
  const FsctlOutcome out = SendFsctlBounded(
      global_handle, FSCTL_EVENT_START, packed.data(),
      static_cast<ULONG>(packed.size()), &info, sizeof(info), timeout_ms);
  if (out.ok() && out.information >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
      info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    const std::wstring dev = ExtractDriverDeviceName(info);
    if (!dev.empty()) {
      *unexpected_device_out = KernelDeviceToNtPath(dev);
    }
    ReleaseDeviceByDriverInfo(info, timeout_ms);
  }
  const ULONG64 expected_features =
      DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS;
  const bool header_ok =
      !out.timed_out && out.status == STATUS_SUCCESS &&
      out.information == DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
      info.StructSize == DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
      info.DriverVersion == static_cast<ULONG>(DOKAN_DRIVER_VERSION) &&
      info.MinorVersion == DOKAN_DRIVER_MINOR_VERSION &&
      info.Status == static_cast<ULONG>(DOKAN_START_FAILED) &&
      info.SupportedFeatures == expected_features &&
      info.DetailStatus == expected_detail && info.DeviceNumber == 0u &&
      info.MountId == 0u && info.ActualDriveLetter == L'\0' &&
      info.Reserved0 == 0u && info.ActiveFeatures == 0ULL &&
      info.Reserved1 == 0u && IsDeviceNameAllZero(info);
  if (!header_ok) {
    *detail_out =
        "FSCTL_EVENT_START expected DOKAN_START_FAILED detail=" +
        fstest::core::FormatNtStatus(expected_detail) +
        ", got timed_out=" + std::to_string(out.timed_out ? 1 : 0) +
        " status=" + fstest::core::FormatNtStatus(out.status) +
        " info=" + std::to_string(out.information) +
        " driver_status=" + std::to_string(info.Status) +
        " detail=" + fstest::core::FormatNtStatus(info.DetailStatus) +
        " active_features=" + std::to_string(info.ActiveFeatures) +
        " dev_zero=" + std::to_string(IsDeviceNameAllZero(info) ? 1 : 0);
    return false;
  }
  return true;
}

void ExpectNoNewMountEntries(const std::vector<std::wstring> &before_devices) {
  std::vector<MountEntrySnapshot> after;
  std::string error;
  ASSERT_TRUE(SnapshotActiveMountEntries(&after, &error)) << error;
  for (const auto &entry : after) {
    EXPECT_TRUE(ContainsDeviceName(before_devices, entry.device_name))
        << "unexpected new mount device: "
        << fstest::core::WideToUtf8(entry.device_name);
  }
}

void ExpectMountMgrAutoMountUnchanged(HANDLE mgr_handle,
                                      bool initial_auto_mount) {
  bool observed_auto_mount = !initial_auto_mount;
  std::string error;
  ASSERT_TRUE(QueryMountMgrAutoMount(mgr_handle, &observed_auto_mount, &error))
      << error;
  EXPECT_EQ(observed_auto_mount, initial_auto_mount);
}

void EnsureMountDeviceReleased(const std::wstring &device_nt_path,
                               DWORD timeout_ms) {
  if (device_nt_path.empty()) {
    return;
  }
  std::vector<MountEntrySnapshot> entries;
  std::string error;
  if (!SnapshotActiveMountEntries(&entries, &error) ||
      FindMountEntryByDevice(entries, device_nt_path) != nullptr) {
    ReleaseDeviceByNtPath(device_nt_path, timeout_ms);
  }
  EXPECT_TRUE(WaitUntilMountDeviceAbsent(device_nt_path, timeout_ms));
}

// Releases a single newly created mount whose UNCName uniquely matches
// expected_unc (if a rejected mount unexpectedly succeeded). Never sweeps
// unrelated mounts when the match is missing or ambiguous, leaving the caller
// to abandon the handle instead.
bool ReleaseSingleNewDeviceByUnc(
    const std::vector<std::wstring> &before_devices,
    const std::wstring &expected_unc, DWORD timeout_ms, std::string *note_out) {
  std::vector<MountEntrySnapshot> after;
  std::string error;
  if (!SnapshotActiveMountEntries(&after, &error)) {
    *note_out = "snapshot failed: " + error;
    return false;
  }
  std::vector<std::wstring> matches;
  for (const auto &entry : after) {
    if (!ContainsDeviceName(before_devices, entry.device_name) &&
        ::_wcsicmp(entry.unc_name.c_str(), expected_unc.c_str()) == 0) {
      matches.push_back(entry.device_name);
    }
  }
  if (matches.size() != 1u) {
    *note_out = "refusing to sweep mounts; expected 1 new UNC match, found " +
                std::to_string(matches.size());
    return false;
  }
  ReleaseDeviceByNtPath(matches[0], timeout_ms);
  return true;
}

bool ReleaseUnexpectedDllMount(
    const DokanApi &api, DOKAN_HANDLE handle, const std::wstring &mount_point,
    const std::wstring &unc_name, ULONG64 options,
    const std::vector<std::wstring> &before_call_devices, DWORD timeout_ms,
    std::string *note_out) {
  bool release_issued = false;
  if (!unc_name.empty()) {
    release_issued = ReleaseSingleNewDeviceByUnc(before_call_devices, unc_name,
                                                 timeout_ms, note_out);
  } else if (!mount_point.empty() &&
             (options & DOKAN_OPTION_MOUNT_MANAGER) == 0ULL) {
    release_issued = api.RemoveMountPoint(mount_point.c_str()) != FALSE;
    if (!release_issued) {
      *note_out = "DokanRemoveMountPoint returned FALSE";
    }
  } else {
    *note_out = "no unique UNC or fixed mount point for safe release";
  }
  const DWORD wait_ms = release_issued ? timeout_ms : 0u;
  if (api.WaitForFileSystemClosed(handle, wait_ms) == WAIT_OBJECT_0) {
    api.CloseHandle(handle);
    return true;
  }
  MarkMountAbandoned();
  return false;
}

bool CheckCreateFileSystemRejected(const wchar_t *mount_point,
                                   const wchar_t *unc_name, ULONG64 options,
                                   int expected_rc, DWORD timeout_ms,
                                   std::string *detail_out,
                                   DWORD *last_error_out = nullptr) {
  struct PinnedState {
    std::shared_ptr<ControllableFs> fs;
    DOKAN_OPERATIONS ops{};
    DOKAN_OPTIONS opts{};
    std::wstring mp_storage;
    std::wstring unc_storage;
  };
  auto state = std::make_unique<PinnedState>();
  state->fs = ControllableFs::Create(L"RejectStartVol");
  state->ops = state->fs->BuildOperations();
  state->opts.StructSize = sizeof(state->opts);
  state->opts.Version = DOKAN_VERSION;
  state->opts.Options = options;
  state->opts.GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
  if (mount_point != nullptr) {
    state->mp_storage = mount_point;
    state->opts.MountPoint = state->mp_storage.c_str();
  }
  if (unc_name != nullptr) {
    state->unc_storage = unc_name;
    state->opts.UNCName = state->unc_storage.c_str();
  }
  state->opts.AllocationUnitSize = 4096;
  state->opts.SectorSize = 512;

  std::vector<std::wstring> before_call_devices;
  if (!state->unc_storage.empty()) {
    std::vector<MountEntrySnapshot> before_call;
    if (!SnapshotActiveMountEntries(&before_call, detail_out)) {
      return false;
    }
    before_call_devices = ExtractDeviceNames(before_call);
  }

  const auto &api = GetDokanApi();
  DOKAN_HANDLE handle = nullptr;
  ::SetLastError(ERROR_SUCCESS);
  const int rc = api.CreateFileSystem(&state->opts, &state->ops, &handle);
  const DWORD last_error = ::GetLastError();
  if (last_error_out != nullptr) {
    *last_error_out = last_error;
  }
  if (rc == DOKAN_SUCCESS && handle != nullptr) {
    std::string cleanup_note;
    if (!ReleaseUnexpectedDllMount(
            api, handle, state->mp_storage, state->unc_storage, options,
            before_call_devices, timeout_ms, &cleanup_note)) {
      static_cast<void>(state.release());
    }
    *detail_out = "DokanCreateFileSystem unexpectedly succeeded";
    if (!cleanup_note.empty()) {
      *detail_out += " (" + cleanup_note + ")";
    }
    return false;
  }
  if (rc != expected_rc || handle != nullptr ||
      state->opts.Options != options) {
    *detail_out =
        "DokanCreateFileSystem expected rc=" + std::to_string(expected_rc) +
        " got rc=" + std::to_string(rc) +
        " handle_null=" + std::to_string(handle == nullptr ? 1 : 0) +
        " options=" + std::to_string(state->opts.Options);
    return false;
  }
  return true;
}

void RunImpersonatedStartRejection(
    const std::string &label, HANDLE token,
    const std::shared_ptr<fstest::core::UniqueHandle> &preopen,
    const RawEventStartParams &params, NTSTATUS expected_status,
    DWORD timeout_ms) {
  auto unexpected_dev = std::make_shared<std::wstring>();
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      label.c_str(), token, /*is_primary=*/true,
      ImpersonatedStartJoinTimeoutMs(timeout_ms),
      [preopen, params, expected_status, timeout_ms,
       unexpected_dev](std::string *detail_out) {
        return CheckRawEventStartRejected(preopen->get(), params,
                                          expected_status, timeout_ms,
                                          unexpected_dev.get(), detail_out);
      }));
  EnsureMountDeviceReleased(*unexpected_dev, timeout_ms);
}

void RunImpersonatedStartFailedInfo(
    const std::string &label, HANDLE token,
    const std::shared_ptr<fstest::core::UniqueHandle> &preopen,
    const RawEventStartParams &params, NTSTATUS expected_detail,
    DWORD timeout_ms) {
  auto unexpected_dev = std::make_shared<std::wstring>();
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      label.c_str(), token, /*is_primary=*/true,
      ImpersonatedStartJoinTimeoutMs(timeout_ms),
      [preopen, params, expected_detail, timeout_ms,
       unexpected_dev](std::string *detail_out) {
        return CheckRawEventStartFailedInfo(preopen->get(), params,
                                            expected_detail, timeout_ms,
                                            unexpected_dev.get(), detail_out);
      }));
  EnsureMountDeviceReleased(*unexpected_dev, timeout_ms);
}

// Verifies DOKAN_NETWORK_FILE_SYSTEM combined with DOKAN_EVENT_MOUNT_MANAGER is
// rejected via Tier 2 DOKAN_START_FAILED + DetailStatus
// STATUS_INVALID_PARAMETER for empty, drive-letter, and directory mount points
// (both elevated and unsandboxed non-privileged callers) without creating a
// mount entry or changing Mount Manager AutoMount, and that
// DokanCreateFileSystem rejects DOKAN_OPTION_NETWORK |
// DOKAN_OPTION_MOUNT_MANAGER with DOKAN_MOUNT_POINT_ERROR without mutating
// caller options.
TEST(IoctlSecurityAndBoundsSuite,
     NetworkMountWithMountManagerRejectedEmptyAndNonEmpty) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  MountSlot drive_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&drive_slot, &error)) << error;
  SlotAbandonGuard drive_guard(&drive_slot);
  MountSlot dir_slot;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);

  fstest::core::UniqueHandle mgr_handle(
      ::CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(mgr_handle.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  bool initial_auto_mount = true;
  ASSERT_TRUE(
      QueryMountMgrAutoMount(mgr_handle.get(), &initial_auto_mount, &error))
      << error;

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto preopen =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildUnsandboxedNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);

  const std::wstring unc = MakeUniqueUncName(L"netmm");
  struct RawCase {
    const char *label;
    std::wstring mount_point;
    std::wstring unc_name;
    ULONG64 flags;
  };
  const std::array<RawCase, 6> raw_cases = {{
      {"empty_mp_empty_unc", L"", L"", DOKAN_EVENT_MOUNT_MANAGER},
      {"empty_mp_with_unc", L"", unc, DOKAN_EVENT_MOUNT_MANAGER},
      {"empty_mp_current_session", L"", L"",
       DOKAN_EVENT_MOUNT_MANAGER | DOKAN_EVENT_CURRENT_SESSION},
      {"drive_letter_with_unc", drive_slot.mount_point(), unc,
       DOKAN_EVENT_MOUNT_MANAGER},
      {"drive_letter_current_session", drive_slot.mount_point(), L"",
       DOKAN_EVENT_MOUNT_MANAGER | DOKAN_EVENT_CURRENT_SESSION},
      {"directory_mp_with_unc", dir_slot.mount_point(), unc,
       DOKAN_EVENT_MOUNT_MANAGER},
  }};

  for (const auto &tc : raw_cases) {
    SCOPED_TRACE(tc.label);
    RawEventStartParams params;
    params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
    params.mount_point = tc.mount_point;
    params.unc_name = tc.unc_name;
    params.flags = tc.flags;

    std::wstring unexpected_dev;
    std::string detail;
    EXPECT_TRUE(CheckRawEventStartFailedInfo(
        preopen->get(), params, STATUS_INVALID_PARAMETER, timeout_ms,
        &unexpected_dev, &detail))
        << "elevated: " << detail;
    EnsureMountDeviceReleased(unexpected_dev, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    ASSERT_NO_FATAL_FAILURE(
        ExpectMountMgrAutoMountUnchanged(mgr_handle.get(), initial_auto_mount));

    for (const auto &caller : callers) {
      const std::string label = std::string(caller.label) + "/" + tc.label;
      ASSERT_NO_FATAL_FAILURE(RunImpersonatedStartFailedInfo(
          label, caller.token.get(), preopen, params, STATUS_INVALID_PARAMETER,
          timeout_ms));
      ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
      ASSERT_NO_FATAL_FAILURE(ExpectMountMgrAutoMountUnchanged(
          mgr_handle.get(), initial_auto_mount));
    }
  }

  struct DllCase {
    const char *label;
    const wchar_t *mount_point;
  };
  const std::array<DllCase, 4> dll_cases = {{
      {"dll_drive_letter", drive_slot.mount_point().c_str()},
      {"dll_empty_mp", L""},
      {"dll_null_mp", nullptr},
      {"dll_directory_mp", dir_slot.mount_point().c_str()},
  }};
  constexpr ULONG64 kNetMountMgr =
      DOKAN_OPTION_NETWORK | DOKAN_OPTION_MOUNT_MANAGER;
  for (const auto &tc : dll_cases) {
    SCOPED_TRACE(tc.label);
    const std::wstring dll_unc = MakeUniqueUncName(L"netmm");
    std::string detail;
    EXPECT_TRUE(CheckCreateFileSystemRejected(
        tc.mount_point, dll_unc.c_str(), kNetMountMgr, DOKAN_MOUNT_POINT_ERROR,
        timeout_ms, &detail))
        << detail;
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    ASSERT_NO_FATAL_FAILURE(
        ExpectMountMgrAutoMountUnchanged(mgr_handle.get(), initial_auto_mount));
  }

  const std::wstring dos_name =
      std::wstring(1, drive_slot.drive_letter()) + L":";
  EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error)) << error;
  const DWORD dir_attrs = ::GetFileAttributesW(dir_slot.mount_point().c_str());
  ASSERT_NE(dir_attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);

  if (WaitUntilMountAbsent(drive_slot.mount_point(), timeout_ms)) {
    drive_guard.Disarm();
  }
  if (WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms)) {
    dir_guard.Disarm();
  }
}

// Verifies DOKAN_DISK_FILE_SYSTEM with DOKAN_EVENT_MOUNT_MANAGER rejects empty
// MountPoint and DOKAN_EVENT_CURRENT_SESSION combinations via Tier 2
// DOKAN_START_FAILED + STATUS_INVALID_PARAMETER (elevated and medium-IL
// filtered admin), while a drive-letter DOKAN_EVENT_MOUNT_MANAGER mount still
// succeeds globally for both callers without leaving a mount entry or changing
// AutoMount.
TEST(IoctlSecurityAndBoundsSuite,
     DiskMountWithMountManagerRejectsEmptyAndCurrentSession) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr ULONG kGlobalSessionId = static_cast<ULONG>(-1);
  std::string error;

  MountSlot drive_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&drive_slot, &error)) << error;
  SlotAbandonGuard drive_guard(&drive_slot);
  const std::wstring mp = drive_slot.mount_point();

  fstest::core::UniqueHandle mgr_handle(
      ::CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(mgr_handle.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  bool initial_auto_mount = true;
  ASSERT_TRUE(
      QueryMountMgrAutoMount(mgr_handle.get(), &initial_auto_mount, &error))
      << error;

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);

  fstest::core::UniqueHandle filtered;
  ASSERT_TRUE(CreateFilteredAdminTokenWithIl(L"S-1-16-8192", &filtered, &error))
      << error;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto preopen =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  struct RejectCase {
    const char *label;
    std::wstring mount_point;
    ULONG64 flags;
  };
  const std::array<RejectCase, 3> reject_cases = {{
      {"empty_mp_mm", L"", DOKAN_EVENT_MOUNT_MANAGER},
      {"empty_mp_mm_cs", L"",
       DOKAN_EVENT_MOUNT_MANAGER | DOKAN_EVENT_CURRENT_SESSION},
      {"drive_mp_mm_cs", mp,
       DOKAN_EVENT_MOUNT_MANAGER | DOKAN_EVENT_CURRENT_SESSION},
  }};
  for (const RejectCase &tc : reject_cases) {
    SCOPED_TRACE(tc.label);
    RawEventStartParams params;
    params.device_type = DOKAN_DISK_FILE_SYSTEM;
    params.mount_point = tc.mount_point;
    params.flags = tc.flags;
    std::wstring unexpected_dev;
    std::string detail;
    EXPECT_TRUE(CheckRawEventStartFailedInfo(
        preopen->get(), params, STATUS_INVALID_PARAMETER, timeout_ms,
        &unexpected_dev, &detail))
        << "elevated: " << detail;
    EnsureMountDeviceReleased(unexpected_dev, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedStartFailedInfo(
        std::string("filtered_admin_medium_il/") + tc.label, filtered.get(),
        preopen, params, STATUS_INVALID_PARAMETER, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    ASSERT_NO_FATAL_FAILURE(
        ExpectMountMgrAutoMountUnchanged(mgr_handle.get(), initial_auto_mount));
  }

  // Elevated positive control: drive-letter Mount Manager mount is global.
  {
    RawDriverSession session;
    ASSERT_TRUE(session.Start(mp, DOKAN_EVENT_MOUNT_MANAGER,
                              /*gc_interval_ms=*/0, timeout_ms, &error))
        << error;
    const std::wstring dev_nt =
        KernelDeviceToNtPath(session.info().device_name);
    std::vector<MountEntrySnapshot> active;
    ASSERT_TRUE(SnapshotActiveMountEntries(&active, &error)) << error;
    const MountEntrySnapshot *entry = FindMountEntryByDevice(active, dev_nt);
    ASSERT_NE(entry, nullptr) << fstest::core::WideToUtf8(dev_nt);
    EXPECT_EQ(entry->session_id, kGlobalSessionId);

    EXPECT_TRUE(session.Release(timeout_ms));
    EXPECT_TRUE(WaitUntilMountDeviceAbsent(dev_nt, timeout_ms));
    ASSERT_TRUE(WaitUntilMountAbsent(mp, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    ASSERT_NO_FATAL_FAILURE(
        ExpectMountMgrAutoMountUnchanged(mgr_handle.get(), initial_auto_mount));
  }

  // Unsandboxed non-privileged callers can still start a drive-letter disk
  // Mount Manager mount (globally scoped).
  auto mounted_dev = std::make_shared<std::wstring>();
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "filtered_admin_medium_il_drive_disk_mm", filtered.get(),
      /*is_primary=*/true, ImpersonatedStartJoinTimeoutMs(timeout_ms),
      [preopen, mp, timeout_ms, mounted_dev](std::string *detail_out) {
        RawEventStartParams params;
        params.device_type = DOKAN_DISK_FILE_SYSTEM;
        params.mount_point = mp;
        params.flags = DOKAN_EVENT_MOUNT_MANAGER;
        EVENT_DRIVER_INFO info{};
        const FsctlOutcome out = SendPackedEventStart(
            preopen->get(), PackEventStart(params), &info, timeout_ms);
        if (out.timed_out || !out.ok() ||
            info.Status != static_cast<ULONG>(DOKAN_MOUNTED)) {
          *detail_out = "Expected DOKAN_MOUNTED, got timed_out=" +
                        std::to_string(out.timed_out ? 1 : 0) +
                        " nt=" + fstest::core::FormatNtStatus(out.status) +
                        " status=" + std::to_string(info.Status) + " detail=" +
                        fstest::core::FormatNtStatus(info.DetailStatus);
          return false;
        }
        const std::wstring dev = ExtractDriverDeviceName(info);
        if (!dev.empty()) {
          *mounted_dev = KernelDeviceToNtPath(dev);
        }
        std::vector<MountEntrySnapshot> active;
        std::string snap_err;
        bool scope_ok = false;
        if (mounted_dev->empty()) {
          *detail_out = "Mounted EVENT_DRIVER_INFO returned empty DeviceName";
        } else if (!SnapshotActiveMountEntries(&active, &snap_err)) {
          *detail_out = "SnapshotActiveMountEntries failed: " + snap_err;
        } else if (const MountEntrySnapshot *entry =
                       FindMountEntryByDevice(active, *mounted_dev);
                   entry == nullptr || entry->session_id != kGlobalSessionId) {
          *detail_out = entry == nullptr
                            ? "Mounted device missing from mount list"
                            : "Expected global session_id, got " +
                                  std::to_string(entry->session_id);
        } else {
          scope_ok = true;
        }
        ReleaseDeviceByDriverInfo(info, timeout_ms);
        return scope_ok;
      }));
  if (!mounted_dev->empty()) {
    EXPECT_TRUE(WaitUntilMountDeviceAbsent(*mounted_dev, timeout_ms));
    EnsureMountDeviceReleased(*mounted_dev, timeout_ms);
  }
  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  ASSERT_NO_FATAL_FAILURE(
      ExpectMountMgrAutoMountUnchanged(mgr_handle.get(), initial_auto_mount));
  if (WaitUntilMountAbsent(mp, timeout_ms)) {
    drive_guard.Disarm();
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     CreateFileSystemRejectsInvalidMountOptionsAndPropagatesLastError) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  MountSlot drive_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&drive_slot, &error)) << error;
  SlotAbandonGuard drive_guard(&drive_slot);
  MountSlot dir_slot;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);

  const std::wstring unc = MakeUniqueUncName(L"dllopt");
  const wchar_t *drive_mp = drive_slot.mount_point().c_str();
  const wchar_t *dir_mp = dir_slot.mount_point().c_str();
  struct DllRejectCase {
    const char *label;
    const wchar_t *mount_point;
    const wchar_t *unc_name;
    ULONG64 options;
  };
  const std::array<DllRejectCase, 14> cases = {{
      {"null_mp_disk", nullptr, nullptr, 0ULL},
      {"empty_mp_disk", L"", nullptr, 0ULL},
      {"empty_mp_mount_manager", L"", nullptr, DOKAN_OPTION_MOUNT_MANAGER},
      {"empty_mp_network", L"", unc.c_str(), DOKAN_OPTION_NETWORK},
      {"invalid_drive_disk", L"1:", nullptr, 0ULL},
      {"invalid_drive_network", L"1:", unc.c_str(), DOKAN_OPTION_NETWORK},
      {"short_mp_disk", L"ab", nullptr, 0ULL},
      {"network_dir_with_unc", dir_mp, unc.c_str(), DOKAN_OPTION_NETWORK},
      {"network_dir_empty_unc", dir_mp, L"", DOKAN_OPTION_NETWORK},
      {"network_drive_null_unc", drive_mp, nullptr, DOKAN_OPTION_NETWORK},
      {"cs_and_mm_drive", drive_mp, nullptr,
       DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_MOUNT_MANAGER},
      {"cs_and_mm_dir", dir_mp, nullptr,
       DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_MOUNT_MANAGER},
      {"disk_drive_with_unc", drive_mp, unc.c_str(),
       DOKAN_OPTION_CURRENT_SESSION},
      {"disk_dir_with_unc", dir_mp, unc.c_str(), DOKAN_OPTION_MOUNT_MANAGER},
  }};
  for (const DllRejectCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    std::string detail;
    DWORD last_error = ERROR_SUCCESS;
    EXPECT_TRUE(CheckCreateFileSystemRejected(
        tc.mount_point, tc.unc_name, tc.options, DOKAN_MOUNT_POINT_ERROR,
        timeout_ms, &detail, &last_error))
        << detail;
    EXPECT_EQ(last_error, static_cast<DWORD>(ERROR_INVALID_PARAMETER));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  }

  // Verify DokanCreateFileSystem preserves RtlNtStatusToDosError(DetailStatus)
  // in GetLastError() across DeleteDokanInstance on a Tier 2 DOKAN_START_FAILED
  // (missing directory mount point with DOKAN_OPTION_MOUNT_MANAGER).
  const std::wstring missing_dir =
      dir_slot.mount_point() + L"\\missing_mount_dir";
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  RawEventStartParams raw_params;
  raw_params.mount_point = missing_dir;
  raw_params.flags = DOKAN_EVENT_MOUNT_MANAGER;
  EVENT_DRIVER_INFO raw_info{};
  const FsctlOutcome raw_out = SendPackedEventStart(
      global.value->get(), PackEventStart(raw_params), &raw_info, timeout_ms);
  if (raw_out.ok() && raw_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    ReleaseDeviceByDriverInfo(raw_info, timeout_ms);
  }
  ASSERT_FALSE(raw_out.timed_out);
  ASSERT_EQ(raw_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(raw_out.status);
  ExpectEventDriverInfoHeader(raw_info, static_cast<ULONG>(DOKAN_START_FAILED));
  EXPECT_NE(raw_info.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED, 0u);
  ASSERT_FALSE(fstest::nt::NtSuccess(raw_info.DetailStatus))
      << fstest::core::FormatNtStatus(raw_info.DetailStatus);
  ASSERT_TRUE(WaitUntilMountAbsent(missing_dir, timeout_ms));

  std::string detail;
  DWORD dll_last_error = ERROR_SUCCESS;
  EXPECT_TRUE(CheckCreateFileSystemRejected(
      missing_dir.c_str(), /*unc_name=*/nullptr, DOKAN_OPTION_MOUNT_MANAGER,
      DOKAN_MOUNT_ERROR, timeout_ms, &detail, &dll_last_error))
      << detail;
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.RtlNtStatusToDosError, nullptr);
  const DWORD expected_dos_error =
      static_cast<DWORD>(ntdll.RtlNtStatusToDosError(raw_info.DetailStatus));
  EXPECT_NE(expected_dos_error, static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_EQ(dll_last_error, expected_dos_error)
      << "detail=" << fstest::core::FormatNtStatus(raw_info.DetailStatus);
  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));

  if (WaitUntilMountAbsent(drive_slot.mount_point(), timeout_ms)) {
    drive_guard.Disarm();
  }
  if (WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms)) {
    dir_guard.Disarm();
  }
}

bool CheckCurrentSessionMountAllowedWithoutDriverLogs(
    HANDLE global_handle, const std::wstring &mount_point, DWORD timeout_ms,
    std::wstring *mounted_device_out, std::string *detail_out) {
  RawEventStartParams params;
  params.mount_point = mount_point;
  params.flags = DOKAN_EVENT_CURRENT_SESSION;
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome out = SendPackedEventStart(
      global_handle, PackEventStart(params), &info, timeout_ms);
  if (out.timed_out || !out.ok() ||
      info.Status != static_cast<ULONG>(DOKAN_MOUNTED)) {
    *detail_out =
        "Expected DOKAN_MOUNTED for CURRENT_SESSION control, got "
        "timed_out=" +
        std::to_string(out.timed_out ? 1 : 0) +
        " nt=" + fstest::core::FormatNtStatus(out.status) +
        " status=" + std::to_string(info.Status);
    return false;
  }
  const std::wstring dev = ExtractDriverDeviceName(info);
  if (!dev.empty()) {
    *mounted_device_out = KernelDeviceToNtPath(dev);
  }
  // Release in the impersonated context so per-session symlink deletion uses
  // the caller's device map; the caller checks WaitUntilMountAbsent and runs
  // the elevated fallback outside RunImpersonatedCheck.
  ReleaseDeviceByDriverInfo(info, timeout_ms);
  return true;
}

// Verifies DOKAN_EVENT_DISPATCH_DRIVER_LOGS requires a privileged caller
// (matching DOKAN_EVENT_DEBUG_LOCK and DOKAN_EVENT_DEBUG_OPLOCKS): unsandboxed
// non-privileged callers receive STATUS_ACCESS_DENIED on both CURRENT_SESSION
// and MOUNT_MANAGER mounts (and DOKAN_START_ERROR via DokanCreateFileSystem),
// while the same caller can still mount CURRENT_SESSION without the flag and an
// elevated caller can still enable DOKAN_EVENT_DISPATCH_DRIVER_LOGS.
TEST(IoctlSecurityAndBoundsSuite, DispatchDriverLogsRequiresPrivilegedCaller) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto preopen =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildUnsandboxedNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);

  struct DeniedCase {
    const char *label;
    ULONG64 flags;
  };
  const std::array<DeniedCase, 2> denied_cases = {{
      {"current_session_driver_logs",
       DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_DISPATCH_DRIVER_LOGS},
      {"mount_manager_driver_logs",
       DOKAN_EVENT_MOUNT_MANAGER | DOKAN_EVENT_DISPATCH_DRIVER_LOGS},
  }};

  for (const auto &caller : callers) {
    for (const auto &tc : denied_cases) {
      RawEventStartParams params;
      params.mount_point = mp;
      params.flags = tc.flags;
      const std::string label = std::string(caller.label) + "/" + tc.label;
      ASSERT_NO_FATAL_FAILURE(RunImpersonatedStartRejection(
          label, caller.token.get(), preopen, params, STATUS_ACCESS_DENIED,
          timeout_ms));
      ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    }

    const std::string dll_label =
        std::string(caller.label) + "/dll_current_session_driver_logs";
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        dll_label.c_str(), caller.token.get(), /*is_primary=*/true,
        ImpersonatedStartJoinTimeoutMs(timeout_ms),
        [mp, timeout_ms](std::string *detail_out) {
          DWORD last_error = ERROR_SUCCESS;
          if (!CheckCreateFileSystemRejected(
                  mp.c_str(), /*unc_name=*/nullptr,
                  DOKAN_OPTION_CURRENT_SESSION |
                      DOKAN_OPTION_DISPATCH_DRIVER_LOGS,
                  DOKAN_START_ERROR, timeout_ms, detail_out, &last_error)) {
            return false;
          }
          if (last_error != ERROR_ACCESS_DENIED) {
            *detail_out =
                "Expected GetLastError() == ERROR_ACCESS_DENIED, "
                "got " +
                fstest::core::FormatWin32Error(last_error);
            return false;
          }
          return true;
        }));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));

    // Non-vacuity control: the same unsandboxed caller passes
    // DokanCaptureStartAuthContext and mounts when the flag is omitted.
    auto control_dev = std::make_shared<std::wstring>();
    const std::string ctrl_label =
        std::string(caller.label) + "/current_session_without_driver_logs";
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        ctrl_label.c_str(), caller.token.get(), /*is_primary=*/true,
        ImpersonatedStartJoinTimeoutMs(timeout_ms),
        [preopen, mp, timeout_ms, control_dev](std::string *detail_out) {
          return CheckCurrentSessionMountAllowedWithoutDriverLogs(
              preopen->get(), mp, timeout_ms, control_dev.get(), detail_out);
        }));
    if (!control_dev->empty()) {
      EXPECT_TRUE(WaitUntilMountAbsent(mp, timeout_ms)) << ctrl_label;
      EnsureMountDeviceReleased(*control_dev, timeout_ms);
    }
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  }

  // Elevated positive control: DOKAN_EVENT_DISPATCH_DRIVER_LOGS succeeds and
  // is reported as DOKAN_OPTION_DISPATCH_DRIVER_LOGS in the SDK mount entry.
  for (const ULONG64 flags :
       {DOKAN_EVENT_DISPATCH_DRIVER_LOGS,
        DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_DISPATCH_DRIVER_LOGS}) {
    SCOPED_TRACE(flags);
    RawDriverSession session;
    ASSERT_TRUE(
        session.Start(mp, flags, /*gc_interval_ms=*/0, timeout_ms, &error))
        << error;
    const std::wstring dev_nt =
        KernelDeviceToNtPath(session.info().device_name);
    std::vector<MountEntrySnapshot> active;
    ASSERT_TRUE(SnapshotActiveMountEntries(&active, &error)) << error;
    const MountEntrySnapshot *entry = FindMountEntryByDevice(active, dev_nt);
    ASSERT_NE(entry, nullptr) << fstest::core::WideToUtf8(dev_nt);
    EXPECT_NE(entry->mount_options & DOKAN_OPTION_DISPATCH_DRIVER_LOGS, 0ULL);
    EXPECT_EQ(entry->mount_options & DOKAN_OPTION_FILELOCK_USER_MODE, 0ULL);
    const ULONG64 expected_session =
        (flags & DOKAN_EVENT_CURRENT_SESSION) != 0ULL
            ? DOKAN_OPTION_CURRENT_SESSION
            : 0ULL;
    EXPECT_EQ(entry->mount_options & DOKAN_OPTION_CURRENT_SESSION,
              expected_session);
    EXPECT_TRUE(session.Release(timeout_ms));
    ASSERT_TRUE(WaitUntilMountAbsent(mp, timeout_ms));
    EXPECT_TRUE(WaitUntilMountDeviceAbsent(dev_nt, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  slot_guard.Disarm();
}

bool SnapshotRedirectorDevices(std::vector<std::wstring> *names_out,
                               std::string *error_out) {
  names_out->clear();
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(L"\\Device", &entries, error_out)) {
    return false;
  }
  constexpr std::wstring_view kPrefix = L"DokanRedirector";
  for (const auto &entry : entries) {
    if (entry.size() >= kPrefix.size() &&
        ::_wcsnicmp(entry.c_str(), kPrefix.data(), kPrefix.size()) == 0) {
      names_out->push_back(entry);
    }
  }
  std::sort(names_out->begin(), names_out->end());
  return true;
}

void ExpectNoNewRedirectorDevices(
    const std::vector<std::wstring> &before_redirectors) {
  std::vector<std::wstring> after;
  std::string error;
  ASSERT_TRUE(SnapshotRedirectorDevices(&after, &error)) << error;
  for (const auto &name : after) {
    EXPECT_TRUE(ContainsDeviceName(before_redirectors, name))
        << "unexpected new redirector device: \\Device\\"
        << fstest::core::WideToUtf8(name);
  }
}

enum class DosSymlinkQueryResult { kFound, kAbsent, kError };

// Queries \??\<dos_name> directly via NtOpenSymbolicLinkObject instead of
// QueryDosDeviceW. QueryDosDeviceW opens \?? with DIRECTORY_QUERY, which fails
// with ERROR_ACCESS_DENIED under a CreateRestrictedToken filtered-admin token
// because the token keeps the elevated admin's AuthenticationId while marking
// BUILTIN\Administrators deny-only, and \Sessions\0\DosDevices\<LUID> grants
// DIRECTORY_QUERY only to SYSTEM and Administrators. Opening the symlink
// directly traverses \?? via SeChangeNotifyPrivilege (retained by
// DISABLE_MAX_PRIVILEGE) and stays in the caller's effective DOS device map.
DosSymlinkQueryResult QueryDosSymbolicLinkTarget(const std::wstring &dos_name,
                                                 std::wstring *target_out,
                                                 std::string *error_out) {
  using NtOpenSymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, fstest::nt::ObjectAttributes *);
  using NtQuerySymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(HANDLE, fstest::nt::UnicodeString *, PULONG);
  constexpr ACCESS_MASK kSymbolicLinkQuery = 0x0001u;

  target_out->clear();
  error_out->clear();
  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    *error_out = "GetModuleHandleW(ntdll.dll) failed";
    return DosSymlinkQueryResult::kError;
  }
  const FARPROC open_raw = ::GetProcAddress(ntdll, "NtOpenSymbolicLinkObject");
  const FARPROC query_raw =
      ::GetProcAddress(ntdll, "NtQuerySymbolicLinkObject");
  if (open_raw == nullptr || query_raw == nullptr) {
    *error_out = "Failed to resolve Nt*SymbolicLinkObject APIs";
    return DosSymlinkQueryResult::kError;
  }
  NtOpenSymbolicLinkObjectFn open_fn = nullptr;
  NtQuerySymbolicLinkObjectFn query_fn = nullptr;
  static_assert(sizeof(open_fn) == sizeof(FARPROC));
  static_assert(sizeof(query_fn) == sizeof(FARPROC));
  std::memcpy(&open_fn, &open_raw, sizeof(open_fn));
  std::memcpy(&query_fn, &query_raw, sizeof(query_fn));

  std::wstring nt_name = L"\\??\\" + dos_name;
  fstest::nt::UnicodeString us =
      fstest::nt::MakeUnicodeString(nt_name.data(), nt_name.size());
  fstest::nt::ObjectAttributes oa =
      fstest::nt::MakeObjectAttributes(&us, fstest::nt::kObjCaseInsensitive);
  HANDLE raw_handle = nullptr;
  const NTSTATUS open_st = open_fn(&raw_handle, kSymbolicLinkQuery, &oa);
  if (open_st == STATUS_OBJECT_NAME_NOT_FOUND) {
    return DosSymlinkQueryResult::kAbsent;
  }
  if (!fstest::nt::NtSuccess(open_st) || raw_handle == nullptr) {
    *error_out = "NtOpenSymbolicLinkObject(" +
                 fstest::core::WideToUtf8(nt_name) +
                 ") failed: " + fstest::core::FormatNtStatus(open_st);
    return DosSymlinkQueryResult::kError;
  }
  fstest::core::UniqueHandle handle(raw_handle);

  std::vector<wchar_t> target_buf(512, L'\0');
  fstest::nt::UnicodeString link_target{};
  link_target.length = 0;
  link_target.maximum_length =
      static_cast<USHORT>(target_buf.size() * sizeof(wchar_t));
  link_target.buffer = target_buf.data();
  const NTSTATUS query_st = query_fn(handle.get(), &link_target, nullptr);
  if (!fstest::nt::NtSuccess(query_st) ||
      (link_target.length % sizeof(wchar_t)) != 0 ||
      link_target.length > link_target.maximum_length) {
    *error_out = "NtQuerySymbolicLinkObject(" +
                 fstest::core::WideToUtf8(nt_name) +
                 ") failed: " + fstest::core::FormatNtStatus(query_st);
    return DosSymlinkQueryResult::kError;
  }
  target_out->assign(link_target.buffer, link_target.length / sizeof(wchar_t));
  return DosSymlinkQueryResult::kFound;
}

bool CheckDosDeviceAbsent(const std::wstring &dos_name,
                          std::string *detail_out) {
  std::wstring target;
  std::string query_err;
  const DosSymlinkQueryResult res =
      QueryDosSymbolicLinkTarget(dos_name, &target, &query_err);
  if (res == DosSymlinkQueryResult::kFound) {
    *detail_out = "unexpected DOS device link " +
                  fstest::core::WideToUtf8(dos_name) + " -> " +
                  fstest::core::WideToUtf8(target);
    return false;
  }
  if (res != DosSymlinkQueryResult::kAbsent) {
    *detail_out = query_err;
    return false;
  }
  return true;
}

// LocalSystem's logon session (SYSTEM_LUID) maps \DosDevices directly to
// \GLOBAL??, so a CURRENT_SESSION symlink created under SYSTEM_LUID (including
// a filtered token derived from LocalSystem) legitimately resides in \GLOBAL??.
bool TokenUsesGlobalDosDevices(HANDLE token, bool *is_global_out,
                               std::string *error_out) {
  LUID auth_id{};
  if (!QueryTokenId(token, /*token_id_out=*/nullptr, &auth_id)) {
    *error_out = "GetTokenInformation(TokenStatistics) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const LUID system_luid = SYSTEM_LUID;
  *is_global_out = LuidEqual(auth_id, system_luid);
  return true;
}

bool VerifyActiveEmptyUncNetworkMount(const std::wstring &dev_nt,
                                      const std::wstring &dos_name,
                                      ULONG expected_session_id,
                                      bool uses_global_dos_devices,
                                      std::string *detail_out) {
  if (dev_nt.find(L"DokanRedirector") == std::wstring::npos) {
    *detail_out = "expected DokanRedirector device, got " +
                  fstest::core::WideToUtf8(dev_nt);
    return false;
  }
  std::vector<MountEntrySnapshot> active;
  if (!SnapshotActiveMountEntries(&active, detail_out)) {
    return false;
  }
  const MountEntrySnapshot *entry = FindMountEntryByDevice(active, dev_nt);
  if (entry == nullptr) {
    *detail_out = "mount entry missing for " + fstest::core::WideToUtf8(dev_nt);
    return false;
  }
  if (entry->type != DOKAN_NETWORK_FILE_SYSTEM || !entry->unc_name.empty() ||
      entry->session_id != expected_session_id ||
      (entry->mount_options & DOKAN_OPTION_NETWORK) == 0ULL ||
      (entry->mount_options & DOKAN_OPTION_CURRENT_SESSION) == 0ULL) {
    *detail_out =
        "unexpected mount entry: type=" + std::to_string(entry->type) +
        " unc=" + fstest::core::WideToUtf8(entry->unc_name) +
        " session=" + std::to_string(entry->session_id) +
        " expected_session=" + std::to_string(expected_session_id) +
        " options=" + std::to_string(entry->mount_options);
    return false;
  }
  std::vector<MountEntrySnapshot> unc_entries;
  if (!SnapshotActiveUncMountEntries(&unc_entries, detail_out)) {
    return false;
  }
  if (FindMountEntryByDevice(unc_entries, dev_nt) != nullptr) {
    *detail_out = "empty-UNC network mount appeared in uncOnly list: " +
                  fstest::core::WideToUtf8(dev_nt);
    return false;
  }
  std::wstring target;
  std::string query_err;
  const DosSymlinkQueryResult link_res =
      QueryDosSymbolicLinkTarget(dos_name, &target, &query_err);
  if (link_res != DosSymlinkQueryResult::kFound ||
      ::_wcsicmp(target.c_str(), dev_nt.c_str()) != 0) {
    *detail_out =
        "DOS link mismatch for " + fstest::core::WideToUtf8(dos_name) +
        " expected=" + fstest::core::WideToUtf8(dev_nt) +
        " got=" + fstest::core::WideToUtf8(target) + " detail=" +
        (link_res == DosSymlinkQueryResult::kAbsent ? "absent" : query_err);
    return false;
  }
  if (!uses_global_dos_devices &&
      !CheckGlobalSymbolicLinkAbsent(dos_name, detail_out)) {
    *detail_out = "global symlink check failed: " + *detail_out;
    return false;
  }
  return true;
}

bool CheckRawEmptyUncNetworkMountAllowed(
    HANDLE global_handle, const std::wstring &mount_point,
    const std::wstring &dos_name, ULONG expected_session_id,
    bool uses_global_dos_devices, DWORD timeout_ms,
    std::wstring *mounted_device_out, std::string *detail_out) {
  RawEventStartParams params;
  params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
  params.mount_point = mount_point;
  params.flags = DOKAN_EVENT_CURRENT_SESSION;
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome out = SendPackedEventStart(
      global_handle, PackEventStart(params), &info, timeout_ms);
  const bool mounted =
      out.ok() && info.Status == static_cast<ULONG>(DOKAN_MOUNTED);
  if (mounted) {
    const std::wstring dev = ExtractDriverDeviceName(info);
    if (!dev.empty()) {
      *mounted_device_out = KernelDeviceToNtPath(dev);
    }
  }
  if (out.timed_out || !mounted || out.information != sizeof(info)) {
    if (mounted) {
      ReleaseDeviceByDriverInfo(info, timeout_ms);
    }
    *detail_out =
        "expected DOKAN_MOUNTED for empty-UNC network mount, got "
        "timed_out=" +
        std::to_string(out.timed_out ? 1 : 0) +
        " nt=" + fstest::core::FormatNtStatus(out.status) +
        " info=" + std::to_string(out.information) +
        " status=" + std::to_string(info.Status);
    return false;
  }

  bool ok = VerifyActiveEmptyUncNetworkMount(
      *mounted_device_out, dos_name, expected_session_id,
      uses_global_dos_devices, detail_out);
  // Release in the impersonated context so per-session symlink deletion targets
  // the caller's DOS device map; the caller waits for absence and performs the
  // elevated fallback outside RunImpersonatedCheck.
  ReleaseDeviceByDriverInfo(info, timeout_ms);
  if (ok) {
    ok = CheckDosDeviceAbsent(dos_name, detail_out);
  }
  return ok;
}

bool VerifyEmptyUncDllMountAndRead(const std::wstring &mount_point,
                                   const std::wstring &dos_name,
                                   ULONG expected_session_id,
                                   bool uses_global_dos_devices,
                                   const std::string &expected_payload,
                                   std::wstring *mounted_device_out,
                                   std::string *detail_out) {
  std::wstring kernel_device;
  if (!FindActiveMountPoint(mount_point, &kernel_device, detail_out)) {
    if (detail_out->empty()) {
      *detail_out = "FindActiveMountPoint did not find " +
                    fstest::core::WideToUtf8(mount_point);
    }
    return false;
  }
  *mounted_device_out = KernelDeviceToNtPath(kernel_device);
  if (!VerifyActiveEmptyUncNetworkMount(*mounted_device_out, dos_name,
                                        expected_session_id,
                                        uses_global_dos_devices, detail_out)) {
    return false;
  }
  const auto read_res =
      fstest::core::ReadFileContents(dos_name + L"\\probe.txt");
  if (!read_res.ok() || *read_res.value != expected_payload) {
    *detail_out = "ReadFileContents failed on empty-UNC network drive: err=" +
                  fstest::core::FormatWin32Error(read_res.error) +
                  " data=" + (read_res.value ? *read_res.value : "");
    return false;
  }
  return true;
}

bool CheckDllEmptyUncNetworkMountAllowed(
    const std::wstring &mount_point, const std::wstring &dos_name,
    ULONG expected_session_id, bool uses_global_dos_devices, DWORD timeout_ms,
    std::wstring *mounted_device_out, std::string *detail_out) {
  struct PinnedState {
    std::shared_ptr<ControllableFs> fs;
    DOKAN_OPERATIONS ops{};
    DOKAN_OPTIONS opts{};
    std::wstring mp_storage;
    std::wstring unc_storage;
  };
  constexpr ULONG64 kOptions =
      DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION;
  const std::string kPayload = "empty-unc-network-ok";
  auto state = std::make_unique<PinnedState>();
  state->fs = ControllableFs::Create(L"EmptyUncNetVol");
  state->fs->SeedFile(L"\\probe.txt",
                      std::vector<uint8_t>(kPayload.begin(), kPayload.end()));
  state->ops = state->fs->BuildOperations();
  state->mp_storage = mount_point;
  state->opts.StructSize = sizeof(state->opts);
  state->opts.Version = DOKAN_VERSION;
  state->opts.Options = kOptions;
  state->opts.GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
  state->opts.MountPoint = state->mp_storage.c_str();
  // Pass non-NULL L"" explicitly (ScopedMount leaves UNCName as nullptr when
  // empty, which DokanCreateFileSystem rejects with DOKAN_MOUNT_POINT_ERROR).
  state->opts.UNCName = state->unc_storage.c_str();
  state->opts.AllocationUnitSize = 4096;
  state->opts.SectorSize = 512;

  const auto &api = GetDokanApi();
  DOKAN_HANDLE handle = nullptr;
  const int rc = api.CreateFileSystem(&state->opts, &state->ops, &handle);
  if (rc != DOKAN_SUCCESS || handle == nullptr) {
    *detail_out = "DokanCreateFileSystem(UNCName=L\"\") failed: rc=" +
                  std::to_string(rc) +
                  " handle_null=" + std::to_string(handle == nullptr ? 1 : 0);
    return false;
  }

  bool ok =
      state->opts.Options == kOptions && state->fs->WaitForMounted(timeout_ms);
  if (!ok) {
    *detail_out = "unexpected options or missing Mounted callback: options=" +
                  std::to_string(state->opts.Options);
  } else {
    ok = VerifyEmptyUncDllMountAndRead(
        mount_point, dos_name, expected_session_id, uses_global_dos_devices,
        kPayload, mounted_device_out, detail_out);
  }

  if (mounted_device_out->empty()) {
    std::wstring kernel_device;
    std::string lookup_err;
    if (FindActiveMountPoint(mount_point, &kernel_device, &lookup_err)) {
      *mounted_device_out = KernelDeviceToNtPath(kernel_device);
    }
  }
  // Unmount in the impersonated context so per-session symlink deletion uses
  // the caller's DOS device map.
  const bool removed = api.RemoveMountPoint(mount_point.c_str()) != FALSE;
  if (!removed && !mounted_device_out->empty()) {
    ReleaseDeviceByNtPath(*mounted_device_out, timeout_ms);
  }
  if (api.WaitForFileSystemClosed(handle, timeout_ms) == WAIT_OBJECT_0) {
    api.CloseHandle(handle);
  } else {
    MarkMountAbandoned();
    static_cast<void>(state.release());
    if (ok) {
      *detail_out = "WaitForFileSystemClosed timed out (removed=" +
                    std::to_string(removed ? 1 : 0) + ")";
    }
    return false;
  }
  if (ok) {
    ok = CheckDosDeviceAbsent(dos_name, detail_out);
  }
  return ok;
}

// Verifies DOKAN_NETWORK_FILE_SYSTEM mounts with a non-empty UNCName require a
// privileged caller even when DOKAN_EVENT_CURRENT_SESSION is set, because
// FsRtlRegisterUncProvider registers a machine-global MUP provider. Unsandboxed
// non-privileged callers receive STATUS_ACCESS_DENIED on raw FSCTL_EVENT_START
// (and DOKAN_START_ERROR via DokanCreateFileSystem) with no mount entry,
// redirector device (required for MUP registration), or DOS symlink created.
// (The sibling test UnprivilegedCurrentSessionNetworkMountWithoutUncAllowed
// confirms the same caller tokens pass DokanCaptureStartAuthContext and mount
// when UNCName is empty.)
TEST(IoctlSecurityAndBoundsSuite,
     UnprivilegedCurrentSessionNetworkMountWithUncRejected) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  MountSlot drive_slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&drive_slot, &error)) << error;
  SlotAbandonGuard drive_guard(&drive_slot);
  const std::wstring mp = drive_slot.mount_point();
  const std::wstring dos_name =
      std::wstring(1, drive_slot.drive_letter()) + L":";

  MountSlot dir_slot;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto preopen =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildUnsandboxedNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);
  std::vector<std::wstring> before_redirectors;
  ASSERT_TRUE(SnapshotRedirectorDevices(&before_redirectors, &error)) << error;

  struct RawCase {
    const char *label;
    std::wstring mount_point;
    std::wstring unc_name;
    ULONG64 flags;
  };
  const std::array<RawCase, 5> raw_cases = {{
      {"drive_letter_current_session_unc", mp, MakeUniqueUncName(L"uncpriv"),
       DOKAN_EVENT_CURRENT_SESSION},
      {"empty_mp_current_session_unc", L"", MakeUniqueUncName(L"uncpriv"),
       DOKAN_EVENT_CURRENT_SESSION},
      {"directory_mp_current_session_unc", dir_slot.mount_point(),
       MakeUniqueUncName(L"uncpriv"), DOKAN_EVENT_CURRENT_SESSION},
      // Any non-empty UNCName (even a single backslash) satisfies
      // Dcb->UNCName->Length > 0 in DokanRegisterUncProvider.
      {"drive_letter_current_session_backslash_unc", mp, L"\\",
       DOKAN_EVENT_CURRENT_SESSION},
      {"drive_letter_global_unc", mp, MakeUniqueUncName(L"uncpriv"), 0ULL},
  }};

  for (const auto &caller : callers) {
    for (const auto &tc : raw_cases) {
      RawEventStartParams params;
      params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
      params.mount_point = tc.mount_point;
      params.unc_name = tc.unc_name;
      params.flags = tc.flags;
      const std::string label = std::string(caller.label) + "/" + tc.label;
      ASSERT_NO_FATAL_FAILURE(RunImpersonatedStartRejection(
          label, caller.token.get(), preopen, params, STATUS_ACCESS_DENIED,
          timeout_ms));
      ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
      ASSERT_NO_FATAL_FAILURE(ExpectNoNewRedirectorDevices(before_redirectors));
    }

    const std::wstring dll_unc = MakeUniqueUncName(L"uncpriv");
    const std::string dll_label =
        std::string(caller.label) + "/dll_current_session_unc";
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        dll_label.c_str(), caller.token.get(), /*is_primary=*/true,
        ImpersonatedStartJoinTimeoutMs(timeout_ms),
        [mp, dll_unc, dos_name, timeout_ms](std::string *detail_out) {
          if (!CheckCreateFileSystemRejected(
                  mp.c_str(), dll_unc.c_str(),
                  DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION,
                  DOKAN_START_ERROR, timeout_ms, detail_out)) {
            return false;
          }
          return CheckDosDeviceAbsent(dos_name, detail_out);
        }));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewRedirectorDevices(before_redirectors));
  }

  EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error)) << error;
  const DWORD dir_attrs = ::GetFileAttributesW(dir_slot.mount_point().c_str());
  ASSERT_NE(dir_attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);

  if (WaitUntilMountAbsent(mp, timeout_ms)) {
    drive_guard.Disarm();
  }
  if (WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms)) {
    dir_guard.Disarm();
  }
}

// Verifies unsandboxed non-privileged callers can still create a per-session
// DOKAN_NETWORK_FILE_SYSTEM drive-letter mount when UNCName is empty (no
// FsRtlRegisterUncProvider call), both via raw FSCTL_EVENT_START
// (UNCNameLength == 0) and via DokanCreateFileSystem with UNCName = L"" (while
// UNCName = nullptr remains rejected with DOKAN_MOUNT_POINT_ERROR).
TEST(IoctlSecurityAndBoundsSuite,
     UnprivilegedCurrentSessionNetworkMountWithoutUncAllowed) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  DWORD cur_session_id = 0;
  ASSERT_NE(::ProcessIdToSessionId(::GetCurrentProcessId(), &cur_session_id),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();
  const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto preopen =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*global.value));

  std::vector<NamedPrimaryToken> callers;
  ASSERT_NO_FATAL_FAILURE(BuildUnsandboxedNonPrivilegedCallerTokens(&callers));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);

  for (const auto &caller : callers) {
    bool uses_global_dos_devices = false;
    ASSERT_TRUE(TokenUsesGlobalDosDevices(caller.token.get(),
                                          &uses_global_dos_devices, &error))
        << error;

    auto raw_dev = std::make_shared<std::wstring>();
    const std::string raw_label =
        std::string(caller.label) + "/raw_current_session_empty_unc";
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        raw_label.c_str(), caller.token.get(), /*is_primary=*/true,
        ImpersonatedStartJoinTimeoutMs(timeout_ms),
        [preopen, mp, dos_name, cur_session_id, uses_global_dos_devices,
         timeout_ms, raw_dev](std::string *detail_out) {
          return CheckRawEmptyUncNetworkMountAllowed(
              preopen->get(), mp, dos_name, cur_session_id,
              uses_global_dos_devices, timeout_ms, raw_dev.get(), detail_out);
        }));
    if (!raw_dev->empty()) {
      EXPECT_TRUE(WaitUntilMountAbsent(mp, timeout_ms)) << raw_label;
      EnsureMountDeviceReleased(*raw_dev, timeout_ms);
    }
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error)) << error;

    const std::string null_label =
        std::string(caller.label) + "/dll_current_session_null_unc";
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        null_label.c_str(), caller.token.get(), /*is_primary=*/true,
        ImpersonatedStartJoinTimeoutMs(timeout_ms),
        [mp, timeout_ms](std::string *detail_out) {
          return CheckCreateFileSystemRejected(
              mp.c_str(), /*unc_name=*/nullptr,
              DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION,
              DOKAN_MOUNT_POINT_ERROR, timeout_ms, detail_out);
        }));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));

    auto dll_dev = std::make_shared<std::wstring>();
    const std::string dll_label =
        std::string(caller.label) + "/dll_current_session_empty_unc";
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        dll_label.c_str(), caller.token.get(), /*is_primary=*/true,
        ImpersonatedStartJoinTimeoutMs(timeout_ms),
        [mp, dos_name, cur_session_id, uses_global_dos_devices, timeout_ms,
         dll_dev](std::string *detail_out) {
          return CheckDllEmptyUncNetworkMountAllowed(
              mp, dos_name, cur_session_id, uses_global_dos_devices, timeout_ms,
              dll_dev.get(), detail_out);
        }));
    if (!dll_dev->empty()) {
      EXPECT_TRUE(WaitUntilMountAbsent(mp, timeout_ms)) << dll_label;
      EnsureMountDeviceReleased(*dll_dev, timeout_ms);
    }
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
    EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error)) << error;
  }

  if (WaitUntilMountAbsent(mp, timeout_ms)) {
    slot_guard.Disarm();
  }
}

// Verifies a privileged caller can still mount DOKAN_OPTION_NETWORK |
// DOKAN_OPTION_CURRENT_SESSION with a non-empty UNCName: the drive letter stays
// scoped to the caller's DOS device map, the UNC path resolves through MUP
// (including from a separate configured local user logon session), and unmount
// cleans up both the mount entry and the drive-letter symlink.
TEST(IoctlSecurityAndBoundsSuite,
     PrivilegedCurrentSessionNetworkMountWithUncSucceeds) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  DWORD cur_session_id = 0;
  ASSERT_NE(::ProcessIdToSessionId(::GetCurrentProcessId(), &cur_session_id),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  fstest::core::UniqueHandle proc_token;
  ASSERT_NE(
      ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, proc_token.put()),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  LUID proc_auth_id{};
  ASSERT_TRUE(QueryTokenId(proc_token.get(), nullptr, &proc_auth_id))
      << fstest::core::FormatWin32Error(::GetLastError());
  bool proc_uses_global_dos_devices = false;
  ASSERT_TRUE(TokenUsesGlobalDosDevices(proc_token.get(),
                                        &proc_uses_global_dos_devices, &error))
      << error;

  std::vector<NamedPrimaryToken> other_users;
  ASSERT_NO_FATAL_FAILURE(AppendConfiguredUnprivilegedUserToken(&other_users));
  ::testing::Test::RecordProperty(
      "unprivileged_user_tested",
      GetTestConfig().unprivileged_user.empty() ? "0" : "1");

  std::vector<MountEntrySnapshot> before;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before, &error)) << error;
  const std::vector<std::wstring> before_devices = ExtractDeviceNames(before);

  const std::string kPayload = "priv-current-session-unc-ok";
  auto fs = ControllableFs::Create(L"PrivCurSessUncVol");
  fs->SeedFile(L"\\probe.txt",
               std::vector<uint8_t>(kPayload.begin(), kPayload.end()));

  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION;
  cfg.unc_name = MakeUniqueUncName(L"uncok");

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  const std::wstring mp = mount.mount_point();
  const std::wstring dos_name = std::wstring(1, mp[0]) + L":";

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mp, &kernel_device, &error)) << error;
  const std::wstring device_nt = KernelDeviceToNtPath(kernel_device);
  EXPECT_NE(device_nt.find(L"DokanRedirector"), std::wstring::npos);

  std::vector<MountEntrySnapshot> active;
  ASSERT_TRUE(SnapshotActiveMountEntries(&active, &error)) << error;
  const MountEntrySnapshot *entry = FindMountEntryByDevice(active, device_nt);
  ASSERT_NE(entry, nullptr) << fstest::core::WideToUtf8(device_nt);
  EXPECT_EQ(entry->type, static_cast<ULONG>(DOKAN_NETWORK_FILE_SYSTEM));
  EXPECT_EQ(entry->unc_name, cfg.unc_name);
  EXPECT_EQ(entry->session_id, cur_session_id);
  EXPECT_NE(entry->mount_options & DOKAN_OPTION_NETWORK, 0ULL);
  EXPECT_NE(entry->mount_options & DOKAN_OPTION_CURRENT_SESSION, 0ULL);

  std::vector<MountEntrySnapshot> active_unc;
  ASSERT_TRUE(SnapshotActiveUncMountEntries(&active_unc, &error)) << error;
  EXPECT_NE(FindMountEntryByDevice(active_unc, device_nt), nullptr);

  std::wstring dos_target;
  DWORD dos_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryDosDeviceFirstTarget(dos_name, &dos_target, &dos_err))
      << fstest::core::FormatWin32Error(dos_err);
  EXPECT_EQ(::_wcsicmp(dos_target.c_str(), device_nt.c_str()), 0);
  if (!proc_uses_global_dos_devices) {
    EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error)) << error;
  }

  const auto drive_read =
      fstest::core::ReadFileContents(mount.Path(L"probe.txt"));
  ASSERT_TRUE(drive_read.ok())
      << fstest::core::FormatWin32Error(drive_read.error);
  EXPECT_EQ(*drive_read.value, kPayload);

  const std::wstring unc_file = L"\\" + cfg.unc_name + L"\\probe.txt";
  const auto unc_read = fstest::core::ReadFileContents(unc_file);
  ASSERT_TRUE(unc_read.ok()) << fstest::core::FormatWin32Error(unc_read.error);
  EXPECT_EQ(*unc_read.value, kPayload);

  for (const auto &other : other_users) {
    LUID other_auth_id{};
    ASSERT_TRUE(QueryTokenId(other.token.get(), nullptr, &other_auth_id))
        << fstest::core::FormatWin32Error(::GetLastError());
    const bool expect_drive_absent = !proc_uses_global_dos_devices &&
                                     !LuidEqual(other_auth_id, proc_auth_id);
    const std::string label = std::string(other.label) + "/unc_visible";
    // Allow extra join headroom in case MUP re-queries higher-order providers
    // for the second logon session on a slow-DNS VM.
    ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
        label.c_str(), other.token.get(), /*is_primary=*/true,
        ClampGateSafetyTimeoutMs(timeout_ms),
        [unc_file, dos_name, kPayload,
         expect_drive_absent](std::string *detail_out) {
          const auto res = fstest::core::ReadFileContents(unc_file);
          if (!res.ok() || *res.value != kPayload) {
            *detail_out = "cross-logon UNC read failed: err=" +
                          fstest::core::FormatWin32Error(res.error) +
                          " data=" + (res.value ? *res.value : "");
            return false;
          }
          if (expect_drive_absent &&
              !CheckDosDeviceAbsent(dos_name, detail_out)) {
            return false;
          }
          return true;
        }));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mp, timeout_ms));
  EXPECT_TRUE(WaitUntilMountDeviceAbsent(device_nt, timeout_ms));
  EXPECT_TRUE(CheckGlobalSymbolicLinkAbsent(dos_name, &error)) << error;
  EXPECT_TRUE(CheckDosDeviceAbsent(dos_name, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
}

// Matches DOKAN_LOG_MAX_ENTRY_CACHED in kernel-only sys/util/log.h.
constexpr size_t kExpectedMaxQueuedLogEvents = 1024u;

struct DokaPoolTagSnapshot {
  bool available = false;
  bool found = false;
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG non_paged_allocs = 0;
  ULONG non_paged_frees = 0;
  uint64_t non_paged_used = 0;

  uint64_t live_non_paged_allocs() const noexcept {
    return static_cast<uint64_t>(
        static_cast<ULONG>(non_paged_allocs - non_paged_frees));
  }
};

struct VerifierDokanPoolSnapshot {
  bool special_pool_active = false;
  bool pool_tracking_active = false;
  bool has_total_succeeded = false;
  bool has_np_allocs = false;
  bool has_np_bytes = false;
  uint64_t total_succeeded = 0;
  uint64_t current_np_allocs = 0;
  uint64_t current_np_bytes = 0;
  std::string detail;

  bool has_pool_stats() const noexcept {
    return has_total_succeeded && has_np_allocs && has_np_bytes;
  }
};

struct DokaPoolSample {
  DokaPoolTagSnapshot tag;
  VerifierDokanPoolSnapshot verifier;
};

struct DokaPoolCheckMode {
  bool check_pool_tag = false;
  bool check_verifier = false;
};

#if defined(_WIN64)
// Positive-control floor for live allocation growth when filling NotifyEvent
// from empty to 1,024 queued log events (leaves margin for incidental logs
// queued just before the baseline snapshot or lazy teardown of prior tests).
constexpr uint64_t kMinSaturationLiveAllocGrowth =
    kExpectedMaxQueuedLogEvents / 2u;
// 1,024 queued log events stay well below 6 MiB even if Special Pool charges a
// full 4 KiB page per allocation. The 32-allocation / 128 KiB slack matches
// 32 * 4 KiB for incidental pending IRPs (and stays far below the ~1.4 MiB
// growth of an uncapped 1,500-query / ~4,500-log burst).
constexpr uint64_t kMaxTotalPoolGrowthBytes = 6u * 1024u * 1024u;
constexpr uint64_t kMaxLiveAllocSlack = 32u;
constexpr uint64_t kMaxPoolSlackBytes = kMaxLiveAllocSlack * 4096u;

// Matches TAG ((ULONG)'AKOD') in sys/dokan.h ("DOKA" in little-endian memory).
constexpr ULONG kDokaPoolTag = 0x414B4F44u;
constexpr ULONG kSystemPoolTagInformation = 22u;

struct SystemPoolTagEntry {
  ULONG tag_ulong;
  ULONG paged_allocs;
  ULONG paged_frees;
  SIZE_T paged_used;
  ULONG non_paged_allocs;
  ULONG non_paged_frees;
  SIZE_T non_paged_used;
};

struct SystemPoolTagInfoHeader {
  ULONG count;
  SystemPoolTagEntry tag_info[1];
};

static_assert(sizeof(SystemPoolTagEntry) == 40u);
static_assert(offsetof(SystemPoolTagInfoHeader, tag_info) == 8u);

bool ExtractDokaPoolTag(const uint8_t *raw, size_t valid_bytes,
                        DokaPoolTagSnapshot *snap) {
  constexpr size_t kHeaderBytes = offsetof(SystemPoolTagInfoHeader, tag_info);
  if (valid_bytes < kHeaderBytes) {
    return false;
  }
  ULONG count = 0;
  std::memcpy(&count, raw, sizeof(count));
  const size_t max_entries =
      (valid_bytes - kHeaderBytes) / sizeof(SystemPoolTagEntry);
  if (static_cast<size_t>(count) > max_entries) {
    return false;
  }
  snap->available = true;
  for (ULONG i = 0; i < count; ++i) {
    SystemPoolTagEntry entry{};
    std::memcpy(&entry,
                raw + kHeaderBytes +
                    static_cast<size_t>(i) * sizeof(SystemPoolTagEntry),
                sizeof(entry));
    if (entry.tag_ulong == kDokaPoolTag) {
      snap->found = true;
      snap->non_paged_allocs = entry.non_paged_allocs;
      snap->non_paged_frees = entry.non_paged_frees;
      snap->non_paged_used = static_cast<uint64_t>(entry.non_paged_used);
      break;
    }
  }
  return true;
}
#endif  // defined(_WIN64)

DokaPoolTagSnapshot QueryDokaPoolTag() {
  DokaPoolTagSnapshot snap;
#if defined(_WIN64)
  using NtQuerySystemInformationFn =
      NTSTATUS(NTAPI *)(ULONG, PVOID, ULONG, PULONG);
  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    return snap;
  }
  const FARPROC proc = ::GetProcAddress(ntdll, "NtQuerySystemInformation");
  if (proc == nullptr) {
    return snap;
  }
  NtQuerySystemInformationFn query_fn = nullptr;
  static_assert(sizeof(query_fn) == sizeof(FARPROC));
  std::memcpy(&query_fn, &proc, sizeof(query_fn));

  constexpr size_t kMaxBufBytes = 16u * 1024u * 1024u;
  size_t buf_bytes = 64u * 1024u;
  while (buf_bytes <= kMaxBufBytes) {
    std::vector<uint64_t> buf(buf_bytes / sizeof(uint64_t), 0u);
    const size_t actual_bytes = buf.size() * sizeof(uint64_t);
    ULONG ret_len = 0;
    const NTSTATUS st = query_fn(kSystemPoolTagInformation, buf.data(),
                                 static_cast<ULONG>(actual_bytes), &ret_len);
    snap.status = st;
    if (st == STATUS_INFO_LENGTH_MISMATCH) {
      const size_t hinted = static_cast<size_t>(ret_len);
      const size_t next = (hinted > actual_bytes)
                              ? ((hinted + 4095u) & ~size_t{4095u})
                              : (actual_bytes * 2u);
      if (next <= actual_bytes) {
        break;
      }
      buf_bytes = next;
      continue;
    }
    if (st != STATUS_SUCCESS) {
      return snap;
    }
    const size_t valid_bytes =
        (ret_len > 0u && static_cast<size_t>(ret_len) <= actual_bytes)
            ? static_cast<size_t>(ret_len)
            : actual_bytes;
    if (!ExtractDokaPoolTag(reinterpret_cast<const uint8_t *>(buf.data()),
                            valid_bytes, &snap)) {
      snap.status = STATUS_INFO_LENGTH_MISMATCH;
    }
    return snap;
  }
#endif  // defined(_WIN64)
  return snap;
}

#if defined(_WIN64)
std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : ch);
  }
  return out;
}

std::string_view TrimLeftSpace(std::string_view s) noexcept {
  const size_t pos = s.find_first_not_of(" \t");
  return (pos == std::string_view::npos) ? std::string_view{} : s.substr(pos);
}

bool ParseLeadingUint64(std::string_view s, unsigned base, uint64_t *value_out,
                        std::string_view *rest_out) noexcept {
  uint64_t value = 0;
  size_t i = 0;
  while (i < s.size()) {
    const char ch = s[i];
    unsigned digit = base;
    if (ch >= '0' && ch <= '9') {
      digit = static_cast<unsigned>(ch - '0');
    } else if (base == 16u && ch >= 'a' && ch <= 'f') {
      digit = static_cast<unsigned>(ch - 'a' + 10);
    }
    if (digit >= base) {
      break;
    }
    if (value > (UINT64_MAX - digit) / base) {
      return false;
    }
    value = value * base + digit;
    ++i;
  }
  if (i == 0u) {
    return false;
  }
  *value_out = value;
  *rest_out = s.substr(i);
  return true;
}

bool ParseVerifierFlagsLine(std::string_view line, uint64_t *flags_out) {
  constexpr std::string_view kPrefix = "verifier flags:";
  std::string_view rest = TrimLeftSpace(line.substr(kPrefix.size()));
  if (!rest.starts_with("0x")) {
    return false;
  }
  std::string_view tail;
  uint64_t flags = 0;
  if (!ParseLeadingUint64(rest.substr(2u), 16u, &flags, &tail) ||
      !TrimLeftSpace(tail).empty()) {
    return false;
  }
  *flags_out = flags;
  return true;
}

bool ParseVerifierNonPagedPair(std::string_view line, std::string_view prefix,
                               uint64_t *value_out) {
  if (!line.starts_with(prefix)) {
    return false;
  }
  std::string_view rest = TrimLeftSpace(line.substr(prefix.size()));
  if (!rest.starts_with('(')) {
    return false;
  }
  std::string_view tail;
  uint64_t value = 0;
  if (!ParseLeadingUint64(TrimLeftSpace(rest.substr(1u)), 10u, &value, &tail) ||
      !TrimLeftSpace(tail).starts_with('/')) {
    return false;
  }
  *value_out = value;
  return true;
}

bool VerifierModuleLineMatches(std::string_view line,
                               std::string_view lower_module) noexcept {
  constexpr std::string_view kPrefix = "module:";
  std::string_view after = line.substr(kPrefix.size());
  if (after.empty() || (after.front() != ' ' && after.front() != '\t')) {
    return false;
  }
  after = TrimLeftSpace(after);
  if (!after.starts_with(lower_module)) {
    return false;
  }
  const std::string_view tail = after.substr(lower_module.size());
  return tail.empty() || tail.front() == ' ' || tail.front() == '\t';
}

void ParseVerifierDokanPool(std::string_view output,
                            std::string_view lower_module,
                            VerifierDokanPoolSnapshot *snap) {
  constexpr uint64_t kSpecialPoolBit = 0x00000001ULL;
  constexpr uint64_t kPoolTrackingBit = 0x00000008ULL;
  constexpr std::string_view kSucceededPrefix = "pool allocations succeeded:";
  const std::string lower = ToLowerAscii(output);
  bool has_flags = false;
  bool module_found = false;
  bool in_target = false;
  uint64_t flags = 0;
  size_t pos = 0;
  while (pos < lower.size()) {
    const size_t nl = lower.find_first_of("\r\n", pos);
    const std::string_view raw_line =
        (nl == std::string_view::npos)
            ? std::string_view(lower).substr(pos)
            : std::string_view(lower).substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? lower.size() : nl + 1u;
    const std::string_view line = TrimLeftSpace(raw_line);
    if (line.starts_with("verifier flags:")) {
      if (has_flags) {
        break;
      }
      has_flags = ParseVerifierFlagsLine(line, &flags);
      in_target = false;
    } else if (line.starts_with(kSucceededPrefix)) {
      std::string_view tail;
      uint64_t value = 0;
      if (ParseLeadingUint64(
              TrimLeftSpace(line.substr(kSucceededPrefix.size())), 10u, &value,
              &tail) &&
          TrimLeftSpace(tail).empty()) {
        snap->total_succeeded = value;
        snap->has_total_succeeded = true;
      }
    } else if (line.starts_with("module:")) {
      in_target = VerifierModuleLineMatches(line, lower_module);
      module_found = module_found || in_target;
    } else if (in_target &&
               ParseVerifierNonPagedPair(line, "current pool allocations:",
                                         &snap->current_np_allocs)) {
      snap->has_np_allocs = true;
    } else if (in_target &&
               ParseVerifierNonPagedPair(
                   line, "current pool bytes:", &snap->current_np_bytes)) {
      snap->has_np_bytes = true;
    }
  }
  snap->special_pool_active =
      has_flags && module_found && (flags & kSpecialPoolBit) != 0ULL;
  snap->pool_tracking_active =
      has_flags && module_found && (flags & kPoolTrackingBit) != 0ULL;
  if (!snap->has_pool_stats()) {
    snap->detail = "missing verifier.exe /query stats (flags=" +
                   std::to_string(has_flags) +
                   " module=" + std::to_string(module_found) +
                   " succeeded=" + std::to_string(snap->has_total_succeeded) +
                   " np_allocs=" + std::to_string(snap->has_np_allocs) +
                   " np_bytes=" + std::to_string(snap->has_np_bytes) + ")";
  }
}

// Queries live Driver Verifier state and per-driver NonPaged pool counters via
// `verifier.exe /query` (matching unload_test.cpp and verifier_helpers.ps1) so
// pool bounds remain observable when Special Pool (0x1) redirects sub-page
// allocations away from SystemPoolTagInformation's PoolTrackTable.
VerifierDokanPoolSnapshot QueryVerifierDokanPool(DWORD timeout_ms) {
  VerifierDokanPoolSnapshot snap;
  wchar_t sys_dir[MAX_PATH] = {};
  const UINT len =
      ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
  if (len == 0u || len >= std::size(sys_dir)) {
    snap.detail = "GetSystemDirectoryW failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return snap;
  }
  const std::wstring verifier = std::wstring(sys_dir, len) + L"\\verifier.exe";
  DWORD exit_code = 0;
  std::string output;
  std::string error;
  if (!RunConsoleCommand(verifier, L"\"verifier.exe\" /query", timeout_ms,
                         &exit_code, &output, &error)) {
    snap.detail = "verifier.exe /query failed to run: " + error;
    return snap;
  }
  if (exit_code != 0u) {
    snap.detail =
        "verifier.exe /query exited with " + std::to_string(exit_code);
    return snap;
  }
  const std::string lower_target = ToLowerAscii(
      fstest::core::WideToUtf8(L"dokan" DOKAN_MAJOR_API_VERSION L".sys"));
  ParseVerifierDokanPool(output, lower_target, &snap);
  return snap;
}
#endif  // defined(_WIN64)

DokaPoolSample QueryDokaPoolSample(bool query_verifier, DWORD timeout_ms) {
  DokaPoolSample sample;
  sample.tag = QueryDokaPoolTag();
#if defined(_WIN64)
  if (query_verifier) {
    sample.verifier = QueryVerifierDokanPool(timeout_ms);
  }
#else
  static_cast<void>(query_verifier);
  static_cast<void>(timeout_ms);
#endif
  return sample;
}

std::wstring DeviceLeafName(std::wstring_view device_nt_path) {
  const size_t slash = device_nt_path.find_last_of(L'\\');
  if (slash == std::wstring_view::npos) {
    return std::wstring(device_nt_path);
  }
  return std::wstring(device_nt_path.substr(slash + 1u));
}

bool IsDeviceObjectPresent(std::wstring_view leaf_name, bool *present_out,
                           std::string *error_out) {
  *present_out = false;
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(L"\\Device", &entries, error_out)) {
    return false;
  }
  const std::wstring leaf(leaf_name);
  const std::wstring link_prefix = leaf + L" -> ";
  for (const auto &entry : entries) {
    if (::_wcsicmp(entry.c_str(), leaf.c_str()) == 0 ||
        (entry.size() >= link_prefix.size() &&
         ::_wcsnicmp(entry.c_str(), link_prefix.c_str(), link_prefix.size()) ==
             0)) {
      *present_out = true;
      return true;
    }
  }
  return true;
}

void PokeDismountedVcbScan(HANDLE global_handle,
                           fstest::core::UniqueHandle *owned_global,
                           bool *open_attempted,
                           std::vector<uint8_t> *scratch) {
  HANDLE handle = global_handle;
  if (handle == nullptr && !*open_attempted) {
    *open_attempted = true;
    auto opened = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    if (opened.ok()) {
      *owned_global = std::move(*opened.value);
    }
  }
  if (handle == nullptr && owned_global->valid()) {
    handle = owned_global->get();
  }
  if (handle == nullptr) {
    return;
  }
  if (scratch->empty()) {
    scratch->resize(4096u);
  }
  static_cast<void>(SendFsctlBounded(
      handle, FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0u, scratch->data(),
      static_cast<ULONG>(scratch->size()), 1000u));
}

// Waits until the named disk DEVICE_OBJECT disappears from \Device. In
// DokanDeleteDcb (sys/init.c), DecrementVcbLogCacheCount runs strictly before
// IoDeleteDevice, so absence proves DCB teardown and any 1 -> 0 global log
// cache drain have completed. Polls \Device every 25 ms (zero Dokan logs) and
// throttles FSCTL_EVENT_MOUNTPOINT_LIST pokes on a reused global handle to once
// per 500 ms so triggering DokanScanForDismountedVcb for a late VPB reference
// drop cannot FIFO-evict the 1,024-entry global log cache.
bool WaitUntilDiskDeviceObjectDeleted(const std::wstring &device_nt_path,
                                      HANDLE global_handle, DWORD timeout_ms,
                                      std::string *error_out) {
  constexpr ULONGLONG kPokeIntervalMs = 500u;
  const std::wstring leaf = DeviceLeafName(device_nt_path);
  if (leaf.empty()) {
    *error_out = "Empty device leaf name";
    return false;
  }
  const ULONGLONG start = ::GetTickCount64();
  const ULONGLONG deadline = start + timeout_ms;
  ULONGLONG next_poke = start;
  fstest::core::UniqueHandle owned_global;
  bool open_attempted = false;
  std::vector<uint8_t> scratch;
  for (;;) {
    bool present = false;
    if (!IsDeviceObjectPresent(leaf, &present, error_out)) {
      return false;
    }
    if (!present) {
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      *error_out = "Timed out waiting for \\Device\\" +
                   fstest::core::WideToUtf8(leaf) + " deletion";
      return false;
    }
    if (now >= next_poke) {
      PokeDismountedVcbScan(global_handle, &owned_global, &open_attempted,
                            &scratch);
      next_poke = ::GetTickCount64() + kPokeIntervalMs;
    }
    const ULONGLONG after_poke = ::GetTickCount64();
    if (after_poke < deadline) {
      WaitBoundedMs(
          static_cast<DWORD>(std::min<ULONGLONG>(25u, deadline - after_poke)));
    }
  }
}

// Opens the volume root before HasEventWait is armed so IopParseDevice routes
// through the VPB to the VCB while DokanHandlePreStartCreate (and any
// minifilter post-create volume query) completes synchronously in kernel mode.
bool OpenPreStartVolumeRoot(const std::wstring &device_nt_path,
                            fstest::core::UniqueHandle *handle_out,
                            std::string *error_out) {
  const std::wstring root_nt = device_nt_path + L"\\";
  auto opened = OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  if (!opened.ok()) {
    *error_out = "Failed to open pre-start volume root '" +
                 fstest::core::WideToUtf8(root_nt) +
                 "': " + fstest::core::FormatNtStatus(opened.status);
    return false;
  }
  *handle_out = std::move(*opened.value);
  return true;
}

// Issues synchronous FSCTL_VOLUME_LABEL requests against a VCB handle to emit
// 3 VCB-tagged cached log lines per call (begin, DOKAN_LOG_IOCTL, end) and
// trigger PopDokanLogEntry without pending to user mode. Unlike
// FileFsDeviceInformation (which the NT I/O Manager answers directly from
// DEVICE_OBJECT on non-network file systems without dispatching an IRP), this
// Dokan-private FSCTL always reaches DokanVolumeUserFsRequest (sys/fscontrol.c)
// and returns L"DOKAN" only when RequestContext->Vcb != NULL.
::testing::AssertionResult IssueVolumeLabelQueries(HANDLE vol_handle,
                                                   size_t count) {
  constexpr wchar_t kExpectedLabel[] = L"DOKAN";
  constexpr ULONG kExpectedBytes = static_cast<ULONG>(sizeof(kExpectedLabel));
  static_assert(kExpectedBytes == 12u);
  const auto &ntdll = fstest::core::Ntdll();
  for (size_t i = 0; i < count; ++i) {
    fstest::nt::IoStatusBlock iosb{};
    std::array<wchar_t, 6> label{};
    const NTSTATUS st = ntdll.NtFsControlFile(
        vol_handle, nullptr, nullptr, nullptr, &iosb, FSCTL_VOLUME_LABEL,
        nullptr, 0u, label.data(),
        static_cast<ULONG>(label.size() * sizeof(wchar_t)));
    if (st != STATUS_SUCCESS || iosb.information != kExpectedBytes ||
        std::memcmp(label.data(), kExpectedLabel, kExpectedBytes) != 0) {
      return ::testing::AssertionFailure()
             << "FSCTL_VOLUME_LABEL query " << i
             << " failed: status=" << fstest::core::FormatNtStatus(st)
             << " info=" << iosb.information;
    }
  }
  return ::testing::AssertionSuccess();
}

struct DrainedRawEvents {
  size_t log_count = 0;
  size_t malformed_logs = 0;
  bool single_pull_emptied = false;
  std::vector<std::string> log_messages;
  std::vector<EVENT_CONTEXT> other_events;
};

void RecordRawLogFrame(const uint8_t *frame, size_t frame_len,
                       bool keep_messages, DrainedRawEvents *out) {
  if (frame_len < sizeof(EVENT_CONTEXT)) {
    ++out->malformed_logs;
    return;
  }
  EVENT_CONTEXT ev{};
  std::memcpy(&ev, frame, sizeof(ev));
  const size_t hdr_size = ev.HeaderSize;
  const ULONG msg_off = ev.Operation.Log.MessageOffset;
  const ULONG msg_len = ev.Operation.Log.MessageLength;
  const bool valid_slice =
      (msg_len == 0u) ? (msg_off == 0u)
                      : (msg_off >= hdr_size && msg_off <= frame_len &&
                         static_cast<size_t>(msg_len) <= frame_len - msg_off);
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > frame_len ||
      ev.SerialNumber != 0u || !valid_slice) {
    ++out->malformed_logs;
    return;
  }
  ++out->log_count;
  if (keep_messages) {
    if (msg_len == 0u) {
      out->log_messages.emplace_back();
    } else {
      out->log_messages.emplace_back(
          reinterpret_cast<const char *>(frame + msg_off),
          static_cast<size_t>(msg_len));
    }
  }
}

template <typename Fn>
bool ForEachRawEventFrame(const uint8_t *raw, size_t total_bytes, Fn &&on_frame,
                          std::string *error_out) {
  size_t offset = 0;
  while (offset < total_bytes) {
    if (total_bytes - offset < sizeof(EVENT_CONTEXT)) {
      *error_out = "Truncated EVENT_CONTEXT header in pull buffer";
      return false;
    }
    EVENT_CONTEXT ev{};
    std::memcpy(&ev, raw + offset, sizeof(ev));
    const size_t frame_len = static_cast<size_t>(ev.Length);
    if (frame_len < sizeof(EVENT_CONTEXT) || frame_len > total_bytes - offset) {
      *error_out = "Invalid EVENT_CONTEXT.Length: " + std::to_string(ev.Length);
      return false;
    }
    if (ev.HeaderSize != DOKAN_EVENT_CONTEXT_V3_0_SIZE || ev.Reserved0 != 0u ||
        ev.EventFlags != 0u) {
      *error_out = "Invalid EVENT_CONTEXT header fields: HeaderSize=" +
                   std::to_string(ev.HeaderSize) +
                   " Reserved0=" + std::to_string(ev.Reserved0) +
                   " EventFlags=" + std::to_string(ev.EventFlags);
      return false;
    }
    on_frame(raw + offset, ev, frame_len);
    offset += frame_len;
  }
  return true;
}

bool ParseRawEventBatch(const uint8_t *raw, size_t total_bytes,
                        bool keep_messages, DrainedRawEvents *out,
                        std::string *error_out) {
  return ForEachRawEventFrame(
      raw, total_bytes,
      [keep_messages, out](const uint8_t *frame, const EVENT_CONTEXT &ev,
                           size_t frame_len) {
        if (ev.MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
          RecordRawLogFrame(frame, frame_len, keep_messages, out);
        } else {
          out->other_events.push_back(ev);
        }
      },
      error_out);
}

bool DrainRawEventsNonBlocking(HANDLE disk_handle, size_t buffer_bytes,
                               bool batched_single_snapshot, bool keep_messages,
                               size_t max_pulls, DWORD timeout_ms,
                               DrainedRawEvents *out, std::string *error_out) {
  *out = DrainedRawEvents{};
  const size_t word_count =
      (buffer_bytes + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  const size_t actual_bytes = word_count * sizeof(uint64_t);
  std::vector<uint64_t> out_buf(word_count, 0u);
  const auto *raw = reinterpret_cast<const uint8_t *>(out_buf.data());
  const EVENT_INFORMATION pull_in = MakeNonBlockingProbe();

  for (size_t pull_idx = 0; pull_idx < max_pulls; ++pull_idx) {
    const FsctlOutcome pull =
        SendFsctlBounded(disk_handle, FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
                         static_cast<ULONG>(sizeof(pull_in)), out_buf.data(),
                         static_cast<ULONG>(actual_bytes), timeout_ms);
    if (!pull.succeeded_strict()) {
      *error_out = "Non-blocking pull failed: timed_out=" +
                   std::to_string(pull.timed_out) +
                   " status=" + fstest::core::FormatNtStatus(pull.status);
      return false;
    }
    if (pull.information == 0u) {
      if (batched_single_snapshot && pull_idx == 0u) {
        out->single_pull_emptied = true;
      }
      return true;
    }
    if (pull.information > actual_bytes) {
      *error_out = "Non-blocking pull exceeded output buffer";
      return false;
    }
    const size_t got = static_cast<size_t>(pull.information);
    if (!ParseRawEventBatch(raw, got, keep_messages, out, error_out)) {
      return false;
    }
    // With AllowIpcBatching enabled, DokanPullEventsLocked stops early only
    // when the remaining buffer cannot fit the next queued item (at most
    // EVENT_CONTEXT_MAX_SIZE). Stopping here proves this pull emptied the
    // queue; the combined result is an atomic snapshot under a single
    // NotifyEvent.ListLock acquisition only when single_pull_emptied is true
    // (pull_idx == 0).
    if (batched_single_snapshot &&
        actual_bytes - got >= static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE)) {
      out->single_pull_emptied = (pull_idx == 0u);
      return true;
    }
  }
  *error_out = "Exceeded max_pulls (" + std::to_string(max_pulls) +
               ") while draining NotifyEvent";
  return false;
}

void ReplyToRawEventStatus(HANDLE disk_handle, const EVENT_CONTEXT &ev,
                           NTSTATUS status, DWORD timeout_ms) {
  if (ev.MajorFunction == kIrpMjClose ||
      ev.MajorFunction == DOKAN_IRP_ORPHAN_CREATE || ev.SerialNumber == 0u) {
    return;
  }
  FsctlOutcome ack{};
  if (ev.MajorFunction == kIrpMjCreate) {
    ack = SendCreateReplyNoPull(
        disk_handle,
        MakeSimpleReply(ev.SerialNumber, status, /*context=*/0u,
                        status >= 0 ? kFileOpened : 0u),
        timeout_ms);
  } else {
    const EVENT_INFORMATION reply =
        MakeSimpleReply(ev.SerialNumber, status, /*context=*/0u);
    ack = SendFsctlBounded(disk_handle, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                           static_cast<ULONG>(sizeof(reply)), nullptr, 0u,
                           timeout_ms);
  }
  if (!ack.succeeded_strict() && ack.status != STATUS_NO_SUCH_DEVICE) {
    ADD_FAILURE() << "Reply to raw event serial=" << ev.SerialNumber
                  << " mj=" << static_cast<unsigned>(ev.MajorFunction)
                  << " failed: " << fstest::core::FormatNtStatus(ack.status);
  }
}

void ReplyToUnexpectedRawEvents(HANDLE disk_handle,
                                const std::vector<EVENT_CONTEXT> &events,
                                DWORD timeout_ms) {
  for (const EVENT_CONTEXT &ev : events) {
    NTSTATUS status = STATUS_NOT_IMPLEMENTED;
    if (ev.MajorFunction == kIrpMjCreate) {
      status = STATUS_OBJECT_NAME_NOT_FOUND;
    } else if (ev.MajorFunction == kIrpMjCleanup) {
      status = STATUS_SUCCESS;
    }
    ReplyToRawEventStatus(disk_handle, ev, status, timeout_ms);
  }
}

struct SizeQueryProbeState {
  SharedHandle vol;
  fstest::core::UniqueHandle entered;
  std::atomic<bool> done{false};
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
};

struct CappedFifoDrainResult {
  DrainedRawEvents before_probe;
  DrainedRawEvents after_probe;
  bool probe_found = false;
  bool probe_in_initial_drain = false;
  size_t nonempty_pulls_through_probe = 0;
  EVENT_CONTEXT probe_ev{};
  std::vector<EVENT_CONTEXT> other_events;
};

bool ScanCappedFifoBatch(const uint8_t *raw, size_t total_bytes, ULONG self_pid,
                         bool initial_drain_done, CappedFifoDrainResult *out,
                         std::string *error_out) {
  constexpr ULONG kSizeClass =
      static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsSizeInformation);
  return ForEachRawEventFrame(
      raw, total_bytes,
      [self_pid, initial_drain_done, out](
          const uint8_t *frame, const EVENT_CONTEXT &ev, size_t frame_len) {
        if (ev.MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
          DrainedRawEvents *bucket =
              out->probe_found ? &out->after_probe : &out->before_probe;
          RecordRawLogFrame(frame, frame_len,
                            /*keep_messages=*/out->probe_found, bucket);
        } else if (!out->probe_found &&
                   ev.MajorFunction == kIrpMjQueryVolumeInformation &&
                   ev.Operation.Volume.FsInformationClass == kSizeClass &&
                   ev.ProcessId == self_pid) {
          out->probe_found = true;
          out->probe_in_initial_drain = !initial_drain_done;
          out->probe_ev = ev;
        } else {
          out->other_events.push_back(ev);
        }
      },
      error_out);
}

// Drains NotifyEvent using exact EVENT_CONTEXT_MAX_SIZE non-blocking pulls in
// strict FIFO order until the queue empties and the probe's
// FileFsSizeInformation frame has been observed.
bool DrainCappedQueueForSizeQuery(
    HANDLE disk_handle, const std::shared_ptr<SizeQueryProbeState> &probe,
    DWORD timeout_ms, CappedFifoDrainResult *out, std::string *error_out) {
  static_assert((EVENT_CONTEXT_MAX_SIZE % sizeof(uint64_t)) == 0u);
  constexpr size_t kMaxNonEmptyPulls = 4096u;
  *out = CappedFifoDrainResult{};
  std::vector<uint64_t> out_buf(EVENT_CONTEXT_MAX_SIZE / sizeof(uint64_t), 0u);
  const auto *raw = reinterpret_cast<const uint8_t *>(out_buf.data());
  const EVENT_INFORMATION pull_in = MakeNonBlockingProbe();
  const ULONG self_pid = ::GetCurrentProcessId();
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool initial_drain_done = false;
  size_t nonempty_pulls = 0;

  while (nonempty_pulls < kMaxNonEmptyPulls) {
    const FsctlOutcome pull = SendFsctlBounded(
        disk_handle, FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
        static_cast<ULONG>(sizeof(pull_in)), out_buf.data(),
        static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE), timeout_ms);
    if (!pull.succeeded_strict()) {
      *error_out = "EVENT_CONTEXT_MAX_SIZE pull failed: timed_out=" +
                   std::to_string(pull.timed_out) +
                   " status=" + fstest::core::FormatNtStatus(pull.status);
      return false;
    }
    if (pull.information > static_cast<ULONG_PTR>(EVENT_CONTEXT_MAX_SIZE)) {
      *error_out = "EVENT_CONTEXT_MAX_SIZE pull exceeded output buffer";
      return false;
    }
    if (pull.information > 0u) {
      ++nonempty_pulls;
      if (!out->probe_found) {
        ++out->nonempty_pulls_through_probe;
      }
      if (!ScanCappedFifoBatch(raw, static_cast<size_t>(pull.information),
                               self_pid, initial_drain_done, out, error_out)) {
        return false;
      }
      continue;
    }
    if (out->probe_found) {
      return true;
    }
    initial_drain_done = true;
    if (probe->done.load(std::memory_order_acquire)) {
      *error_out = "FileFsSizeInformation completed before delivery: " +
                   fstest::core::FormatNtStatus(
                       probe->status.load(std::memory_order_acquire));
      return false;
    }
    if (::GetTickCount64() >= deadline) {
      *error_out = "Timed out waiting for FileFsSizeInformation while capped";
      return false;
    }
    WaitBoundedMs(5u);
  }
  *error_out = "Exceeded max non-empty pulls while draining capped NotifyEvent";
  return false;
}

bool AnyLogContains(const std::vector<std::string> &logs,
                    std::string_view needle);

enum class CappedFifoOutcome { kVerified, kRetry, kFailed };

// Re-saturates NotifyEvent to DOKAN_LOG_MAX_ENTRY_CACHED, enqueues a
// FileFsSizeInformation query while capped, and drains with
// EVENT_CONTEXT_MAX_SIZE pulls. Because DokanRegisterPendingIrp logs both
// before and after ("Pending Registration") DokanEventNotification at
// PASSIVE_LEVEL, observing exactly kExpectedMaxQueuedLogEvents logs ahead of
// the probe in the initial drain with no "Pending Registration" log after it
// confirms the query was queued while the cap was full and delivered in strict
// FIFO order behind all 1,024 logs.
CappedFifoOutcome RunCappedSizeQueryFifoAttempt(
    RawDriverSession *session, HANDLE vol_handle, const SharedHandle &probe_vol,
    DWORD settle_ms, DWORD timeout_ms, std::string *detail_out) {
  const HANDLE disk = session->disk_handle();
  const auto flood = IssueVolumeLabelQueries(vol_handle, 1200u);
  if (!flood) {
    *detail_out = flood.message();
    return CappedFifoOutcome::kFailed;
  }

  auto probe = std::make_shared<SizeQueryProbeState>();
  probe->vol = probe_vol;
  probe->entered.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  if (!probe->entered.valid()) {
    *detail_out = "CreateEventW failed for probe entered event";
    return CappedFifoOutcome::kFailed;
  }

  ScopedWorker probe_worker(timeout_ms);
  RawSessionStopGuard stop_guard(session, /*stop_flag=*/nullptr, timeout_ms);
  if (!probe_worker.Start([probe] {
        ::SetEvent(probe->entered.get());
        fstest::nt::IoStatusBlock iosb{};
        fstest::nt::FileFsSizeInfo size_info{};
        const NTSTATUS st = fstest::core::Ntdll().NtQueryVolumeInformationFile(
            probe->vol->get(), &iosb, &size_info,
            static_cast<ULONG>(sizeof(size_info)),
            fstest::nt::FsInfoClass::FileFsSizeInformation);
        probe->status.store(st, std::memory_order_release);
        probe->done.store(true, std::memory_order_release);
      })) {
    *detail_out = "Failed to start FileFsSizeInformation probe worker";
    return CappedFifoOutcome::kFailed;
  }
  if (::WaitForSingleObject(probe->entered.get(), timeout_ms) !=
      WAIT_OBJECT_0) {
    *detail_out = "Probe worker did not reach NtQueryVolumeInformationFile";
    return CappedFifoOutcome::kFailed;
  }
  WaitBoundedMs(settle_ms);

  CappedFifoDrainResult res;
  const bool drained_ok =
      DrainCappedQueueForSizeQuery(disk, probe, timeout_ms, &res, detail_out);
  if (res.probe_found) {
    ReplyToRawEventStatus(disk, res.probe_ev, STATUS_NOT_IMPLEMENTED,
                          timeout_ms);
  }
  ReplyToUnexpectedRawEvents(disk, res.other_events, timeout_ms);
  if (!drained_ok) {
    return CappedFifoOutcome::kFailed;
  }
  if (!probe_worker.Join(timeout_ms)) {
    *detail_out = "Probe worker did not exit after replying to probe";
    return CappedFifoOutcome::kFailed;
  }
  stop_guard.released = true;

  EXPECT_EQ(probe->status.load(std::memory_order_acquire),
            STATUS_NOT_IMPLEMENTED);
  if (res.before_probe.malformed_logs != 0u ||
      res.after_probe.malformed_logs != 0u) {
    *detail_out = "Malformed DOKAN_IRP_LOG_MESSAGE frame during FIFO drain";
    return CappedFifoOutcome::kFailed;
  }
  if (res.before_probe.log_count < kExpectedMaxQueuedLogEvents) {
    *detail_out = "FileFsSizeInformation overtook queued logs: before=" +
                  std::to_string(res.before_probe.log_count) +
                  " expected=" + std::to_string(kExpectedMaxQueuedLogEvents);
    return CappedFifoOutcome::kFailed;
  }
  const bool saw_pending_reg_after =
      AnyLogContains(res.after_probe.log_messages, "Pending Registration");
  if (res.probe_in_initial_drain &&
      res.before_probe.log_count == kExpectedMaxQueuedLogEvents &&
      !saw_pending_reg_after) {
    EXPECT_GE(res.nonempty_pulls_through_probe, 2u);
    ::testing::Test::RecordProperty("fifo_logs_before_probe",
                                    std::to_string(res.before_probe.log_count));
    ::testing::Test::RecordProperty("fifo_logs_after_probe",
                                    std::to_string(res.after_probe.log_count));
    ::testing::Test::RecordProperty(
        "fifo_pulls_through_probe",
        std::to_string(res.nonempty_pulls_through_probe));
    return CappedFifoOutcome::kVerified;
  }
  *detail_out =
      "Probe raced initial drain: in_initial=" +
      std::to_string(res.probe_in_initial_drain ? 1 : 0) +
      " logs_before=" + std::to_string(res.before_probe.log_count) +
      " logs_after=" + std::to_string(res.after_probe.log_count) +
      " pending_reg_after=" + std::to_string(saw_pending_reg_after ? 1 : 0);
  return CappedFifoOutcome::kRetry;
}

#if defined(_WIN64)
uint64_t VerifierCounterDelta(uint64_t earlier, uint64_t later) noexcept {
  if (later >= earlier) {
    return later - earlier;
  }
  // PoolAllocationsSucceeded is a 32-bit ULONG and may wrap on a long boot.
  return static_cast<uint64_t>(static_cast<uint32_t>(later) -
                               static_cast<uint32_t>(earlier));
}

void ExpectPoolSaturationAndPlateau(uint64_t before_live, uint64_t mid_live,
                                    uint64_t after_live, uint64_t before_bytes,
                                    uint64_t mid_bytes, uint64_t after_bytes,
                                    uint64_t mid_alloc_delta,
                                    uint64_t second_alloc_delta,
                                    const char *source) {
  // Positive controls: confirm the chosen counter actually observed both
  // 1,500-query bursts (~4,500 log lines each) and the initial saturation.
  EXPECT_GE(mid_alloc_delta, kExpectedMaxQueuedLogEvents) << source;
  EXPECT_GE(second_alloc_delta, kExpectedMaxQueuedLogEvents) << source;
  EXPECT_GE(mid_live, before_live + kMinSaturationLiveAllocGrowth) << source;
  EXPECT_GT(mid_bytes, before_bytes) << source;
  // Upper bounds: the second burst must not grow NonPagedPoolNx linearly.
  EXPECT_LE(after_bytes, before_bytes + kMaxTotalPoolGrowthBytes) << source;
  EXPECT_LE(after_bytes, mid_bytes + kMaxPoolSlackBytes) << source;
  EXPECT_LE(after_live,
            before_live + kExpectedMaxQueuedLogEvents + kMaxLiveAllocSlack)
      << source;
  EXPECT_LE(after_live, mid_live + kMaxLiveAllocSlack) << source;
}

void CheckPoolTagBounded(const DokaPoolTagSnapshot &before,
                         const DokaPoolTagSnapshot &mid,
                         const DokaPoolTagSnapshot &after) {
  if (!before.available || !mid.available || !after.available) {
    return;
  }
  EXPECT_TRUE(before.found) << "DOKA pool tag missing at baseline";
  EXPECT_TRUE(mid.found) << "DOKA pool tag missing after first burst";
  EXPECT_TRUE(after.found) << "DOKA pool tag missing after second burst";
  if (!before.found || !mid.found || !after.found) {
    return;
  }
  const uint64_t mid_delta = static_cast<uint64_t>(
      static_cast<ULONG>(mid.non_paged_allocs - before.non_paged_allocs));
  const uint64_t second_delta = static_cast<uint64_t>(
      static_cast<ULONG>(after.non_paged_allocs - mid.non_paged_allocs));
  ExpectPoolSaturationAndPlateau(
      before.live_non_paged_allocs(), mid.live_non_paged_allocs(),
      after.live_non_paged_allocs(), before.non_paged_used, mid.non_paged_used,
      after.non_paged_used, mid_delta, second_delta, "pool_tag");
}

void CheckVerifierPoolBounded(const VerifierDokanPoolSnapshot &before,
                              const VerifierDokanPoolSnapshot &mid,
                              const VerifierDokanPoolSnapshot &after) {
  EXPECT_TRUE(before.has_pool_stats()) << before.detail;
  EXPECT_TRUE(mid.has_pool_stats()) << mid.detail;
  EXPECT_TRUE(after.has_pool_stats()) << after.detail;
  if (!before.has_pool_stats() || !mid.has_pool_stats() ||
      !after.has_pool_stats()) {
    return;
  }
  const uint64_t mid_delta =
      VerifierCounterDelta(before.total_succeeded, mid.total_succeeded);
  const uint64_t second_delta =
      VerifierCounterDelta(mid.total_succeeded, after.total_succeeded);
  ::testing::Test::RecordProperty("dv_np_allocs_before",
                                  std::to_string(before.current_np_allocs));
  ::testing::Test::RecordProperty("dv_np_allocs_mid",
                                  std::to_string(mid.current_np_allocs));
  ::testing::Test::RecordProperty("dv_np_allocs_after",
                                  std::to_string(after.current_np_allocs));
  ::testing::Test::RecordProperty("dv_np_bytes_before",
                                  std::to_string(before.current_np_bytes));
  ::testing::Test::RecordProperty("dv_np_bytes_mid",
                                  std::to_string(mid.current_np_bytes));
  ::testing::Test::RecordProperty("dv_np_bytes_after",
                                  std::to_string(after.current_np_bytes));
  ::testing::Test::RecordProperty("dv_succeeded_mid_delta",
                                  std::to_string(mid_delta));
  ::testing::Test::RecordProperty("dv_succeeded_second_delta",
                                  std::to_string(second_delta));
  ExpectPoolSaturationAndPlateau(
      before.current_np_allocs, mid.current_np_allocs, after.current_np_allocs,
      before.current_np_bytes, mid.current_np_bytes, after.current_np_bytes,
      mid_delta, second_delta, "verifier_query");
}
#endif  // defined(_WIN64)

DokaPoolCheckMode CheckDokaPoolBounded(const DokaPoolSample &before,
                                       const DokaPoolSample &mid,
                                       const DokaPoolSample &after) {
  DokaPoolCheckMode mode;
  ::testing::Test::RecordProperty(
      "dv_special_pool_active",
      before.verifier.special_pool_active ? "1" : "0");
  ::testing::Test::RecordProperty(
      "dv_pool_tracking_active",
      before.verifier.pool_tracking_active ? "1" : "0");
  ::testing::Test::RecordProperty("doka_pool_available",
                                  before.tag.available ? "1" : "0");
  ::testing::Test::RecordProperty("doka_pool_found",
                                  after.tag.found ? "1" : "0");
#if !defined(_WIN64)
  static_cast<void>(mid);
  ::testing::Test::RecordProperty("doka_pool_check", "unsupported_win32");
  return mode;
#else
  EXPECT_TRUE(before.tag.available)
      << fstest::core::FormatNtStatus(before.tag.status);
  EXPECT_TRUE(mid.tag.available)
      << fstest::core::FormatNtStatus(mid.tag.status);
  EXPECT_TRUE(after.tag.available)
      << fstest::core::FormatNtStatus(after.tag.status);
  bool tag_observed = false;
  if (before.tag.available && mid.tag.available && after.tag.available) {
    const ULONG mid_delta = static_cast<ULONG>(mid.tag.non_paged_allocs -
                                               before.tag.non_paged_allocs);
    const ULONG second_delta = static_cast<ULONG>(after.tag.non_paged_allocs -
                                                  mid.tag.non_paged_allocs);
    const ULONG allocs_delta = static_cast<ULONG>(after.tag.non_paged_allocs -
                                                  before.tag.non_paged_allocs);
    ::testing::Test::RecordProperty("doka_pool_allocs_delta",
                                    std::to_string(allocs_delta));
    ::testing::Test::RecordProperty(
        "doka_pool_live_before",
        std::to_string(before.tag.live_non_paged_allocs()));
    ::testing::Test::RecordProperty(
        "doka_pool_live_mid", std::to_string(mid.tag.live_non_paged_allocs()));
    ::testing::Test::RecordProperty(
        "doka_pool_live_after",
        std::to_string(after.tag.live_non_paged_allocs()));
    ::testing::Test::RecordProperty("doka_pool_used_before",
                                    std::to_string(before.tag.non_paged_used));
    ::testing::Test::RecordProperty("doka_pool_used_mid",
                                    std::to_string(mid.tag.non_paged_used));
    ::testing::Test::RecordProperty("doka_pool_used_after",
                                    std::to_string(after.tag.non_paged_used));
    tag_observed = before.tag.found && mid.tag.found && after.tag.found &&
                   mid_delta >= kExpectedMaxQueuedLogEvents &&
                   second_delta >= kExpectedMaxQueuedLogEvents;
  }
  if (!before.verifier.special_pool_active) {
    if (!before.verifier.detail.empty()) {
      ::testing::Test::RecordProperty("dv_query_detail",
                                      before.verifier.detail);
    }
    ::testing::Test::RecordProperty("doka_pool_check", "pool_tag");
    mode.check_pool_tag = true;
    CheckPoolTagBounded(before.tag, mid.tag, after.tag);
    return mode;
  }
  if (before.verifier.pool_tracking_active) {
    ::testing::Test::RecordProperty("doka_pool_check", "verifier_query");
    mode.check_verifier = true;
    CheckVerifierPoolBounded(before.verifier, mid.verifier, after.verifier);
    return mode;
  }
  if (tag_observed) {
    ::testing::Test::RecordProperty("doka_pool_check", "pool_tag");
    mode.check_pool_tag = true;
    CheckPoolTagBounded(before.tag, mid.tag, after.tag);
    return mode;
  }
  ::testing::Test::RecordProperty("doka_pool_check",
                                  "unsupported_special_pool_no_tracking");
  return mode;
#endif  // !defined(_WIN64)
}

void CheckDokaPoolReturnedToBaseline(const DokaPoolSample &before,
                                     const DokaPoolSample &snap,
                                     const DokaPoolCheckMode &mode,
                                     const char *label) {
#if !defined(_WIN64)
  static_cast<void>(before);
  static_cast<void>(snap);
  static_cast<void>(mode);
  static_cast<void>(label);
#else
  EXPECT_TRUE(snap.tag.available)
      << label << ": " << fstest::core::FormatNtStatus(snap.tag.status);
  if (snap.tag.available) {
    ::testing::Test::RecordProperty(
        std::string("doka_pool_live_") + label,
        std::to_string(snap.tag.live_non_paged_allocs()));
    ::testing::Test::RecordProperty(std::string("doka_pool_used_") + label,
                                    std::to_string(snap.tag.non_paged_used));
  }
  if (mode.check_pool_tag && before.tag.available && snap.tag.available) {
    EXPECT_TRUE(snap.tag.found) << label;
    if (before.tag.found && snap.tag.found) {
      EXPECT_LE(snap.tag.non_paged_used,
                before.tag.non_paged_used + kMaxPoolSlackBytes)
          << label;
      EXPECT_LE(snap.tag.live_non_paged_allocs(),
                before.tag.live_non_paged_allocs() + kMaxLiveAllocSlack)
          << label;
    }
  }
  if (mode.check_verifier) {
    EXPECT_TRUE(snap.verifier.has_pool_stats())
        << label << ": " << snap.verifier.detail;
    if (before.verifier.has_pool_stats() && snap.verifier.has_pool_stats()) {
      ::testing::Test::RecordProperty(
          std::string("dv_np_allocs_") + label,
          std::to_string(snap.verifier.current_np_allocs));
      ::testing::Test::RecordProperty(
          std::string("dv_np_bytes_") + label,
          std::to_string(snap.verifier.current_np_bytes));
      EXPECT_LE(snap.verifier.current_np_bytes,
                before.verifier.current_np_bytes + kMaxPoolSlackBytes)
          << label;
      EXPECT_LE(snap.verifier.current_np_allocs,
                before.verifier.current_np_allocs + kMaxLiveAllocSlack)
          << label;
    }
  }
#endif  // !defined(_WIN64)
}

bool ContainsAsciiCaseInsensitive(std::string_view haystack,
                                  std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  const auto it = std::search(
      haystack.begin(), haystack.end(), needle.begin(), needle.end(),
      [](char a, char b) {
        const char la = (a >= 'A' && a <= 'Z') ? static_cast<char>(a + 32) : a;
        const char lb = (b >= 'A' && b <= 'Z') ? static_cast<char>(b + 32) : b;
        return la == lb;
      });
  return it != haystack.end();
}

bool AnyLogContains(const std::vector<std::string> &logs,
                    std::string_view needle) {
  return std::any_of(logs.begin(), logs.end(),
                     [needle](const std::string &line) {
                       return ContainsAsciiCaseInsensitive(line, needle);
                     });
}

bool AnyLogContainsBoth(const std::vector<std::string> &logs,
                        std::string_view first, std::string_view second) {
  return std::any_of(logs.begin(), logs.end(),
                     [first, second](const std::string &line) {
                       return ContainsAsciiCaseInsensitive(line, first) &&
                              ContainsAsciiCaseInsensitive(line, second);
                     });
}

std::string MakeUniqueLogMarker(std::string_view tag) {
  return "dokan_log_probe_" + std::string(tag) + "_" +
         std::to_string(::GetCurrentProcessId()) + "_" +
         std::to_string(::GetTickCount64());
}

// Emits a deterministic global (Vcb == NULL, RequestContext != NULL) log entry
// via DokanGlobalEventRelease's not-found branch without mutating driver state.
::testing::AssertionResult EmitGlobalLogMarker(HANDLE global_handle,
                                               std::string_view marker_ascii,
                                               DWORD timeout_ms) {
  std::wstring path = L"C:\\";
  for (const char ch : marker_ascii) {
    path.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
  }
  const FsctlOutcome res =
      ReleaseMountByNameRaw(global_handle, path, timeout_ms);
  if (res.timed_out || res.status != STATUS_BUFFER_TOO_SMALL) {
    return ::testing::AssertionFailure()
           << "Expected STATUS_BUFFER_TOO_SMALL for marker '" << marker_ascii
           << "', got timed_out=" << res.timed_out
           << " status=" << fstest::core::FormatNtStatus(res.status);
  }
  return ::testing::AssertionSuccess();
}

bool ReleaseAndWaitForDiskDeletion(RawDriverSession *session,
                                   const std::wstring &mount_point,
                                   const std::wstring &device_nt_path,
                                   HANDLE global_handle, DWORD timeout_ms,
                                   std::string *error_out) {
  if (!session->Release(timeout_ms)) {
    *error_out = "RawDriverSession::Release failed for " +
                 fstest::core::WideToUtf8(device_nt_path);
    return false;
  }
  // Wait for IoDeleteDevice first via zero-log \Device polling (with throttled
  // dismount-scan pokes). DokanEventRelease removes the mount entry before
  // DokanCheckForDismount/DokanDeleteDcb, so the two checks below succeed on
  // the first query without 25 ms mount-list retries churning the log cache.
  if (!WaitUntilDiskDeviceObjectDeleted(device_nt_path, global_handle,
                                        timeout_ms, error_out)) {
    return false;
  }
  if (!WaitUntilMountAbsent(mount_point, timeout_ms)) {
    *error_out =
        "Mount point stayed present: " + fstest::core::WideToUtf8(mount_point);
    return false;
  }
  if (!WaitUntilMountDeviceAbsent(device_nt_path, timeout_ms)) {
    *error_out = "Mount entry stayed present: " +
                 fstest::core::WideToUtf8(device_nt_path);
    return false;
  }
  return true;
}

// Mounts and unmounts a non-logging disk volume so
// DokanDisableDeviceInterfacesAndSymlink emits a unique RequestContext == NULL
// DOKAN_LOG_("Delete Symbolic Name: ...") entry containing its Volume{GUID}.
bool StartAndUnmountNonLoggingVolume(const std::wstring &mount_point,
                                     HANDLE global_handle, DWORD timeout_ms,
                                     std::string *leaf_utf8_out,
                                     std::string *error_out) {
  RawDriverSession session;
  if (!session.Start(mount_point, /*event_flags=*/0ULL, /*gc_interval_ms=*/0u,
                     timeout_ms, error_out)) {
    return false;
  }
  const std::wstring dev_nt = KernelDeviceToNtPath(session.info().device_name);
  const std::wstring leaf = DeviceLeafName(dev_nt);
  bool present = false;
  if (!IsDeviceObjectPresent(leaf, &present, error_out) || !present) {
    if (error_out->empty()) {
      *error_out = "Expected non-logging device in \\Device: " +
                   fstest::core::WideToUtf8(leaf);
    }
    return false;
  }
  *leaf_utf8_out = fstest::core::WideToUtf8(leaf);
  return ReleaseAndWaitForDiskDeletion(&session, mount_point, dev_nt,
                                       global_handle, timeout_ms, error_out);
}

bool FlushAndDrainRawVolumeLogs(HANDLE disk_handle, HANDLE vol_handle,
                                DWORD timeout_ms, DrainedRawEvents *out,
                                std::string *error_out) {
  const auto query = IssueVolumeLabelQueries(vol_handle, 1u);
  if (!query) {
    *error_out = query.message();
    return false;
  }
  if (!DrainRawEventsNonBlocking(
          disk_handle, static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE),
          /*batched_single_snapshot=*/false, /*keep_messages=*/true,
          /*max_pulls=*/4096u, timeout_ms, out, error_out)) {
    return false;
  }
  ReplyToUnexpectedRawEvents(disk_handle, out->other_events, timeout_ms);
  return true;
}

// Flushes cached driver logs once via FSCTL_VOLUME_LABEL and polls additional
// non-blocking drains until ready(*out) holds or timeout_ms elapses. Polling
// covers the window where a concurrent background IRP already detached cached
// entries, unlocked g_DokanLogEntryList.Resource, and is still running
// DispatchDokanLogEvents. Returns true on predicate timeout so callers report
// which specific marker was missing.
template <typename ReadyFn>
bool FlushAndDrainRawVolumeLogsUntil(HANDLE disk_handle, HANDLE vol_handle,
                                     DWORD timeout_ms, const ReadyFn &ready,
                                     DrainedRawEvents *out,
                                     std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  if (!FlushAndDrainRawVolumeLogs(disk_handle, vol_handle, timeout_ms, out,
                                  error_out)) {
    return false;
  }
  while (!ready(*out) && ::GetTickCount64() < deadline) {
    WaitBoundedMs(5u);
    DrainedRawEvents chunk;
    if (!DrainRawEventsNonBlocking(
            disk_handle, static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE),
            /*batched_single_snapshot=*/false, /*keep_messages=*/true,
            /*max_pulls=*/4096u, timeout_ms, &chunk, error_out)) {
      return false;
    }
    ReplyToUnexpectedRawEvents(disk_handle, chunk.other_events, timeout_ms);
    out->log_count += chunk.log_count;
    out->malformed_logs += chunk.malformed_logs;
    for (std::string &msg : chunk.log_messages) {
      out->log_messages.push_back(std::move(msg));
    }
  }
  return true;
}

// Verifies per-DCB DOKAN_IRP_LOG_MESSAGE events queued in Dcb->NotifyEvent are
// capped at DOKAN_LOG_MAX_ENTRY_CACHED (1,024) when a logging mount stops
// pulling, rejected undersized pulls preserve QueuedLogEventCount, normal IRP
// events queued while capped are still delivered in strict FIFO order across
// EVENT_CONTEXT_MAX_SIZE pulls, DOKA NonPagedPoolNx stays bounded, and
// draining/unmounting restores and releases queued log entries.
// Post-test FSCTL_UNLOAD with zero leaks is verified by UnloadSuite (which runs
// after this suite in full runs, keeping driver reloads confined there) and
// the end-of-run dokanctl.exe /s gate.
TEST(IoctlSecurityAndBoundsSuite,
     StalledLogDispatchMountBoundsQueuedLogEvents) {
  ASSERT_NE(fstest::core::Ntdll().NtFsControlFile, nullptr);
  ASSERT_NE(fstest::core::Ntdll().NtQueryVolumeInformationFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();

  std::vector<MountEntrySnapshot> before_mounts;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before_mounts, &error)) << error;
  const std::vector<std::wstring> before_devices =
      ExtractDeviceNames(before_mounts);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(
      mp, DOKAN_EVENT_DISPATCH_DRIVER_LOGS | DOKAN_EVENT_ALLOW_IPC_BATCHING,
      /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const std::wstring dev_nt = KernelDeviceToNtPath(session.info().device_name);
  bool present = false;
  ASSERT_TRUE(IsDeviceObjectPresent(DeviceLeafName(dev_nt), &present, &error))
      << error;
  ASSERT_TRUE(present) << fstest::core::WideToUtf8(dev_nt);

  fstest::core::UniqueHandle vol_h;
  ASSERT_TRUE(OpenPreStartVolumeRoot(dev_nt, &vol_h, &error)) << error;
  SharedHandle probe_vol = std::make_shared<fstest::core::UniqueHandle>();
  ASSERT_TRUE(OpenPreStartVolumeRoot(dev_nt, probe_vol.get(), &error)) << error;

  RawSessionStopGuard session_guard(&session, /*stop_flag=*/nullptr,
                                    timeout_ms);

  const FsctlOutcome arm = ArmRawSession(session.disk_handle(), timeout_ms);
  ASSERT_TRUE(arm.succeeded_strict())
      << fstest::core::FormatNtStatus(arm.status);

  // Flush and drain pre-arm mount logs to establish a clean pool baseline.
  constexpr size_t kBatchedDrainBytes = 1024u * 1024u;
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_h.get(), 1u));
  DrainedRawEvents initial;
  ASSERT_TRUE(DrainRawEventsNonBlocking(
      session.disk_handle(), kBatchedDrainBytes,
      /*batched_single_snapshot=*/false, /*keep_messages=*/false,
      /*max_pulls=*/64u, timeout_ms, &initial, &error))
      << error;
  ReplyToUnexpectedRawEvents(session.disk_handle(), initial.other_events,
                             timeout_ms);
  ::testing::Test::RecordProperty("initial_log_count",
                                  std::to_string(initial.log_count));
  EXPECT_EQ(initial.malformed_logs, 0u);
  EXPECT_GT(initial.log_count, 0u);

  const DokaPoolSample pool_before =
      QueryDokaPoolSample(/*query_verifier=*/true, timeout_ms);
  const bool track_verifier = pool_before.verifier.special_pool_active &&
                              pool_before.verifier.pool_tracking_active;

  // Issue 3,000 (> 2,500) synchronous FSCTL_VOLUME_LABEL queries without
  // pulling (~3 cached log lines each, ~9,000 total).
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_h.get(), 1500u));
  const DokaPoolSample pool_mid =
      QueryDokaPoolSample(track_verifier, timeout_ms);
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_h.get(), 1500u));
  const DokaPoolSample pool_after =
      QueryDokaPoolSample(track_verifier, timeout_ms);
  const DokaPoolCheckMode pool_mode =
      CheckDokaPoolBounded(pool_before, pool_mid, pool_after);

  // Reject undersized pulls while capped, then flood again to verify rejected
  // pulls neither drained queued logs nor decremented QueuedLogEventCount.
  ExpectUndersizedPurePullsRejected(session.disk_handle(), timeout_ms);
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_h.get(), 500u));

  DrainedRawEvents drained;
  ASSERT_TRUE(DrainRawEventsNonBlocking(
      session.disk_handle(), kBatchedDrainBytes,
      /*batched_single_snapshot=*/true, /*keep_messages=*/false,
      /*max_pulls=*/64u, timeout_ms, &drained, &error))
      << error;
  ::testing::Test::RecordProperty("drained_log_count",
                                  std::to_string(drained.log_count));
  ::testing::Test::RecordProperty("single_pull_emptied",
                                  drained.single_pull_emptied ? "1" : "0");
  ::testing::Test::RecordProperty("pending_other_at_drain",
                                  std::to_string(drained.other_events.size()));
  EXPECT_EQ(drained.malformed_logs, 0u);
  EXPECT_TRUE(drained.single_pull_emptied);
  EXPECT_EQ(drained.log_count, kExpectedMaxQueuedLogEvents);

  const DokaPoolSample pool_drained =
      QueryDokaPoolSample(track_verifier, timeout_ms);
  CheckDokaPoolReturnedToBaseline(pool_before, pool_drained, pool_mode,
                                  "drained");
  ReplyToUnexpectedRawEvents(session.disk_handle(), drained.other_events,
                             timeout_ms);

  // Re-saturate, enqueue FileFsSizeInformation while capped, and drain using
  // EVENT_CONTEXT_MAX_SIZE pulls to confirm strict FIFO delivery without
  // dropping the normal IRP or exceeding the log cap.
  bool verified_fifo = false;
  std::string fifo_detail;
  for (DWORD attempt = 0; attempt < 6u; ++attempt) {
    fifo_detail.clear();
    const CappedFifoOutcome outcome = RunCappedSizeQueryFifoAttempt(
        &session, vol_h.get(), probe_vol, /*settle_ms=*/50u * (attempt + 1u),
        timeout_ms, &fifo_detail);
    if (outcome == CappedFifoOutcome::kVerified) {
      verified_fifo = true;
      break;
    }
    if (outcome == CappedFifoOutcome::kFailed) {
      break;
    }
  }
  ASSERT_TRUE(verified_fifo) << fifo_detail;

  // Confirm draining decremented QueuedLogEventCount so new logs resume.
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_h.get(), 5u));
  DrainedRawEvents resumed;
  ASSERT_TRUE(DrainRawEventsNonBlocking(
      session.disk_handle(), kBatchedDrainBytes,
      /*batched_single_snapshot=*/false, /*keep_messages=*/true,
      /*max_pulls=*/64u, timeout_ms, &resumed, &error))
      << error;
  ReplyToUnexpectedRawEvents(session.disk_handle(), resumed.other_events,
                             timeout_ms);
  EXPECT_EQ(resumed.malformed_logs, 0u);
  EXPECT_GE(resumed.log_count, 5u);
  EXPECT_TRUE(AnyLogContains(resumed.log_messages, "FSCTL_VOLUME_LABEL"));

  // Re-saturate NotifyEvent and unmount without draining to exercise
  // ReleaseNotifyEvent freeing queued log events and resetting the counter.
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_h.get(), 1200u));
  probe_vol->reset();
  vol_h.reset();

  session_guard.released = true;
  ASSERT_TRUE(ReleaseAndWaitForDiskDeletion(&session, mp, dev_nt,
                                            /*global_handle=*/nullptr,
                                            timeout_ms, &error))
      << error;

  const DokaPoolSample pool_unmounted =
      QueryDokaPoolSample(track_verifier, timeout_ms);
  CheckDokaPoolReturnedToBaseline(pool_before, pool_unmounted, pool_mode,
                                  "unmounted");

  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  slot_guard.Disarm();
}

// Verifies global (Vcb == NULL) driver log caching stays active across a
// 2 -> 1 unmount of overlapping logging mounts, drains and disables on the
// 1 -> 0 unmount (dropping both pre-unmount entries and idle-period
// RequestContext == NULL / non-NULL global logs), and re-enables on 0 -> 1.
TEST(IoctlSecurityAndBoundsSuite,
     GlobalLogCacheDrainsWhenLastLoggingMountUnmounts) {
  ASSERT_NE(fstest::core::Ntdll().NtFsControlFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;

  std::vector<MountEntrySnapshot> before_mounts;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before_mounts, &error)) << error;
  for (const auto &entry : before_mounts) {
    ASSERT_EQ(entry.mount_options & DOKAN_OPTION_DISPATCH_DRIVER_LOGS, 0ULL)
        << "Pre-existing logging mount prevents testing 1 -> 0 drain: "
        << fstest::core::WideToUtf8(entry.device_name);
  }
  const std::vector<std::wstring> before_devices =
      ExtractDeviceNames(before_mounts);

  MountSlot slot_a;
  MountSlot slot_b;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot_a, &error)) << error;
  SlotAbandonGuard guard_a(&slot_a);
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot_b, &error)) << error;
  SlotAbandonGuard guard_b(&slot_b);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  // Phase 1: overlapping logging mounts (2 -> 1) must not drain cached global
  // entries or disable global caching.
  RawDriverSession vol1;
  ASSERT_TRUE(vol1.Start(slot_a.mount_point(), DOKAN_EVENT_DISPATCH_DRIVER_LOGS,
                         /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  const std::wstring vol1_dev_nt =
      KernelDeviceToNtPath(vol1.info().device_name);
  const std::string vol1_leaf =
      fstest::core::WideToUtf8(DeviceLeafName(vol1_dev_nt));
  bool present = false;
  ASSERT_TRUE(
      IsDeviceObjectPresent(DeviceLeafName(vol1_dev_nt), &present, &error))
      << error;
  ASSERT_TRUE(present) << vol1_leaf;

  RawDriverSession vol2;
  ASSERT_TRUE(vol2.Start(slot_b.mount_point(), DOKAN_EVENT_DISPATCH_DRIVER_LOGS,
                         /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(vol2.OpenDiskDevice(&error)) << error;
  const std::wstring vol2_dev_nt =
      KernelDeviceToNtPath(vol2.info().device_name);
  const std::string vol2_leaf =
      fstest::core::WideToUtf8(DeviceLeafName(vol2_dev_nt));
  ASSERT_NE(vol1_leaf, vol2_leaf);
  ASSERT_TRUE(
      IsDeviceObjectPresent(DeviceLeafName(vol2_dev_nt), &present, &error))
      << error;
  ASSERT_TRUE(present) << vol2_leaf;

  fstest::core::UniqueHandle vol2_query_h;
  ASSERT_TRUE(OpenPreStartVolumeRoot(vol2_dev_nt, &vol2_query_h, &error))
      << error;

  // Neither vol1 nor vol2 has armed HasEventWait yet, so overlap_marker stays
  // in g_DokanLogEntryList.Log across vol1's unmount (2 -> 1).
  const std::string overlap_marker = MakeUniqueLogMarker("overlap");
  ASSERT_TRUE(
      EmitGlobalLogMarker(global.value->get(), overlap_marker, timeout_ms));
  ASSERT_TRUE(ReleaseAndWaitForDiskDeletion(&vol1, slot_a.mount_point(),
                                            vol1_dev_nt, global.value->get(),
                                            timeout_ms, &error))
      << error;

  // Arm and drain vol2 right after vol1 deletion so the subsequent non-logging
  // mount cycle does not share the 1,024-entry global cache window with
  // overlap_marker and vol1's teardown logs.
  const FsctlOutcome arm2 = ArmRawSession(vol2.disk_handle(), timeout_ms);
  ASSERT_TRUE(arm2.succeeded_strict())
      << fstest::core::FormatNtStatus(arm2.status);

  DrainedRawEvents vol2_logs;
  ASSERT_TRUE(FlushAndDrainRawVolumeLogsUntil(
      vol2.disk_handle(), vol2_query_h.get(), timeout_ms,
      [&](const DrainedRawEvents &ev) {
        return AnyLogContains(ev.log_messages, overlap_marker) &&
               AnyLogContainsBoth(ev.log_messages, "Delete Symbolic Name",
                                  vol1_leaf);
      },
      &vol2_logs, &error))
      << error;
  ::testing::Test::RecordProperty("phase1_log_count",
                                  std::to_string(vol2_logs.log_count));
  EXPECT_EQ(vol2_logs.malformed_logs, 0u);
  EXPECT_LT(vol2_logs.log_count, kExpectedMaxQueuedLogEvents);
  EXPECT_TRUE(AnyLogContains(vol2_logs.log_messages, overlap_marker))
      << "2 -> 1 transition prematurely drained pre-unmount global log entry";
  EXPECT_TRUE(AnyLogContainsBoth(vol2_logs.log_messages, "Delete Symbolic Name",
                                 vol1_leaf))
      << "2 -> 1 transition lost vol1 RequestContext == NULL teardown log";

  const std::string after_2to1_marker = MakeUniqueLogMarker("after2to1");
  ASSERT_TRUE(
      EmitGlobalLogMarker(global.value->get(), after_2to1_marker, timeout_ms));
  std::string nonlog1_leaf;
  ASSERT_TRUE(StartAndUnmountNonLoggingVolume(slot_a.mount_point(),
                                              global.value->get(), timeout_ms,
                                              &nonlog1_leaf, &error))
      << error;
  ASSERT_NE(nonlog1_leaf, vol1_leaf);
  ASSERT_NE(nonlog1_leaf, vol2_leaf);

  DrainedRawEvents vol2_post_logs;
  ASSERT_TRUE(FlushAndDrainRawVolumeLogsUntil(
      vol2.disk_handle(), vol2_query_h.get(), timeout_ms,
      [&](const DrainedRawEvents &ev) {
        return AnyLogContains(ev.log_messages, after_2to1_marker) &&
               AnyLogContainsBoth(ev.log_messages, "Delete Symbolic Name",
                                  nonlog1_leaf);
      },
      &vol2_post_logs, &error))
      << error;
  ::testing::Test::RecordProperty("phase1_post_log_count",
                                  std::to_string(vol2_post_logs.log_count));
  EXPECT_EQ(vol2_post_logs.malformed_logs, 0u);
  EXPECT_LT(vol2_post_logs.log_count, kExpectedMaxQueuedLogEvents);
  EXPECT_TRUE(AnyLogContains(vol2_post_logs.log_messages, after_2to1_marker))
      << "Global CDO logging stopped after 2 -> 1 transition";
  EXPECT_TRUE(AnyLogContainsBoth(vol2_post_logs.log_messages,
                                 "Delete Symbolic Name", nonlog1_leaf))
      << "RequestContext == NULL logging stopped after 2 -> 1 transition";

  // Close vol2's VCB handle before emitting the pre-drain marker so
  // cleanup/close logging does not pop that marker into vol2's NotifyEvent.
  vol2_query_h.reset();

  // Emit a pre-unmount global marker, then unmount the last logging mount
  // (1 -> 0). vol2's own "Delete Symbolic Name" log is emitted after
  // VcbDismountInProgress, so it can only be cleared by the 1 -> 0 drain in
  // DecrementVcbLogCacheCount.
  const std::string pre_drain_marker = MakeUniqueLogMarker("predrain");
  ASSERT_TRUE(
      EmitGlobalLogMarker(global.value->get(), pre_drain_marker, timeout_ms));
  ASSERT_TRUE(ReleaseAndWaitForDiskDeletion(&vol2, slot_b.mount_point(),
                                            vol2_dev_nt, global.value->get(),
                                            timeout_ms, &error))
      << error;

  // Generate idle-period global logs while zero logging mounts exist (both
  // RequestContext != NULL via global CDO and RequestContext == NULL via a
  // non-logging mount/unmount).
  const std::string idle_marker = MakeUniqueLogMarker("idle");
  ASSERT_TRUE(
      EmitGlobalLogMarker(global.value->get(), idle_marker, timeout_ms));
  std::string idle_nonlog_leaf;
  ASSERT_TRUE(StartAndUnmountNonLoggingVolume(slot_a.mount_point(),
                                              global.value->get(), timeout_ms,
                                              &idle_nonlog_leaf, &error))
      << error;
  ASSERT_NE(idle_nonlog_leaf, vol2_leaf);

  // Mount a fresh logging volume (0 -> 1) and verify no stale pre-unmount or
  // idle-period global entries are delivered, while new global logs are.
  RawDriverSession vol3;
  ASSERT_TRUE(vol3.Start(slot_b.mount_point(), DOKAN_EVENT_DISPATCH_DRIVER_LOGS,
                         /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(vol3.OpenDiskDevice(&error)) << error;
  const std::wstring vol3_dev_nt =
      KernelDeviceToNtPath(vol3.info().device_name);
  const std::string vol3_leaf =
      fstest::core::WideToUtf8(DeviceLeafName(vol3_dev_nt));
  ASSERT_NE(vol3_leaf, vol2_leaf);
  ASSERT_NE(vol3_leaf, idle_nonlog_leaf);

  fstest::core::UniqueHandle vol3_query_h;
  ASSERT_TRUE(OpenPreStartVolumeRoot(vol3_dev_nt, &vol3_query_h, &error))
      << error;

  const std::string post_remount_marker = MakeUniqueLogMarker("postremount");
  ASSERT_TRUE(EmitGlobalLogMarker(global.value->get(), post_remount_marker,
                                  timeout_ms));

  const FsctlOutcome arm3 = ArmRawSession(vol3.disk_handle(), timeout_ms);
  ASSERT_TRUE(arm3.succeeded_strict())
      << fstest::core::FormatNtStatus(arm3.status);

  DrainedRawEvents vol3_logs;
  ASSERT_TRUE(FlushAndDrainRawVolumeLogsUntil(
      vol3.disk_handle(), vol3_query_h.get(), timeout_ms,
      [&](const DrainedRawEvents &ev) {
        return AnyLogContains(ev.log_messages, "FSCTL_VOLUME_LABEL") &&
               AnyLogContains(ev.log_messages, post_remount_marker);
      },
      &vol3_logs, &error))
      << error;
  ::testing::Test::RecordProperty("phase2_log_count",
                                  std::to_string(vol3_logs.log_count));
  EXPECT_EQ(vol3_logs.malformed_logs, 0u);
  EXPECT_GT(vol3_logs.log_count, 0u);
  EXPECT_LT(vol3_logs.log_count, kExpectedMaxQueuedLogEvents);
  EXPECT_TRUE(AnyLogContains(vol3_logs.log_messages, "FSCTL_VOLUME_LABEL"));
  EXPECT_TRUE(AnyLogContains(vol3_logs.log_messages, post_remount_marker))
      << "0 -> 1 transition did not re-enable global CDO log caching";
  EXPECT_FALSE(AnyLogContains(vol3_logs.log_messages, pre_drain_marker))
      << "Stale pre-unmount global log entry survived 1 -> 0 drain";
  EXPECT_FALSE(AnyLogContains(vol3_logs.log_messages, vol2_leaf))
      << "Stale vol2 teardown log survived 1 -> 0 drain";
  EXPECT_FALSE(AnyLogContains(vol3_logs.log_messages, idle_marker))
      << "Idle-period global CDO log was cached with zero logging mounts";
  EXPECT_FALSE(AnyLogContains(vol3_logs.log_messages, idle_nonlog_leaf))
      << "Idle-period RequestContext == NULL log was cached with zero logging "
         "mounts";
  // Record (rather than assert) the untargeted "Deleting VCB" line because a
  // lazily deleted VCB from an earlier test may legitimately log after vol3
  // increments the cache count; vol2_leaf above checks vol2's 1 -> 0 drain.
  ::testing::Test::RecordProperty(
      "phase2_saw_deleting_vcb",
      AnyLogContains(vol3_logs.log_messages, "Deleting VCB") ? "1" : "0");

  // Confirm RequestContext == NULL logging also re-enabled on 0 -> 1.
  std::string post_nonlog_leaf;
  ASSERT_TRUE(StartAndUnmountNonLoggingVolume(slot_a.mount_point(),
                                              global.value->get(), timeout_ms,
                                              &post_nonlog_leaf, &error))
      << error;
  DrainedRawEvents vol3_post_logs;
  ASSERT_TRUE(FlushAndDrainRawVolumeLogsUntil(
      vol3.disk_handle(), vol3_query_h.get(), timeout_ms,
      [&](const DrainedRawEvents &ev) {
        return AnyLogContainsBoth(ev.log_messages, "Delete Symbolic Name",
                                  post_nonlog_leaf);
      },
      &vol3_post_logs, &error))
      << error;
  ::testing::Test::RecordProperty("phase2_post_log_count",
                                  std::to_string(vol3_post_logs.log_count));
  EXPECT_EQ(vol3_post_logs.malformed_logs, 0u);
  EXPECT_LT(vol3_post_logs.log_count, kExpectedMaxQueuedLogEvents);
  EXPECT_TRUE(AnyLogContainsBoth(vol3_post_logs.log_messages,
                                 "Delete Symbolic Name", post_nonlog_leaf))
      << "0 -> 1 transition did not re-enable RequestContext == NULL logging";

  vol3_query_h.reset();
  ASSERT_TRUE(ReleaseAndWaitForDiskDeletion(&vol3, slot_b.mount_point(),
                                            vol3_dev_nt, global.value->get(),
                                            timeout_ms, &error))
      << error;
  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  guard_b.Disarm();
  guard_a.Disarm();
}

struct RawLogMountGuard {
  HANDLE global_handle = nullptr;
  std::wstring mount_point;
  SharedHandle release_handle;
  DWORD timeout_ms = 0u;
  bool active = false;

  RawLogMountGuard() = default;
  RawLogMountGuard(const RawLogMountGuard &) = delete;
  RawLogMountGuard &operator=(const RawLogMountGuard &) = delete;
  ~RawLogMountGuard() { static_cast<void>(ReleaseNow()); }

  bool ReleaseNow() noexcept {
    if (!active) {
      return true;
    }
    active = false;
    bool ok = false;
    if (release_handle != nullptr && release_handle->valid()) {
      const FsctlOutcome rel =
          SendFsctlBounded(release_handle->get(), FSCTL_EVENT_RELEASE, nullptr,
                           0u, nullptr, 0u, timeout_ms);
      ok = rel.succeeded_strict() || rel.status == STATUS_NO_SUCH_DEVICE;
    }
    if (!ok && global_handle != nullptr && !mount_point.empty()) {
      const FsctlOutcome rel =
          ReleaseMountByNameRaw(global_handle, mount_point, timeout_ms);
      ok = rel.ok() || rel.status == STATUS_NO_SUCH_DEVICE;
    }
    return ok;
  }
};

struct ConcurrentLogDispatchState {
  std::atomic<bool> stop{false};
  std::atomic<bool> releasing{false};
  std::atomic<size_t> log_count{0u};
  std::atomic<size_t> malformed_logs{0u};
  std::atomic<size_t> parked_log_completions{0u};
  SRWLOCK park_lock = SRWLOCK_INIT;
  CONDITION_VARIABLE park_cv = CONDITION_VARIABLE_INIT;
  size_t currently_parked = 0u;
  std::mutex err_mu;
  std::string first_error;

  void RequestStop(bool begin_release) noexcept {
    ::AcquireSRWLockExclusive(&park_lock);
    if (begin_release) {
      releasing.store(true, std::memory_order_release);
    }
    stop.store(true, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&park_lock);
    ::WakeAllConditionVariable(&park_cv);
  }

  void RecordError(std::string msg) {
    {
      std::lock_guard<std::mutex> lock(err_mu);
      if (first_error.empty()) {
        first_error = std::move(msg);
      }
    }
    RequestStop(/*begin_release=*/false);
  }

  std::string FirstError() {
    std::lock_guard<std::mutex> lock(err_mu);
    return first_error;
  }

  void OnPullParked() noexcept {
    ::AcquireSRWLockExclusive(&park_lock);
    ++currently_parked;
    ::ReleaseSRWLockExclusive(&park_lock);
    ::WakeAllConditionVariable(&park_cv);
  }

  void OnPullUnparked() noexcept {
    ::AcquireSRWLockExclusive(&park_lock);
    if (currently_parked > 0u) {
      --currently_parked;
    }
    ::ReleaseSRWLockExclusive(&park_lock);
  }

  void OnParkedLogCompleted() noexcept {
    ::AcquireSRWLockExclusive(&park_lock);
    parked_log_completions.fetch_add(1u, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&park_lock);
    ::WakeAllConditionVariable(&park_cv);
  }

  bool WaitForParkedPuller(ULONGLONG deadline_ms,
                           bool stop_on_parked_log) noexcept {
    ::AcquireSRWLockExclusive(&park_lock);
    bool parked = false;
    while (!stop.load(std::memory_order_acquire)) {
      if (stop_on_parked_log &&
          parked_log_completions.load(std::memory_order_acquire) > 0u) {
        break;
      }
      if (currently_parked > 0u) {
        parked = true;
        break;
      }
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline_ms) {
        break;
      }
      const ULONGLONG rem = deadline_ms - now;
      const DWORD wait_ms = (rem >= static_cast<ULONGLONG>(INFINITE))
                                ? (INFINITE - 1u)
                                : static_cast<DWORD>(rem);
      static_cast<void>(
          ::SleepConditionVariableSRW(&park_cv, &park_lock, wait_ms, 0u));
    }
    ::ReleaseSRWLockExclusive(&park_lock);
    return parked;
  }
};

struct ParkedPullScope {
  ConcurrentLogDispatchState *state = nullptr;

  explicit ParkedPullScope(ConcurrentLogDispatchState *target) noexcept
      : state(target) {
    if (state != nullptr) {
      state->OnPullParked();
    }
  }
  ParkedPullScope(const ParkedPullScope &) = delete;
  ParkedPullScope &operator=(const ParkedPullScope &) = delete;
  ~ParkedPullScope() {
    if (state != nullptr) {
      state->OnPullUnparked();
    }
  }
};

struct ConcurrentLogWorkerExitGuard {
  std::shared_ptr<ConcurrentLogDispatchState> state;
  RawLogMountGuard *mount_guard = nullptr;
  bool completed = false;

  ConcurrentLogWorkerExitGuard(
      std::shared_ptr<ConcurrentLogDispatchState> target_state,
      RawLogMountGuard *target_guard) noexcept
      : state(std::move(target_state)), mount_guard(target_guard) {}
  ConcurrentLogWorkerExitGuard(const ConcurrentLogWorkerExitGuard &) = delete;
  ConcurrentLogWorkerExitGuard &operator=(
      const ConcurrentLogWorkerExitGuard &) = delete;

  ~ConcurrentLogWorkerExitGuard() {
    const bool will_release = !completed && mount_guard != nullptr;
    if (state != nullptr) {
      state->RequestStop(will_release);
    }
    if (will_release) {
      static_cast<void>(mount_guard->ReleaseNow());
    }
  }
};

bool FindFirstLogIndex(const std::vector<std::string> &logs,
                       std::string_view needle, size_t *index_out) {
  for (size_t i = 0u; i < logs.size(); ++i) {
    if (ContainsAsciiCaseInsensitive(logs[i], needle)) {
      *index_out = i;
      return true;
    }
  }
  return false;
}

struct TimedPullResult {
  bool was_parked = false;
  DWORD bytes = 0u;
  DWORD err = ERROR_SUCCESS;
};

bool IssueTimedOverlappedPull(HANDLE handle, ULONG pull_timeout_ms,
                              DWORD wait_timeout_ms, AsyncRequest *req,
                              ConcurrentLogDispatchState *park_state,
                              TimedPullResult *result_out) {
  *result_out = TimedPullResult{};
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = pull_timeout_ms;
  req->Reset();
  if (::DeviceIoControl(handle, FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
                        static_cast<DWORD>(sizeof(pull_in)), req->bytes(),
                        req->size(), nullptr, &req->ov)) {
    if (!::GetOverlappedResult(handle, &req->ov, &result_out->bytes,
                               /*bWait=*/TRUE)) {
      result_out->err = ::GetLastError();
      return false;
    }
    return true;
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_IO_PENDING) {
    result_out->err = err;
    return false;
  }
  req->pending = true;
  result_out->was_parked = true;
  ParkedPullScope parked_scope(park_state);
  if (!WaitOverlappedError(handle, req, wait_timeout_ms, &result_out->err,
                           &result_out->bytes)) {
    result_out->err = ERROR_TIMEOUT;
    return false;
  }
  return result_out->err == ERROR_SUCCESS;
}

void RunConcurrentLogPullWorker(
    const SharedHandle &pull_handle,
    const std::shared_ptr<ConcurrentLogDispatchState> &st, DWORD timeout_ms) {
  constexpr ULONG kPullTimeoutMs = 250u;
  AsyncRequestGuard guard;
  guard.handle = pull_handle->get();
  guard.req = std::make_unique<AsyncRequest>(
      static_cast<DWORD>(EVENT_CONTEXT_MAX_SIZE));
  if (!guard.req->valid()) {
    st->RecordError("Failed to allocate AsyncRequest for log pull worker");
    return;
  }
  while (!st->stop.load(std::memory_order_acquire)) {
    TimedPullResult res;
    if (!IssueTimedOverlappedPull(pull_handle->get(), kPullTimeoutMs,
                                  timeout_ms, guard.req.get(), st.get(),
                                  &res)) {
      if (!st->releasing.load(std::memory_order_acquire) ||
          res.err == ERROR_TIMEOUT) {
        st->RecordError("Timed pull failed: " +
                        fstest::core::FormatWin32Error(res.err));
      }
      return;
    }
    if (res.bytes == 0u) {
      continue;
    }
    DrainedRawEvents batch;
    std::string parse_err;
    if (!ParseRawEventBatch(guard.req->bytes(), res.bytes,
                            /*keep_messages=*/false, &batch, &parse_err)) {
      st->RecordError(std::move(parse_err));
      return;
    }
    st->malformed_logs.fetch_add(batch.malformed_logs,
                                 std::memory_order_relaxed);
    st->log_count.fetch_add(batch.log_count, std::memory_order_release);
    if (res.was_parked && batch.log_count > 0u) {
      st->OnParkedLogCompleted();
    }
    ReplyToUnexpectedRawEvents(pull_handle->get(), batch.other_events,
                               timeout_ms);
  }
}

void RunConcurrentVcbLogWorker(
    const SharedHandle &vol_handle,
    const std::shared_ptr<ConcurrentLogDispatchState> &st,
    ULONGLONG retry_deadline_ms) {
  constexpr size_t kBursts = 10u;
  constexpr size_t kQueriesPerBurst = 10u;
  for (size_t b = 0u; b < kBursts && !st->stop.load(std::memory_order_acquire);
       ++b) {
    const auto res =
        IssueVolumeLabelQueries(vol_handle->get(), kQueriesPerBurst);
    if (!res) {
      st->RecordError(res.message());
      return;
    }
    // Brief pause lets pullers drain NotifyEvent and re-park in PullIrpList.
    WaitBoundedMs(1u);
  }
  // If an unrelated frame or pull timeout consumed the initially parked pull,
  // wait for a puller to re-park and emit one query at a time until a parked
  // log delivery completes (bounded strictly before the caller's Join timeout).
  while (st->parked_log_completions.load(std::memory_order_acquire) == 0u &&
         !st->stop.load(std::memory_order_acquire) &&
         ::GetTickCount64() < retry_deadline_ms) {
    if (!st->WaitForParkedPuller(retry_deadline_ms,
                                 /*stop_on_parked_log=*/true)) {
      return;
    }
    const auto res = IssueVolumeLabelQueries(vol_handle->get(), 1u);
    if (!res) {
      st->RecordError(res.message());
      return;
    }
    WaitBoundedMs(1u);
  }
}

void RunConcurrentGlobalLogWorker(
    const SharedHandle &global_handle,
    const std::shared_ptr<ConcurrentLogDispatchState> &st, std::string_view tag,
    DWORD timeout_ms) {
  constexpr size_t kMarkers = 40u;
  const std::string prefix = MakeUniqueLogMarker(tag);
  for (size_t i = 0u; i < kMarkers && !st->stop.load(std::memory_order_acquire);
       ++i) {
    const auto res = EmitGlobalLogMarker(
        global_handle->get(), prefix + "_" + std::to_string(i), timeout_ms);
    if (!res) {
      st->RecordError(res.message());
      return;
    }
    if ((i + 1u) % 5u == 0u) {
      WaitBoundedMs(2u);
    }
  }
}

bool TryParkPullRecordingSync(HANDLE pull_handle, DWORD timeout_ms,
                              AsyncRequestGuard *guard, DrainedRawEvents *out,
                              std::string *error_out) {
  DWORD err = ERROR_SUCCESS;
  if (ParkInfiniteOverlappedPull(pull_handle,
                                 static_cast<DWORD>(EVENT_CONTEXT_MAX_SIZE),
                                 guard, &err)) {
    return true;
  }
  if (err != ERROR_SUCCESS) {
    *error_out = "ParkInfiniteOverlappedPull failed: " +
                 fstest::core::FormatWin32Error(err);
    return false;
  }
  DWORD got = 0u;
  if (!::GetOverlappedResult(pull_handle, &guard->req->ov, &got,
                             /*bWait=*/TRUE)) {
    *error_out = "GetOverlappedResult failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (got > 0u &&
      !ParseRawEventBatch(guard->req->bytes(), got,
                          /*keep_messages=*/false, out, error_out)) {
    return false;
  }
  ReplyToUnexpectedRawEvents(pull_handle, out->other_events, timeout_ms);
  out->other_events.clear();
  return true;
}

void VerifyInitialParkedPullFlushAndFifo(
    const std::array<SharedHandle, 2> &pull_handles, HANDLE vol_handle,
    const std::array<std::string, 3> &seeds, DWORD timeout_ms,
    size_t *parked_completions_out) {
  *parked_completions_out = 0u;
  std::array<AsyncRequestGuard, 2> parked;
  DrainedRawEvents sync_events;
  std::string error;
  for (size_t i = 0u; i < parked.size(); ++i) {
    ASSERT_TRUE(TryParkPullRecordingSync(pull_handles[i]->get(), timeout_ms,
                                         &parked[i], &sync_events, &error))
        << error;
  }
  EXPECT_EQ(sync_events.malformed_logs, 0u);

  // Trigger a single VCB log flush so PushDokanLogEntry detaches the cached
  // batch, releases g_DokanLogEntryList.Resource, and completes parked pulls.
  ASSERT_TRUE(IssueVolumeLabelQueries(vol_handle, 1u));

  for (size_t i = 0u; i < parked.size(); ++i) {
    if (parked[i].req == nullptr || !parked[i].req->pending) {
      continue;
    }
    DWORD err = ERROR_SUCCESS;
    DWORD got = 0u;
    ASSERT_TRUE(WaitOverlappedError(pull_handles[i]->get(), parked[i].req.get(),
                                    timeout_ms, &err, &got));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(err);
    ASSERT_GT(got, 0u);
    DrainedRawEvents ev;
    ASSERT_TRUE(ParseRawEventBatch(parked[i].req->bytes(), got,
                                   /*keep_messages=*/false, &ev, &error))
        << error;
    EXPECT_EQ(ev.malformed_logs, 0u);
    ReplyToUnexpectedRawEvents(pull_handles[i]->get(), ev.other_events,
                               timeout_ms);
    if (ev.log_count > 0u) {
      ++(*parked_completions_out);
    }
  }

  // The 20 pre-arm FSCTL_VOLUME_LABEL calls (~60 entries) precede the 3 seed
  // markers, and without AllowIpcBatching each parked pull consumes 1 frame, so
  // all 3 seeds remain in the drained stream in strict FIFO order. Poll briefly
  // in case a concurrent background IRP detached the initial batch right after
  // HasEventWait was armed and is still running DispatchDokanLogEvents.
  std::vector<std::string> drained_logs;
  size_t drained_count = 0u;
  std::array<size_t, 3> idx{};
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool found_all = false;
  for (;;) {
    DrainedRawEvents chunk;
    ASSERT_TRUE(DrainRawEventsNonBlocking(
        pull_handles[0]->get(), static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE),
        /*batched_single_snapshot=*/false, /*keep_messages=*/true,
        /*max_pulls=*/4096u, timeout_ms, &chunk, &error))
        << error;
    ReplyToUnexpectedRawEvents(pull_handles[0]->get(), chunk.other_events,
                               timeout_ms);
    EXPECT_EQ(chunk.malformed_logs, 0u);
    drained_count += chunk.log_count;
    for (std::string &msg : chunk.log_messages) {
      drained_logs.push_back(std::move(msg));
    }
    found_all = FindFirstLogIndex(drained_logs, seeds[0], &idx[0]) &&
                FindFirstLogIndex(drained_logs, seeds[1], &idx[1]) &&
                FindFirstLogIndex(drained_logs, seeds[2], &idx[2]);
    if (found_all || ::GetTickCount64() >= deadline) {
      break;
    }
    WaitBoundedMs(5u);
  }
  EXPECT_GT(drained_count, 0u);
  for (size_t i = 0u; i < seeds.size(); ++i) {
    ASSERT_TRUE(FindFirstLogIndex(drained_logs, seeds[i], &idx[i]))
        << "Missing seeded global log marker " << seeds[i];
  }
  EXPECT_LT(idx[0], idx[1]);
  EXPECT_LT(idx[1], idx[2]);
  EXPECT_GE(*parked_completions_out, 1u);
}

void RunConcurrentLogDispatchWithParkedPulls(bool is_network,
                                             DWORD timeout_ms) {
  const std::string label = is_network ? "network" : "disk";
  SCOPED_TRACE(label);
  std::string error;

  std::vector<MountEntrySnapshot> before_mounts;
  ASSERT_TRUE(SnapshotActiveMountEntries(&before_mounts, &error)) << error;
  for (const auto &entry : before_mounts) {
    ASSERT_EQ(entry.mount_options & DOKAN_OPTION_DISPATCH_DRIVER_LOGS, 0ULL)
        << "Pre-existing logging mount interferes with FIFO log check: "
        << fstest::core::WideToUtf8(entry.device_name);
  }
  const std::vector<std::wstring> before_devices =
      ExtractDeviceNames(before_mounts);

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  auto worker_global_res =
      OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(worker_global_res.ok())
      << fstest::core::FormatWin32Error(worker_global_res.error);
  SharedHandle worker_global = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*worker_global_res.value));

  RawEventStartParams params;
  params.device_type =
      is_network ? DOKAN_NETWORK_FILE_SYSTEM : DOKAN_DISK_FILE_SYSTEM;
  params.flags = DOKAN_EVENT_DISPATCH_DRIVER_LOGS;
  params.mount_point = mp;
  EVENT_DRIVER_INFO info{};
  const FsctlOutcome start_out = SendPackedEventStart(
      global.value->get(), PackEventStart(params), &info, timeout_ms);
  RawLogMountGuard mount_guard;
  mount_guard.global_handle = global.value->get();
  mount_guard.mount_point = mp;
  mount_guard.timeout_ms = timeout_ms;
  mount_guard.active =
      start_out.ok() && info.Status == static_cast<ULONG>(DOKAN_MOUNTED);
  ASSERT_TRUE(start_out.ok()) << fstest::core::FormatNtStatus(start_out.status);
  ASSERT_EQ(start_out.information, sizeof(info));
  ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED));

  const std::wstring dev_nt =
      KernelDeviceToNtPath(ExtractDriverDeviceName(info));
  bool present = false;
  ASSERT_TRUE(IsDeviceObjectPresent(DeviceLeafName(dev_nt), &present, &error))
      << error;
  ASSERT_TRUE(present) << fstest::core::WideToUtf8(dev_nt);

  // Open all control and volume-root handles before arming HasEventWait so
  // network-redirector VCB opens complete synchronously with FsContext2 ==
  // NULL.
  auto open_async_ctrl = [&dev_nt]() {
    return OpenNtObject(dev_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0u);
  };
  auto rel_res = open_async_ctrl();
  ASSERT_TRUE(rel_res.ok()) << fstest::core::FormatNtStatus(rel_res.status);
  mount_guard.release_handle =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*rel_res.value));

  std::array<SharedHandle, 2> pull_handles;
  for (SharedHandle &h : pull_handles) {
    auto res = open_async_ctrl();
    ASSERT_TRUE(res.ok()) << fstest::core::FormatNtStatus(res.status);
    h = std::make_shared<fstest::core::UniqueHandle>(std::move(*res.value));
  }
  std::array<SharedHandle, 3> vol_handles;
  for (SharedHandle &h : vol_handles) {
    h = std::make_shared<fstest::core::UniqueHandle>();
    ASSERT_TRUE(OpenPreStartVolumeRoot(dev_nt, h.get(), &error)) << error;
  }

  ASSERT_TRUE(IssueVolumeLabelQueries(vol_handles[0]->get(), 20u));
  const std::array<std::string, 3> seeds = {
      MakeUniqueLogMarker(label + "_seed0"),
      MakeUniqueLogMarker(label + "_seed1"),
      MakeUniqueLogMarker(label + "_seed2"),
  };
  for (const std::string &seed : seeds) {
    ASSERT_TRUE(EmitGlobalLogMarker(global.value->get(), seed, timeout_ms));
  }

  size_t phase1_parked = 0u;
  ASSERT_NO_FATAL_FAILURE(VerifyInitialParkedPullFlushAndFifo(
      pull_handles, vol_handles[0]->get(), seeds, timeout_ms, &phase1_parked));
  ::testing::Test::RecordProperty(label + "_phase1_parked",
                                  std::to_string(phase1_parked));

  auto st = std::make_shared<ConcurrentLogDispatchState>();
  {
    std::array<ScopedWorker, 2> pull_workers{ScopedWorker(timeout_ms),
                                             ScopedWorker(timeout_ms)};
    std::array<ScopedWorker, 3> log_workers{ScopedWorker(timeout_ms),
                                            ScopedWorker(timeout_ms),
                                            ScopedWorker(timeout_ms)};
    ScopedWorker global_worker(timeout_ms);
    ConcurrentLogWorkerExitGuard exit_guard(st, &mount_guard);

    for (size_t i = 0u; i < pull_workers.size(); ++i) {
      ASSERT_TRUE(pull_workers[i].Start([h = pull_handles[i], st, timeout_ms] {
        RunConcurrentLogPullWorker(h, st, timeout_ms);
      }));
    }
    const ULONGLONG park_deadline = ::GetTickCount64() + timeout_ms;
    ASSERT_TRUE(
        st->WaitForParkedPuller(park_deadline, /*stop_on_parked_log=*/false))
        << "No phase-2 pull worker reached ERROR_IO_PENDING; first_error="
        << st->FirstError();
    const ULONGLONG retry_deadline = ::GetTickCount64() + (timeout_ms / 2u);
    for (size_t i = 0u; i < log_workers.size(); ++i) {
      ASSERT_TRUE(
          log_workers[i].Start([h = vol_handles[i], st, retry_deadline] {
            RunConcurrentVcbLogWorker(h, st, retry_deadline);
          }));
    }
    ASSERT_TRUE(global_worker.Start([worker_global, st, label, timeout_ms] {
      RunConcurrentGlobalLogWorker(worker_global, st, label + "_conc",
                                   timeout_ms);
    }));

    for (ScopedWorker &w : log_workers) {
      ASSERT_TRUE(w.Join(timeout_ms));
    }
    ASSERT_TRUE(global_worker.Join(timeout_ms));
    const ULONGLONG pull_deadline = ::GetTickCount64() + timeout_ms;
    while ((st->log_count.load(std::memory_order_acquire) == 0u ||
            st->parked_log_completions.load(std::memory_order_acquire) == 0u) &&
           !st->stop.load(std::memory_order_acquire) &&
           ::GetTickCount64() < pull_deadline) {
      WaitBoundedMs(1u);
    }
    st->RequestStop(/*begin_release=*/false);
    for (ScopedWorker &w : pull_workers) {
      ASSERT_TRUE(w.Join(timeout_ms));
    }
    exit_guard.completed = true;
  }

  const std::string first_error = st->FirstError();
  EXPECT_TRUE(first_error.empty()) << first_error;
  EXPECT_EQ(st->malformed_logs.load(std::memory_order_relaxed), 0u);
  EXPECT_GT(st->log_count.load(std::memory_order_acquire), 0u);
  EXPECT_GT(st->parked_log_completions.load(std::memory_order_acquire), 0u);
  ::testing::Test::RecordProperty(
      label + "_phase2_logs",
      std::to_string(st->log_count.load(std::memory_order_acquire)));
  ::testing::Test::RecordProperty(
      label + "_phase2_parked", std::to_string(st->parked_log_completions.load(
                                    std::memory_order_acquire)));

  DrainedRawEvents tail;
  ASSERT_TRUE(DrainRawEventsNonBlocking(
      pull_handles[0]->get(), static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE),
      /*batched_single_snapshot=*/false, /*keep_messages=*/false,
      /*max_pulls=*/4096u, timeout_ms, &tail, &error))
      << error;
  ReplyToUnexpectedRawEvents(pull_handles[0]->get(), tail.other_events,
                             timeout_ms);
  EXPECT_EQ(tail.malformed_logs, 0u);

  for (SharedHandle &h : vol_handles) {
    h.reset();
  }
  for (SharedHandle &h : pull_handles) {
    h.reset();
  }
  ASSERT_TRUE(mount_guard.ReleaseNow());
  mount_guard.release_handle.reset();
  ASSERT_TRUE(WaitUntilDiskDeviceObjectDeleted(dev_nt, global.value->get(),
                                               timeout_ms, &error))
      << error;
  ASSERT_TRUE(WaitUntilMountAbsent(mp, timeout_ms));
  ASSERT_TRUE(WaitUntilMountDeviceAbsent(dev_nt, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(ExpectNoNewMountEntries(before_devices));
  slot_guard.Disarm();
}

// Verifies DOKAN_EVENT_DISPATCH_DRIVER_LOGS flushes multi-entry cached batches
// in FIFO order and completes parked FSCTL_EVENT_PROCESS_N_PULL IRPs under
// concurrent VCB and global logging on both disk and network mounts (where
// pull IRPs traverse the named network-redirector VCB stack).
TEST(IoctlSecurityAndBoundsSuite, ConcurrentLogDispatchCompletesParkedPulls) {
  ASSERT_NE(fstest::core::Ntdll().NtFsControlFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunConcurrentLogDispatchWithParkedPulls(
      /*is_network=*/false, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunConcurrentLogDispatchWithParkedPulls(/*is_network=*/true, timeout_ms));
}

struct RawDriverInfoReleaseGuard {
  EVENT_DRIVER_INFO info{};
  DWORD timeout_ms = 0;
  bool active = false;
  ~RawDriverInfoReleaseGuard() {
    if (active) {
      ReleaseDeviceByDriverInfo(info, timeout_ms);
    }
  }
  RawDriverInfoReleaseGuard() = default;
  RawDriverInfoReleaseGuard(const RawDriverInfoReleaseGuard &) = delete;
  RawDriverInfoReleaseGuard &operator=(const RawDriverInfoReleaseGuard &) =
      delete;
};

void VerifyRawDiskAndPreStartGeometry(const std::wstring &dev_nt,
                                      ULONG want_sector, ULONG want_alloc,
                                      DWORD timeout_ms) {
  auto disk = OpenNtObject(dev_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);

  const LONGLONG want_cylinders =
      static_cast<LONGLONG>(DOKAN_DEFAULT_DISK_SIZE / want_sector / 32u / 2u);
  DISK_GEOMETRY geom{};
  FsctlOutcome out =
      SendNtDeviceIoctlBounded(disk.value->get(), IOCTL_DISK_GET_DRIVE_GEOMETRY,
                               nullptr, 0, &geom, sizeof(geom), timeout_ms);
  ASSERT_EQ(out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(out.status);
  EXPECT_EQ(out.information, sizeof(geom));
  EXPECT_EQ(geom.BytesPerSector, static_cast<DWORD>(want_sector));
  EXPECT_EQ(geom.Cylinders.QuadPart, want_cylinders);

  GET_MEDIA_TYPES mt{};
  out = SendNtDeviceIoctlBounded(disk.value->get(),
                                 IOCTL_STORAGE_GET_MEDIA_TYPES_EX, nullptr, 0,
                                 &mt, sizeof(mt), timeout_ms);
  ASSERT_EQ(out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(out.status);
  EXPECT_EQ(out.information, sizeof(mt));
  EXPECT_EQ(mt.MediaInfo[0].DeviceSpecific.DiskInfo.BytesPerSector,
            static_cast<DWORD>(want_sector));
  EXPECT_EQ(mt.MediaInfo[0].DeviceSpecific.DiskInfo.Cylinders.QuadPart,
            want_cylinders);

  fstest::core::UniqueHandle root_h;
  std::string error;
  ASSERT_TRUE(OpenPreStartVolumeRoot(dev_nt, &root_h, &error)) << error;

  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);
  const LONGLONG want_total =
      (1024LL * 1024LL * 1024LL) / static_cast<LONGLONG>(want_alloc);
  const LONGLONG want_free =
      (512LL * 1024LL * 1024LL) / static_cast<LONGLONG>(want_alloc);
  const ULONG want_spau = want_alloc / want_sector;

  fstest::nt::IoStatusBlock iosb{};
  alignas(fstest::nt::kInfoBufferAlignment)
      fstest::nt::FileFsSizeInfo size_info{};
  NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
      root_h.get(), &iosb, &size_info, static_cast<ULONG>(sizeof(size_info)),
      fstest::nt::FsInfoClass::FileFsSizeInformation);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  EXPECT_EQ(size_info.total_allocation_units.QuadPart, want_total);
  EXPECT_EQ(size_info.available_allocation_units.QuadPart, want_free);
  EXPECT_EQ(size_info.sectors_per_allocation_unit, want_spau);
  EXPECT_EQ(size_info.bytes_per_sector, want_sector);

  iosb = {};
  alignas(fstest::nt::kInfoBufferAlignment)
      fstest::nt::FileFsFullSizeInfo full_info{};
  st = ntdll.NtQueryVolumeInformationFile(
      root_h.get(), &iosb, &full_info, static_cast<ULONG>(sizeof(full_info)),
      fstest::nt::FsInfoClass::FileFsFullSizeInformation);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  EXPECT_EQ(full_info.total_allocation_units.QuadPart, want_total);
  EXPECT_EQ(full_info.caller_available_allocation_units.QuadPart, want_free);
  EXPECT_EQ(full_info.actual_available_allocation_units.QuadPart, want_free);
  EXPECT_EQ(full_info.sectors_per_allocation_unit, want_spau);
  EXPECT_EQ(full_info.bytes_per_sector, want_sector);
}

TEST(IoctlSecurityAndBoundsSuite,
     EventStartPropagatesPerMountGeometryAndPosixFlag) {
  static_assert(DOKAN_EVENT_POSIX_UNLINK_RENAME == (1ULL << 13u));
  static_assert(DOKAN_MIN_SECTOR_SIZE == 512u);
  static_assert(DOKAN_MAX_SECTOR_SIZE == 32768u);
  static_assert(DOKAN_MIN_ALLOCATION_UNIT_SIZE == 512u);
  static_assert(DOKAN_MAX_ALLOCATION_UNIT_SIZE == (32u * 1024u * 1024u));

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  struct GeomCase {
    const char *label;
    ULONG in_sector;
    ULONG in_alloc;
    ULONG want_sector;
    ULONG want_alloc;
    bool set_posix;
  };
  const std::array<GeomCase, 4> cases = {{
      {"default_0_0", 0u, 0u, 512u, 512u, false},
      {"sector_4096_alloc_0", 4096u, 0u, 4096u, 4096u, true},
      {"sector_0_alloc_4096", 0u, 4096u, 512u, 4096u, true},
      {"sector_32768_alloc_32mib", 32768u, 32u * 1024u * 1024u, 32768u,
       32u * 1024u * 1024u, true},
  }};

  for (const GeomCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    RawEventStartParams params;
    params.flags = DOKAN_EVENT_CURRENT_SESSION |
                   (tc.set_posix ? DOKAN_EVENT_POSIX_UNLINK_RENAME : 0ULL);
    params.mount_point = slot.mount_point();
    params.sector_size = tc.in_sector;
    params.allocation_unit_size = tc.in_alloc;

    RawDriverInfoReleaseGuard release_guard;
    release_guard.timeout_ms = timeout_ms;
    const FsctlOutcome start_out =
        SendPackedEventStart(global.value->get(), PackEventStart(params),
                             &release_guard.info, timeout_ms);
    if (start_out.ok() &&
        release_guard.info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      release_guard.active = true;
    }
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(start_out.status);
    ExpectEventDriverInfoHeader(release_guard.info,
                                static_cast<ULONG>(DOKAN_MOUNTED));
    ASSERT_EQ(release_guard.info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
    EXPECT_EQ(release_guard.info.DetailStatus, STATUS_SUCCESS);

    const std::wstring expected_mp =
        std::wstring(L"\\DosDevices\\") +
        static_cast<wchar_t>(::towupper(slot.mount_point()[0])) + L":";
    EVENT_MOUNT_POINT_INFO wire_entry{};
    ASSERT_TRUE(FindRawMountPointEntry(global.value->get(), expected_mp,
                                       timeout_ms, &wire_entry))
        << fstest::core::WideToUtf8(expected_mp);
    const ULONG64 want_posix =
        tc.set_posix ? DOKAN_EVENT_POSIX_UNLINK_RENAME : 0ULL;
    EXPECT_EQ(wire_entry.MountOptions & DOKAN_EVENT_POSIX_UNLINK_RENAME,
              want_posix);

    const std::wstring dev_nt =
        KernelDeviceToNtPath(ExtractDriverDeviceName(release_guard.info));
    EXPECT_NO_FATAL_FAILURE(VerifyRawDiskAndPreStartGeometry(
        dev_nt, tc.want_sector, tc.want_alloc, timeout_ms));

    ReleaseDeviceByDriverInfo(release_guard.info, timeout_ms);
    release_guard.active = false;
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();
  }
}

NTSTATUS TryOpenByFileId(HANDLE root_dir, const void *id_bytes, USHORT id_len) {
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtCreateFile == nullptr) {
    return STATUS_UNSUCCESSFUL;
  }
  alignas(uint64_t) uint8_t buf[32] = {};
  if (id_len > sizeof(buf)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (id_len > 0u) {
    std::memcpy(buf, id_bytes, id_len);
  }
  fstest::nt::UnicodeString us{};
  us.length = id_len;
  us.maximum_length = id_len;
  us.buffer = (id_len > 0u) ? reinterpret_cast<PWSTR>(buf) : nullptr;
  fstest::nt::ObjectAttributes oa = fstest::nt::MakeObjectAttributes(
      &us, fstest::nt::kObjCaseInsensitive, root_dir);
  fstest::nt::IoStatusBlock iosb{};
  HANDLE raw = nullptr;
  const NTSTATUS st = ntdll.NtCreateFile(
      &raw, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, nullptr, 0,
      kShareAll, fstest::nt::kFileOpen,
      fstest::nt::kFileOpenByFileId | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
  if (fstest::nt::NtSuccess(st)) {
    ::CloseHandle(raw);
  }
  return st;
}

void VerifyOpenByFileIdBounded(const SharedHandle &root_dir,
                               const void *id_bytes, USHORT id_len,
                               DWORD timeout_ms) {
  std::vector<uint8_t> copy(static_cast<const uint8_t *>(id_bytes),
                            static_cast<const uint8_t *>(id_bytes) + id_len);
  auto status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  ScopedWorker worker(timeout_ms);
  ASSERT_TRUE(worker.Start([root_dir, copy, id_len, status] {
    status->store(TryOpenByFileId(root_dir->get(), copy.data(), id_len),
                  std::memory_order_release);
  })) << fstest::core::FormatWin32Error(worker.last_error());
  ASSERT_TRUE(worker.Join(timeout_ms))
      << "FILE_OPEN_BY_FILE_ID blocked instead of failing immediately";
  const NTSTATUS st = status->load(std::memory_order_acquire);
  EXPECT_EQ(st, STATUS_NOT_IMPLEMENTED) << fstest::core::FormatNtStatus(st);
}

// Verifies DokanDispatchCreate rejects FILE_OPEN_BY_FILE_ID with
// STATUS_NOT_IMPLEMENTED immediately after the fileObject == NULL guard, before
// %wZ path logging, pre-start create handling, or dispatching binary 8/16-byte
// IDs to user mode.
TEST(IoctlSecurityAndBoundsSuite,
     OpenByFileIdRejectedWithoutDispatchOrPathLogging) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr uint8_t kZero8[8] = {};
  constexpr uint8_t kDummy8[8] = {0x08, 0x07, 0x06, 0x05,
                                  0x04, 0x03, 0x02, 0x01};
  constexpr uint8_t kSlashNul8[8] = {0x5C, 0x00, 0x5C, 0x00,
                                     0x41, 0x00, 0x00, 0x00};
  constexpr wchar_t kMarker1[8] = {L'F', L'I', L'D', L'M',
                                   L'A', L'R', L'K', L'1'};
  constexpr wchar_t kMarker2[8] = {L'F', L'I', L'D', L'M',
                                   L'A', L'R', L'K', L'2'};
  constexpr uint8_t kSlashBin16[16] = {0x5C, 0x00, 0x5C, 0x00, 0x00, 0x00,
                                       0xFF, 0xFE, 0x11, 0x22, 0x33, 0x44,
                                       0x55, 0x66, 0x77, 0x88};
  struct IdCase {
    const char *label;
    const void *bytes;
    USHORT len;
  };
  const std::array<IdCase, 5> id_cases = {{
      {"zero_8", kZero8, sizeof(kZero8)},
      {"dummy_8", kDummy8, sizeof(kDummy8)},
      {"slash_nul_8", kSlashNul8, sizeof(kSlashNul8)},
      {"marker_16", kMarker1, sizeof(kMarker1)},
      {"slash_bin_16", kSlashBin16, sizeof(kSlashBin16)},
  }};

  // Part A: live mounted filesystem must see zero FILE_OPEN_BY_FILE_ID creates.
  {
    auto fs = ControllableFs::Create(L"OpenById");
    fs->SeedFile(L"\\probe.bin", {1u, 2u, 3u});
    MountConfig cfg;
    cfg.kind = MountKind::kDriveLetter;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring vol_nt =
        L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":";
    auto root_h = OpenNtObject(
        vol_nt + L"\\", FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(root_h.ok()) << fstest::core::FormatNtStatus(root_h.status);
    auto vol_h = OpenNtObject(vol_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(vol_h.ok()) << fstest::core::FormatNtStatus(vol_h.status);

    const DWORD self_pid = ::GetCurrentProcessId();
    auto self_creates = std::make_shared<std::atomic<size_t>>(0u);
    auto by_id_creates = std::make_shared<std::atomic<size_t>>(0u);
    fs->SetHook(FsOp::kCreate, [self_pid, self_creates, by_id_creates](
                                   const OpContext &ctx, NTSTATUS *) {
      if ((ctx.create_options & fstest::nt::kFileOpenByFileId) != 0u) {
        by_id_creates->fetch_add(1u, std::memory_order_acq_rel);
      }
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
        self_creates->fetch_add(1u, std::memory_order_acq_rel);
      }
      return false;
    });

    for (const IdCase &tc : id_cases) {
      SCOPED_TRACE(tc.label);
      const NTSTATUS root_st =
          TryOpenByFileId(root_h.value->get(), tc.bytes, tc.len);
      EXPECT_EQ(root_st, STATUS_NOT_IMPLEMENTED)
          << fstest::core::FormatNtStatus(root_st);
      const NTSTATUS vol_st =
          TryOpenByFileId(vol_h.value->get(), tc.bytes, tc.len);
      EXPECT_EQ(vol_st, STATUS_NOT_IMPLEMENTED)
          << fstest::core::FormatNtStatus(vol_st);
    }
    EXPECT_EQ(by_id_creates->load(std::memory_order_acquire), 0u);
    EXPECT_EQ(self_creates->load(std::memory_order_acquire), 0u);

    // Confirm the hook is live for ordinary path opens.
    auto normal = fstest::core::CreateWin32File(
        mount.Path(L"probe.bin"), FILE_READ_ATTRIBUTES, kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_TRUE(normal.ok()) << fstest::core::FormatWin32Error(normal.error);
    EXPECT_GE(self_creates->load(std::memory_order_acquire), 1u);
    normal.value->reset();
    vol_h.value->reset();
    root_h.value->reset();
    fs->ClearHooks();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }

  // Part B: pre-start raw mount and non-volume control device reject without
  // blocking, and driver-log dispatch never formats the binary ID with %wZ.
  {
    ASSERT_NE(fstest::core::Ntdll().NtFsControlFile, nullptr);
    std::string error;
    MountSlot slot;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
    const NTSTATUS global_st =
        TryOpenByFileId(global.value->get(), kDummy8, sizeof(kDummy8));
    EXPECT_EQ(global_st, STATUS_NOT_IMPLEMENTED)
        << fstest::core::FormatNtStatus(global_st);

    RawDriverSession vol;
    ASSERT_TRUE(vol.Start(slot.mount_point(), DOKAN_EVENT_DISPATCH_DRIVER_LOGS,
                          /*gc_interval_ms=*/0u, timeout_ms, &error))
        << error;
    ASSERT_TRUE(vol.OpenDiskDevice(&error)) << error;
    const std::wstring dev_nt = KernelDeviceToNtPath(vol.info().device_name);

    SharedHandle root_h = std::make_shared<fstest::core::UniqueHandle>();
    ASSERT_TRUE(OpenPreStartVolumeRoot(dev_nt, root_h.get(), &error)) << error;

    // Pre-start (no pull thread armed): must fail immediately.
    ASSERT_NO_FATAL_FAILURE(
        VerifyOpenByFileIdBounded(root_h, kZero8, sizeof(kZero8), timeout_ms));
    ASSERT_NO_FATAL_FAILURE(VerifyOpenByFileIdBounded(
        root_h, kMarker1, sizeof(kMarker1), timeout_ms));

    const FsctlOutcome arm = ArmRawSession(vol.disk_handle(), timeout_ms);
    ASSERT_TRUE(arm.succeeded_strict())
        << fstest::core::FormatNtStatus(arm.status);

    // Drain pre-start and post-arm windows separately and assert log_count is
    // below the 1,024-entry cap so neither marker's absence can be caused by
    // FIFO eviction or queue-cap drops.
    DrainedRawEvents pre_logs;
    ASSERT_TRUE(FlushAndDrainRawVolumeLogsUntil(
        vol.disk_handle(), root_h->get(), timeout_ms,
        [](const DrainedRawEvents &ev) {
          return AnyLogContainsBoth(ev.log_messages,
                                    "Rejecting FILE_OPEN_BY_FILE_ID",
                                    "Length=8 ") &&
                 AnyLogContainsBoth(ev.log_messages,
                                    "Rejecting FILE_OPEN_BY_FILE_ID",
                                    "Length=16 ");
        },
        &pre_logs, &error))
        << error;
    EXPECT_EQ(pre_logs.malformed_logs, 0u);
    EXPECT_LT(pre_logs.log_count, kExpectedMaxQueuedLogEvents);
    EXPECT_TRUE(AnyLogContainsBoth(
        pre_logs.log_messages, "Rejecting FILE_OPEN_BY_FILE_ID", "Length=8 "));
    EXPECT_TRUE(AnyLogContainsBoth(
        pre_logs.log_messages, "Rejecting FILE_OPEN_BY_FILE_ID", "Length=16 "));
    EXPECT_FALSE(AnyLogContains(pre_logs.log_messages, "FIDMARK1"));

    ASSERT_NO_FATAL_FAILURE(VerifyOpenByFileIdBounded(
        root_h, kMarker2, sizeof(kMarker2), timeout_ms));

    DrainedRawEvents post_logs;
    ASSERT_TRUE(FlushAndDrainRawVolumeLogs(vol.disk_handle(), root_h->get(),
                                           timeout_ms, &post_logs, &error))
        << error;
    EXPECT_EQ(post_logs.malformed_logs, 0u);
    EXPECT_LT(post_logs.log_count, kExpectedMaxQueuedLogEvents);
    EXPECT_TRUE(AnyLogContainsBoth(post_logs.log_messages,
                                   "Rejecting FILE_OPEN_BY_FILE_ID",
                                   "Length=16 "));
    EXPECT_FALSE(AnyLogContains(post_logs.log_messages, "FIDMARK1"));
    EXPECT_FALSE(AnyLogContains(post_logs.log_messages, "FIDMARK2"));

    root_h.reset();
    ASSERT_TRUE(ReleaseAndWaitForDiskDeletion(&vol, slot.mount_point(), dev_nt,
                                              global.value->get(), timeout_ms,
                                              &error))
        << error;
    slot_guard.Disarm();
  }
}

constexpr ULONG64 kEvCtxFileCtx = 0x6101u;
constexpr ULONG64 kEvCtxDelCtx = 0x6102u;
constexpr ULONG64 kEvCtxDirCtx = 0x6103u;
constexpr ULONG kEvCtxInlineWriteBytes = 512u;
constexpr ULONG kEvCtxStagedWriteBytes = 65536u;
constexpr uint8_t kEvCtxStagedFill = 0x5Cu;

struct EvCtxLockRecord {
  UCHAR minor = 0;
  ULONGLONG offset = 0;
  ULONGLONG length = 0;
  ULONG key = 0;
  ULONG reserved0 = 0;
  ULONG file_flags = 0;
};

struct EvCtxDirRecord {
  ULONG pat_off = 0;
  ULONG pat_len = 0;
  ULONG flags = 0;
  ULONG file_flags = 0;
};

struct EvCtxWirePumpState {
  fstest::core::UniqueHandle disk;
  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
  std::atomic<bool> stop{false};
  std::atomic<bool> pump_error{false};
  std::atomic<bool> saw_pattern_log{false};
  std::mutex mu;
  size_t leaked_flags_count = 0;
  UCHAR first_leaked_mj = 0;
  ULONG first_leaked_flags = 0;
  size_t log_count = 0;
  size_t malformed_logs = 0;
  bool pattern_log_clean_end = false;
  std::vector<LONGLONG> file_create_alloc_sizes;
  std::vector<ULONG> file_create_flags;
  std::vector<ULONG> dir_create_flags;
  bool saw_read = false;
  ULONG read_flags = 0;
  ULONG read_key = 0xFFFFFFFFu;
  bool saw_inline_write = false;
  ULONG inline_buf_off = 0;
  ULONG inline_buf_len = 0;
  ULONG inline_key = 0xFFFFFFFFu;
  ULONG inline_flags = 0;
  bool saw_staged_stub = false;
  ULONG stub_buf_off = 0xFFFFFFFFu;
  ULONG stub_buf_len = 0;
  ULONG stub_req_len = 0;
  ULONG stub_key = 0xFFFFFFFFu;
  ULONG stub_flags = 0;
  bool fetched_ok = false;
  ULONG fetched_buf_off = 0;
  ULONG fetched_buf_len = 0;
  ULONG fetched_req_len = 0xFFFFFFFFu;
  ULONG fetched_key = 0xFFFFFFFFu;
  ULONG fetched_flags = 0;
  bool fetched_payload_ok = false;
  bool saw_volume = false;
  ULONG volume_flags = 0;
  std::vector<EvCtxDirRecord> dir_queries;
  std::vector<EvCtxLockRecord> locks;
  std::vector<ULONG> file_cleanup_flags;
  std::vector<ULONG> del_cleanup_flags;
  std::vector<ULONG> cleanup_ctx_flags;
  std::vector<ULONG> cleanup_ctx_reserved0;
};

void SendEvCtxPayloadReply(HANDLE disk, ULONG64 serial, NTSTATUS status,
                           const void *payload, ULONG payload_len,
                           DWORD timeout_ms) {
  const size_t total = (std::max)(sizeof(EVENT_INFORMATION),
                                  offsetof(EVENT_INFORMATION, Buffer) +
                                      static_cast<size_t>(payload_len));
  const size_t words = (total + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> buf(words, 0u);
  auto *raw = reinterpret_cast<uint8_t *>(buf.data());
  auto *reply = reinterpret_cast<EVENT_INFORMATION *>(raw);
  reply->Length = static_cast<ULONG>(total);
  reply->SerialNumber = serial;
  reply->Status = status;
  reply->BufferLength = payload_len;
  if (payload != nullptr && payload_len > 0u) {
    std::memcpy(raw + offsetof(EVENT_INFORMATION, Buffer), payload,
                payload_len);
  }
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, raw,
                                     static_cast<ULONG>(total), nullptr, 0u,
                                     timeout_ms));
}

void HandleEvCtxLogEvent(EvCtxWirePumpState *st, const EVENT_CONTEXT *ev,
                         ULONG ev_len) {
  const ULONG msg_off = ev->Operation.Log.MessageOffset;
  const ULONG msg_len = ev->Operation.Log.MessageLength;
  const bool slice_ok =
      (msg_len == 0u) ? (msg_off == 0u)
                      : (msg_off == sizeof(EVENT_CONTEXT) &&
                         msg_off <= ev_len && msg_len <= ev_len - msg_off);
  const bool valid =
      ev->SerialNumber == 0u &&
      ev->HeaderSize == DOKAN_EVENT_CONTEXT_V3_0_SIZE && slice_ok &&
      ev_len == ((sizeof(EVENT_CONTEXT) + static_cast<size_t>(msg_len) + 7u) &
                 ~size_t{7u});
  std::lock_guard<std::mutex> lock(st->mu);
  if (!valid) {
    ++st->malformed_logs;
    return;
  }
  ++st->log_count;
  if (msg_len == 0u) {
    return;
  }
  const std::string_view msg(reinterpret_cast<const char *>(ev) + msg_off,
                             msg_len);
  constexpr std::string_view kNeedle = "ccb->SearchPattern evpq";
  const size_t pos = msg.find(kNeedle);
  if (pos != std::string_view::npos) {
    const size_t end = pos + kNeedle.size();
    st->pattern_log_clean_end =
        (end == msg.size() || msg[end] == '\r' || msg[end] == '\n');
    st->saw_pattern_log.store(true, std::memory_order_release);
  }
}

void HandleEvCtxWriteEvent(EvCtxWirePumpState *st, const EVENT_CONTEXT *ev) {
  const ULONG req_len = ev->Operation.Write.RequestLength;
  if (req_len == 0u) {
    std::lock_guard<std::mutex> lock(st->mu);
    st->saw_inline_write = true;
    st->inline_buf_off = ev->Operation.Write.BufferOffset;
    st->inline_buf_len = ev->Operation.Write.BufferLength;
    st->inline_key = ev->Operation.Write.Key;
    st->inline_flags = ev->FileFlags;
  } else {
    EVENT_INFORMATION req{};
    req.Length = DOKAN_EVENT_INFO_HEADER_SIZE;
    req.SerialNumber = ev->SerialNumber;
    const size_t words =
        (static_cast<size_t>(req_len) + sizeof(uint64_t) - 1u) /
        sizeof(uint64_t);
    std::vector<uint64_t> full_words(words, 0u);
    auto *full_raw = reinterpret_cast<uint8_t *>(full_words.data());
    const FsctlOutcome fetch = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_WRITE, &req, DOKAN_EVENT_INFO_HEADER_SIZE,
        full_raw, req_len, st->timeout_ms);
    std::lock_guard<std::mutex> lock(st->mu);
    st->saw_staged_stub = true;
    st->stub_buf_off = ev->Operation.Write.BufferOffset;
    st->stub_buf_len = ev->Operation.Write.BufferLength;
    st->stub_req_len = req_len;
    st->stub_key = ev->Operation.Write.Key;
    st->stub_flags = ev->FileFlags;
    if (fetch.succeeded_strict() && fetch.information == req_len &&
        req_len >= sizeof(EVENT_CONTEXT)) {
      const auto *full = reinterpret_cast<const EVENT_CONTEXT *>(full_raw);
      st->fetched_ok = true;
      st->fetched_buf_off = full->Operation.Write.BufferOffset;
      st->fetched_buf_len = full->Operation.Write.BufferLength;
      st->fetched_req_len = full->Operation.Write.RequestLength;
      st->fetched_key = full->Operation.Write.Key;
      st->fetched_flags = full->FileFlags;
      if (st->fetched_buf_off <= req_len &&
          st->fetched_buf_len <= req_len - st->fetched_buf_off) {
        st->fetched_payload_ok = AllBytesEqual(
            full_raw, st->fetched_buf_off,
            static_cast<size_t>(st->fetched_buf_off) + st->fetched_buf_len,
            kEvCtxStagedFill);
      }
    }
  }
  EVENT_INFORMATION reply =
      MakeSimpleReply(ev->SerialNumber, STATUS_SUCCESS, /*context=*/0u);
  reply.BufferLength = 0u;
  reply.Operation.Write.BytesWritten = ev->Operation.Write.BufferLength;
  if (ev->Operation.Write.ByteOffset.QuadPart >= 0) {
    reply.Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
    reply.Operation.Write.EndOffset.QuadPart =
        ev->Operation.Write.ByteOffset.QuadPart +
        static_cast<LONGLONG>(ev->Operation.Write.BufferLength);
  }
  static_cast<void>(SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL,
                                     &reply, sizeof(reply), nullptr, 0u,
                                     st->timeout_ms));
}

void HandleEvCtxCreateEvent(EvCtxWirePumpState *st, const EVENT_CONTEXT *ev,
                            ULONG ev_len) {
  ULONG64 ctx = 1u;
  ULONG flags = 0u;
  ULONG info = kFileOpened;
  if (ev->ProcessId == st->self_pid) {
    const ULONG disp = (ev->Operation.Create.CreateOptions >> 24) & 0xFFu;
    const ULONG opts = ev->Operation.Create.CreateOptions;
    if (CreateMatchesExactName(ev, ev_len, L"\\evctx_file.bin")) {
      ctx = kEvCtxFileCtx;
      info = (disp == fstest::nt::kFileCreate)
                 ? static_cast<ULONG>(fstest::nt::kFileCreated)
                 : kFileOpened;
      std::lock_guard<std::mutex> lock(st->mu);
      if (disp == fstest::nt::kFileCreate) {
        st->file_create_alloc_sizes.push_back(
            ev->Operation.Create.AllocationSize.QuadPart);
      }
      st->file_create_flags.push_back(ev->FileFlags);
    } else if (CreateMatchesExactName(ev, ev_len, L"\\evctx_del.bin") &&
               disp == fstest::nt::kFileCreate &&
               (opts & fstest::nt::kFileDeleteOnClose) != 0u) {
      ctx = kEvCtxDelCtx;
      info = static_cast<ULONG>(fstest::nt::kFileCreated);
    } else if (CreateMatchesExactName(ev, ev_len, L"\\evctx_dir")) {
      ctx = kEvCtxDirCtx;
      flags = DOKAN_CREATE_REPLY_DIRECTORY;
      std::lock_guard<std::mutex> lock(st->mu);
      st->dir_create_flags.push_back(ev->FileFlags);
    }
  }
  EVENT_INFORMATION reply =
      MakeSimpleReply(ev->SerialNumber, STATUS_SUCCESS, ctx, info);
  reply.Operation.Create.Flags = flags;
  static_cast<void>(
      SendCreateReplyNoPull(st->disk.get(), reply, st->timeout_ms));
}

void HandleEvCtxWireEvent(EvCtxWirePumpState *st, const EVENT_CONTEXT *ev,
                          ULONG ev_len) {
  if ((ev->FileFlags & ~DOKAN_EVENT_FILE_FLAGS_MASK) != 0u) {
    std::lock_guard<std::mutex> lock(st->mu);
    if (st->leaked_flags_count++ == 0u) {
      st->first_leaked_mj = ev->MajorFunction;
      st->first_leaked_flags = ev->FileFlags;
    }
  }
  if (ev->MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
    HandleEvCtxLogEvent(st, ev, ev_len);
    return;
  }
  if (ev->MajorFunction == kIrpMjClose || ev->SerialNumber == 0u) {
    return;
  }
  if (ev->MajorFunction == kIrpMjCreate) {
    HandleEvCtxCreateEvent(st, ev, ev_len);
    return;
  }
  if (ev->MajorFunction == kIrpMjWrite && ev->Context == kEvCtxFileCtx) {
    HandleEvCtxWriteEvent(st, ev);
    return;
  }
  if (ev->MajorFunction == kIrpMjRead && ev->Context == kEvCtxFileCtx) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->saw_read = true;
      st->read_flags = ev->FileFlags;
      st->read_key = ev->Operation.Read.Key;
    }
    const ULONG out_len =
        (std::min)(ev->Operation.Read.BufferLength, kEvCtxInlineWriteBytes);
    std::vector<uint8_t> zeros(out_len, 0u);
    SendEvCtxPayloadReply(st->disk.get(), ev->SerialNumber, STATUS_SUCCESS,
                          zeros.data(), out_len, st->timeout_ms);
    return;
  }
  if (ev->MajorFunction == kIrpMjQueryVolumeInformation &&
      ev->Context == kEvCtxFileCtx &&
      ev->Operation.Volume.FsInformationClass ==
          static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsSizeInformation)) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->saw_volume = true;
      st->volume_flags = ev->FileFlags;
    }
    fstest::nt::FileFsSizeInfo info{};
    info.total_allocation_units.QuadPart = 1024;
    info.available_allocation_units.QuadPart = 512;
    info.sectors_per_allocation_unit = 8;
    info.bytes_per_sector = 512;
    SendEvCtxPayloadReply(st->disk.get(), ev->SerialNumber, STATUS_SUCCESS,
                          &info, static_cast<ULONG>(sizeof(info)),
                          st->timeout_ms);
    return;
  }
  if (ev->MajorFunction == kIrpMjDirectoryControl &&
      ev->MinorFunction == kIrpMnQueryDirectory &&
      ev->Context == kEvCtxDirCtx) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->dir_queries.push_back({ev->Operation.Directory.SearchPatternOffset,
                                 ev->Operation.Directory.SearchPatternLength,
                                 ev->Operation.Directory.Flags, ev->FileFlags});
    }
    SendEvCtxPayloadReply(st->disk.get(), ev->SerialNumber, STATUS_NO_SUCH_FILE,
                          nullptr, 0u, st->timeout_ms);
    return;
  }
  if (ev->MajorFunction == kIrpMjLockControl && ev->Context == kEvCtxFileCtx) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->locks.push_back({ev->MinorFunction, ev->Operation.Lock.ByteOffset,
                           ev->Operation.Lock.Length, ev->Operation.Lock.Key,
                           ev->Operation.Lock.Reserved0, ev->FileFlags});
    }
    SendEvCtxPayloadReply(st->disk.get(), ev->SerialNumber, STATUS_SUCCESS,
                          nullptr, 0u, st->timeout_ms);
    return;
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    if (ev->Context == kEvCtxFileCtx || ev->Context == kEvCtxDelCtx) {
      std::lock_guard<std::mutex> lock(st->mu);
      auto &dst = (ev->Context == kEvCtxFileCtx) ? st->file_cleanup_flags
                                                 : st->del_cleanup_flags;
      dst.push_back(ev->FileFlags);
      st->cleanup_ctx_flags.push_back(ev->Operation.Cleanup.Flags);
      st->cleanup_ctx_reserved0.push_back(ev->Operation.Cleanup.Reserved0);
    }
    SendEvCtxPayloadReply(st->disk.get(), ev->SerialNumber, STATUS_SUCCESS,
                          nullptr, 0u, st->timeout_ms);
    return;
  }
  SendEvCtxPayloadReply(st->disk.get(), ev->SerialNumber,
                        STATUS_NOT_IMPLEMENTED, nullptr, 0u, st->timeout_ms);
}

void PumpEvCtxWireEvents(const std::shared_ptr<EvCtxWirePumpState> &st) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> buf(EVENT_CONTEXT_MAX_SIZE * 2u, 0u);
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe),
        buf.data(), static_cast<ULONG>(buf.size()), st->timeout_ms);
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->pump_error.store(true, std::memory_order_release);
      }
      return;
    }
    if (res.information == 0u) {
      WaitBoundedMs(2);
      continue;
    }
    ForEachPulledEvent(buf, res.information,
                       [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
                         HandleEvCtxWireEvent(st.get(), ev, ev_len);
                       });
  }
}

// Expects file_h to be opened for synchronous I/O (FO_SYNCHRONOUS_IO). Keeps
// the IO_STATUS_BLOCK on the heap and cancels/abandons it if a pending call
// does not drain so a late kernel completion cannot write to freed memory.
void IssueEvCtxLockAndUnlock(HANDLE file_h, ULONGLONG offset, ULONGLONG length,
                             ULONG key, BOOLEAN exclusive, DWORD timeout_ms) {
  const auto &ntdll = fstest::core::Ntdll();
  fstest::core::UniqueHandle evt(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(evt.valid());
  LARGE_INTEGER off_li{};
  LARGE_INTEGER len_li{};
  off_li.QuadPart = static_cast<LONGLONG>(offset);
  len_li.QuadPart = static_cast<LONGLONG>(length);
  auto iosb = std::make_unique<fstest::nt::IoStatusBlock>();
  NTSTATUS st = ntdll.NtLockFile(file_h, evt.get(), nullptr, nullptr,
                                 iosb.get(), &off_li, &len_li, key,
                                 /*fail_immediately=*/TRUE, exclusive);
  if (st == STATUS_PENDING) {
    const DWORD wait_rc = ::WaitForSingleObject(evt.get(), timeout_ms);
    if (wait_rc != WAIT_OBJECT_0) {
      ::CancelIoEx(file_h, nullptr);
      if (::WaitForSingleObject(evt.get(), 1000u) != WAIT_OBJECT_0) {
        static_cast<void>(iosb.release());
      }
      FAIL() << "NtLockFile wait failed (rc=" << wait_rc << ")";
    }
    st = iosb->status;
  }
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);

  *iosb = {};
  st = ntdll.NtUnlockFile(file_h, iosb.get(), &off_li, &len_li, key);
  if (st == STATUS_PENDING) {
    ::CancelIoEx(file_h, nullptr);
    static_cast<void>(iosb.release());
    FAIL() << "NtUnlockFile unexpectedly returned STATUS_PENDING";
  }
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
}

// Verifies closed 5-bit EVENT_CONTEXT.FileFlags across create/cleanup/read/
// write/directory/volume/lock/log, CREATE_CONTEXT.AllocationSize forwarding,
// staged-write stub BufferOffset == 0 vs fetched BufferOffset == 128,
// READ/WRITE_CONTEXT.Key == 0, LOG_CONTEXT raw framing (including %wZ logging
// of an 8-byte-multiple search pattern), and unsigned 64-bit LOCK_CONTEXT
// ranges with ByteOffset >= 2^63 and Length >= 2^63.
TEST(IoctlSecurityAndBoundsSuite,
     EventContextClosedFileFlagsAllocationSizeAndLockRanges) {
  static_assert(sizeof(EVENT_CONTEXT) == 128u);
  static_assert(sizeof(CREATE_CONTEXT) == 88u);
  static_assert(std::is_same_v<decltype(LOCK_CONTEXT::ByteOffset), ULONGLONG>);
  static_assert(std::is_same_v<decltype(LOCK_CONTEXT::Length), ULONGLONG>);

  namespace nt = fstest::nt;
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtLockFile, nullptr);
  ASSERT_NE(ntdll.NtUnlockFile, nullptr);
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtQueryDirectoryFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string error;
  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(),
                            DOKAN_EVENT_FILELOCK_USER_MODE |
                                DOKAN_EVENT_DISPATCH_DRIVER_LOGS |
                                DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/2000u, timeout_ms, &error))
      << error;
  auto disk = OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, 0u);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);
  ASSERT_TRUE(ArmRawSession(disk.value->get(), timeout_ms).succeeded_strict());

  auto st = std::make_shared<EvCtxWirePumpState>();
  st->disk = std::move(*disk.value);
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st] { PumpEvCtxWireEvents(st); }));

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":";
  constexpr LONGLONG kAllocSize = 0x123450000LL;
  LARGE_INTEGER alloc_li{};
  alloc_li.QuadPart = kAllocSize;
  auto file_h = fstest::core::NtCreateFilePath(
      prefix + L"\\evctx_file.bin",
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert |
          nt::kFileNoIntermediateBuffering,
      nullptr, nullptr, 0u, &alloc_li);
  ASSERT_TRUE(file_h.ok()) << fstest::core::FormatNtStatus(file_h.status);

  VirtualBuffer inline_buf(kEvCtxInlineWriteBytes);
  VirtualBuffer staged_buf(kEvCtxStagedWriteBytes);
  VirtualBuffer read_buf(kEvCtxInlineWriteBytes);
  ASSERT_NE(inline_buf.ptr, nullptr);
  ASSERT_NE(staged_buf.ptr, nullptr);
  ASSERT_NE(read_buf.ptr, nullptr);
  std::memset(inline_buf.ptr, 0x3A, kEvCtxInlineWriteBytes);
  std::memset(staged_buf.ptr, kEvCtxStagedFill, kEvCtxStagedWriteBytes);
  std::memset(read_buf.ptr, 0, kEvCtxInlineWriteBytes);

  DWORD transferred = 0;
  ASSERT_NE(::WriteFile(file_h.value->get(), inline_buf.ptr,
                        kEvCtxInlineWriteBytes, &transferred, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(transferred, kEvCtxInlineWriteBytes);

  LARGE_INTEGER zero_pos{};
  ASSERT_NE(
      ::SetFilePointerEx(file_h.value->get(), zero_pos, nullptr, FILE_BEGIN),
      FALSE);
  ASSERT_NE(::WriteFile(file_h.value->get(), staged_buf.ptr,
                        kEvCtxStagedWriteBytes, &transferred, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(transferred, kEvCtxStagedWriteBytes);

  ASSERT_NE(
      ::SetFilePointerEx(file_h.value->get(), zero_pos, nullptr, FILE_BEGIN),
      FALSE);
  ASSERT_NE(::ReadFile(file_h.value->get(), read_buf.ptr,
                       kEvCtxInlineWriteBytes, &transferred, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(transferred, kEvCtxInlineWriteBytes);

  // Re-open the written file while still open so DOKAN_FILE_CHANGE_LAST_WRITE
  // is set on the FCB and must be masked out of EVENT_CONTEXT.FileFlags.
  auto file_h2 = fstest::core::NtCreateFilePath(
      prefix + L"\\evctx_file.bin", FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_TRUE(file_h2.ok()) << fstest::core::FormatNtStatus(file_h2.status);

  // Volume query on an open file handle (ccb != NULL, DOKAN_FILE_OPENED set).
  nt::IoStatusBlock vol_iosb{};
  nt::FileFsSizeInfo fs_size{};
  const NTSTATUS vol_st = ntdll.NtQueryVolumeInformationFile(
      file_h.value->get(), &vol_iosb, &fs_size, sizeof(fs_size),
      nt::FsInfoClass::FileFsSizeInformation);
  EXPECT_EQ(vol_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(vol_st);

  // Unsigned 64-bit byte-range locks with ByteOffset >= 2^63 and Length >=
  // 2^63.
  constexpr ULONGLONG kHighOff = 0x8000000000001000ULL;
  constexpr ULONGLONG kHighOffLen = 0x2000ULL;
  constexpr ULONGLONG kLowOff = 0x10ULL;
  constexpr ULONGLONG kHighLen = 0x8000000000000000ULL;
  constexpr ULONG kLockKey = 0x12345678u;
  ASSERT_NO_FATAL_FAILURE(IssueEvCtxLockAndUnlock(
      file_h.value->get(), kHighOff, kHighOffLen, kLockKey, TRUE, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(IssueEvCtxLockAndUnlock(
      file_h.value->get(), kLowOff, kHighLen, kLockKey, FALSE, timeout_ms));

  // Directory open + re-open (DOKAN_FILE_DIRECTORY set on FCB) and NULL plus
  // 4-WCHAR (8-byte exact multiple) search-pattern queries.
  auto dir_h1 = OpenNtObject(
      prefix + L"\\evctx_dir", FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
      FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(dir_h1.ok()) << fstest::core::FormatNtStatus(dir_h1.status);
  auto dir_h2 = OpenNtObject(
      prefix + L"\\evctx_dir", FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
      FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(dir_h2.ok()) << fstest::core::FormatNtStatus(dir_h2.status);
  std::vector<uint64_t> dir_buf(32u, 0u);
  nt::IoStatusBlock dir_iosb{};
  EXPECT_EQ(
      ntdll.NtQueryDirectoryFile(
          dir_h1.value->get(), nullptr, nullptr, nullptr, &dir_iosb,
          dir_buf.data(), static_cast<ULONG>(dir_buf.size() * sizeof(uint64_t)),
          nt::FileInfoClass::FileBothDirectoryInformation, TRUE, nullptr, TRUE),
      STATUS_NO_SUCH_FILE);
  std::wstring pat = L"evpq";
  nt::UnicodeString pat_us = nt::MakeUnicodeString(pat.data(), pat.size());
  EXPECT_EQ(
      ntdll.NtQueryDirectoryFile(
          dir_h2.value->get(), nullptr, nullptr, nullptr, &dir_iosb,
          dir_buf.data(), static_cast<ULONG>(dir_buf.size() * sizeof(uint64_t)),
          nt::FileInfoClass::FileBothDirectoryInformation, TRUE, &pat_us, TRUE),
      STATUS_NO_SUCH_FILE);

  // Delete-on-close cleanup emits DOKAN_DELETE_ON_CLOSE and nothing else.
  auto del_h = fstest::core::NtCreateFilePath(
      prefix + L"\\evctx_del.bin", DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert |
          nt::kFileDeleteOnClose);
  ASSERT_TRUE(del_h.ok()) << fstest::core::FormatNtStatus(del_h.status);
  del_h.value->reset();
  dir_h2.value->reset();
  dir_h1.value->reset();
  file_h2.value->reset();
  file_h.value->reset();

  const ULONGLONG log_deadline = ::GetTickCount64() + 1000u;
  while (!st->saw_pattern_log.load(std::memory_order_acquire) &&
         ::GetTickCount64() < log_deadline) {
    WaitBoundedMs(10);
  }

  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();

  std::lock_guard<std::mutex> lock(st->mu);
  EXPECT_EQ(st->leaked_flags_count, 0u)
      << "mj=0x" << std::hex << static_cast<unsigned>(st->first_leaked_mj)
      << " flags=0x" << st->first_leaked_flags;
  EXPECT_EQ(st->malformed_logs, 0u);
  EXPECT_GT(st->log_count, 0u);
  EXPECT_TRUE(st->saw_pattern_log.load(std::memory_order_acquire));
  EXPECT_TRUE(st->pattern_log_clean_end);

  ASSERT_EQ(st->file_create_alloc_sizes.size(), 1u);
  EXPECT_EQ(st->file_create_alloc_sizes[0], kAllocSize);
  ASSERT_GE(st->file_create_flags.size(), 2u);
  for (ULONG f : st->file_create_flags) {
    EXPECT_EQ(f, 0u);
  }
  ASSERT_GE(st->dir_create_flags.size(), 2u);
  for (ULONG f : st->dir_create_flags) {
    EXPECT_EQ(f, 0u);
  }

  EXPECT_TRUE(st->saw_read);
  EXPECT_EQ(st->read_key, 0u);
  EXPECT_EQ(st->read_flags, DOKAN_SYNCHRONOUS_IO | DOKAN_NOCACHE);

  EXPECT_TRUE(st->saw_inline_write);
  EXPECT_EQ(st->inline_buf_off, sizeof(EVENT_CONTEXT));
  EXPECT_EQ(st->inline_buf_len, kEvCtxInlineWriteBytes);
  EXPECT_EQ(st->inline_key, 0u);
  EXPECT_EQ(st->inline_flags, DOKAN_SYNCHRONOUS_IO | DOKAN_NOCACHE);

  EXPECT_TRUE(st->saw_staged_stub);
  EXPECT_EQ(st->stub_buf_off, 0u);
  EXPECT_EQ(st->stub_buf_len, kEvCtxStagedWriteBytes);
  EXPECT_EQ(st->stub_req_len, sizeof(EVENT_CONTEXT) + kEvCtxStagedWriteBytes);
  EXPECT_EQ(st->stub_key, 0u);
  EXPECT_EQ(st->stub_flags, DOKAN_SYNCHRONOUS_IO | DOKAN_NOCACHE);
  EXPECT_TRUE(st->fetched_ok);
  EXPECT_EQ(st->fetched_buf_off, sizeof(EVENT_CONTEXT));
  EXPECT_EQ(st->fetched_buf_len, kEvCtxStagedWriteBytes);
  EXPECT_EQ(st->fetched_req_len, 0u);
  EXPECT_EQ(st->fetched_key, 0u);
  EXPECT_EQ(st->fetched_flags & ~DOKAN_EVENT_FILE_FLAGS_MASK, 0u);
  EXPECT_TRUE(st->fetched_payload_ok);

  EXPECT_TRUE(st->saw_volume);
  EXPECT_EQ(st->volume_flags, 0u);

  ASSERT_EQ(st->dir_queries.size(), 2u);
  EXPECT_EQ(st->dir_queries[0].pat_off, 0u);
  EXPECT_EQ(st->dir_queries[0].pat_len, 0u);
  EXPECT_EQ(st->dir_queries[0].flags, 0u);
  EXPECT_EQ(st->dir_queries[0].file_flags, 0u);
  EXPECT_EQ(st->dir_queries[1].pat_off, sizeof(EVENT_CONTEXT));
  EXPECT_EQ(st->dir_queries[1].pat_len, 8u);
  EXPECT_EQ(st->dir_queries[1].flags, 0u);
  EXPECT_EQ(st->dir_queries[1].file_flags, 0u);

  std::vector<EvCtxLockRecord> explicit_locks;
  for (const EvCtxLockRecord &rec : st->locks) {
    EXPECT_EQ(rec.reserved0, 0u);
    EXPECT_EQ(rec.file_flags, 0u);
    if (rec.minor == kIrpMnLock || rec.minor == kIrpMnUnlockSingle) {
      explicit_locks.push_back(rec);
    }
  }
  ASSERT_EQ(explicit_locks.size(), 4u);
  EXPECT_EQ(explicit_locks[0].minor, kIrpMnLock);
  EXPECT_EQ(explicit_locks[0].offset, kHighOff);
  EXPECT_EQ(explicit_locks[0].length, kHighOffLen);
  EXPECT_EQ(explicit_locks[0].key, kLockKey);
  EXPECT_EQ(explicit_locks[1].minor, kIrpMnUnlockSingle);
  EXPECT_EQ(explicit_locks[1].offset, kHighOff);
  EXPECT_EQ(explicit_locks[1].length, kHighOffLen);
  EXPECT_EQ(explicit_locks[1].key, kLockKey);
  EXPECT_EQ(explicit_locks[2].minor, kIrpMnLock);
  EXPECT_EQ(explicit_locks[2].offset, kLowOff);
  EXPECT_EQ(explicit_locks[2].length, kHighLen);
  EXPECT_EQ(explicit_locks[2].key, kLockKey);
  EXPECT_EQ(explicit_locks[3].minor, kIrpMnUnlockSingle);
  EXPECT_EQ(explicit_locks[3].offset, kLowOff);
  EXPECT_EQ(explicit_locks[3].length, kHighLen);
  EXPECT_EQ(explicit_locks[3].key, kLockKey);

  ASSERT_GE(st->file_cleanup_flags.size(), 2u);
  for (ULONG f : st->file_cleanup_flags) {
    EXPECT_EQ(f, 0u);
  }
  ASSERT_EQ(st->del_cleanup_flags.size(), 1u);
  EXPECT_EQ(st->del_cleanup_flags[0], DOKAN_DELETE_ON_CLOSE);
  ASSERT_EQ(st->cleanup_ctx_flags.size(),
            st->file_cleanup_flags.size() + st->del_cleanup_flags.size());
  for (ULONG f : st->cleanup_ctx_flags) {
    EXPECT_EQ(f & DOKAN_CLEANUP_FLAG_OPEN_CANCELLED, 0u);
  }
  for (ULONG r : st->cleanup_ctx_reserved0) {
    EXPECT_EQ(r, 0u);
  }
}

struct WriteAlignProbe {
  DOKAN_OPERATIONS orig_ops{};
  DWORD self_pid = 0;
  std::mutex mu;
  std::vector<std::pair<DWORD, uintptr_t>> samples;
};

NTSTATUS DOKAN_CALLBACK ProbeAlignedWriteFile(
    LPCWSTR file_name, LPCVOID buffer, DWORD bytes_to_write, LONGLONG offset,
    DOKAN_WRITE_RESULT *result, const DOKAN_FILE_INFO *file_info) {
  auto probe = std::static_pointer_cast<WriteAlignProbe>(
      ControllableFs::UserDataFromInfo(file_info));
  if (probe == nullptr) {
    return STATUS_INTERNAL_ERROR;
  }
  if (file_info->ProcessId == probe->self_pid && file_name != nullptr &&
      ControllableFs::NormalizeKey(file_name) == L"\\ALIGN.BIN") {
    std::lock_guard<std::mutex> lock(probe->mu);
    probe->samples.emplace_back(bytes_to_write,
                                reinterpret_cast<uintptr_t>(buffer));
  }
  return probe->orig_ops.WriteFile(file_name, buffer, bytes_to_write, offset,
                                   result, file_info);
}

void RunWriteAlignmentCheck(bool single_thread, ULONG64 extra_options,
                            std::span<const DWORD> sizes, DWORD timeout_ms) {
  auto fs = ControllableFs::Create(L"WriteAlignVol");
  auto probe = std::make_shared<WriteAlignProbe>();
  probe->self_pid = ::GetCurrentProcessId();
  fs->SetUserData(probe);

  MountConfig cfg;
  cfg.single_thread = single_thread;
  cfg.extra_options = extra_options;
  cfg.customize_ops = [probe](DOKAN_OPERATIONS *ops) {
    probe->orig_ops = *ops;
    ops->WriteFile = &ProbeAlignedWriteFile;
  };

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  fstest::core::UniqueHandle h(::CreateFileW(
      mount.Path(L"align.bin").c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
      nullptr, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  std::vector<uint8_t> expected;
  for (size_t i = 0; i < sizes.size(); ++i) {
    const DWORD sz = sizes[i];
    const uint8_t fill = static_cast<uint8_t>(0x21u + i * 0x13u);
    VirtualBuffer buf(sz);
    ASSERT_NE(buf.ptr, nullptr);
    std::memset(buf.ptr, fill, sz);
    DWORD written = 0;
    ASSERT_NE(::WriteFile(h.get(), buf.ptr, sz, &written, nullptr), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(written, sz);
    expected.insert(expected.end(), sz, fill);
  }
  h.reset();

  std::vector<uint8_t> actual;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\align.bin", &actual));
  EXPECT_EQ(actual, expected);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  std::lock_guard<std::mutex> lock(probe->mu);
  for (DWORD sz : sizes) {
    SCOPED_TRACE(sz);
    size_t matches = 0;
    for (const auto &[seen_sz, addr] : probe->samples) {
      if (seen_sz == sz) {
        ++matches;
        EXPECT_EQ(addr % 64u, 0u) << "addr=0x" << std::hex << addr;
      }
    }
    EXPECT_GE(matches, 1u);
  }
}

// Verifies DOKAN_IO_BATCH 64-byte alignment delivers 64-byte-aligned WriteFile
// callback buffers for frame-0 inline writes (4 KiB), pooled staged writes
// (64 KiB), and non-pooled heap staged writes (256 KiB), including staged
// writes when DOKAN_OPTION_ALLOW_IPC_BATCHING is enabled.
TEST(IoctlSecurityAndBoundsSuite,
     WriteCallbackBufferIs64ByteAlignedForInlineAndStagedWrites) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  // SingleThread disables IPC batching so the 4 KiB inline write is always
  // frame 0 of DOKAN_IO_BATCH (offset 64 + 128 = 192, 192 % 64 == 0).
  constexpr std::array<DWORD, 3> kAllSizes = {4096u, 65536u, 262144u};
  ASSERT_NO_FATAL_FAILURE(RunWriteAlignmentCheck(
      /*single_thread=*/true, /*extra_options=*/0u, kAllSizes, timeout_ms));

  // Staged FSCTL_EVENT_WRITE payloads always occupy frame 0 of their own
  // DOKAN_IO_BATCH, even when IPC batching is enabled.
  constexpr std::array<DWORD, 2> kStagedSizes = {65536u, 262144u};
  ASSERT_NO_FATAL_FAILURE(RunWriteAlignmentCheck(
      /*single_thread=*/false, DOKAN_OPTION_ALLOW_IPC_BATCHING, kStagedSizes,
      timeout_ms));
}

struct ArmTestAbortGuard {
  RawSessionStopGuard *stop_guard = nullptr;
  bool armed = true;
  ~ArmTestAbortGuard() {
    if (armed && stop_guard != nullptr) {
      stop_guard->ReleaseNow();
    }
  }
};

void OpenRawHandleForArmTest(HANDLE disk, RawSessionStopGuard *stop_guard,
                             const std::wstring &nt_path,
                             std::wstring_view suffix, ACCESS_MASK access,
                             bool is_dir, ULONG64 ctx, DWORD timeout_ms,
                             fstest::core::UniqueHandle *out) {
  auto opened = std::make_shared<fstest::core::UniqueHandle>();
  auto status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
  const ULONG opts = (is_dir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
                     FILE_SYNCHRONOUS_IO_NONALERT;
  ScopedWorker worker(timeout_ms);
  ArmTestAbortGuard abort_guard{stop_guard};
  ASSERT_TRUE(worker.Start([nt_path, access, opts, opened, status] {
    auto r = OpenNtObject(nt_path, access, kShareAll, opts);
    status->store(r.status, std::memory_order_release);
    if (r.ok()) {
      *opened = std::move(*r.value);
    }
  }));
  CapturedEvent ev{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [suffix](const EVENT_CONTEXT *c, ULONG len) {
        return c->MajorFunction == kIrpMjCreate &&
               CreateEventMatchesSuffix(c, len, suffix);
      },
      &ev, &trace))
      << trace;
  EVENT_INFORMATION reply =
      MakeSimpleReply(ev.serial, STATUS_SUCCESS, ctx, kFileOpened);
  if (is_dir) {
    reply.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
  }
  ASSERT_EQ(SendCreateReplyNoPull(disk, reply, timeout_ms).status,
            STATUS_SUCCESS);
  ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
  abort_guard.armed = false;
  ASSERT_EQ(status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(status->load(std::memory_order_acquire));
  ASSERT_TRUE(opened->valid());
  *out = std::move(*opened);
}

void ExerciseReadArmValidation(HANDLE disk, RawSessionStopGuard *stop_guard,
                               HANDLE file_h, ULONG64 ctx, DWORD timeout_ms) {
  const auto read_fn = fstest::core::Ntdll().NtReadFile;
  ASSERT_NE(read_fn, nullptr);
  struct ReadCase {
    const char *name;
    NTSTATUS reply_status;
    ULONG flags;
    ULONG direct_len;
    NTSTATUS expected;
    ULONG expected_info;
  };
  constexpr ReadCase kCases[] = {
      {"ok_flags_1", STATUS_SUCCESS, 1u, 0u, STATUS_INVALID_PARAMETER, 0u},
      {"ok_direct_4", STATUS_SUCCESS, 0u, 4u, STATUS_INVALID_PARAMETER, 0u},
      {"ok_both_high", STATUS_SUCCESS, 0x80000000u, 0xFFFFFFFFu,
       STATUS_INVALID_PARAMETER, 0u},
      {"eof_flags_1", STATUS_END_OF_FILE, 1u, 0u, STATUS_INVALID_PARAMETER, 0u},
      {"err_direct_1", STATUS_IO_DEVICE_ERROR, 0u, 1u, STATUS_INVALID_PARAMETER,
       0u},
      {"ok_zero_arm", STATUS_SUCCESS, 0u, 0u, STATUS_SUCCESS, 4u},
  };
  constexpr uint8_t kSentinel = 0xA5u;
  constexpr uint8_t kFill = 0x5Au;
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    auto buf = std::make_shared<std::array<uint8_t, 16>>();
    buf->fill(kSentinel);
    auto st = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
    auto info = std::make_shared<std::atomic<ULONG_PTR>>(0u);
    ScopedWorker worker(timeout_ms);
    ArmTestAbortGuard abort_guard{stop_guard};
    ASSERT_TRUE(worker.Start([read_fn, file_h, buf, st, info] {
      fstest::nt::IoStatusBlock iosb{};
      LARGE_INTEGER off{};
      const NTSTATUS r =
          read_fn(file_h, nullptr, nullptr, nullptr, &iosb, buf->data(),
                  static_cast<ULONG>(buf->size()), &off, nullptr);
      st->store(r, std::memory_order_release);
      info->store(iosb.information, std::memory_order_release);
    }));
    CapturedEvent ev{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        disk, timeout_ms,
        [ctx](const EVENT_CONTEXT *c, ULONG) {
          return c->MajorFunction == kIrpMjRead && c->Context == ctx;
        },
        &ev));
    EVENT_INFORMATION reply =
        MakeSimpleReply(ev.serial, tc.reply_status, /*context=*/0u);
    reply.BufferLength = 4u;
    std::memset(reply.Buffer, kFill, 4u);
    reply.Operation.Read.Flags = tc.flags;
    reply.Operation.Read.DirectLength = tc.direct_len;
    ASSERT_EQ(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                               static_cast<ULONG>(sizeof(reply)), nullptr, 0,
                               timeout_ms)
                  .status,
              STATUS_SUCCESS);
    ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
    abort_guard.armed = false;
    EXPECT_EQ(st->load(std::memory_order_acquire), tc.expected)
        << fstest::core::FormatNtStatus(st->load(std::memory_order_acquire));
    EXPECT_EQ(info->load(std::memory_order_acquire),
              static_cast<ULONG_PTR>(tc.expected_info));
    if (tc.expected_info == 0u) {
      EXPECT_TRUE(AllBytesEqual(buf->data(), 0u, buf->size(), kSentinel));
    } else {
      EXPECT_TRUE(AllBytesEqual(buf->data(), 0u, 4u, kFill));
      EXPECT_TRUE(AllBytesEqual(buf->data(), 4u, buf->size(), kSentinel));
    }
  }
}

void ExerciseWriteInlineBufferValidation(HANDLE disk,
                                         RawSessionStopGuard *stop_guard,
                                         HANDLE file_h, ULONG64 ctx,
                                         DWORD timeout_ms) {
  const auto write_fn = fstest::core::Ntdll().NtWriteFile;
  ASSERT_NE(write_fn, nullptr);
  struct WriteCase {
    const char *name;
    NTSTATUS reply_status;
    ULONG buf_len;
    ULONG bytes_written;
    NTSTATUS expected;
    ULONG expected_info;
  };
  constexpr WriteCase kCases[] = {
      {"ok_inbounds_buflen_4", STATUS_SUCCESS, 4u, 4u, STATUS_INVALID_PARAMETER,
       0u},
      {"err_inbounds_buflen_4", STATUS_DISK_FULL, 4u, 0u,
       STATUS_INVALID_PARAMETER, 0u},
      {"ok_zero_buflen", STATUS_SUCCESS, 0u, 4u, STATUS_SUCCESS, 4u},
  };
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    auto st = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
    auto info = std::make_shared<std::atomic<ULONG_PTR>>(0u);
    ScopedWorker worker(timeout_ms);
    ArmTestAbortGuard abort_guard{stop_guard};
    ASSERT_TRUE(worker.Start([write_fn, file_h, st, info] {
      std::array<uint8_t, 8> data{};
      data.fill(0x42u);
      fstest::nt::IoStatusBlock iosb{};
      LARGE_INTEGER off{};
      const NTSTATUS r =
          write_fn(file_h, nullptr, nullptr, nullptr, &iosb, data.data(),
                   static_cast<ULONG>(data.size()), &off, nullptr);
      st->store(r, std::memory_order_release);
      info->store(iosb.information, std::memory_order_release);
    }));
    CapturedEvent ev{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        disk, timeout_ms,
        [ctx](const EVENT_CONTEXT *c, ULONG) {
          return c->MajorFunction == kIrpMjWrite && c->Context == ctx;
        },
        &ev));
    EVENT_INFORMATION reply =
        MakeSimpleReply(ev.serial, tc.reply_status, /*context=*/0u);
    reply.BufferLength = tc.buf_len;
    reply.Operation.Write.BytesWritten = tc.bytes_written;
    if (tc.bytes_written > 0u) {
      reply.Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
      reply.Operation.Write.EndOffset.QuadPart =
          static_cast<LONGLONG>(tc.bytes_written);
    }
    ASSERT_EQ(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                               static_cast<ULONG>(sizeof(reply)), nullptr, 0,
                               timeout_ms)
                  .status,
              STATUS_SUCCESS);
    ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
    abort_guard.armed = false;
    EXPECT_EQ(st->load(std::memory_order_acquire), tc.expected)
        << fstest::core::FormatNtStatus(st->load(std::memory_order_acquire));
    EXPECT_EQ(info->load(std::memory_order_acquire),
              static_cast<ULONG_PTR>(tc.expected_info));
  }
}

void ExerciseDirectoryReserved0Validation(HANDLE disk,
                                          RawSessionStopGuard *stop_guard,
                                          HANDLE dir_h, ULONG64 ctx,
                                          DWORD timeout_ms) {
  const auto qdir_fn = fstest::core::Ntdll().NtQueryDirectoryFile;
  ASSERT_NE(qdir_fn, nullptr);
  constexpr ULONG kBufOff =
      static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer));
  constexpr ULONG kEntryLen = static_cast<ULONG>(
      offsetof(fstest::nt::FileNamesInfo, file_name) + sizeof(WCHAR));
  fstest::nt::FileNamesInfo entry{};
  entry.next_entry_offset = 0u;
  entry.file_index = 0u;
  entry.file_name_length = static_cast<ULONG>(sizeof(WCHAR));
  entry.file_name[0] = L'a';

  struct DirCase {
    const char *name;
    NTSTATUS reply_status;
    bool with_entry;
    ULONG reserved0;
    NTSTATUS expected;
    ULONG expected_info;
  };
  constexpr DirCase kCases[] = {
      {"no_more_reserved_1", STATUS_NO_MORE_FILES, false, 1u,
       STATUS_INVALID_PARAMETER, 0u},
      {"no_more_reserved_high", STATUS_NO_MORE_FILES, false, 0x80000000u,
       STATUS_INVALID_PARAMETER, 0u},
      {"success_reserved_high", STATUS_SUCCESS, true, 0x80000000u,
       STATUS_INVALID_PARAMETER, 0u},
      {"success_reserved_0", STATUS_SUCCESS, true, 0u, STATUS_SUCCESS,
       kEntryLen},
      {"no_more_reserved_0", STATUS_NO_MORE_FILES, false, 0u,
       STATUS_NO_MORE_FILES, 0u},
  };
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    auto st = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
    auto info = std::make_shared<std::atomic<ULONG_PTR>>(0u);
    ScopedWorker worker(timeout_ms);
    ArmTestAbortGuard abort_guard{stop_guard};
    ASSERT_TRUE(worker.Start([qdir_fn, dir_h, st, info] {
      std::vector<uint64_t> words(64u, 0u);
      fstest::nt::IoStatusBlock iosb{};
      const NTSTATUS r =
          qdir_fn(dir_h, nullptr, nullptr, nullptr, &iosb, words.data(),
                  static_cast<ULONG>(words.size() * sizeof(uint64_t)),
                  fstest::nt::FileInfoClass::FileNamesInformation, FALSE,
                  nullptr, TRUE);
      st->store(r, std::memory_order_release);
      info->store(iosb.information, std::memory_order_release);
    }));
    CapturedEvent ev{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        disk, timeout_ms,
        [ctx](const EVENT_CONTEXT *c, ULONG) {
          return c->MajorFunction == kIrpMjDirectoryControl &&
                 c->Context == ctx;
        },
        &ev));
    const ULONG payload_len = tc.with_entry ? kEntryLen : 0u;
    const ULONG frame_len = kBufOff + payload_len;
    const ULONG alloc_len = (frame_len + 7u) & ~7u;
    std::vector<uint64_t> reply_words(alloc_len / sizeof(uint64_t), 0u);
    auto *reply_raw = reinterpret_cast<uint8_t *>(reply_words.data());
    EVENT_INFORMATION hdr =
        MakeSimpleReply(ev.serial, tc.reply_status, /*context=*/0u);
    hdr.Length = frame_len;
    hdr.BufferLength = payload_len;
    hdr.Operation.Directory.Reserved0 = tc.reserved0;
    std::memcpy(reply_raw, &hdr, kBufOff);
    if (tc.with_entry) {
      std::memcpy(reply_raw + kBufOff, &entry, kEntryLen);
    }
    ASSERT_EQ(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply_raw,
                               frame_len, nullptr, 0, timeout_ms)
                  .status,
              STATUS_SUCCESS);
    ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
    abort_guard.armed = false;
    EXPECT_EQ(st->load(std::memory_order_acquire), tc.expected)
        << fstest::core::FormatNtStatus(st->load(std::memory_order_acquire));
    EXPECT_EQ(info->load(std::memory_order_acquire),
              static_cast<ULONG_PTR>(tc.expected_info));
  }
}

TEST(IoctlSecurityAndBoundsSuite,
     ReplyArmsRejectReadReservedDirReservedAndWriteInlineBuffer) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0u,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_EQ(ArmRawSession(session.disk_handle(), timeout_ms).status,
            STATUS_SUCCESS);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  constexpr ULONG64 kFileCtx = 0x301u;
  constexpr ULONG64 kDirCtx = 0x302u;
  fstest::core::UniqueHandle file_h;
  fstest::core::UniqueHandle dir_h;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleForArmTest(
        session.disk_handle(), &stop_guard, prefix + L"arm_file.bin",
        L"\\arm_file.bin",
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        /*is_dir=*/false, kFileCtx, timeout_ms, &file_h));
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleForArmTest(
        session.disk_handle(), &stop_guard, prefix + L"arm_dir", L"\\arm_dir",
        FILE_LIST_DIRECTORY | SYNCHRONIZE, /*is_dir=*/true, kDirCtx, timeout_ms,
        &dir_h));

    ASSERT_NO_FATAL_FAILURE(ExerciseReadArmValidation(session.disk_handle(),
                                                      &stop_guard, file_h.get(),
                                                      kFileCtx, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExerciseWriteInlineBufferValidation(
        session.disk_handle(), &stop_guard, file_h.get(), kFileCtx,
        timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExerciseDirectoryReserved0Validation(
        session.disk_handle(), &stop_guard, dir_h.get(), kDirCtx, timeout_ms));

    stop_guard.ReleaseNow();
  }
  dir_h.reset();
  file_h.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void RunOobReplyBufferLengthCase(bool is_write, DWORD timeout_ms) {
  SCOPED_TRACE(is_write ? "irp_mj_write" : "irp_mj_query_security_overflow");
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtWriteFile, nullptr);
  ASSERT_NE(ntdll.NtQuerySecurityObject, nullptr);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_EQ(ArmRawSession(session.disk_handle(), timeout_ms).status,
            STATUS_SUCCESS);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  constexpr ULONG64 kCtx = 0x401u;
  fstest::core::UniqueHandle target_h;
  auto w0_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto w1_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto w0_handle = std::make_shared<fstest::core::UniqueHandle>();
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleForArmTest(
        session.disk_handle(), &stop_guard, prefix + L"oob_target.bin",
        L"\\oob_target.bin", FILE_WRITE_DATA | READ_CONTROL | SYNCHRONIZE,
        /*is_dir=*/false, kCtx, timeout_ms, &target_h));

    ScopedWorker w0(timeout_ms);
    ScopedWorker w1(timeout_ms);
    ArmTestAbortGuard abort_guard{&stop_guard};
    const std::wstring frame0_path = prefix + L"oob_frame0.bin";
    ASSERT_TRUE(w0.Start([frame0_path, w0_status, w0_handle] {
      auto r = OpenNtObject(frame0_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      w0_status->store(r.status, std::memory_order_release);
      if (r.ok()) {
        *w0_handle = std::move(*r.value);
      }
    }));
    CapturedEvent ev0{};
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [](const EVENT_CONTEXT *c, ULONG len) {
          return c->MajorFunction == kIrpMjCreate &&
                 CreateEventMatchesSuffix(c, len, L"\\oob_frame0.bin");
        },
        &ev0));

    const HANDLE raw_target = target_h.get();
    const auto write_fn = ntdll.NtWriteFile;
    const auto qsec_fn = ntdll.NtQuerySecurityObject;
    ASSERT_TRUE(w1.Start([is_write, raw_target, write_fn, qsec_fn, w1_status] {
      if (is_write) {
        std::array<uint8_t, 16> data{};
        fstest::nt::IoStatusBlock iosb{};
        LARGE_INTEGER off{};
        w1_status->store(
            write_fn(raw_target, nullptr, nullptr, nullptr, &iosb, data.data(),
                     static_cast<ULONG>(data.size()), &off, nullptr),
            std::memory_order_release);
      } else {
        ULONG needed = 0u;
        w1_status->store(qsec_fn(raw_target, OWNER_SECURITY_INFORMATION,
                                 nullptr, 0u, &needed),
                         std::memory_order_release);
      }
    }));
    CapturedEvent ev1{};
    const UCHAR expected_mj = is_write ? kIrpMjWrite : kIrpMjQuerySecurity;
    ASSERT_TRUE(PullUntilMatchingEvent(
        session.disk_handle(), timeout_ms,
        [expected_mj](const EVENT_CONTEXT *c, ULONG) {
          return c->MajorFunction == expected_mj && c->Context == kCtx;
        },
        &ev1));
    ASSERT_LT(ev0.serial, ev1.serial);

    // Frame 1 reports BufferLength > 136 - 128 (8) on a matched IRP_MJ_WRITE or
    // IRP_MJ_QUERY_SECURITY (STATUS_BUFFER_OVERFLOW); ValidateReplyBatch must
    // reject the whole batch pre-lock before detaching frame 0 or frame 1.
    std::array<EVENT_INFORMATION, 2> batch = {{
        MakeSimpleReply(ev0.serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                        /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
        MakeSimpleReply(ev1.serial,
                        is_write ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW,
                        /*context=*/0u),
    }};
    batch[1].BufferLength = is_write ? 16u : 128u;
    const FsctlOutcome res = SendFsctlBounded(
        session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, batch.data(),
        static_cast<ULONG>(sizeof(batch)), nullptr, 0, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);

    stop_guard.ReleaseNow();
    abort_guard.armed = false;
    ASSERT_TRUE(w0.Join(timeout_ms));
    ASSERT_TRUE(w1.Join(timeout_ms));
  }
  w0_handle->reset();
  target_h.reset();
  EXPECT_EQ(w0_status->load(std::memory_order_acquire), STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(
             w0_status->load(std::memory_order_acquire));
  EXPECT_EQ(w1_status->load(std::memory_order_acquire), STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(
             w1_status->load(std::memory_order_acquire));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     WriteAndQuerySecurityRejectOutOfBoundsBufferLengthPreLock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(
      RunOobReplyBufferLengthCase(/*is_write=*/true, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunOobReplyBufferLengthCase(/*is_write=*/false, timeout_ms));
}

void ExpectOrphanCreateFrame(const uint8_t *raw, ULONG expected_mount_id,
                             ULONG64 expected_orig_serial, ULONG64 expected_ctx,
                             NTSTATUS expected_reason) {
  EVENT_CONTEXT actual{};
  std::memcpy(&actual, raw, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(actual.Length, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(actual.HeaderSize,
            static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE));
  EXPECT_EQ(actual.MountId, expected_mount_id);
  EXPECT_EQ(actual.SerialNumber, 0u);
  EXPECT_EQ(actual.MajorFunction, static_cast<UCHAR>(DOKAN_IRP_ORPHAN_CREATE));
  EXPECT_EQ(actual.Context, expected_ctx);
  EXPECT_EQ(actual.Operation.OrphanCreate.OriginalSerialNumber,
            expected_orig_serial);
  EXPECT_EQ(actual.Operation.OrphanCreate.Reason, expected_reason)
      << fstest::core::FormatNtStatus(actual.Operation.OrphanCreate.Reason);
  EXPECT_EQ(actual.Operation.OrphanCreate.Reserved0, 0u);

  EVENT_CONTEXT expected{};
  expected.Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  expected.MountId = expected_mount_id;
  expected.MajorFunction = DOKAN_IRP_ORPHAN_CREATE;
  expected.HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  expected.Context = expected_ctx;
  expected.Operation.OrphanCreate.OriginalSerialNumber = expected_orig_serial;
  expected.Operation.OrphanCreate.Reason = expected_reason;
  EXPECT_EQ(std::memcmp(raw, &expected, DOKAN_EVENT_CONTEXT_V3_0_SIZE), 0)
      << "Unexpected non-zero byte in 128-byte DOKAN_IRP_ORPHAN_CREATE frame";
}

bool MatchesRawCreateEvent(const EVENT_CONTEXT *c, ULONG len, ULONG self_pid,
                           std::wstring_view suffix, ACCESS_MASK access,
                           ULONG create_options, ULONG required_opt_mask) {
  if (c->MajorFunction != kIrpMjCreate || c->ProcessId != self_pid) {
    return false;
  }
  // Skip synchronous same-PID PreCreate minifilter metadata probes (such as
  // fileinfo.sys / WdFilter carrying FILE_COMPLETE_IF_OPLOCKED or
  // FILE_OPEN_FOR_BACKUP_INTENT) unless the caller requested those flags.
  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  const ULONG excluded_opts = kFilterProbeOpts & ~create_options;
  const ULONG got_opts = c->Operation.Create.CreateOptions;
  const ACCESS_MASK got_access =
      c->Operation.Create.SecurityContext.DesiredAccess;
  return (got_access & access) == access &&
         (got_opts & required_opt_mask) == required_opt_mask &&
         (got_opts & excluded_opts) == 0u &&
         CreateEventMatchesSuffix(c, len, suffix);
}

void OpenRawHandleWithOptions(HANDLE disk, RawSessionStopGuard *stop_guard,
                              const std::wstring &nt_path,
                              std::wstring_view suffix, ACCESS_MASK access,
                              ULONG create_options, ULONG required_opt_mask,
                              ULONG64 ctx, DWORD timeout_ms,
                              fstest::core::UniqueHandle *out) {
  const ULONG self_pid = ::GetCurrentProcessId();
  auto opened = std::make_shared<fstest::core::UniqueHandle>();
  auto status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
  ScopedWorker worker(timeout_ms);
  ArmTestAbortGuard abort_guard{stop_guard};
  ASSERT_TRUE(worker.Start([nt_path, access, create_options, opened, status] {
    auto r = OpenNtObject(nt_path, access, kShareAll, create_options);
    status->store(r.status, std::memory_order_release);
    if (r.ok()) {
      *opened = std::move(*r.value);
    }
  }));
  CapturedEvent ev{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [suffix, self_pid, access, create_options, required_opt_mask](
          const EVENT_CONTEXT *c, ULONG len) {
        return MatchesRawCreateEvent(c, len, self_pid, suffix, access,
                                     create_options, required_opt_mask);
      },
      &ev, &trace))
      << trace;
  const EVENT_INFORMATION reply =
      MakeSimpleReply(ev.serial, STATUS_SUCCESS, ctx, kFileOpened);
  const FsctlOutcome ack = SendCreateReplyNoPull(disk, reply, timeout_ms);
  ASSERT_EQ(ack.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ack.status);
  EXPECT_EQ(ack.information, 0u);
  ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
  abort_guard.armed = false;
  ASSERT_EQ(status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(status->load(std::memory_order_acquire));
  ASSERT_TRUE(opened->valid());
  *out = std::move(*opened);
}

void VerifyUnmatchedAndSpoofedOrphanReplies(HANDLE disk, ULONG mount_id,
                                            DWORD timeout_ms) {
  constexpr ULONG kFrame = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;

  // Batched NO_PULL (C = 3, exact 3 * 128 B out): Context == 0, non-zero
  // Context, and STATUS_PENDING (Reason == STATUS_INVALID_PARAMETER).
  constexpr ULONG64 kS0 = 0x200000001ULL;
  constexpr ULONG64 kS1 = 0x200000002ULL;
  constexpr ULONG64 kS2 = 0x200000003ULL;
  constexpr ULONG64 kCtx1 = 0xCAFEBABE12345678ULL;
  constexpr ULONG64 kCtx2 = 0x55ULL;
  std::array<EVENT_INFORMATION, 3> batch = {{
      MakeSimpleReply(kS0, STATUS_SUCCESS, /*context=*/0u, kFileOpened,
                      DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL),
      MakeSimpleReply(kS1, STATUS_SUCCESS, kCtx1, kFileOpened,
                      DOKAN_EVENT_INFO_CREATE_REPLY),
      MakeSimpleReply(kS2, STATUS_PENDING, kCtx2, kFileOpened,
                      DOKAN_EVENT_INFO_CREATE_REPLY),
  }};
  std::vector<uint8_t> out(3u * kFrame, kRejectPoisonByte);
  const FsctlOutcome res =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, batch.data(),
                       static_cast<ULONG>(sizeof(batch)), out.data(),
                       static_cast<ULONG>(out.size()), timeout_ms);
  ASSERT_FALSE(res.timed_out);
  ASSERT_EQ(res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(res.status);
  ASSERT_EQ(res.information, 3u * kFrame);
  ExpectOrphanCreateFrame(out.data(), mount_id, kS0, 0u, STATUS_CANCELLED);
  ExpectOrphanCreateFrame(out.data() + kFrame, mount_id, kS1, kCtx1,
                          STATUS_CANCELLED);
  ExpectOrphanCreateFrame(out.data() + 2u * kFrame, mount_id, kS2, kCtx2,
                          STATUS_INVALID_PARAMETER);

  // Failed CREATE_REPLY with Context == 0 succeeds with outLen == 0 and no
  // 0x21.
  const EVENT_INFORMATION failed = MakeSimpleReply(
      0x200000010ULL, STATUS_OBJECT_NAME_NOT_FOUND, /*context=*/0u,
      /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY);
  const FsctlOutcome fail_res = SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, &failed,
      static_cast<ULONG>(sizeof(failed)), nullptr, 0u, timeout_ms);
  EXPECT_FALSE(fail_res.timed_out);
  EXPECT_EQ(fail_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(fail_res.status);
  EXPECT_EQ(fail_res.information, 0u);

  // Unaligned 131 B orphan frame 0 (padded to 136 B) + exact 128 B orphan frame
  // 1 rewrites both 0x21 frames in place without misaligning.
  constexpr ULONG kUnaligned = kHdr + 3u;
  constexpr ULONG kStride = (kUnaligned + 7u) & ~7u;
  std::vector<uint8_t> unaligned(kStride + kHdr, 0u);
  EVENT_INFORMATION f0 = MakeSimpleReply(
      0x200000020ULL, STATUS_SUCCESS, /*context=*/0u, kFileOpened,
      DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL);
  f0.Length = kUnaligned;
  f0.BufferLength = 3u;
  std::memcpy(unaligned.data(), &f0, kHdr);
  unaligned[kHdr] = 0xAAu;
  unaligned[kHdr + 1u] = 0xBBu;
  unaligned[kHdr + 2u] = 0xCCu;
  EVENT_INFORMATION f1 =
      MakeSimpleReply(0x200000021ULL, STATUS_SUCCESS, 0x77ULL, kFileOpened,
                      DOKAN_EVENT_INFO_CREATE_REPLY);
  f1.Length = kHdr;
  std::memcpy(unaligned.data() + kStride, &f1, kHdr);
  std::vector<uint8_t> out2(2u * kFrame, kRejectPoisonByte);
  const FsctlOutcome u_res =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, unaligned.data(),
                       static_cast<ULONG>(unaligned.size()), out2.data(),
                       static_cast<ULONG>(out2.size()), timeout_ms);
  ASSERT_FALSE(u_res.timed_out);
  ASSERT_EQ(u_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(u_res.status);
  ASSERT_EQ(u_res.information, 2u * kFrame);
  ExpectOrphanCreateFrame(out2.data(), mount_id, 0x200000020ULL, 0u,
                          STATUS_CANCELLED);
  ExpectOrphanCreateFrame(out2.data() + kFrame, mount_id, 0x200000021ULL,
                          0x77ULL, STATUS_CANCELLED);

  // Spoofed in-place orphan markers (Reserved0 / Reserved[0]) on CREATE_REPLY
  // are rejected on frame 0 without modifying output or unmounting.
  for (const bool spoof_reserved0 : {true, false}) {
    EVENT_INFORMATION spoof = MakeSimpleReply(
        0x200000030ULL, STATUS_SUCCESS, 0x88ULL, kFileOpened,
        DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL);
    if (spoof_reserved0) {
      spoof.Reserved0 = 1u;
    } else {
      spoof.Reserved[0] = static_cast<ULONG>(STATUS_CANCELLED);
    }
    std::vector<uint8_t> spoof_out(kFrame, kRejectPoisonByte);
    const FsctlOutcome s_res =
        SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &spoof,
                         static_cast<ULONG>(sizeof(spoof)), spoof_out.data(),
                         kFrame, timeout_ms);
    EXPECT_FALSE(s_res.timed_out);
    EXPECT_EQ(s_res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(s_res.status);
    EXPECT_EQ(s_res.information, 0u);
    EXPECT_TRUE(AllBytesEqual(spoof_out.data(), 0, spoof_out.size(),
                              kRejectPoisonByte));
  }
}

void VerifyNoPullSkipNotifyAndUnalignedRead(HANDLE disk, ULONG mount_id,
                                            HANDLE async_read_h,
                                            ULONG64 read_ctx,
                                            DWORD timeout_ms) {
  constexpr ULONG kFrame = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;

  // Issue an overlapped ReadFile: DokanDispatchRead queues IRP_MJ_READ onto
  // NotifyEvent synchronously before returning ERROR_IO_PENDING.
  AsyncRequestGuard read_guard;
  read_guard.handle = async_read_h;
  read_guard.req = std::make_unique<AsyncRequest>(64u, 0u);
  ASSERT_TRUE(read_guard.req->valid());
  std::memset(read_guard.req->buf.ptr, kRejectPoisonByte, 16u);
  ASSERT_EQ(::ReadFile(async_read_h, read_guard.req->buf.ptr, 16u, nullptr,
                       &read_guard.req->ov),
            FALSE);
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  read_guard.req->pending = true;

  // NO_PULL with K == 0 and a 32 KiB output buffer never drains NotifyEvent or
  // parks (even with PullEventTimeoutMs = 30000).
  std::vector<uint8_t> big_out(EVENT_CONTEXT_MAX_SIZE, kRejectPoisonByte);
  for (const ULONG64 serial : {0ULL, 0x300000010ULL}) {
    EVENT_INFORMATION no_pull =
        MakeSimpleReply(serial, STATUS_SUCCESS, /*context=*/0u,
                        /*create_info=*/0u, DOKAN_EVENT_INFO_NO_PULL);
    no_pull.PullEventTimeoutMs = 30000u;
    const FsctlOutcome np =
        SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &no_pull,
                         static_cast<ULONG>(sizeof(no_pull)), big_out.data(),
                         static_cast<ULONG>(big_out.size()), timeout_ms);
    EXPECT_FALSE(np.timed_out);
    EXPECT_EQ(np.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(np.status);
    EXPECT_EQ(np.information, 0u);
    EXPECT_TRUE(
        AllBytesEqual(big_out.data(), 0, big_out.size(), kRejectPoisonByte));
  }

  // K > 0 with normal 32 KiB output buffer (both blocking and NONBLOCKING)
  // skips NotifyEvent and returns only the K * 128 B orphan frame(s).
  for (const bool nonblocking : {false, true}) {
    const ULONG64 serial = nonblocking ? 0x300000012ULL : 0x300000011ULL;
    const ULONG64 ctx = nonblocking ? 0u : 0x1234ULL;
    const ULONG flags = DOKAN_EVENT_INFO_CREATE_REPLY |
                        (nonblocking ? DOKAN_EVENT_INFO_NONBLOCKING : 0u);
    const EVENT_INFORMATION orphan_rep =
        MakeSimpleReply(serial, STATUS_SUCCESS, ctx, kFileOpened, flags);
    std::fill(big_out.begin(), big_out.end(), kRejectPoisonByte);
    const FsctlOutcome o_res =
        SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &orphan_rep,
                         static_cast<ULONG>(sizeof(orphan_rep)), big_out.data(),
                         static_cast<ULONG>(big_out.size()), timeout_ms);
    ASSERT_FALSE(o_res.timed_out);
    ASSERT_EQ(o_res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(o_res.status);
    ASSERT_EQ(o_res.information, kFrame);
    ExpectOrphanCreateFrame(big_out.data(), mount_id, serial, ctx,
                            STATUS_CANCELLED);
    EXPECT_TRUE(AllBytesEqual(big_out.data(), kFrame, big_out.size(),
                              kRejectPoisonByte));
  }

  // The queued IRP_MJ_READ is still intact in NotifyEvent; pull it and complete
  // it with an unaligned 131 B reply followed by a 128 B orphaned CREATE_REPLY.
  CapturedEvent ev_read{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [read_ctx](const EVENT_CONTEXT *c, ULONG) {
        return c->MajorFunction == kIrpMjRead && c->Context == read_ctx;
      },
      &ev_read, &trace))
      << trace;

  constexpr ULONG kReadLen = kHdr + 3u;
  constexpr ULONG kReadStride = (kReadLen + 7u) & ~7u;
  constexpr uint8_t kPayload[3] = {'X', 'Y', 'Z'};
  const ULONG64 orphan_serial = ev_read.serial + 0x10000ULL;
  constexpr ULONG64 kOrphanCtx = 0x99887766ULL;
  std::vector<uint8_t> mixed(kReadStride + kHdr, 0u);
  EVENT_INFORMATION read_hdr =
      MakeSimpleReply(ev_read.serial, STATUS_SUCCESS, /*context=*/0u,
                      /*create_info=*/0u, DOKAN_EVENT_INFO_NO_PULL);
  read_hdr.Length = kReadLen;
  read_hdr.BufferLength = 3u;
  std::memcpy(mixed.data(), &read_hdr, kHdr);
  std::memcpy(mixed.data() + kHdr, kPayload, sizeof(kPayload));
  EVENT_INFORMATION orphan_hdr =
      MakeSimpleReply(orphan_serial, STATUS_SUCCESS, kOrphanCtx, kFileOpened,
                      DOKAN_EVENT_INFO_CREATE_REPLY);
  orphan_hdr.Length = kHdr;
  std::memcpy(mixed.data() + kReadStride, &orphan_hdr, kHdr);

  std::vector<uint8_t> orphan_out(kFrame, kRejectPoisonByte);
  const FsctlOutcome m_res = SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, mixed.data(),
      static_cast<ULONG>(mixed.size()), orphan_out.data(), kFrame, timeout_ms);
  ASSERT_FALSE(m_res.timed_out);
  ASSERT_EQ(m_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(m_res.status);
  ASSERT_EQ(m_res.information, kFrame);
  ExpectOrphanCreateFrame(orphan_out.data(), mount_id, orphan_serial,
                          kOrphanCtx, STATUS_CANCELLED);

  DWORD read_err = ERROR_SUCCESS;
  DWORD read_bytes = 0u;
  ASSERT_TRUE(WaitOverlappedError(async_read_h, read_guard.req.get(),
                                  timeout_ms, &read_err, &read_bytes));
  EXPECT_EQ(read_err, static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(read_err);
  ASSERT_EQ(read_bytes, 3u);
  EXPECT_EQ(std::memcmp(read_guard.req->bytes(), kPayload, sizeof(kPayload)),
            0);
}

void VerifyRejectedCreateCompletionEmitsOrphan(HANDLE disk, ULONG mount_id,
                                               RawSessionStopGuard *stop_guard,
                                               const std::wstring &prefix,
                                               std::wstring_view name,
                                               NTSTATUS reply_status,
                                               ULONG64 ctx, DWORD timeout_ms) {
  const std::wstring nt_path = prefix + std::wstring(name);
  const std::wstring suffix = L"\\" + std::wstring(name);
  const ULONG self_pid = ::GetCurrentProcessId();
  auto client_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  auto opened = std::make_shared<fstest::core::UniqueHandle>();
  ScopedWorker worker(timeout_ms);
  ArmTestAbortGuard abort_guard{stop_guard};
  constexpr ACCESS_MASK kRejectAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kRejectOpts =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  ASSERT_TRUE(worker.Start([nt_path, client_status, opened] {
    auto r = OpenNtObject(nt_path, kRejectAccess, kShareAll, kRejectOpts);
    client_status->store(r.status, std::memory_order_release);
    if (r.ok()) {
      *opened = std::move(*r.value);
    }
  }));
  CapturedEvent ev{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [&suffix, self_pid](const EVENT_CONTEXT *c, ULONG len) {
        return MatchesRawCreateEvent(c, len, self_pid, suffix, kRejectAccess,
                                     kRejectOpts, /*required_opt_mask=*/0u);
      },
      &ev, &trace))
      << trace;

  EVENT_CONTEXT orphan_out{};
  std::memset(&orphan_out, kRejectPoisonByte, sizeof(orphan_out));
  const FsctlOutcome ack = SendCreateReplyNoPull(
      disk, MakeSimpleReply(ev.serial, reply_status, ctx, kFileOpened),
      timeout_ms, &orphan_out);
  ASSERT_FALSE(ack.timed_out);
  ASSERT_EQ(ack.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ack.status);
  ASSERT_EQ(ack.information, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  ExpectOrphanCreateFrame(reinterpret_cast<const uint8_t *>(&orphan_out),
                          mount_id, ev.serial, ctx, STATUS_INVALID_PARAMETER);

  ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
  abort_guard.armed = false;
  EXPECT_FALSE(opened->valid());
  EXPECT_EQ(client_status->load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(
             client_status->load(std::memory_order_acquire));
}

void VerifyOplockBreakInProgressCreateEmitsNoOrphan(
    HANDLE disk, RawSessionStopGuard *stop_guard, const std::wstring &prefix,
    DWORD timeout_ms, fstest::core::UniqueHandle *holder_out,
    fstest::core::UniqueHandle *peer_out) {
  const std::wstring nt_path = prefix + L"oplock_orphan.bin";
  ASSERT_NO_FATAL_FAILURE(OpenRawHandleWithOptions(
      disk, stop_guard, nt_path, L"\\oplock_orphan.bin",
      FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, FILE_NON_DIRECTORY_FILE,
      /*required_opt_mask=*/0u, /*ctx=*/0x331u, timeout_ms, holder_out));

  constexpr DWORD kOplockRwh = OPLOCK_LEVEL_CACHE_READ |
                               OPLOCK_LEVEL_CACHE_WRITE |
                               OPLOCK_LEVEL_CACHE_HANDLE;
  AsyncRequestGuard break_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(holder_out->get(), kOplockRwh, &break_guard));

  const ULONG self_pid = ::GetCurrentProcessId();
  auto peer_status =
      std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
  auto peer_opened = std::make_shared<fstest::core::UniqueHandle>();
  ScopedWorker worker(timeout_ms);
  ArmTestAbortGuard abort_guard{stop_guard};
  constexpr ACCESS_MASK kPeerAccess = FILE_READ_DATA | SYNCHRONIZE;
  constexpr ULONG kPeerOpts = FILE_NON_DIRECTORY_FILE |
                              FILE_SYNCHRONOUS_IO_NONALERT |
                              fstest::nt::kFileCompleteIfOplocked;
  ASSERT_TRUE(worker.Start([nt_path, peer_status, peer_opened] {
    auto r = OpenNtObject(nt_path, kPeerAccess, kShareAll, kPeerOpts);
    peer_status->store(r.status, std::memory_order_release);
    if (r.ok()) {
      *peer_opened = std::move(*r.value);
    }
  }));
  CapturedEvent ev{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [self_pid](const EVENT_CONTEXT *c, ULONG len) {
        return MatchesRawCreateEvent(c, len, self_pid, L"\\oplock_orphan.bin",
                                     kPeerAccess, kPeerOpts,
                                     fstest::nt::kFileCompleteIfOplocked);
      },
      &ev, &trace))
      << trace;

  EVENT_CONTEXT orphan_out{};
  std::memset(&orphan_out, kRejectPoisonByte, sizeof(orphan_out));
  const FsctlOutcome ack = SendCreateReplyNoPull(
      disk, MakeSimpleReply(ev.serial, STATUS_SUCCESS, 0x332u, kFileOpened),
      timeout_ms, &orphan_out);
  ASSERT_FALSE(ack.timed_out);
  ASSERT_EQ(ack.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ack.status);
  EXPECT_EQ(ack.information, 0u);
  EXPECT_TRUE(AllBytesEqual(reinterpret_cast<const uint8_t *>(&orphan_out), 0,
                            DOKAN_EVENT_CONTEXT_V3_0_SIZE, kRejectPoisonByte));

  ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
  abort_guard.armed = false;
  break_guard.CancelAndDrain();
  EXPECT_EQ(peer_status->load(std::memory_order_acquire),
            fstest::nt::kStatusOplockBreakInProgress)
      << fstest::core::FormatNtStatus(
             peer_status->load(std::memory_order_acquire));
  ASSERT_TRUE(peer_opened->valid());
  *peer_out = std::move(*peer_opened);
}

TEST(IoctlSecurityAndBoundsSuite, OrphanCreateInlineEmissionAndNoPullContract) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const HANDLE disk = session.disk_handle();
  const ULONG mount_id = session.info().mount_id;
  ASSERT_EQ(ArmRawSession(disk, timeout_ms).status, STATUS_SUCCESS);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  fstest::core::UniqueHandle async_read_h;
  fstest::core::UniqueHandle oplock_holder;
  fstest::core::UniqueHandle oplock_peer;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(
        VerifyUnmatchedAndSpoofedOrphanReplies(disk, mount_id, timeout_ms));

    constexpr ULONG64 kReadCtx = 0x310u;
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleWithOptions(
        disk, &stop_guard, prefix + L"unaligned_read.bin",
        L"\\unaligned_read.bin", FILE_READ_DATA | SYNCHRONIZE,
        FILE_NON_DIRECTORY_FILE, /*required_opt_mask=*/0u, kReadCtx, timeout_ms,
        &async_read_h));
    ASSERT_NO_FATAL_FAILURE(VerifyNoPullSkipNotifyAndUnalignedRead(
        disk, mount_id, async_read_h.get(), kReadCtx, timeout_ms));

    ASSERT_NO_FATAL_FAILURE(VerifyRejectedCreateCompletionEmitsOrphan(
        disk, mount_id, &stop_guard, prefix, L"reject_reparse.bin",
        STATUS_REPARSE, 0x111ULL, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(VerifyRejectedCreateCompletionEmitsOrphan(
        disk, mount_id, &stop_guard, prefix, L"reject_pending.bin",
        STATUS_PENDING, 0x222ULL, timeout_ms));

    ASSERT_NO_FATAL_FAILURE(VerifyOplockBreakInProgressCreateEmitsNoOrphan(
        disk, &stop_guard, prefix, timeout_ms, &oplock_holder, &oplock_peer));
    stop_guard.ReleaseNow();
  }
  oplock_peer.reset();
  oplock_holder.reset();
  async_read_h.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     OrphanCreateOutputBufferSizingRejectsBeforeApplying) {
  constexpr ULONG kFrame = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr ULONG kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
  constexpr size_t kLargeC = (EVENT_CONTEXT_MAX_SIZE / kFrame) + 1u;
  static_assert(kLargeC == 257u);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const HANDLE disk = session.disk_handle();
  const ULONG mount_id = session.info().mount_id;
  ASSERT_EQ(ArmRawSession(disk, timeout_ms).status, STATUS_SUCCESS);

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\size_gate.bin";
  const ULONG self_pid = ::GetCurrentProcessId();
  auto opened = std::make_shared<fstest::core::UniqueHandle>();
  auto open_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ScopedWorker worker(timeout_ms);
    ArmTestAbortGuard abort_guard{&stop_guard};
    constexpr ACCESS_MASK kGateAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    constexpr ULONG kGateOpts =
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
    ASSERT_TRUE(worker.Start([target, opened, open_status] {
      auto r = OpenNtObject(target, kGateAccess, kShareAll, kGateOpts);
      open_status->store(r.status, std::memory_order_release);
      if (r.ok()) {
        *opened = std::move(*r.value);
      }
    }));
    CapturedEvent ev0{};
    std::string trace;
    ASSERT_TRUE(PullUntilMatchingEvent(
        disk, timeout_ms,
        [self_pid](const EVENT_CONTEXT *c, ULONG len) {
          return MatchesRawCreateEvent(c, len, self_pid, L"\\size_gate.bin",
                                       kGateAccess, kGateOpts,
                                       /*required_opt_mask=*/0u);
        },
        &ev0, &trace))
        << trace;

    // C = 1 with outLen == 0 (blocking, NONBLOCKING, NO_PULL, and
    // STATUS_PENDING with Context == 0) must all fail STATUS_BUFFER_TOO_SMALL.
    for (const ULONG extra : {ULONG{0u}, ULONG{DOKAN_EVENT_INFO_NONBLOCKING},
                              ULONG{DOKAN_EVENT_INFO_NO_PULL}}) {
      const EVENT_INFORMATION rep =
          MakeSimpleReply(ev0.serial, STATUS_SUCCESS, /*context=*/0u,
                          kFileOpened, DOKAN_EVENT_INFO_CREATE_REPLY | extra);
      const FsctlOutcome r = SendFsctlBounded(
          disk, FSCTL_EVENT_PROCESS_N_PULL, &rep,
          static_cast<ULONG>(sizeof(rep)), nullptr, 0u, timeout_ms);
      EXPECT_FALSE(r.timed_out);
      EXPECT_EQ(r.status, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(r.status);
      EXPECT_EQ(r.information, 0u);
    }
    {
      const EVENT_INFORMATION pending_rep = MakeSimpleReply(
          ev0.serial, STATUS_PENDING, /*context=*/0u, kFileOpened,
          DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL);
      const FsctlOutcome r = SendFsctlBounded(
          disk, FSCTL_EVENT_PROCESS_N_PULL, &pending_rep,
          static_cast<ULONG>(sizeof(pending_rep)), nullptr, 0u, timeout_ms);
      EXPECT_EQ(r.status, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(r.status);
      EXPECT_EQ(r.information, 0u);
    }

    // C = 1 (outLen = 127) and C = 2 (outLen = 255) with NO_PULL.
    for (const size_t c : {size_t{1u}, size_t{2u}}) {
      std::vector<EVENT_INFORMATION> reps;
      reps.push_back(MakeSimpleReply(
          ev0.serial, STATUS_SUCCESS, 1u, kFileOpened,
          DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL));
      if (c == 2u) {
        reps.push_back(MakeSimpleReply(ev0.serial + 0x10000ULL, STATUS_SUCCESS,
                                       0u, kFileOpened,
                                       DOKAN_EVENT_INFO_CREATE_REPLY));
      }
      std::vector<uint8_t> short_out(c * kFrame - 1u, kRejectPoisonByte);
      const FsctlOutcome r = SendFsctlBounded(
          disk, FSCTL_EVENT_PROCESS_N_PULL, reps.data(),
          static_cast<ULONG>(reps.size() * sizeof(EVENT_INFORMATION)),
          short_out.data(), static_cast<ULONG>(short_out.size()), timeout_ms);
      EXPECT_EQ(r.status, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(r.status);
      EXPECT_EQ(r.information, 0u);
      EXPECT_TRUE(AllBytesEqual(short_out.data(), 0, short_out.size(),
                                kRejectPoisonByte));
    }

    // C = 257 with outLen == EVENT_CONTEXT_MAX_SIZE (32 KiB) without NO_PULL
    // fails STATUS_BUFFER_TOO_SMALL (both blocking and NONBLOCKING).
    const ULONG64 miss_base = ev0.serial + 0x20000ULL;
    std::vector<uint8_t> big_batch(kLargeC * kHdr, 0u);
    auto write_frame = [&](size_t idx, ULONG64 serial, ULONG64 ctx,
                           ULONG flags) {
      EVENT_INFORMATION hdr =
          MakeSimpleReply(serial, STATUS_SUCCESS, ctx, kFileOpened, flags);
      hdr.Length = kHdr;
      std::memcpy(big_batch.data() + idx * kHdr, &hdr, kHdr);
    };
    for (size_t i = 1u; i < kLargeC; ++i) {
      const ULONG64 ctx = (i % 2u == 0u) ? 0u : (0x1000ULL + i);
      write_frame(i, miss_base + i, ctx, DOKAN_EVENT_INFO_CREATE_REPLY);
    }
    std::vector<uint8_t> out_32k(EVENT_CONTEXT_MAX_SIZE, kRejectPoisonByte);
    for (const ULONG extra : {ULONG{0u}, ULONG{DOKAN_EVENT_INFO_NONBLOCKING}}) {
      write_frame(0u, ev0.serial, 0x42u, DOKAN_EVENT_INFO_CREATE_REPLY | extra);
      const FsctlOutcome r =
          SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, big_batch.data(),
                           static_cast<ULONG>(big_batch.size()), out_32k.data(),
                           static_cast<ULONG>(out_32k.size()), timeout_ms);
      EXPECT_FALSE(r.timed_out);
      EXPECT_EQ(r.status, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(r.status);
      EXPECT_EQ(r.information, 0u);
      EXPECT_TRUE(
          AllBytesEqual(out_32k.data(), 0, out_32k.size(), kRejectPoisonByte));
    }

    // Frame 0 is still pending and the mount is active: retry C = 257 with
    // NO_PULL and outLen == 257 * 128 B -> completes ev0 and emits 256 0x21s.
    write_frame(0u, ev0.serial, 0x42u,
                DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL);
    std::vector<uint8_t> out_ok(kLargeC * kFrame, kRejectPoisonByte);
    const FsctlOutcome ok_res =
        SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, big_batch.data(),
                         static_cast<ULONG>(big_batch.size()), out_ok.data(),
                         static_cast<ULONG>(out_ok.size()), timeout_ms);
    ASSERT_FALSE(ok_res.timed_out);
    ASSERT_EQ(ok_res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ok_res.status);
    ASSERT_EQ(ok_res.information, (kLargeC - 1u) * kFrame);
    for (size_t i = 1u; i < kLargeC; ++i) {
      const ULONG64 ctx = (i % 2u == 0u) ? 0u : (0x1000ULL + i);
      ExpectOrphanCreateFrame(out_ok.data() + (i - 1u) * kFrame, mount_id,
                              miss_base + i, ctx, STATUS_CANCELLED);
    }

    ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
    abort_guard.armed = false;
    EXPECT_EQ(open_status->load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               open_status->load(std::memory_order_acquire));
    EXPECT_TRUE(opened->valid());
    stop_guard.ReleaseNow();
  }
  opened->reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void RunCreateReplyParityMismatchCase(bool create_first, bool single_frame,
                                      DWORD timeout_ms) {
  SCOPED_TRACE(create_first ? "create_reply_on_read"
                            : "missing_create_reply_on_create");
  SCOPED_TRACE(single_frame ? "single_frame" : "two_frame_batch");
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtReadFile, nullptr);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const HANDLE disk = session.disk_handle();
  ASSERT_EQ(ArmRawSession(disk, timeout_ms).status, STATUS_SUCCESS);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  constexpr ULONG64 kReadCtx = 0x601u;
  const ULONG self_pid = ::GetCurrentProcessId();
  fstest::core::UniqueHandle read_h;
  auto create_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto read_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto create_handle = std::make_shared<fstest::core::UniqueHandle>();
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleWithOptions(
        disk, &stop_guard, prefix + L"parity_target.bin",
        L"\\parity_target.bin", FILE_READ_DATA | SYNCHRONIZE,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
        /*required_opt_mask=*/0u, kReadCtx, timeout_ms, &read_h));

    ScopedWorker w_create(timeout_ms);
    ScopedWorker w_read(timeout_ms);
    ArmTestAbortGuard abort_guard{&stop_guard};
    CapturedEvent ev_create{};
    CapturedEvent ev_read{};

    auto start_create = [&]() {
      const std::wstring path = prefix + L"parity_create.bin";
      constexpr ACCESS_MASK kCreateAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
      constexpr ULONG kCreateOpts = FILE_SYNCHRONOUS_IO_NONALERT;
      ASSERT_TRUE(w_create.Start([path, create_status, create_handle] {
        auto r = OpenNtObject(path, kCreateAccess, kShareAll, kCreateOpts);
        create_status->store(r.status, std::memory_order_release);
        if (r.ok()) {
          *create_handle = std::move(*r.value);
        }
      }));
      ASSERT_TRUE(PullUntilMatchingEvent(
          disk, timeout_ms,
          [self_pid](const EVENT_CONTEXT *c, ULONG len) {
            return MatchesRawCreateEvent(c, len, self_pid,
                                         L"\\parity_create.bin", kCreateAccess,
                                         kCreateOpts,
                                         /*required_opt_mask=*/0u);
          },
          &ev_create));
    };
    auto start_read = [&]() {
      const HANDLE raw_h = read_h.get();
      const auto read_fn = ntdll.NtReadFile;
      ASSERT_TRUE(w_read.Start([raw_h, read_fn, read_status] {
        std::array<uint8_t, 16> buf{};
        fstest::nt::IoStatusBlock iosb{};
        LARGE_INTEGER off{};
        read_status->store(
            read_fn(raw_h, nullptr, nullptr, nullptr, &iosb, buf.data(),
                    static_cast<ULONG>(buf.size()), &off, nullptr),
            std::memory_order_release);
      }));
      ASSERT_TRUE(PullUntilMatchingEvent(
          disk, timeout_ms,
          [](const EVENT_CONTEXT *c, ULONG) {
            return c->MajorFunction == kIrpMjRead && c->Context == kReadCtx;
          },
          &ev_read));
    };

    std::array<EVENT_INFORMATION, 2> batch{};
    std::vector<uint8_t> out_buf(DOKAN_EVENT_CONTEXT_V3_0_SIZE,
                                 kRejectPoisonByte);
    ULONG out_len = 0u;
    if (create_first) {
      ASSERT_NO_FATAL_FAILURE(start_create());
      ASSERT_NO_FATAL_FAILURE(start_read());
      ASSERT_LT(ev_create.serial, ev_read.serial);
      batch[0] = MakeSimpleReply(
          ev_create.serial, STATUS_ACCESS_DENIED, /*context=*/0u,
          /*create_info=*/0u,
          DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL);
      batch[1] = MakeSimpleReply(ev_read.serial, STATUS_SUCCESS, /*context=*/7u,
                                 kFileOpened, DOKAN_EVENT_INFO_CREATE_REPLY);
      out_len = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    } else {
      ASSERT_NO_FATAL_FAILURE(start_read());
      ASSERT_NO_FATAL_FAILURE(start_create());
      ASSERT_LT(ev_read.serial, ev_create.serial);
      batch[0] = MakeSimpleReply(ev_read.serial, STATUS_ACCESS_DENIED,
                                 /*context=*/0u, /*create_info=*/0u,
                                 DOKAN_EVENT_INFO_NO_PULL);
      batch[1] = MakeSimpleReply(ev_create.serial, STATUS_ACCESS_DENIED,
                                 /*context=*/0u);
    }

    const void *in_ptr = batch.data();
    ULONG in_len = static_cast<ULONG>(sizeof(batch));
    if (single_frame) {
      batch[1].Flags |= DOKAN_EVENT_INFO_NO_PULL;
      in_ptr = &batch[1];
      in_len = static_cast<ULONG>(sizeof(batch[1]));
    }
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_len,
        out_len > 0u ? out_buf.data() : nullptr, out_len, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
    EXPECT_TRUE(
        AllBytesEqual(out_buf.data(), 0, out_buf.size(), kRejectPoisonByte));

    stop_guard.ReleaseNow();
    abort_guard.armed = false;
    ASSERT_TRUE(w_create.Join(timeout_ms));
    ASSERT_TRUE(w_read.Join(timeout_ms));
  }
  create_handle->reset();
  read_h.reset();
  EXPECT_EQ(create_status->load(std::memory_order_acquire), STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(
             create_status->load(std::memory_order_acquire));
  EXPECT_EQ(read_status->load(std::memory_order_acquire), STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(
             read_status->load(std::memory_order_acquire));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(IoctlSecurityAndBoundsSuite,
     CreateReplyParityAndContextRejectBeforeDetaching) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
      "failed_create_nonzero_context_frame0",
      [](ULONG64 live_serial) {
        return std::vector<EVENT_INFORMATION>{
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/1u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
            MakeSimpleReply(live_serial + 1ULL, STATUS_SUCCESS, /*context=*/0u),
        };
      },
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
      "failed_create_nonzero_context_frame1",
      [](ULONG64 live_serial) {
        return std::vector<EVENT_INFORMATION>{
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
            MakeSimpleReply(live_serial + 1ULL, STATUS_ACCESS_DENIED,
                            /*context=*/1u, /*create_info=*/0u,
                            DOKAN_EVENT_INFO_CREATE_REPLY),
        };
      },
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunRejectedReplyBatchLeavesFrame0Pending(
      "noncreate_nonzero_context_frame1",
      [](ULONG64 live_serial) {
        return std::vector<EVENT_INFORMATION>{
            MakeSimpleReply(live_serial, STATUS_ACCESS_DENIED, /*context=*/0u,
                            /*create_info=*/0u, DOKAN_EVENT_INFO_CREATE_REPLY),
            MakeSimpleReply(live_serial + 1ULL, STATUS_SUCCESS, /*context=*/1u),
        };
      },
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunCreateReplyParityMismatchCase(
      /*create_first=*/true, /*single_frame=*/false, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunCreateReplyParityMismatchCase(
      /*create_first=*/false, /*single_frame=*/false, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunCreateReplyParityMismatchCase(
      /*create_first=*/true, /*single_frame=*/true, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunCreateReplyParityMismatchCase(
      /*create_first=*/false, /*single_frame=*/true, timeout_ms));
}

void CloseRawHandleAndExpectCleanupFlags(HANDLE disk,
                                         RawSessionStopGuard *stop_guard,
                                         fstest::core::UniqueHandle *handle,
                                         ULONG64 ctx, ULONG expected_file_flags,
                                         DWORD timeout_ms) {
  auto owned = std::make_shared<fstest::core::UniqueHandle>(std::move(*handle));
  ScopedWorker closer(timeout_ms);
  ArmTestAbortGuard abort_guard{stop_guard};
  ASSERT_TRUE(closer.Start([owned] { owned->reset(); }));

  ULONG observed_file_flags = 0xFFFFFFFFu;
  ULONG observed_cleanup_flags = 0xFFFFFFFFu;
  ULONG observed_reserved0 = 0xFFFFFFFFu;
  CapturedEvent ev{};
  std::string trace;
  ASSERT_TRUE(PullUntilMatchingEvent(
      disk, timeout_ms,
      [&](const EVENT_CONTEXT *c, ULONG) {
        if (c->MajorFunction == kIrpMjCleanup && c->Context == ctx) {
          observed_file_flags = c->FileFlags;
          observed_cleanup_flags = c->Operation.Cleanup.Flags;
          observed_reserved0 = c->Operation.Cleanup.Reserved0;
          return true;
        }
        return false;
      },
      &ev, &trace))
      << trace;
  const EVENT_INFORMATION ack =
      MakeSimpleReply(ev.serial, STATUS_SUCCESS, /*context=*/0u);
  ASSERT_EQ(
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &ack,
                       static_cast<ULONG>(sizeof(ack)), nullptr, 0u, timeout_ms)
          .status,
      STATUS_SUCCESS);
  ASSERT_TRUE(JoinWhilePumping(disk, &closer, timeout_ms));
  abort_guard.armed = false;
  EXPECT_EQ(observed_file_flags, expected_file_flags);
  EXPECT_EQ(observed_cleanup_flags & DOKAN_CLEANUP_FLAG_OPEN_CANCELLED, 0u);
  EXPECT_EQ(observed_reserved0, 0u);
}

TEST(IoctlSecurityAndBoundsSuite,
     CleanupOpenCancelledFlagDefaultClearPreservesDeletePending) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const HANDLE disk = session.disk_handle();
  ASSERT_EQ(ArmRawSession(disk, timeout_ms).status, STATUS_SUCCESS);

  const std::wstring nt_path = L"\\??\\" +
                               std::wstring(1, slot.drive_letter()) +
                               L":\\cleanup_flags.bin";
  fstest::core::UniqueHandle h1;
  fstest::core::UniqueHandle h2;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleWithOptions(
        disk, &stop_guard, nt_path, L"\\cleanup_flags.bin",
        DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
            FILE_DELETE_ON_CLOSE,
        FILE_DELETE_ON_CLOSE, /*ctx=*/0x501u, timeout_ms, &h1));
    ASSERT_NO_FATAL_FAILURE(OpenRawHandleWithOptions(
        disk, &stop_guard, nt_path, L"\\cleanup_flags.bin",
        FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
        /*required_opt_mask=*/0u, /*ctx=*/0x502u, timeout_ms, &h2));

    ASSERT_NO_FATAL_FAILURE(CloseRawHandleAndExpectCleanupFlags(
        disk, &stop_guard, &h1, 0x501u, /*expected_file_flags=*/0u,
        timeout_ms));
    ASSERT_NO_FATAL_FAILURE(CloseRawHandleAndExpectCleanupFlags(
        disk, &stop_guard, &h2, 0x502u, DOKAN_DELETE_ON_CLOSE, timeout_ms));
    stop_guard.ReleaseNow();
  }
  h2.reset();
  h1.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

}  // namespace
}  // namespace dokan_driver_test
