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
#include "fstest/core/os_info.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>
#include <winsvc.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

constexpr wchar_t kDokanDriverServiceName[] = L"Dokan" DOKAN_MAJOR_API_VERSION;
constexpr DWORD kServiceStopTimeoutMs = 5000;
constexpr DWORD kServicePollIntervalMs = 50;
constexpr uint32_t kBuildWin10_2004 = 19041u;
constexpr wchar_t kMountMgrDosDeviceName[] = L"\\\\.\\MountPointManager";
constexpr DWORD kMountMgrControlType = 0x0000006Du;
constexpr DWORD kIoctlMountMgrQueryPoints =
    CTL_CODE(kMountMgrControlType, 2u, METHOD_BUFFERED, FILE_ANY_ACCESS);

// Mirror of WDK km/mountmgr.h MOUNTMGR_MOUNT_POINT / MOUNTMGR_MOUNT_POINTS so
// user-mode driver_test does not depend on kernel-mode WDK headers.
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

struct MountMgrMountPoints {
  ULONG size;
  ULONG number_of_mount_points;
  MountMgrMountPoint mount_points[1];
};
static_assert(offsetof(MountMgrMountPoints, mount_points) == 8u);

struct MountMgrPointsSnapshot {
  ULONG required_bytes = 0;
  ULONG total_points = 0;
  std::vector<std::string> dokan_entries;
};

char ToLowerAscii(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

bool IsHexDigitAscii(char ch) noexcept {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
         (ch >= 'A' && ch <= 'F');
}

bool IsFourHexDigits(std::string_view s) noexcept {
  return s.size() == 4u && IsHexDigitAscii(s[0]) && IsHexDigitAscii(s[1]) &&
         IsHexDigitAscii(s[2]) && IsHexDigitAscii(s[3]);
}

// Matches Dokan volume GUIDs derived from DOKAN_BASE_GUID
// ({9819c768-XXXX-XXXX-90f4-fdb87add2fdd}, where Data2/Data3 vary with
// MountId).
bool ContainsDokanBaseGuidAscii(std::string_view lower_text) noexcept {
  constexpr std::string_view kPrefix = "9819c768-";
  constexpr std::string_view kSuffix = "-90f4-fdb87add2fdd";
  constexpr size_t kGuidLen = 36u;
  size_t pos = 0;
  while ((pos = lower_text.find(kPrefix, pos)) != std::string_view::npos) {
    if (pos + kGuidLen <= lower_text.size() &&
        IsFourHexDigits(lower_text.substr(pos + 9u, 4u)) &&
        lower_text[pos + 13u] == '-' &&
        IsFourHexDigits(lower_text.substr(pos + 14u, 4u)) &&
        lower_text.substr(pos + 18u, kSuffix.size()) == kSuffix) {
      return true;
    }
    ++pos;
  }
  return false;
}

bool ContainsDokanIdentifierAscii(std::string_view text) {
  std::string lower;
  lower.reserve(text.size());
  for (const char ch : text) {
    lower.push_back(ToLowerAscii(ch));
  }
  return lower.find("dokan") != std::string::npos ||
         ContainsDokanBaseGuidAscii(lower);
}

std::vector<std::string> FindLingeringDokanLines(std::string_view output) {
  std::vector<std::string> hits;
  size_t start = 0;
  while (start < output.size()) {
    size_t end = output.find('\n', start);
    if (end == std::string_view::npos) {
      end = output.size();
    }
    std::string_view line = output.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (ContainsDokanIdentifierAscii(line)) {
      hits.emplace_back(line);
    }
    start = end + 1u;
  }
  return hits;
}

bool SupportsMountMgrVolumeRemoval() {
  const fstest::core::OsInfo &os = fstest::core::GetOsInfo();
  return os.major > 10u ||
         (os.major == 10u && (os.minor > 0u || os.build >= kBuildWin10_2004));
}

bool ExtractUtf16Slice(const std::vector<uint8_t> &buf, DWORD valid_bytes,
                       ULONG offset, USHORT length, std::wstring *out) {
  out->clear();
  if (length == 0u) {
    return true;
  }
  if ((length % sizeof(wchar_t)) != 0u) {
    return false;
  }
  const uint64_t end =
      static_cast<uint64_t>(offset) + static_cast<uint64_t>(length);
  if (end > valid_bytes) {
    return false;
  }
  out->assign(length / sizeof(wchar_t), L'\0');
  std::memcpy(out->data(), buf.data() + offset, length);
  return true;
}

bool FetchMountManagerPointsBuffer(HANDLE mgr, std::vector<uint8_t> *buf_out,
                                   DWORD *returned_out,
                                   std::string *error_out) {
  MountMgrMountPoint query{};
  buf_out->assign(sizeof(MountMgrMountPoints), 0u);
  constexpr size_t kMaxMountMgrBytes = 16u * 1024u * 1024u;
  for (int attempt = 0; attempt < 4; ++attempt) {
    DWORD returned = 0;
    const BOOL ok = ::DeviceIoControl(
        mgr, kIoctlMountMgrQueryPoints, &query, sizeof(query), buf_out->data(),
        static_cast<DWORD>(buf_out->size()), &returned, nullptr);
    if (ok != FALSE) {
      *returned_out = returned;
      return true;
    }
    const DWORD err = ::GetLastError();
    if (err != ERROR_MORE_DATA ||
        returned < offsetof(MountMgrMountPoints, mount_points)) {
      *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS failed: " +
                   fstest::core::FormatWin32Error(err);
      return false;
    }
    ULONG needed = 0;
    std::memcpy(&needed, buf_out->data(), sizeof(needed));
    if (needed < sizeof(MountMgrMountPoints) || needed > kMaxMountMgrBytes) {
      *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS reported implausible size " +
                   std::to_string(needed);
      return false;
    }
    buf_out->assign(needed, 0u);
  }
  *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS kept returning ERROR_MORE_DATA";
  return false;
}

bool QueryMountManagerPoints(MountMgrPointsSnapshot *snapshot_out,
                             std::string *error_out) {
  *snapshot_out = MountMgrPointsSnapshot{};
  error_out->clear();
  fstest::core::UniqueHandle mgr(
      ::CreateFileW(kMountMgrDosDeviceName, FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!mgr.valid()) {
    *error_out = "CreateFileW(MountPointManager) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }

  std::vector<uint8_t> buf;
  DWORD returned = 0;
  if (!FetchMountManagerPointsBuffer(mgr.get(), &buf, &returned, error_out)) {
    return false;
  }
  const size_t array_offset = offsetof(MountMgrMountPoints, mount_points);
  if (returned < array_offset) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS returned truncated header (" +
                 std::to_string(returned) + " bytes)";
    return false;
  }
  MountMgrMountPoints header{};
  std::memcpy(&header, buf.data(), array_offset);
  snapshot_out->required_bytes = header.size;
  snapshot_out->total_points = header.number_of_mount_points;

  const size_t max_entries =
      (returned - array_offset) / sizeof(MountMgrMountPoint);
  if (header.number_of_mount_points > max_entries) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS truncated entry array (" +
                 std::to_string(header.number_of_mount_points) +
                 " entries exceed " + std::to_string(returned) + " bytes)";
    return false;
  }

  for (ULONG i = 0; i < header.number_of_mount_points; ++i) {
    const size_t entry_offset = array_offset + i * sizeof(MountMgrMountPoint);
    MountMgrMountPoint entry{};
    std::memcpy(&entry, buf.data() + entry_offset, sizeof(entry));
    std::wstring dev_w;
    std::wstring sym_w;
    if (!ExtractUtf16Slice(buf, returned, entry.device_name_offset,
                           entry.device_name_length, &dev_w) ||
        !ExtractUtf16Slice(buf, returned, entry.symbolic_link_name_offset,
                           entry.symbolic_link_name_length, &sym_w)) {
      *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS entry " + std::to_string(i) +
                   " has out-of-bounds or odd-length UTF-16 slice";
      return false;
    }
    const std::string dev = fstest::core::WideToUtf8(dev_w);
    const std::string sym = fstest::core::WideToUtf8(sym_w);
    if (ContainsDokanIdentifierAscii(dev) ||
        ContainsDokanIdentifierAscii(sym)) {
      snapshot_out->dokan_entries.push_back("dev=" + dev + " sym=" + sym);
    }
  }
  return true;
}

bool IsExpectedUnloadingControlOpenError(DWORD err) {
  return err == static_cast<DWORD>(ERROR_FILE_NOT_FOUND) ||
         err == static_cast<DWORD>(ERROR_ACCESS_DENIED) ||
         err == static_cast<DWORD>(ERROR_NO_SUCH_DEVICE);
}

void RunControlOpenRaceWorker(const std::shared_ptr<SyncBarrier> &start_barrier,
                              const std::shared_ptr<std::atomic<bool>> &stop,
                              const std::shared_ptr<std::string> &error_out,
                              DWORD timeout_ms) {
  if (!start_barrier->ArriveAndWait()) {
    return;
  }
  while (!stop->load(std::memory_order_acquire)) {
    auto h = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    if (!h.ok()) {
      if (!IsExpectedUnloadingControlOpenError(h.error)) {
        *error_out = "Unexpected control open error: " +
                     fstest::core::FormatWin32Error(h.error);
        return;
      }
      ::SwitchToThread();
      continue;
    }
    ULONG version = 0;
    const FsctlOutcome out =
        SendFsctlBounded(h.value->get(), FSCTL_GET_VERSION, nullptr, 0,
                         &version, sizeof(version), timeout_ms);
    h.value->reset();
    if (out.timed_out ||
        (out.status != STATUS_SUCCESS && out.status != STATUS_DELETE_PENDING)) {
      *error_out = "Unexpected FSCTL_GET_VERSION outcome: timed_out=" +
                   std::to_string(out.timed_out) +
                   " status=" + fstest::core::FormatNtStatus(out.status);
      return;
    }
    ::SwitchToThread();
  }
}

std::string JoinStrings(const std::vector<std::string> &items,
                        std::string_view sep) {
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0u) {
      out.append(sep);
    }
    out.append(items[i]);
  }
  return out;
}

class ScopedScHandle {
 public:
  explicit ScopedScHandle(SC_HANDLE handle = nullptr) noexcept
      : handle_(handle) {}
  ~ScopedScHandle() { Reset(); }

  ScopedScHandle(const ScopedScHandle &) = delete;
  ScopedScHandle &operator=(const ScopedScHandle &) = delete;

  void Reset(SC_HANDLE next = nullptr) noexcept {
    if (handle_ != nullptr) {
      ::CloseServiceHandle(handle_);
    }
    handle_ = next;
  }

  SC_HANDLE get() const noexcept { return handle_; }
  bool valid() const noexcept { return handle_ != nullptr; }

 private:
  SC_HANDLE handle_ = nullptr;
};

bool OpenDokanDriverService(DWORD desired_access, ScopedScHandle *scm_out,
                            ScopedScHandle *svc_out, std::string *error_out) {
  error_out->clear();
  scm_out->Reset(::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm_out->valid()) {
    *error_out = "OpenSCManagerW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  svc_out->Reset(
      ::OpenServiceW(scm_out->get(), kDokanDriverServiceName, desired_access));
  if (!svc_out->valid()) {
    *error_out = "OpenServiceW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    scm_out->Reset();
    return false;
  }
  return true;
}

bool QueryDriverServiceState(DWORD *state_out, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(SERVICE_QUERY_STATUS, &scm, &svc, error_out)) {
    return false;
  }
  SERVICE_STATUS status{};
  if (::QueryServiceStatus(svc.get(), &status) == FALSE) {
    *error_out = "QueryServiceStatus failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *state_out = status.dwCurrentState;
  return true;
}

bool WaitForDriverServiceState(DWORD target_state, DWORD timeout_ms,
                               DWORD *last_state_out, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(SERVICE_QUERY_STATUS, &scm, &svc, error_out)) {
    return false;
  }
  const ULONGLONG start = ::GetTickCount64();
  DWORD last_state = 0;
  for (;;) {
    SERVICE_STATUS status{};
    if (::QueryServiceStatus(svc.get(), &status) == FALSE) {
      *error_out = "QueryServiceStatus failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    last_state = status.dwCurrentState;
    if (last_state_out != nullptr) {
      *last_state_out = last_state;
    }
    if (last_state == target_state) {
      return true;
    }
    if (::GetTickCount64() - start >= timeout_ms) {
      *error_out = "Timed out waiting for driver service state " +
                   std::to_string(target_state) + " (last state " +
                   std::to_string(last_state) + ")";
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

bool StartsWithIgnoreCase(std::wstring_view text,
                          std::wstring_view prefix) noexcept {
  return text.size() >= prefix.size() &&
         fstest::core::EqualsIgnoreCase(text.substr(0u, prefix.size()), prefix);
}

std::wstring JoinWindowsDir(std::wstring_view windows_dir,
                            std::wstring_view relative) {
  while (!windows_dir.empty() && windows_dir.back() == L'\\') {
    windows_dir.remove_suffix(1u);
  }
  if (windows_dir.empty()) {
    return {};
  }
  std::wstring out;
  out.reserve(windows_dir.size() + 1u + relative.size());
  out.append(windows_dir);
  out.push_back(L'\\');
  out.append(relative);
  return out;
}

// Converts common SCM driver ImagePath forms into a Win32 path for
// GetFileAttributesW. Returns an empty string when raw_path is empty, uses an
// unsupported NT root prefix, or needs a missing windows_dir.
std::wstring NormalizeServiceBinaryPath(std::wstring_view raw_path,
                                        std::wstring_view windows_dir) {
  std::wstring_view path = raw_path;
  if (path.size() >= 2u && path.front() == L'"' && path.back() == L'"') {
    path.remove_prefix(1u);
    path.remove_suffix(1u);
  }
  if (path.empty()) {
    return {};
  }
  constexpr std::wstring_view kNtDosPrefix = L"\\??\\";
  if (path.starts_with(kNtDosPrefix)) {
    std::wstring out(L"\\\\?\\");
    out.append(path.substr(kNtDosPrefix.size()));
    return out;
  }
  constexpr std::wstring_view kSystemRootPrefix = L"\\SystemRoot\\";
  if (StartsWithIgnoreCase(path, kSystemRootPrefix)) {
    return JoinWindowsDir(windows_dir, path.substr(kSystemRootPrefix.size()));
  }
  constexpr std::wstring_view kSystem32Prefix = L"System32\\";
  if (StartsWithIgnoreCase(path, kSystem32Prefix)) {
    return JoinWindowsDir(windows_dir, path);
  }
  if (path.front() == L'\\' && !path.starts_with(L"\\\\")) {
    return {};
  }
  return std::wstring(path);
}

std::wstring GetSystemWindowsDir() {
  std::wstring buf(MAX_PATH, L'\0');
  for (int attempt = 0; attempt < 2; ++attempt) {
    const UINT len =
        ::GetSystemWindowsDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    if (len == 0u) {
      return {};
    }
    if (len < buf.size()) {
      buf.resize(len);
      return buf;
    }
    buf.assign(static_cast<size_t>(len) + 1u, L'\0');
  }
  return {};
}

std::wstring ResolveServiceBinaryPath(const wchar_t *raw_path) {
  if (raw_path == nullptr || raw_path[0] == L'\0') {
    return {};
  }
  const DWORD needed = ::ExpandEnvironmentStringsW(raw_path, nullptr, 0u);
  if (needed == 0u) {
    return {};
  }
  std::wstring expanded(needed, L'\0');
  const DWORD written =
      ::ExpandEnvironmentStringsW(raw_path, expanded.data(), needed);
  if (written == 0u || written > needed) {
    return {};
  }
  expanded.resize(written - 1u);
  return NormalizeServiceBinaryPath(expanded, GetSystemWindowsDir());
}

bool DriverBinaryFileExists(const std::wstring &win32_path) {
  if (win32_path.empty()) {
    return false;
  }
#if !defined(_WIN64)
  // A 32-bit test binary would otherwise probe SysWOW64\drivers instead of
  // System32\drivers.
  PVOID old_redirection = nullptr;
  const BOOL redirection_disabled =
      ::Wow64DisableWow64FsRedirection(&old_redirection);
#endif
  const DWORD attrs = ::GetFileAttributesW(win32_path.c_str());
#if !defined(_WIN64)
  if (redirection_disabled != FALSE) {
    ::Wow64RevertWow64FsRedirection(old_redirection);
  }
#endif
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

bool ConfiguredDriverBinaryExists(SC_HANDLE svc) {
  static_assert(alignof(uint64_t) >= alignof(QUERY_SERVICE_CONFIGW));
  // QueryServiceConfigW caps cbBufSize at 8 KiB.
  constexpr DWORD kMaxConfigBytes = 8192u;
  std::vector<uint64_t> storage;
  for (int attempt = 0; attempt < 4; ++attempt) {
    const DWORD buf_bytes =
        static_cast<DWORD>(storage.size() * sizeof(uint64_t));
    QUERY_SERVICE_CONFIGW *cfg = nullptr;
    if (!storage.empty()) {
      cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW *>(storage.data());
    }
    DWORD needed = 0;
    if (::QueryServiceConfigW(svc, cfg, buf_bytes, &needed) != FALSE) {
      return cfg != nullptr && DriverBinaryFileExists(ResolveServiceBinaryPath(
                                   cfg->lpBinaryPathName));
    }
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
        needed < sizeof(QUERY_SERVICE_CONFIGW) || needed > kMaxConfigBytes) {
      return false;
    }
    const size_t words = (static_cast<size_t>(needed) + sizeof(uint64_t) - 1u) /
                         sizeof(uint64_t);
    storage.assign(words, 0u);
  }
  return false;
}

bool ShouldRetryDriverStartError(SC_HANDLE svc, DWORD err) {
  if (err == ERROR_SERVICE_ALREADY_RUNNING || err == ERROR_SERVICE_START_HANG) {
    return true;
  }
  // After SERVICE_STOPPED, Windows can return ERROR_FILE_NOT_FOUND while the
  // prior driver image finishes unmapping even when the binary is on disk.
  return err == ERROR_FILE_NOT_FOUND && ConfiguredDriverBinaryExists(svc);
}

enum class ControlProbeResult { kReady, kDraining, kFailed };

ControlProbeResult ProbeRunningControlDevice(std::string *error_out) {
  // ZwUnloadDriver leaves SCM reporting SERVICE_RUNNING until DokanUnload
  // returns, even after the global symbolic link is deleted or marked
  // delete-pending. Probe the control device so a draining driver is not
  // mistaken for a healthy running instance.
  auto probe = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  if (probe.ok()) {
    return ControlProbeResult::kReady;
  }
  if (IsExpectedUnloadingControlOpenError(probe.error)) {
    return ControlProbeResult::kDraining;
  }
  *error_out = "OpenGlobalControlDevice probe failed: " +
               fstest::core::FormatWin32Error(probe.error);
  return ControlProbeResult::kFailed;
}

bool TryStartStoppedDriverService(SC_HANDLE svc, DWORD *last_start_error,
                                  int *file_not_found_retries_out,
                                  std::string *error_out) {
  if (::StartServiceW(svc, /*dwNumServiceArgs=*/0, nullptr) != FALSE) {
    *last_start_error = ERROR_SUCCESS;
    return true;
  }
  const DWORD err = ::GetLastError();
  *last_start_error = err;
  if (!ShouldRetryDriverStartError(svc, err)) {
    *error_out = "StartServiceW failed: " + fstest::core::FormatWin32Error(err);
    return false;
  }
  if (err == ERROR_FILE_NOT_FOUND && file_not_found_retries_out != nullptr) {
    ++(*file_not_found_retries_out);
  }
  return true;
}

// Requires SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_START on svc;
// without SERVICE_QUERY_CONFIG, ERROR_FILE_NOT_FOUND retries fail closed.
bool EnsureDriverServiceRunningOnHandle(
    SC_HANDLE svc, DWORD timeout_ms, std::string *error_out,
    int *file_not_found_retries_out = nullptr) {
  error_out->clear();
  if (file_not_found_retries_out != nullptr) {
    *file_not_found_retries_out = 0;
  }
  const ULONGLONG start = ::GetTickCount64();
  DWORD last_state = 0;
  DWORD last_start_error = ERROR_SUCCESS;
  for (;;) {
    SERVICE_STATUS status{};
    if (::QueryServiceStatus(svc, &status) == FALSE) {
      *error_out = "QueryServiceStatus failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    last_state = status.dwCurrentState;
    if (last_state == SERVICE_RUNNING) {
      const ControlProbeResult probe = ProbeRunningControlDevice(error_out);
      if (probe != ControlProbeResult::kDraining) {
        return probe == ControlProbeResult::kReady;
      }
    } else if (last_state == SERVICE_STOPPED &&
               !TryStartStoppedDriverService(svc, &last_start_error,
                                             file_not_found_retries_out,
                                             error_out)) {
      return false;
    }
    if (::GetTickCount64() - start >= timeout_ms) {
      *error_out =
          "Timed out waiting for Dokan driver service to restart "
          "(last state " +
          std::to_string(last_state);
      if (last_start_error != ERROR_SUCCESS) {
        *error_out += ", last StartServiceW error " +
                      fstest::core::FormatWin32Error(last_start_error);
      }
      *error_out += ")";
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

bool EnsureDriverServiceRunning(DWORD timeout_ms, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(
          SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_START, &scm,
          &svc, error_out)) {
    return false;
  }
  return EnsureDriverServiceRunningOnHandle(svc.get(), timeout_ms, error_out);
}

// Ensures the Dokan driver service is restarted on scope exit so an assertion
// failure while the driver is stopped cannot break subsequent tests. Declare
// before any raw global control handle so the handle closes before reload.
class ScopedDriverReloadGuard {
 public:
  explicit ScopedDriverReloadGuard(DWORD timeout_ms) noexcept
      : timeout_ms_(timeout_ms) {}

  ~ScopedDriverReloadGuard() {
    std::string error;
    if (!EnsureDriverServiceRunning(timeout_ms_, &error)) {
      std::fprintf(stderr, "[unload-test] failed to reload driver: %s\n",
                   error.c_str());
      ADD_FAILURE() << "Failed to reload Dokan driver during teardown: "
                    << error;
      RecordFatalTeardownFailure();
    }
  }

  ScopedDriverReloadGuard(const ScopedDriverReloadGuard &) = delete;
  ScopedDriverReloadGuard &operator=(const ScopedDriverReloadGuard &) = delete;

  bool ReloadNow(DWORD timeout_ms, std::string *error_out) const {
    return EnsureDriverServiceRunning(timeout_ms, error_out);
  }

 private:
  DWORD timeout_ms_ = 15000;
};

bool VerifyUnloadDeniedOnHandle(HANDLE global_handle, DWORD timeout_ms,
                                std::string *detail_out) {
  const FsctlOutcome outcome = SendFsctlBounded(
      global_handle, FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  if (outcome.timed_out) {
    *detail_out = "FSCTL_UNLOAD timed out";
    return false;
  }
  if (outcome.status != STATUS_ACCESS_DENIED) {
    *detail_out = "Expected STATUS_ACCESS_DENIED, got " +
                  fstest::core::FormatNtStatus(outcome.status);
    return false;
  }
  return true;
}

bool RunFltmcInstances(DWORD timeout_ms, DWORD *exit_code_out,
                       std::string *output_out, std::string *error_out) {
  wchar_t sys_dir[MAX_PATH] = {};
  const UINT len =
      ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
  if (len == 0 || len >= std::size(sys_dir)) {
    *error_out = "GetSystemDirectoryW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const std::wstring fltmc = std::wstring(sys_dir, len) + L"\\fltmc.exe";
  return RunConsoleCommand(fltmc, L"\"fltmc.exe\" instances", timeout_ms,
                           exit_code_out, output_out, error_out);
}

void ExpectFltmcCleanAfterUnload(DWORD timeout_ms) {
  DWORD fltmc_exit = 0;
  std::string fltmc_output;
  std::string error;
  ASSERT_TRUE(RunFltmcInstances(timeout_ms, &fltmc_exit, &fltmc_output, &error))
      << error;
  EXPECT_EQ(fltmc_exit, 0u) << fltmc_output;
  EXPECT_FALSE(fltmc_output.empty())
      << "fltmc.exe instances produced no output";
  const std::vector<std::string> lingering =
      FindLingeringDokanLines(fltmc_output);
  EXPECT_TRUE(lingering.empty())
      << "Lingering Dokan instance(s) in fltmc output: "
      << JoinStrings(lingering, "; ") << "\nFull output:\n"
      << fltmc_output;
}

bool IsDokanNtObjectCandidate(std::string_view name) {
  static const std::string kMajor = []() {
    std::string s = fstest::core::WideToUtf8(DOKAN_MAJOR_API_VERSION);
    for (char &ch : s) {
      ch = ToLowerAscii(ch);
    }
    return s;
  }();
  static const std::string kControlName = "dokan_" + kMajor;
  static const std::string kVolumePrefix = kControlName + "{";
  static const std::string kFsName = "dokanfs" + kMajor;
  static const std::string kCdFsName = "dokancdfs" + kMajor;
  static const std::string kRedirectorName = "dokanredirector" + kMajor;
  static const std::string kRedirectorPrefix = kRedirectorName + "{";

  std::string lower;
  lower.reserve(name.size());
  for (const char ch : name) {
    lower.push_back(ToLowerAscii(ch));
  }
  if (lower == kControlName || lower.starts_with(kVolumePrefix) ||
      lower == kFsName || lower == kCdFsName || lower == kRedirectorName ||
      lower.starts_with(kRedirectorPrefix)) {
    return true;
  }
  constexpr size_t kVolumeGuidLen = 44u;  // "volume{" (7) + 36-char GUID + "}"
  return lower.size() == kVolumeGuidLen && lower.starts_with("volume{") &&
         lower.back() == '}' &&
         ContainsDokanBaseGuidAscii(std::string_view(lower).substr(7u, 36u));
}

bool IsDokanNtObjectEntry(std::string_view entry) {
  constexpr std::string_view kArrow = " -> ";
  const size_t arrow = entry.find(kArrow);
  if (arrow == std::string_view::npos) {
    return IsDokanNtObjectCandidate(entry);
  }
  const std::string_view link_name = entry.substr(0u, arrow);
  const std::string_view target = entry.substr(arrow + kArrow.size());
  const size_t last_sep = target.rfind('\\');
  const std::string_view target_leaf = (last_sep == std::string_view::npos)
                                           ? target
                                           : target.substr(last_sep + 1u);
  return IsDokanNtObjectCandidate(link_name) ||
         IsDokanNtObjectCandidate(target_leaf);
}

void ExpectNoLingeringDokanObjectsAfterUnload() {
  std::vector<std::string> lingering;
  for (const std::wstring_view dir : {L"\\Device", L"\\GLOBAL??"}) {
    std::vector<std::wstring> entries;
    std::string error;
    ASSERT_TRUE(ListNtObjectDirectory(dir, &entries, &error)) << error;
    EXPECT_FALSE(entries.empty())
        << "NT Object Manager directory '" << fstest::core::WideToUtf8(dir)
        << "' returned zero entries";
    for (const std::wstring &entry : entries) {
      const std::string utf8 = fstest::core::WideToUtf8(entry);
      if (IsDokanNtObjectEntry(utf8)) {
        lingering.push_back(fstest::core::WideToUtf8(dir) + "\\" + utf8);
      }
    }
  }
  EXPECT_TRUE(lingering.empty())
      << "Lingering Dokan NT object(s) after unload: "
      << JoinStrings(lingering, ", ");
}

std::wstring ExtractDeviceNameFromDriverInfo(
    const EVENT_DRIVER_INFO &driver_info) {
  const size_t max_chars = std::size(driver_info.DeviceName);
  size_t len = 0;
  while (len < max_chars && driver_info.DeviceName[len] != L'\0') {
    ++len;
  }
  return std::wstring(driver_info.DeviceName, len);
}

bool ReleaseStartedRawMount(const EVENT_DRIVER_INFO &driver_info,
                            const std::wstring &mount_point, DWORD timeout_ms) {
  const std::wstring device_name = ExtractDeviceNameFromDriverInfo(driver_info);
  NTSTATUS open_status = STATUS_UNSUCCESSFUL;
  if (!device_name.empty()) {
    const std::wstring nt_path = KernelDeviceToNtPath(device_name);
    auto opened = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    open_status = opened.status;
    if (opened.ok()) {
      const FsctlOutcome res =
          SendFsctlBounded(opened.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                           nullptr, 0, timeout_ms);
      if (res.succeeded_strict()) {
        return true;
      }
    }
  }
  if (mount_point.empty()) {
    // DokanGlobalEventRelease rejects empty mount points; treat the mount as
    // released only when the device object is already absent.
    return !device_name.empty() &&
           (open_status == STATUS_OBJECT_NAME_NOT_FOUND ||
            open_status == STATUS_OBJECT_PATH_NOT_FOUND);
  }
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  if (global.ok()) {
    const FsctlOutcome fallback =
        ReleaseMountByNameRaw(global.value->get(), mount_point, timeout_ms);
    if (fallback.succeeded_strict()) {
      return true;
    }
  }
  return WaitUntilMountAbsent(mount_point, timeout_ms);
}

void RunEventStartRaceWorker(const std::shared_ptr<SyncBarrier> &start_barrier,
                             const std::shared_ptr<std::atomic<bool>> &stop,
                             const std::shared_ptr<std::string> &error_out,
                             const std::vector<uint8_t> &start_in,
                             const std::wstring &mount_point,
                             DWORD timeout_ms) {
  if (!start_barrier->ArriveAndWait()) {
    return;
  }
  while (!stop->load(std::memory_order_acquire)) {
    auto h = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
    if (!h.ok()) {
      if (!IsExpectedUnloadingControlOpenError(h.error)) {
        *error_out = "Unexpected start open error: " +
                     fstest::core::FormatWin32Error(h.error);
        return;
      }
      WaitBoundedMs(5);
      continue;
    }
    EVENT_DRIVER_INFO reply{};
    const FsctlOutcome out = SendFsctlBounded(
        h.value->get(), FSCTL_EVENT_START, start_in.data(),
        static_cast<ULONG>(start_in.size()), &reply, sizeof(reply), timeout_ms);
    h.value->reset();
    if (out.timed_out) {
      *error_out = "FSCTL_EVENT_START timed out";
      return;
    }
    if (out.status == STATUS_DELETE_PENDING) {
      WaitBoundedMs(5);
      continue;
    }
    if (out.status != STATUS_SUCCESS) {
      *error_out = "Unexpected FSCTL_EVENT_START status: " +
                   fstest::core::FormatNtStatus(out.status);
      return;
    }
    if (out.information != sizeof(reply) || reply.Status != DOKAN_MOUNTED) {
      *error_out = "Unexpected FSCTL_EVENT_START reply: info=" +
                   std::to_string(out.information) +
                   " status=" + std::to_string(reply.Status) +
                   " flags=" + std::to_string(reply.Flags);
      return;
    }
    if (!ReleaseStartedRawMount(reply, mount_point, timeout_ms)) {
      MarkMountAbandoned();
      *error_out = "Failed to release raw mount started during race";
      return;
    }
    WaitBoundedMs(5);
  }
}

bool TryUnloadDuringWindow(HANDLE global_handle, DWORD window_ms,
                           DWORD ioctl_timeout_ms, bool *unloaded_out,
                           std::string *error_out) {
  const ULONGLONG start = ::GetTickCount64();
  while (::GetTickCount64() - start < window_ms) {
    const FsctlOutcome out = SendFsctlBounded(
        global_handle, FSCTL_UNLOAD, nullptr, 0, nullptr, 0, ioctl_timeout_ms);
    if (out.timed_out) {
      *error_out = "FSCTL_UNLOAD timed out during race";
      return false;
    }
    if (out.status == STATUS_SUCCESS) {
      *unloaded_out = true;
      return true;
    }
    if (out.status != STATUS_DEVICE_BUSY) {
      *error_out = "Unexpected FSCTL_UNLOAD status during race: " +
                   fstest::core::FormatNtStatus(out.status);
      return false;
    }
    ::SwitchToThread();
  }
  return true;
}

MountConfig MakeMountManagerJunctionConfig() {
  MountConfig cfg;
  cfg.kind = MountKind::kJunction;
  cfg.extra_options = DOKAN_OPTION_MOUNT_MANAGER;
  return cfg;
}

FsctlOutcome SendUnloadWithBusyRetry(HANDLE global_handle, DWORD timeout_ms) {
  const ULONGLONG start = ::GetTickCount64();
  for (;;) {
    const FsctlOutcome out = SendFsctlBounded(
        global_handle, FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
    if (out.timed_out || out.status != STATUS_DEVICE_BUSY ||
        ::GetTickCount64() - start >= timeout_ms) {
      return out;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

bool CallDriverUnloadWithBusyRetry(DWORD timeout_ms, DWORD *last_error_out) {
  const ULONGLONG start = ::GetTickCount64();
  for (;;) {
    ::SetLastError(ERROR_SUCCESS);
    if (GetDokanApi().DriverUnload() != FALSE) {
      *last_error_out = ERROR_SUCCESS;
      return true;
    }
    const DWORD err = ::GetLastError();
    if (err != static_cast<DWORD>(ERROR_BUSY) ||
        ::GetTickCount64() - start >= timeout_ms) {
      *last_error_out = err;
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
}

void VerifyFreshMountRoundTrip(DWORD timeout_ms,
                               const MountConfig &cfg = MountConfig{}) {
  auto fs = ControllableFs::Create(L"UnloadReload");
  fs->SeedFile(L"\\probe.txt", {'o', 'k'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  if (!WaitForDispatchReady(fs, mount, timeout_ms, &error)) {
    const DWORD attrs = ::GetFileAttributesW(mount.mount_point().c_str());
    const DWORD attrs_err =
        (attrs == INVALID_FILE_ATTRIBUTES) ? ::GetLastError() : ERROR_SUCCESS;
    const std::wstring diag_probe = mount.Path(L"probe.txt");
    fstest::core::UniqueHandle ph(::CreateFileW(
        diag_probe.c_str(), FILE_READ_ATTRIBUTES, fstest::core::kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    const DWORD probe_err = ph.valid() ? ERROR_SUCCESS : ::GetLastError();
    char attr_buf[128];
    std::snprintf(attr_buf, sizeof(attr_buf),
                  "attrs=0x%08lX(err=%lu) probe_err=%lu",
                  static_cast<unsigned long>(attrs),
                  static_cast<unsigned long>(attrs_err),
                  static_cast<unsigned long>(probe_err));
    FAIL() << error << " (vol_dev='"
           << fstest::core::WideToUtf8(mount.VolumeDevicePath()) << "' "
           << attr_buf << ")";
  }

  const std::wstring probe_path = mount.Path(L"probe.txt");
  fstest::core::UniqueHandle h(
      ::CreateFileW(probe_path.c_str(), GENERIC_READ, fstest::core::kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  char buf[8] = {};
  DWORD read_bytes = 0;
  ASSERT_NE(::ReadFile(h.get(), buf, sizeof(buf), &read_bytes, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(std::string_view(buf, read_bytes), "ok");
  h.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
}

TEST(UnloadSuite, UnprivilegedCallerDenied) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const HANDLE global_handle = global.value->get();

  fstest::core::UniqueHandle filtered;
  std::string error;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered, &error)) << error;
  RunImpersonatedCheck("filtered-admin", filtered.get(), /*is_primary=*/true,
                       timeout_ms,
                       [global_handle, timeout_ms](std::string *detail_out) {
                         return VerifyUnloadDeniedOnHandle(
                             global_handle, timeout_ms, detail_out);
                       });

  fstest::core::UniqueHandle low_il;
  ASSERT_TRUE(CreateLowIntegrityToken(&low_il, &error)) << error;
  RunImpersonatedCheck("low-integrity", low_il.get(), /*is_primary=*/true,
                       timeout_ms,
                       [global_handle, timeout_ms](std::string *detail_out) {
                         return VerifyUnloadDeniedOnHandle(
                             global_handle, timeout_ms, detail_out);
                       });

  global.value->reset();
  ULONG version = 0;
  ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
  EXPECT_EQ(version, kDefaultDriverVersion);
}

TEST(UnloadSuite, ActiveMountReturnsDeviceBusy) {
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto fs = ControllableFs::Create(L"UnloadBusyMount");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const FsctlOutcome outcome = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(outcome.timed_out);
  EXPECT_EQ(outcome.status, STATUS_DEVICE_BUSY)
      << fstest::core::FormatNtStatus(outcome.status);
  global.value->reset();

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().DriverUnload(), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_BUSY));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
}

TEST(UnloadSuite, ExtraControlHandleReturnsDeviceBusy) {
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto h1 = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(h1.ok()) << fstest::core::FormatWin32Error(h1.error);
  auto h2 = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(h2.ok()) << fstest::core::FormatWin32Error(h2.error);

  const FsctlOutcome outcome = SendFsctlBounded(
      h1.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(outcome.timed_out);
  EXPECT_EQ(outcome.status, STATUS_DEVICE_BUSY)
      << fstest::core::FormatNtStatus(outcome.status);

  h2.value->reset();
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().DriverUnload(), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_BUSY));

  h1.value->reset();
  ULONG version = 0;
  std::string error;
  ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
  EXPECT_EQ(version, kDefaultDriverVersion);
}

TEST(UnloadSuite, DoubleUnloadIdempotentAndRejectsEventStartThenReloads) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;

  ScopedDriverReloadGuard reload_guard(timeout_ms);
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  const FsctlOutcome first =
      SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
  ASSERT_TRUE(first.succeeded_strict())
      << "timed_out=" << first.timed_out
      << " status=" << fstest::core::FormatNtStatus(first.status);

  const FsctlOutcome second = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(second.succeeded_strict())
      << "timed_out=" << second.timed_out
      << " status=" << fstest::core::FormatNtStatus(second.status);

  RawEventStartParams start_params;
  start_params.device_type = DOKAN_DISK_FILE_SYSTEM;
  start_params.mount_point = slot.mount_point();
  const std::vector<uint8_t> start_in = PackEventStart(start_params);
  EVENT_DRIVER_INFO start_reply{};
  const FsctlOutcome start_out =
      SendFsctlBounded(global.value->get(), FSCTL_EVENT_START, start_in.data(),
                       static_cast<ULONG>(start_in.size()), &start_reply,
                       sizeof(start_reply), timeout_ms);
  EXPECT_FALSE(start_out.timed_out);
  EXPECT_EQ(start_out.status, STATUS_DELETE_PENDING)
      << fstest::core::FormatNtStatus(start_out.status);

  auto reopen = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  EXPECT_FALSE(reopen.ok()) << "Global control device reopened after unload";
  if (!reopen.ok()) {
    EXPECT_TRUE(IsExpectedUnloadingControlOpenError(reopen.error))
        << fstest::core::FormatWin32Error(reopen.error);
  }

  global.value->reset();

  DWORD last_state = 0;
  EXPECT_TRUE(WaitForDriverServiceState(SERVICE_STOPPED, kServiceStopTimeoutMs,
                                        &last_state, &error))
      << error;

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(GetDokanApi().DriverUnload(), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));

  ASSERT_NO_FATAL_FAILURE(ExpectFltmcCleanAfterUnload(timeout_ms));

  ASSERT_TRUE(reload_guard.ReloadNow(timeout_ms, &error)) << error;
  ULONG version = 0;
  ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
  EXPECT_EQ(version, kDefaultDriverVersion);

  slot.Release();
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshMountRoundTrip(timeout_ms, MakeMountManagerJunctionConfig()));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

TEST(UnloadSuite, DokanDriverUnloadStopsIdleDriverAndReloads) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  ScopedDriverReloadGuard reload_guard(timeout_ms);
  // Exercise a Mount Manager junction both before and immediately after reload
  // so the seeded MountId avoids post-reload collisions even when this test
  // runs standalone (Mount Manager record non-growth on build 19041+ is
  // verified directly by MountManagerQueryPointsDoesNotGrowAfterUnmount).
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshMountRoundTrip(timeout_ms, MakeMountManagerJunctionConfig()));
  DWORD unload_error = ERROR_SUCCESS;
  ASSERT_TRUE(CallDriverUnloadWithBusyRetry(timeout_ms, &unload_error))
      << fstest::core::FormatWin32Error(unload_error);

  DWORD state = 0;
  std::string error;
  ASSERT_TRUE(QueryDriverServiceState(&state, &error)) << error;
  EXPECT_EQ(state, static_cast<DWORD>(SERVICE_STOPPED));
  ASSERT_NO_FATAL_FAILURE(ExpectFltmcCleanAfterUnload(timeout_ms));
  ASSERT_NO_FATAL_FAILURE(ExpectNoLingeringDokanObjectsAfterUnload());

  ASSERT_TRUE(reload_guard.ReloadNow(timeout_ms, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshMountRoundTrip(timeout_ms, MakeMountManagerJunctionConfig()));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

TEST(UnloadSuite, MountManagerQueryPointsDoesNotGrowAfterUnmount) {
  if (!SupportsMountMgrVolumeRemoval()) {
    GTEST_SKIP() << "Mount Manager non-PnP volume removal requires Windows 10 "
                    "2004 (build 19041) or later (host: "
                 << fstest::core::GetOsInfo().version_string << ").";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountMgrPointsSnapshot before;
  std::string error;
  ASSERT_TRUE(QueryMountManagerPoints(&before, &error)) << error;
  ASSERT_TRUE(before.dokan_entries.empty())
      << "Unexpected pre-existing Dokan Mount Manager entries: "
      << JoinStrings(before.dokan_entries, "; ");

  for (int cycle = 0; cycle < 3; ++cycle) {
    SCOPED_TRACE("Mount Manager cycle " + std::to_string(cycle));
    ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(
        timeout_ms, MakeMountManagerJunctionConfig()));
  }

  MountMgrPointsSnapshot after;
  ASSERT_TRUE(QueryMountManagerPoints(&after, &error)) << error;
  EXPECT_TRUE(after.dokan_entries.empty())
      << "Lingering Dokan Mount Manager entries after unmount: "
      << JoinStrings(after.dokan_entries, "; ");
  EXPECT_LE(after.required_bytes, before.required_bytes)
      << "IOCTL_MOUNTMGR_QUERY_POINTS required buffer grew from "
      << before.required_bytes << " bytes (" << before.total_points
      << " points) to " << after.required_bytes << " bytes ("
      << after.total_points << " points)";
}

TEST(UnloadSuite, ConcurrentUnloadRacesControlOpensAndEventStart) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  ASSERT_NE(GetDokanApi().DriverUnload, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  ScopedDriverReloadGuard reload_guard(timeout_ms);
  RawEventStartParams start_params;
  start_params.device_type = DOKAN_DISK_FILE_SYSTEM;
  start_params.mount_point = slot.mount_point();
  const std::vector<uint8_t> start_in = PackEventStart(start_params);
  const std::wstring mount_point = slot.mount_point();

  const DWORD open_join_ms = ClampGateSafetyTimeoutMs(timeout_ms);
  const uint64_t start_join_64 =
      static_cast<uint64_t>(timeout_ms) * 4u +
      static_cast<uint64_t>(kCancelDrainTimeoutMs) * 3u;
  const DWORD start_join_ms = (start_join_64 < static_cast<uint64_t>(INFINITE))
                                  ? static_cast<DWORD>(start_join_64)
                                  : (INFINITE - 1u);

  for (int round = 0; round < 2; ++round) {
    SCOPED_TRACE("Concurrent unload race round " + std::to_string(round));
    auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

    auto start_barrier = std::make_shared<SyncBarrier>(3);
    auto open_stop = std::make_shared<std::atomic<bool>>(false);
    auto start_stop = std::make_shared<std::atomic<bool>>(false);
    auto open_error = std::make_shared<std::string>();
    auto start_error = std::make_shared<std::string>();

    ScopedWorker open_worker(open_join_ms);
    ScopedWorker start_worker(start_join_ms);
    BarrierAbortGuard barrier_guard(start_barrier);
    StopFlagGuard open_stop_guard(open_stop);
    StopFlagGuard start_stop_guard(start_stop);
    ASSERT_TRUE(
        open_worker.Start([start_barrier, open_stop, open_error, timeout_ms] {
          RunControlOpenRaceWorker(start_barrier, open_stop, open_error,
                                   timeout_ms);
        }));
    ASSERT_TRUE(start_worker.Start([start_barrier, start_stop, start_error,
                                    start_in, mount_point, timeout_ms] {
      RunEventStartRaceWorker(start_barrier, start_stop, start_error, start_in,
                              mount_point, timeout_ms);
    }));
    ASSERT_TRUE(start_barrier->ArriveAndWait());

    bool unloaded = false;
    std::string race_err;
    ASSERT_TRUE(TryUnloadDuringWindow(global.value->get(), 250u, timeout_ms,
                                      &unloaded, &race_err))
        << race_err;

    start_stop->store(true, std::memory_order_release);
    ASSERT_TRUE(start_worker.Join(start_join_ms))
        << "start_worker did not exit";
    ASSERT_TRUE(start_error->empty()) << *start_error;

    if (!unloaded) {
      ASSERT_TRUE(TryUnloadDuringWindow(global.value->get(), 150u, timeout_ms,
                                        &unloaded, &race_err))
          << race_err;
    }

    open_stop->store(true, std::memory_order_release);
    ASSERT_TRUE(open_worker.Join(open_join_ms)) << "open_worker did not exit";
    ASSERT_TRUE(open_error->empty()) << *open_error;

    if (!unloaded) {
      const FsctlOutcome out =
          SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
      ASSERT_TRUE(out.succeeded_strict())
          << "timed_out=" << out.timed_out
          << " status=" << fstest::core::FormatNtStatus(out.status);
    }
    global.value->reset();

    DWORD last_state = 0;
    EXPECT_TRUE(WaitForDriverServiceState(
        SERVICE_STOPPED, kServiceStopTimeoutMs, &last_state, &error))
        << error;
    ASSERT_NO_FATAL_FAILURE(ExpectFltmcCleanAfterUnload(timeout_ms));

    ASSERT_TRUE(reload_guard.ReloadNow(timeout_ms, &error)) << error;
    ULONG version = 0;
    ASSERT_TRUE(QueryDriverVersionRaw(&version, timeout_ms, &error)) << error;
    EXPECT_EQ(version, kDefaultDriverVersion);
  }

  slot_guard.Disarm();
  slot.Release();
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

constexpr DWORD kRacePageSize = 4096u;
constexpr size_t kRaceMappedPages = 16u;

// Isolated POD-only SEH wrapper (no C++ destructors, avoiding MSVC C2712) so
// paging faults aborted by a concurrent FSCTL_EVENT_RELEASE return false.
bool TryTouchMappedPage(volatile uint8_t *page, bool write,
                        uint8_t value) noexcept {
  __try {
    if (write) {
      *page = value;
    } else {
      const uint8_t observed = *page;
      static_cast<void>(observed);
    }
    return true;
  } __except (GetExceptionCode() == static_cast<DWORD>(STATUS_IN_PAGE_ERROR)
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

struct UnmountIoRaceTotals {
  uint64_t lock_ops = 0;
  uint64_t unlock_ops = 0;
  uint64_t read_ops = 0;
  uint64_t write_ops = 0;
  uint64_t dir_ops = 0;
  uint64_t vol_ops = 0;
  uint64_t sec_ops = 0;
  uint64_t paging_ops = 0;
};

struct UnmountIoRaceState {
  explicit UnmountIoRaceState(int parties) : barrier(parties) {}
  SyncBarrier barrier;
  std::shared_ptr<std::atomic<bool>> stop =
      std::make_shared<std::atomic<bool>>(false);
  std::atomic<bool> unmount_started{false};
  std::atomic<uint64_t> lock_ops{0};
  std::atomic<uint64_t> unlock_ops{0};
  std::atomic<uint64_t> read_ops{0};
  std::atomic<uint64_t> write_ops{0};
  std::atomic<uint64_t> dir_ops{0};
  std::atomic<uint64_t> vol_ops{0};
  std::atomic<uint64_t> sec_ops{0};
  std::atomic<uint64_t> paging_ops{0};
  BoundedErrorLog errors{12u};

  bool AllWorkersStarted() const noexcept {
    return unlock_ops.load(std::memory_order_relaxed) > 0u &&
           read_ops.load(std::memory_order_relaxed) > 0u &&
           write_ops.load(std::memory_order_relaxed) > 0u &&
           sec_ops.load(std::memory_order_relaxed) > 0u &&
           paging_ops.load(std::memory_order_relaxed) > 0u;
  }
};

void RunUserModeLockRaceWorker(const std::shared_ptr<UnmountIoRaceState> &state,
                               const std::wstring &path, DWORD timeout_ms) {
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, fstest::core::kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  const DWORD open_err = h.valid() ? ERROR_SUCCESS : ::GetLastError();
  AsyncRequestGuard guard{h.get(), std::make_unique<AsyncRequest>(64u)};
  const DWORD req_err = guard.req->valid() ? ERROR_SUCCESS : ::GetLastError();
  const bool ready = h.valid() && guard.req->valid();
  if (!ready) {
    state->errors.Add(
        "lock worker setup failed: " +
        fstest::core::FormatWin32Error(h.valid() ? req_err : open_err));
  }
  if (!state->barrier.ArriveAndWait() || !ready) {
    return;
  }
  constexpr DWORD kLockLen = 64u;
  uint32_t iter = 0;
  while (!state->stop->load(std::memory_order_acquire)) {
    const DWORD offset = (iter & 7u) * kLockLen;
    guard.req->Reset(offset);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::LockFileEx(
        h.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
        kLockLen, 0, &guard.req->ov);
    if (!FinishOverlappedForUnmountRace(
            h.get(), ok, guard.req.get(), timeout_ms,
            UnmountRaceOp::kWriteLockOrQuery, state->unmount_started,
            "LockFileEx", &state->errors)) {
      break;
    }
    state->lock_ops.fetch_add(1u, std::memory_order_relaxed);
    if (!UnlockFileRangeForUnmountRace(h.get(), offset, kLockLen,
                                       state->unmount_started,
                                       &state->errors)) {
      break;
    }
    state->unlock_ops.fetch_add(1u, std::memory_order_relaxed);
    ++iter;
  }
  guard.CancelAndDrain();
  h.reset();
}

void RunAsyncDataIoRaceWorker(const std::shared_ptr<UnmountIoRaceState> &state,
                              const std::wstring &path, bool is_write,
                              DWORD timeout_ms) {
  const DWORD access = is_write ? GENERIC_WRITE : GENERIC_READ;
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), access, fstest::core::kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  const DWORD open_err = h.valid() ? ERROR_SUCCESS : ::GetLastError();
  AsyncRequestGuard guard{h.get(),
                          std::make_unique<AsyncRequest>(kRacePageSize)};
  const DWORD req_err = guard.req->valid() ? ERROR_SUCCESS : ::GetLastError();
  const bool ready = h.valid() && guard.req->valid();
  if (!ready) {
    state->errors.Add(
        std::string(is_write ? "write" : "read") + " worker setup failed: " +
        fstest::core::FormatWin32Error(h.valid() ? req_err : open_err));
  }
  if (!state->barrier.ArriveAndWait() || !ready) {
    return;
  }
  if (is_write) {
    std::memset(guard.req->bytes(), 0x6Bu, kRacePageSize);
  }
  uint64_t iter = 0;
  while (!state->stop->load(std::memory_order_acquire)) {
    const uint64_t offset = (iter & 15u) * kRacePageSize;
    guard.req->Reset(offset);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = is_write
                        ? ::WriteFile(h.get(), guard.req->bytes(),
                                      kRacePageSize, nullptr, &guard.req->ov)
                        : ::ReadFile(h.get(), guard.req->bytes(), kRacePageSize,
                                     nullptr, &guard.req->ov);
    const UnmountRaceOp op =
        is_write ? UnmountRaceOp::kWriteLockOrQuery : UnmountRaceOp::kRead;
    if (!FinishOverlappedForUnmountRace(h.get(), ok, guard.req.get(),
                                        timeout_ms, op, state->unmount_started,
                                        is_write ? "WriteFile" : "ReadFile",
                                        &state->errors)) {
      break;
    }
    if (is_write) {
      state->write_ops.fetch_add(1u, std::memory_order_relaxed);
    } else {
      state->read_ops.fetch_add(1u, std::memory_order_relaxed);
    }
    ++iter;
  }
  guard.CancelAndDrain();
  h.reset();
}

bool RunOneQueryIteration(HANDLE dir_h, HANDLE sec_h,
                          std::vector<uint64_t> *dir_buf,
                          std::vector<uint8_t> *sd_buf,
                          UnmountIoRaceState *state) {
  if (::GetFileInformationByHandleEx(
          dir_h, FileIdBothDirectoryRestartInfo, dir_buf->data(),
          static_cast<DWORD>(dir_buf->size() * sizeof(uint64_t))) == FALSE) {
    const DWORD err = ::GetLastError();
    if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                  state->unmount_started)) {
      state->errors.Add("GetFileInformationByHandleEx failed: " +
                        fstest::core::FormatWin32Error(err));
    }
    return false;
  }
  state->dir_ops.fetch_add(1u, std::memory_order_relaxed);

  wchar_t vol_name[64] = {};
  if (::GetVolumeInformationByHandleW(
          sec_h, vol_name, static_cast<DWORD>(std::size(vol_name)), nullptr,
          nullptr, nullptr, nullptr, 0) == FALSE) {
    const DWORD err = ::GetLastError();
    if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                  state->unmount_started)) {
      state->errors.Add("GetVolumeInformationByHandleW failed: " +
                        fstest::core::FormatWin32Error(err));
    }
    return false;
  }
  state->vol_ops.fetch_add(1u, std::memory_order_relaxed);

  DWORD needed = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL sec_ok = ::GetKernelObjectSecurity(
      sec_h, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      sd_buf->data(), static_cast<DWORD>(sd_buf->size()), &needed);
  if (sec_ok == FALSE) {
    const DWORD err = ::GetLastError();
    // ControllableFs::HandleGetFileSecurity returns STATUS_NOT_IMPLEMENTED, and
    // DispatchQuerySecurity falls back to DefaultGetFileSecurity (returning a
    // default descriptor or STATUS_BUFFER_OVERFLOW ->
    // ERROR_INSUFFICIENT_BUFFER) after traversing DokanDispatchQuerySecurity's
    // MDL + pending-IRP path.
    if (err != ERROR_INSUFFICIENT_BUFFER) {
      if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                    state->unmount_started)) {
        state->errors.Add("GetKernelObjectSecurity failed: " +
                          fstest::core::FormatWin32Error(err));
      }
      return false;
    }
  }
  state->sec_ops.fetch_add(1u, std::memory_order_relaxed);
  return true;
}

void RunQueryRaceWorker(const std::shared_ptr<UnmountIoRaceState> &state,
                        const std::wstring &dir_path,
                        const std::wstring &sec_path) {
  fstest::core::UniqueHandle dir_h(
      ::CreateFileW(dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
                    fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  const DWORD dir_err = dir_h.valid() ? ERROR_SUCCESS : ::GetLastError();
  fstest::core::UniqueHandle sec_h(::CreateFileW(
      sec_path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
      fstest::core::kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
      nullptr));
  const DWORD sec_err = sec_h.valid() ? ERROR_SUCCESS : ::GetLastError();
  const bool ready = dir_h.valid() && sec_h.valid();
  if (!ready) {
    state->errors.Add(
        "query worker setup failed: " +
        fstest::core::FormatWin32Error(dir_h.valid() ? sec_err : dir_err));
  }
  if (!state->barrier.ArriveAndWait() || !ready) {
    return;
  }
  std::vector<uint64_t> dir_buf(512u, 0u);
  std::vector<uint8_t> sd_buf(512u, 0u);
  while (!state->stop->load(std::memory_order_acquire)) {
    if (!RunOneQueryIteration(dir_h.get(), sec_h.get(), &dir_buf, &sd_buf,
                              state.get())) {
      break;
    }
  }
  sec_h.reset();
  dir_h.reset();
}

void RunPagingIoRaceWorker(const std::shared_ptr<UnmountIoRaceState> &state,
                           const std::wstring &path) {
  constexpr size_t kViewBytes = kRaceMappedPages * kRacePageSize;
  fstest::core::UniqueHandle file_h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, fstest::core::kShareAll,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle mapping;
  if (file_h.valid()) {
    mapping.reset(::CreateFileMappingW(file_h.get(), nullptr, PAGE_READWRITE, 0,
                                       0, nullptr));
  }
  void *view = nullptr;
  if (mapping.valid()) {
    view = ::MapViewOfFile(mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                           kViewBytes);
  }
  if (view == nullptr) {
    state->errors.Add("paging worker mapping failed: " +
                      fstest::core::FormatWin32Error(::GetLastError()));
  }
  if (!state->barrier.ArriveAndWait() || view == nullptr) {
    if (view != nullptr) {
      static_cast<void>(::UnmapViewOfFile(view));
    }
    return;
  }
  auto *base = static_cast<uint8_t *>(view);
  size_t iter = 0;
  while (!state->stop->load(std::memory_order_acquire)) {
    const size_t page_idx = iter % kRaceMappedPages;
    uint8_t *page = base + page_idx * kRacePageSize;
    const bool write = (page_idx & 1u) != 0u;
    if (!TryTouchMappedPage(page, write, static_cast<uint8_t>(iter & 0xFFu))) {
      if (!state->unmount_started.load(std::memory_order_acquire)) {
        state->errors.Add("STATUS_IN_PAGE_ERROR before unmount started");
      }
      break;
    }
    if (write && ::FlushViewOfFile(page, kRacePageSize) == FALSE) {
      const DWORD err = ::GetLastError();
      if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                    state->unmount_started)) {
        state->errors.Add("FlushViewOfFile failed: " +
                          fstest::core::FormatWin32Error(err));
      }
      break;
    }
    state->paging_ops.fetch_add(1u, std::memory_order_relaxed);
    ++iter;
  }
  static_cast<void>(::UnmapViewOfFile(view));
  mapping.reset();
  file_h.reset();
}

void RunAsyncLockAndIoUnmountRound(bool is_network, int round, DWORD timeout_ms,
                                   UnmountIoRaceTotals *totals) {
  SCOPED_TRACE("network=" + std::to_string(is_network) +
               " round=" + std::to_string(round));
  auto fs = ControllableFs::Create(L"AsyncIoUnmount");
  const size_t kDataBytes = kRaceMappedPages * kRacePageSize;
  fs->SeedFile(L"\\lock.bin", std::vector<uint8_t>(kRacePageSize * 2u, 0x11u));
  fs->SeedFile(L"\\read.bin", std::vector<uint8_t>(kDataBytes, 0x22u));
  fs->SeedFile(L"\\write.bin", std::vector<uint8_t>(kDataBytes, 0x33u));
  fs->SeedFile(L"\\mapped.bin", std::vector<uint8_t>(kDataBytes, 0x44u));
  fs->SeedFile(L"\\sec.bin", std::vector<uint8_t>(64u, 0x55u));
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\entry.txt", {'e'});

  // ControllableFs defaults lock/unlock to STATUS_NOT_IMPLEMENTED; install
  // single-owner hooks for the isolated lock.bin before mounting.
  ScopedClearHooks clear_hooks(fs);
  auto allow_lock = [](const OpContext &ctx, NTSTATUS *st) {
    if (ctx.normalized_path != L"\\LOCK.BIN") {
      return false;
    }
    *st = STATUS_SUCCESS;
    return true;
  };
  fs->SetHook(FsOp::kLockFile, allow_lock);
  fs->SetHook(FsOp::kUnlockFile, allow_lock);

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_FILELOCK_USER_MODE;
  if (is_network) {
    cfg.extra_options |= DOKAN_OPTION_NETWORK;
    cfg.unc_name = MakeUniqueTestUncName(L"iorace", round);
  }

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring mount_point = mount.mount_point();
  auto rel_global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(rel_global.ok())
      << fstest::core::FormatWin32Error(rel_global.error);

  auto state = std::make_shared<UnmountIoRaceState>(6);
  std::vector<ScopedWorker> workers;
  workers.reserve(5u);
  BarrierAbortGuard barrier_guard{
      std::shared_ptr<SyncBarrier>(state, &state->barrier)};
  StopFlagGuard stop_guard(state->stop);

  const std::wstring lock_path = mount.Path(L"lock.bin");
  const std::wstring read_path = mount.Path(L"read.bin");
  const std::wstring write_path = mount.Path(L"write.bin");
  const std::wstring dir_path = mount.Path(L"dir");
  const std::wstring sec_path = mount.Path(L"sec.bin");
  const std::wstring mapped_path = mount.Path(L"mapped.bin");

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, lock_path, timeout_ms] {
    RunUserModeLockRaceWorker(state, lock_path, timeout_ms);
  }));
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, read_path, timeout_ms] {
    RunAsyncDataIoRaceWorker(state, read_path, /*is_write=*/false, timeout_ms);
  }));
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, write_path, timeout_ms] {
    RunAsyncDataIoRaceWorker(state, write_path, /*is_write=*/true, timeout_ms);
  }));
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, dir_path, sec_path] {
    RunQueryRaceWorker(state, dir_path, sec_path);
  }));
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start(
      [state, mapped_path] { RunPagingIoRaceWorker(state, mapped_path); }));

  ASSERT_TRUE(state->barrier.ArriveAndWait());
  const DWORD warm_ms = (timeout_ms < 2000u) ? timeout_ms : 2000u;
  const ULONGLONG warm_deadline = ::GetTickCount64() + warm_ms;
  while (!state->AllWorkersStarted() && ::GetTickCount64() < warm_deadline) {
    WaitBoundedMs(2u);
  }

  state->unmount_started.store(true, std::memory_order_release);
  const FsctlOutcome rel =
      ReleaseMountByNameRaw(rel_global.value->get(), mount_point, timeout_ms);
  rel_global.value->reset();
  EXPECT_TRUE(rel.succeeded_strict())
      << "FSCTL_EVENT_RELEASE failed: timed_out=" << rel.timed_out
      << " status=" << fstest::core::FormatNtStatus(rel.status);
  state->stop->store(true, std::memory_order_release);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  for (size_t i = 0; i < workers.size(); ++i) {
    EXPECT_TRUE(workers[i].Join(timeout_ms))
        << "race worker " << i << " stayed blocked after FSCTL_EVENT_RELEASE";
  }
  for (const std::string &e : state->errors.Take()) {
    ADD_FAILURE() << e;
  }
  totals->lock_ops += state->lock_ops.load(std::memory_order_relaxed);
  totals->unlock_ops += state->unlock_ops.load(std::memory_order_relaxed);
  totals->read_ops += state->read_ops.load(std::memory_order_relaxed);
  totals->write_ops += state->write_ops.load(std::memory_order_relaxed);
  totals->dir_ops += state->dir_ops.load(std::memory_order_relaxed);
  totals->vol_ops += state->vol_ops.load(std::memory_order_relaxed);
  totals->sec_ops += state->sec_ops.load(std::memory_order_relaxed);
  totals->paging_ops += state->paging_ops.load(std::memory_order_relaxed);

  ASSERT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
}

void WaitStoppedAndReload(const ScopedDriverReloadGuard &reload_guard,
                          DWORD timeout_ms, bool check_objects) {
  DWORD last_state = 0;
  std::string error;
  ASSERT_TRUE(WaitForDriverServiceState(SERVICE_STOPPED, kServiceStopTimeoutMs,
                                        &last_state, &error))
      << error;
  if (check_objects) {
    ASSERT_NO_FATAL_FAILURE(ExpectFltmcCleanAfterUnload(timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectNoLingeringDokanObjectsAfterUnload());
  }
  ASSERT_TRUE(reload_guard.ReloadNow(timeout_ms, &error)) << error;
}

// Stresses concurrent user-mode lock, async read/write, query, and paging I/O
// against FSCTL_EVENT_RELEASE followed by FSCTL_UNLOAD. This test does not
// enable or query Driver Verifier itself; run with Driver Verifier Special Pool
// enabled (for example, `verifier /standard /driver dokan3.sys`) to trap
// use-after-free accesses during teardown.
TEST(UnloadSuite, AsyncLockAndIoRaceUnmountUnderSpecialPool) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);

  UnmountIoRaceTotals totals;
  constexpr int kRoundsPerKind = 3;
  for (const bool is_network : {false, true}) {
    for (int round = 0; round < kRoundsPerKind; ++round) {
      ASSERT_NO_FATAL_FAILURE(RunAsyncLockAndIoUnmountRound(
          is_network, round, timeout_ms, &totals));
    }
  }

  EXPECT_GT(totals.lock_ops, 0u);
  EXPECT_GT(totals.unlock_ops, 0u);
  EXPECT_GT(totals.read_ops, 0u);
  EXPECT_GT(totals.write_ops, 0u);
  EXPECT_GT(totals.dir_ops, 0u);
  EXPECT_GT(totals.vol_ops, 0u);
  EXPECT_GT(totals.sec_ops, 0u);
  EXPECT_GT(totals.paging_ops, 0u);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const FsctlOutcome unload =
      SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
  ASSERT_TRUE(unload.succeeded_strict())
      << "timed_out=" << unload.timed_out
      << " status=" << fstest::core::FormatNtStatus(unload.status);
  global.value->reset();

  ASSERT_NO_FATAL_FAILURE(
      WaitStoppedAndReload(reload_guard, timeout_ms, /*check_objects=*/true));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

struct RawMountReleaseGuard {
  EVENT_DRIVER_INFO info{};
  std::wstring mount_point;
  DWORD timeout_ms = 15000;
  bool armed = false;

  ~RawMountReleaseGuard() {
    if (armed && !ReleaseStartedRawMount(info, mount_point, timeout_ms)) {
      MarkMountAbandoned();
    }
  }
};

void RunFailedCreateProbeWorker(const std::shared_ptr<SyncBarrier> &barrier,
                                const std::shared_ptr<std::atomic<bool>> &stop,
                                const std::shared_ptr<std::string> &error_out,
                                const std::wstring &target_nt) {
  if (!barrier->ArriveAndWait()) {
    return;
  }
  while (!stop->load(std::memory_order_acquire)) {
    const auto res =
        OpenNtObject(target_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     fstest::core::kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    if (res.ok()) {
      *error_out = "Post-dismount open unexpectedly succeeded";
      return;
    }
    if (res.status == STATUS_OBJECT_NAME_NOT_FOUND ||
        res.status == STATUS_OBJECT_PATH_NOT_FOUND) {
      return;
    }
    ::SwitchToThread();
  }
}

void RunScopedCloseAndUnloadRound(const ScopedDriverReloadGuard &reload_guard,
                                  bool is_network, int round, bool concurrent,
                                  DWORD timeout_ms, int *first_try_busy_count) {
  SCOPED_TRACE("scoped network=" + std::to_string(is_network) +
               " round=" + std::to_string(round) +
               " concurrent=" + std::to_string(concurrent));
  auto fs = ControllableFs::Create(L"CloseUnload");
  fs->SeedFile(L"\\probe.txt", {'o', 'k'});

  MountConfig cfg;
  if (is_network) {
    cfg.extra_options = DOKAN_OPTION_NETWORK;
    cfg.unc_name = MakeUniqueTestUncName(L"unlcls", round);
  }
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);
  const std::wstring mount_point = mount.mount_point();
  const std::wstring probe_path = mount.Path(L"probe.txt");

  auto held_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(probe_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                    fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(held_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  // Synchronous failed IRP_MJ_CREATE (UncleanCount != 0 with FILE_CREATE hits
  // STATUS_OBJECT_NAME_COLLISION in DokanDispatchCreate before pending).
  ::SetLastError(ERROR_SUCCESS);
  fstest::core::UniqueHandle dup_h(::CreateFileW(
      probe_path.c_str(), FILE_READ_ATTRIBUTES, fstest::core::kShareAll,
      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_FALSE(dup_h.valid());
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_EXISTS));

  // Async failed IRP_MJ_CREATE routed through user mode.
  ::SetLastError(ERROR_SUCCESS);
  fstest::core::UniqueHandle missing_h(
      ::CreateFileW(mount.Path(L"missing.txt").c_str(), FILE_READ_ATTRIBUTES,
                    fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_FALSE(missing_h.valid());
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  ASSERT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));

  const std::wstring fail_target =
      is_network ? (device_nt + L"\\missing.txt") : device_nt;
  const auto post_open =
      OpenNtObject(fail_target, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   fstest::core::kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_FALSE(post_open.ok());
  if (is_network) {
    EXPECT_EQ(post_open.status, STATUS_NO_SUCH_DEVICE)
        << fstest::core::FormatNtStatus(post_open.status);
  } else {
    EXPECT_NE(post_open.status, STATUS_OBJECT_NAME_NOT_FOUND);
    EXPECT_NE(post_open.status, STATUS_OBJECT_PATH_NOT_FOUND);
  }

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const FsctlOutcome while_held = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_FALSE(while_held.timed_out);
  EXPECT_EQ(while_held.status, STATUS_DEVICE_BUSY)
      << fstest::core::FormatNtStatus(while_held.status);

  bool unloaded = false;
  if (concurrent) {
    auto barrier = std::make_shared<SyncBarrier>(3);
    auto stop = std::make_shared<std::atomic<bool>>(false);
    auto probe_err = std::make_shared<std::string>();
    ScopedWorker close_worker(timeout_ms);
    ScopedWorker probe_worker(timeout_ms);
    BarrierAbortGuard barrier_guard(barrier);
    StopFlagGuard stop_guard(stop);
    ASSERT_TRUE(close_worker.Start([barrier, held_h] {
      if (barrier->ArriveAndWait()) {
        held_h->reset();
      }
    }));
    ASSERT_TRUE(probe_worker.Start([barrier, stop, probe_err, fail_target] {
      RunFailedCreateProbeWorker(barrier, stop, probe_err, fail_target);
    }));
    ASSERT_TRUE(barrier->ArriveAndWait());
    std::string race_err;
    ASSERT_TRUE(TryUnloadDuringWindow(global.value->get(), 250u, timeout_ms,
                                      &unloaded, &race_err))
        << race_err;
    stop->store(true, std::memory_order_release);
    ASSERT_TRUE(close_worker.Join(timeout_ms));
    ASSERT_TRUE(probe_worker.Join(timeout_ms));
    EXPECT_TRUE(probe_err->empty()) << *probe_err;
  } else {
    held_h->reset();
    // Local volumes keep Vpb->ReferenceCount >= 1 until IopDeleteFile returns
    // from IRP_MJ_CLOSE, so DokanReleaseVcbOpenRef defers deletion to
    // DokanDismountRetryWorkItem (briefly holding ActiveWorkItems == 1);
    // ScopedMount network mounts may also observe transient MUP/shell probes.
    const FsctlOutcome first = SendFsctlBounded(
        global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
    ASSERT_FALSE(first.timed_out);
    if (first.status == STATUS_SUCCESS) {
      unloaded = true;
    } else {
      ASSERT_EQ(first.status, STATUS_DEVICE_BUSY)
          << fstest::core::FormatNtStatus(first.status);
      ++(*first_try_busy_count);
    }
  }

  if (!unloaded) {
    const FsctlOutcome retry =
        SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
    ASSERT_TRUE(retry.succeeded_strict())
        << "timed_out=" << retry.timed_out
        << " status=" << fstest::core::FormatNtStatus(retry.status);
  }
  global.value->reset();
  ASSERT_NO_FATAL_FAILURE(
      WaitStoppedAndReload(reload_guard, timeout_ms, /*check_objects=*/false));
}

// Raw DOKAN_NETWORK_FILE_SYSTEM mount with a reserved per-session drive letter
// and empty UNCName (no MUP registration, no WM_DEVICECHANGE broadcast):
// FSCTL_EVENT_RELEASE removes the per-session symlink in the caller's context,
// and closing the final handle deletes the VCB/DCB synchronously inside
// DokanReleaseVcbOpenRef before IRP_MJ_CLOSE completes. The volume still mounts
// through FLTMGR.SYS and ActiveControlHandles is shared with dokannp3.dll/MPR
// and the filesystem CDOs, so a transient STATUS_DEVICE_BUSY on the first
// FSCTL_UNLOAD is recorded, probed against device_nt, and strictly retried.
void RunRawNetworkImmediateUnloadRound(
    const ScopedDriverReloadGuard &reload_guard, int round, DWORD timeout_ms,
    bool check_objects, int *first_try_busy_count) {
  SCOPED_TRACE("raw_network round=" + std::to_string(round));
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  RawEventStartParams params;
  params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
  params.flags = DOKAN_EVENT_CURRENT_SESSION;
  params.mount_point = slot.mount_point();
  const std::vector<uint8_t> start_in = PackEventStart(params);
  EVENT_DRIVER_INFO reply{};
  const FsctlOutcome start_out = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_START, start_in.data(),
      static_cast<ULONG>(start_in.size()), &reply, sizeof(reply), timeout_ms);
  // Arm before asserting on status/size (matching RawDriverSession::Start) so
  // a mounted volume reporting an unexpected byte count is still released.
  RawMountReleaseGuard release_guard{
      reply, slot.mount_point(), timeout_ms,
      /*armed=*/start_out.ok() &&
          reply.Status == static_cast<ULONG>(DOKAN_MOUNTED)};
  ASSERT_TRUE(start_out.succeeded_strict())
      << fstest::core::FormatNtStatus(start_out.status);
  ASSERT_EQ(start_out.information, sizeof(reply));
  ASSERT_EQ(reply.Status, static_cast<ULONG>(DOKAN_MOUNTED));

  const std::wstring raw_name = ExtractDeviceNameFromDriverInfo(reply);
  ASSERT_FALSE(raw_name.empty());
  const std::wstring device_nt = KernelDeviceToNtPath(raw_name);

  // Synchronous pre-start failed IRP_MJ_CREATE releases its VCB open ref
  // before completing with STATUS_NO_SUCH_FILE.
  const auto svi_open =
      OpenNtObject(device_nt + L"\\System Volume Information",
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE, fstest::core::kShareAll,
                   FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_FALSE(svi_open.ok());
  EXPECT_EQ(svi_open.status, STATUS_NO_SUCH_FILE)
      << fstest::core::FormatNtStatus(svi_open.status);

  auto held_h = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(held_h.ok()) << fstest::core::FormatNtStatus(held_h.status);

  const FsctlOutcome rel =
      SendFsctlBounded(held_h.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                       nullptr, 0, timeout_ms);
  ASSERT_TRUE(rel.succeeded_strict())
      << fstest::core::FormatNtStatus(rel.status);
  release_guard.armed = false;

  const auto post_fail = OpenNtObject(
      device_nt + L"\\missing.txt", FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      fstest::core::kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_FALSE(post_fail.ok());
  EXPECT_EQ(post_fail.status, STATUS_NO_SUCH_DEVICE)
      << fstest::core::FormatNtStatus(post_fail.status);

  const FsctlOutcome while_held = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_FALSE(while_held.timed_out);
  EXPECT_EQ(while_held.status, STATUS_DEVICE_BUSY)
      << fstest::core::FormatNtStatus(while_held.status);

  held_h.value->reset();
  const ULONGLONG unload_start = ::GetTickCount64();
  const FsctlOutcome immediate = SendFsctlBounded(
      global.value->get(), FSCTL_UNLOAD, nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_FALSE(immediate.timed_out);
  if (immediate.status != STATUS_SUCCESS) {
    ASSERT_EQ(immediate.status, STATUS_DEVICE_BUSY)
        << fstest::core::FormatNtStatus(immediate.status);
    ++(*first_try_busy_count);
    // Distinguish a still-present volume device (e.g. STATUS_NO_SUCH_DEVICE
    // from a transient FLTMGR.SYS/minifilter open, delayed IopDeleteFile, or
    // brief Vpb->ReferenceCount > 0) from an already-deleted device blocked by
    // ActiveControlHandles or ActiveWorkItems (STATUS_OBJECT_NAME_NOT_FOUND).
    // Do not hard-fail on STATUS_NO_SUCH_DEVICE here; the caller bounds
    // raw_net_first_busy < kRawRounds to catch a deterministic synchronous
    // teardown regression. Scope the probe so an unexpected open cannot pin the
    // retry below.
    std::string probe_str;
    {
      const auto busy_probe =
          OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                       fstest::core::kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      EXPECT_FALSE(busy_probe.ok());
      probe_str = fstest::core::FormatNtStatus(busy_probe.status);
    }
    const FsctlOutcome fallback =
        SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
    const ULONGLONG elapsed_ms = ::GetTickCount64() - unload_start;
    std::printf(
        "[unload-test] raw_network round=%d first FSCTL_UNLOAD returned "
        "STATUS_DEVICE_BUSY; device_probe=%s retry_status=%s "
        "elapsed_ms=%llu\n",
        round, probe_str.c_str(),
        fstest::core::FormatNtStatus(fallback.status).c_str(),
        static_cast<unsigned long long>(elapsed_ms));
    ::testing::Test::RecordProperty(
        "raw_network_round" + std::to_string(round) + "_busy_probe", probe_str);
    ASSERT_TRUE(fallback.succeeded_strict())
        << "timed_out=" << fallback.timed_out
        << " status=" << fstest::core::FormatNtStatus(fallback.status)
        << " device_probe=" << probe_str;
  }

  const auto after_close =
      OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   fstest::core::kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_FALSE(after_close.ok());
  EXPECT_EQ(after_close.status, STATUS_OBJECT_NAME_NOT_FOUND)
      << fstest::core::FormatNtStatus(after_close.status);

  global.value->reset();
  ASSERT_NO_FATAL_FAILURE(
      WaitStoppedAndReload(reload_guard, timeout_ms, check_objects));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(UnloadSuite, CloseAndFailedCreateImmediatelyAllowUnload) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);

  int local_first_busy = 0;
  int net_first_busy = 0;
  for (const bool is_network : {false, true}) {
    int *busy_counter = is_network ? &net_first_busy : &local_first_busy;
    ASSERT_NO_FATAL_FAILURE(RunScopedCloseAndUnloadRound(
        reload_guard, is_network, /*round=*/0, /*concurrent=*/false, timeout_ms,
        busy_counter));
    ASSERT_NO_FATAL_FAILURE(RunScopedCloseAndUnloadRound(
        reload_guard, is_network, /*round=*/1, /*concurrent=*/true, timeout_ms,
        busy_counter));
  }
  ::testing::Test::RecordProperty("local_first_try_busy",
                                  std::to_string(local_first_busy));
  ::testing::Test::RecordProperty("scoped_network_first_try_busy",
                                  std::to_string(net_first_busy));

  // Driver is freshly reloaded here with no prior dismount work items.
  int raw_net_first_busy = 0;
  constexpr int kRawRounds = 3;
  for (int round = 0; round < kRawRounds; ++round) {
    ASSERT_NO_FATAL_FAILURE(RunRawNetworkImmediateUnloadRound(
        reload_guard, round, timeout_ms,
        /*check_objects=*/(round + 1 == kRawRounds), &raw_net_first_busy));
  }
  ::testing::Test::RecordProperty("raw_network_first_try_busy",
                                  std::to_string(raw_net_first_busy));
  EXPECT_LT(raw_net_first_busy, kRawRounds)
      << "Every raw network round returned STATUS_DEVICE_BUSY on the first "
         "FSCTL_UNLOAD across fresh driver reloads.";

  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

TEST(UnloadSuite, NormalizeServiceBinaryPathHandlesDriverFormats) {
  EXPECT_EQ(NormalizeServiceBinaryPath(L"", L"C:\\Windows"), L"");
  EXPECT_EQ(NormalizeServiceBinaryPath(L"\"\"", L"C:\\Windows"), L"");
  EXPECT_EQ(
      NormalizeServiceBinaryPath(
          L"\\??\\C:\\Windows\\System32\\drivers\\dokan3.sys", L"C:\\Windows"),
      L"\\\\?\\C:\\Windows\\System32\\drivers\\dokan3.sys");
  EXPECT_EQ(NormalizeServiceBinaryPath(L"\\??\\UNC\\server\\share\\dokan3.sys",
                                       L"C:\\Windows"),
            L"\\\\?\\UNC\\server\\share\\dokan3.sys");
  EXPECT_EQ(NormalizeServiceBinaryPath(
                L"\\SystemRoot\\System32\\drivers\\dokan3.sys", L"C:\\Windows"),
            L"C:\\Windows\\System32\\drivers\\dokan3.sys");
  EXPECT_EQ(
      NormalizeServiceBinaryPath(L"\\systemroot\\System32\\drivers\\dokan3.sys",
                                 L"C:\\Windows\\"),
      L"C:\\Windows\\System32\\drivers\\dokan3.sys");
  EXPECT_EQ(NormalizeServiceBinaryPath(L"System32\\drivers\\dokan3.sys",
                                       L"C:\\Windows"),
            L"C:\\Windows\\System32\\drivers\\dokan3.sys");
  EXPECT_EQ(NormalizeServiceBinaryPath(L"system32\\drivers\\dokan3.sys",
                                       L"C:\\Windows\\"),
            L"C:\\Windows\\system32\\drivers\\dokan3.sys");
  EXPECT_EQ(
      NormalizeServiceBinaryPath(
          L"\"\\SystemRoot\\System32\\drivers\\dokan3.sys\"", L"C:\\Windows"),
      L"C:\\Windows\\System32\\drivers\\dokan3.sys");
  EXPECT_EQ(NormalizeServiceBinaryPath(
                L"C:\\Windows\\System32\\drivers\\dokan3.sys", L"C:\\Windows"),
            L"C:\\Windows\\System32\\drivers\\dokan3.sys");
  EXPECT_EQ(NormalizeServiceBinaryPath(
                L"\\SystemRoot\\System32\\drivers\\dokan3.sys", L""),
            L"");
  EXPECT_EQ(NormalizeServiceBinaryPath(L"System32\\drivers\\dokan3.sys", L""),
            L"");
  EXPECT_EQ(NormalizeServiceBinaryPath(L"\\Device\\HarddiskVolume1\\dokan3.sys",
                                       L"C:\\Windows"),
            L"");

  EXPECT_EQ(ResolveServiceBinaryPath(nullptr), L"");
  EXPECT_EQ(ResolveServiceBinaryPath(L""), L"");

  const std::wstring win_dir = GetSystemWindowsDir();
  ASSERT_FALSE(win_dir.empty());
  const std::wstring rel_driver =
      L"System32\\drivers\\dokan" DOKAN_MAJOR_API_VERSION L".sys";
  const std::wstring resolved = ResolveServiceBinaryPath(
      L"%SystemRoot%"
      L"\\System32\\drivers\\dokan" DOKAN_MAJOR_API_VERSION L".sys");
  EXPECT_TRUE(fstest::core::EqualsIgnoreCase(
      resolved, JoinWindowsDir(win_dir, rel_driver)))
      << fstest::core::WideToUtf8(resolved);

  EXPECT_FALSE(DriverBinaryFileExists(L""));
  EXPECT_FALSE(DriverBinaryFileExists(win_dir));
  EXPECT_FALSE(DriverBinaryFileExists(JoinWindowsDir(
      win_dir, L"System32\\drivers\\dokan_nonexistent_test_driver.sys")));

  ScopedScHandle scm;
  ScopedScHandle svc;
  std::string error;
  ASSERT_TRUE(OpenDokanDriverService(SERVICE_QUERY_CONFIG, &scm, &svc, &error))
      << error;
  EXPECT_TRUE(ConfiguredDriverBinaryExists(svc.get()));
  EXPECT_TRUE(
      ShouldRetryDriverStartError(svc.get(), ERROR_SERVICE_ALREADY_RUNNING));
  EXPECT_TRUE(ShouldRetryDriverStartError(svc.get(), ERROR_SERVICE_START_HANG));
  EXPECT_TRUE(ShouldRetryDriverStartError(svc.get(), ERROR_FILE_NOT_FOUND));
  EXPECT_FALSE(ShouldRetryDriverStartError(svc.get(), ERROR_ACCESS_DENIED));

  ScopedScHandle status_scm;
  ScopedScHandle status_svc;
  ASSERT_TRUE(OpenDokanDriverService(SERVICE_QUERY_STATUS, &status_scm,
                                     &status_svc, &error))
      << error;
  EXPECT_FALSE(
      ShouldRetryDriverStartError(status_svc.get(), ERROR_FILE_NOT_FOUND));
}

struct ServiceHandles {
  ScopedScHandle scm;
  ScopedScHandle svc;  // Declared after scm so svc closes first.
};

void RunReloadAfterStoppedWorker(
    const std::shared_ptr<ServiceHandles> &handles,
    const std::shared_ptr<SyncBarrier> &barrier,
    const std::shared_ptr<std::atomic<bool>> &stop,
    const std::shared_ptr<std::string> &error_out,
    const std::shared_ptr<std::atomic<int>> &retries_out, DWORD timeout_ms) {
  if (!barrier->ArriveAndWait()) {
    return;
  }
  const ULONGLONG stop_start = ::GetTickCount64();
  for (;;) {
    if (stop->load(std::memory_order_acquire)) {
      return;
    }
    SERVICE_STATUS status{};
    if (::QueryServiceStatus(handles->svc.get(), &status) == FALSE) {
      *error_out = "QueryServiceStatus failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return;
    }
    if (status.dwCurrentState == SERVICE_STOPPED) {
      break;
    }
    if (::GetTickCount64() - stop_start >= kServiceStopTimeoutMs) {
      *error_out = "Timed out waiting for SERVICE_STOPPED (last state " +
                   std::to_string(status.dwCurrentState) + ")";
      return;
    }
    ::SwitchToThread();
  }
  int retries = 0;
  std::string reload_err;
  if (!EnsureDriverServiceRunningOnHandle(handles->svc.get(), timeout_ms,
                                          &reload_err, &retries)) {
    *error_out = std::move(reload_err);
  }
  retries_out->store(retries, std::memory_order_release);
}

TEST(UnloadSuite, ConcurrentReloadAfterServiceStoppedRetriesUnmapWindow) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const uint64_t join_ms_64 = static_cast<uint64_t>(kServiceStopTimeoutMs) +
                              static_cast<uint64_t>(timeout_ms) + 5000u;
  const DWORD join_ms =
      static_cast<DWORD>((std::min<uint64_t>)(join_ms_64, INFINITE - 1u));
  ScopedDriverReloadGuard reload_guard(timeout_ms);

  constexpr int kRounds = 20;
  int total_retries = 0;
  for (int round = 0; round < kRounds; ++round) {
    SCOPED_TRACE("round=" + std::to_string(round));
    auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

    auto handles = std::make_shared<ServiceHandles>();
    std::string error;
    ASSERT_TRUE(OpenDokanDriverService(
        SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_START,
        &handles->scm, &handles->svc, &error))
        << error;

    const FsctlOutcome unload =
        SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
    ASSERT_TRUE(unload.succeeded_strict())
        << "timed_out=" << unload.timed_out
        << " status=" << fstest::core::FormatNtStatus(unload.status);

    auto barrier = std::make_shared<SyncBarrier>(2);
    auto stop = std::make_shared<std::atomic<bool>>(false);
    auto worker_error = std::make_shared<std::string>();
    auto round_retries = std::make_shared<std::atomic<int>>(0);
    ScopedWorker worker(join_ms);
    BarrierAbortGuard barrier_guard(barrier);
    StopFlagGuard stop_guard(stop);
    ASSERT_TRUE(worker.Start(
        [handles, barrier, stop, worker_error, round_retries, timeout_ms] {
          RunReloadAfterStoppedWorker(handles, barrier, stop, worker_error,
                                      round_retries, timeout_ms);
        }));
    ASSERT_TRUE(barrier->ArriveAndWait());
    global.value->reset();
    ASSERT_TRUE(worker.Join(join_ms)) << "reload worker did not exit";
    total_retries += round_retries->load(std::memory_order_acquire);
    ASSERT_TRUE(worker_error->empty()) << *worker_error;
  }

  // Record rather than assert > 0 because hitting the unmap gap depends on
  // scheduler timing and CPU count.
  std::printf(
      "[unload-test] concurrent reload observed %d ERROR_FILE_NOT_FOUND "
      "retries across %d rounds\n",
      total_retries, kRounds);
  ::testing::Test::RecordProperty("file_not_found_retries",
                                  std::to_string(total_retries));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

// Verifies rejected trailing-name and relative IRP_MJ_CREATE requests against
// the three VPB-less global control devices roll back ActiveControlHandles, and
// that a direct per-mount disk device bare open/close (ActiveDiskDevices) plus
// VPB-routed empty/unrooted relative opens rejected by
// DokanResolveRelatedCreateFileName (Vcb->OpenFileCount) leave no leaked
// references blocking FSCTL_UNLOAD. (On a mounted FILE_DEVICE_DISK,
// IopParseDevice routes relative opens through the VPB to volDeviceObject, so
// the Vcb == NULL OwnsDiskHandleRef failure rollback in DokanDispatchRequest is
// reachable only from direct kernel/filter-built IRPs.)
TEST(UnloadSuite, RejectedNonVolumeOpensDoNotLeakUnloadRefs) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr ACCESS_MASK kReadAttrs = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr std::array<const wchar_t *, 3> kGlobalDevices = {
      L"\\Device\\Dokan_" DOKAN_MAJOR_API_VERSION,
      L"\\Device\\DokanFs" DOKAN_MAJOR_API_VERSION,
      L"\\Device\\DokanCdFs" DOKAN_MAJOR_API_VERSION,
  };

  ScopedDriverReloadGuard reload_guard(timeout_ms);

  for (const wchar_t *target : kGlobalDevices) {
    const std::wstring dev_path(target);
    SCOPED_TRACE(fstest::core::WideToUtf8(dev_path));
    auto bare = fstest::core::NtCreateFilePath(dev_path, kReadAttrs, 0u,
                                               fstest::core::kShareAll,
                                               fstest::nt::kFileOpen, 0u);
    ASSERT_EQ(bare.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(bare.status);
    ASSERT_TRUE(bare.value.has_value());
    EXPECT_EQ(bare.information, fstest::nt::kFileOpened);

    for (const wchar_t *suffix : {L"\\", L"\\sub"}) {
      SCOPED_TRACE(fstest::core::WideToUtf8(suffix));
      auto trailing = fstest::core::NtCreateFilePath(
          dev_path + suffix, kReadAttrs, 0u, fstest::core::kShareAll,
          fstest::nt::kFileOpen, 0u);
      EXPECT_EQ(trailing.status, STATUS_OBJECT_NAME_INVALID)
          << fstest::core::FormatNtStatus(trailing.status);
    }
    auto rel_empty = fstest::core::NtCreateFilePath(
        L"", kReadAttrs, 0u, fstest::core::kShareAll, fstest::nt::kFileOpen, 0u,
        bare.value->get());
    EXPECT_EQ(rel_empty.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(rel_empty.status);
    auto rel_sub = fstest::core::NtCreateFilePath(
        L"sub", kReadAttrs, 0u, fstest::core::kShareAll, fstest::nt::kFileOpen,
        0u, bare.value->get());
    EXPECT_EQ(rel_sub.status, STATUS_OBJECT_NAME_INVALID)
        << fstest::core::FormatNtStatus(rel_sub.status);
  }

  {
    auto fs = ControllableFs::Create(L"UnloadNonVolOpen");
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    std::wstring kernel_device;
    ASSERT_TRUE(
        FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
        << error;
    auto disk = fstest::core::NtCreateFilePath(
        KernelDeviceToNtPath(kernel_device), kReadAttrs, 0u,
        fstest::core::kShareAll, fstest::nt::kFileOpen, 0u);
    ASSERT_EQ(disk.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(disk.status);
    ASSERT_TRUE(disk.value.has_value());
    EXPECT_EQ(disk.information, fstest::nt::kFileOpened);

    // Both relative opens route via the mounted VPB to volDeviceObject
    // (DokanResolveRelatedCreateFileName), returning STATUS_INVALID_PARAMETER
    // and exercising Vcb->OpenFileCount rollback rather than OwnsDiskHandleRef.
    for (const wchar_t *rel : {L"", L"sub"}) {
      SCOPED_TRACE(fstest::core::WideToUtf8(rel));
      auto rel_res = fstest::core::NtCreateFilePath(
          rel, kReadAttrs, 0u, fstest::core::kShareAll, fstest::nt::kFileOpen,
          0u, disk.value->get());
      EXPECT_EQ(rel_res.status, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(rel_res.status);
    }
    disk.value.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
    ASSERT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));
  }

  auto global = OpenGlobalControlDevice(kReadAttrs);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const FsctlOutcome unload =
      SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
  ASSERT_TRUE(unload.succeeded_strict())
      << "timed_out=" << unload.timed_out
      << " status=" << fstest::core::FormatNtStatus(unload.status);
  global.value->reset();

  ASSERT_NO_FATAL_FAILURE(
      WaitStoppedAndReload(reload_guard, timeout_ms, /*check_objects=*/true));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

std::wstring StripLeadingBackslash(std::wstring_view name) {
  if (!name.empty() && name.front() == L'\\') {
    name.remove_prefix(1u);
  }
  return std::wstring(name);
}

bool HasNtDirectoryEntryNamed(std::wstring_view dir, std::wstring_view leaf,
                              bool *found_out, std::string *error_out) {
  *found_out = false;
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(dir, &entries, error_out)) {
    return false;
  }
  constexpr std::wstring_view kArrow = L" -> ";
  for (const std::wstring &entry : entries) {
    const size_t arrow = entry.find(kArrow);
    const std::wstring_view entry_name =
        (arrow == std::wstring::npos)
            ? std::wstring_view(entry)
            : std::wstring_view(entry).substr(0u, arrow);
    if (fstest::core::EqualsIgnoreCase(entry_name, leaf)) {
      *found_out = true;
      return true;
    }
  }
  return true;
}

bool WaitForNtObjectAbsent(const std::wstring &nt_path, DWORD timeout_ms,
                           NTSTATUS *last_status_out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    const auto res =
        OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     fstest::core::kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    if (last_status_out != nullptr) {
      *last_status_out = res.status;
    }
    if (!res.ok() && (res.status == STATUS_OBJECT_NAME_NOT_FOUND ||
                      res.status == STATUS_OBJECT_PATH_NOT_FOUND)) {
      return true;
    }
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    ::Sleep(25u);
  }
}

bool MountListContainsDevice(const DOKAN_MOUNT_POINT_INFO *list, ULONG count,
                             const std::wstring &device_nt) {
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    if (fstest::core::EqualsIgnoreCase(KernelDeviceToNtPath(entry->DeviceName),
                                       device_nt)) {
      return true;
    }
  }
  return false;
}

bool IsTransientOomWin32Error(DWORD err) noexcept {
  return err == ERROR_NO_SYSTEM_RESOURCES || err == ERROR_NOT_ENOUGH_MEMORY;
}

bool WaitUntilDeviceAbsentFromMountList(const std::wstring &device_nt,
                                        DWORD timeout_ms,
                                        std::string *error_out) {
  error_out->clear();
  const auto &api = GetDokanApi();
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    ULONG count = 0;
    ::SetLastError(ERROR_SUCCESS);
    const DOKAN_MOUNT_POINT_INFO *list =
        api.GetMountPointList(/*uncOnly=*/FALSE, &count);
    if (list != nullptr) {
      const bool found = MountListContainsDevice(list, count, device_nt);
      api.ReleaseMountPointList(list);
      if (!found) {
        return true;
      }
    } else if (const DWORD err = ::GetLastError();
               !IsTransientOomWin32Error(err)) {
      *error_out = "DokanGetMountPointList failed: " +
                   fstest::core::FormatWin32Error(err);
      return false;
    }
    if (::GetTickCount64() >= deadline) {
      *error_out = "Timed out waiting for device to leave mount list: " +
                   fstest::core::WideToUtf8(device_nt);
      return false;
    }
    ::Sleep(25u);
  }
}

bool QueryActiveMountCountWithOomRetry(DWORD timeout_ms, ULONG *count_out,
                                       std::string *error_out) {
  error_out->clear();
  const auto &api = GetDokanApi();
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    ULONG count = 0;
    ::SetLastError(ERROR_SUCCESS);
    const DOKAN_MOUNT_POINT_INFO *list =
        api.GetMountPointList(/*uncOnly=*/FALSE, &count);
    if (list != nullptr) {
      api.ReleaseMountPointList(list);
      *count_out = count;
      return true;
    }
    const DWORD err = ::GetLastError();
    if (!IsTransientOomWin32Error(err)) {
      *error_out = "DokanGetMountPointList failed: " +
                   fstest::core::FormatWin32Error(err);
      return false;
    }
    if (::GetTickCount64() >= deadline) {
      *error_out = "Timed out querying mount list under LRS";
      return false;
    }
    ::Sleep(25u);
  }
}

void ExpectRedirectorDeviceAndLinkGone(const std::wstring &raw_device_name,
                                       DWORD timeout_ms) {
  const std::wstring device_nt = KernelDeviceToNtPath(raw_device_name);
  const std::wstring leaf = StripLeadingBackslash(raw_device_name);
  std::string error;
  ASSERT_TRUE(WaitUntilDeviceAbsentFromMountList(device_nt, timeout_ms, &error))
      << error;
  NTSTATUS last_status = STATUS_SUCCESS;
  ASSERT_TRUE(WaitForNtObjectAbsent(device_nt, timeout_ms, &last_status))
      << "device=" << fstest::core::WideToUtf8(device_nt)
      << " last_status=" << fstest::core::FormatNtStatus(last_status);
  // Enumerate \GLOBAL?? directly rather than calling OpenNtObject so a dangling
  // symbolic link whose target was already deleted is still caught.
  bool link_found = false;
  ASSERT_TRUE(
      HasNtDirectoryEntryNamed(L"\\GLOBAL??", leaf, &link_found, &error))
      << error;
  EXPECT_FALSE(link_found) << "Lingering \\GLOBAL??\\"
                           << fstest::core::WideToUtf8(leaf);
}

void UnloadAndReloadClean(const ScopedDriverReloadGuard &reload_guard,
                          DWORD timeout_ms) {
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  const FsctlOutcome unload =
      SendUnloadWithBusyRetry(global.value->get(), timeout_ms);
  ASSERT_TRUE(unload.succeeded_strict())
      << "timed_out=" << unload.timed_out
      << " status=" << fstest::core::FormatNtStatus(unload.status);
  global.value->reset();
  ASSERT_NO_FATAL_FAILURE(
      WaitStoppedAndReload(reload_guard, timeout_ms, /*check_objects=*/true));
}

// Sends a single valid-header EVENT_INFORMATION with a non-zero unmatched
// SerialNumber followed by 4 trailing bytes. DokanParsePullInput forwards the
// resulting BatchDisabled/Truncated step status to DokanCompleteIrp's pre-lock
// ValidateReplyBatch, which queues DokanDeferredReleaseWorkItem on
// DelayedWorkQueue in PsInitialSystemProcess (sys/event.c, sys/timeout.c).
FsctlOutcome SendMalformedReplyForDeferredRelease(HANDLE device_handle,
                                                  DWORD timeout_ms) {
  EVENT_INFORMATION hdr{};
  hdr.Length = static_cast<ULONG>(sizeof(EVENT_INFORMATION));
  hdr.SerialNumber = 0x7FFFFF01u;
  hdr.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  std::vector<uint8_t> payload(sizeof(EVENT_INFORMATION) + 4u, 0u);
  std::memcpy(payload.data(), &hdr, sizeof(hdr));
  return SendFsctlBounded(device_handle, FSCTL_EVENT_PROCESS_N_PULL,
                          payload.data(), static_cast<ULONG>(payload.size()),
                          nullptr, 0u, timeout_ms);
}

void MountNetworkUncAndVerifyRead(ScopedMount *mount,
                                  const std::wstring &unc_name,
                                  std::string_view expected_payload,
                                  const std::wstring &explicit_mount_point,
                                  DWORD timeout_ms) {
  auto fs = ControllableFs::Create(L"MupLifecycle");
  fs->SeedFile(L"\\probe.txt", std::vector<uint8_t>(expected_payload.begin(),
                                                    expected_payload.end()));
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.explicit_mount_point = explicit_mount_point;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = unc_name;
  std::string error;
  ASSERT_TRUE(mount->Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, *mount, timeout_ms, &error)) << error;

  const auto unc_read =
      fstest::core::ReadFileContents(L"\\" + unc_name + L"\\probe.txt");
  ASSERT_TRUE(unc_read.ok())
      << "unc=" << fstest::core::WideToUtf8(unc_name)
      << " err=" << fstest::core::FormatWin32Error(unc_read.error);
  EXPECT_EQ(*unc_read.value, expected_payload);
}

void RunScopedNetworkUncReleaseRound(
    const ScopedDriverReloadGuard &reload_guard, bool use_deferred_release,
    DWORD timeout_ms) {
  SCOPED_TRACE(use_deferred_release ? "deferred_release_system_process"
                                    : "explicit_user_process_release");
  const std::wstring unc_name =
      MakeUniqueTestUncName(use_deferred_release ? L"mupdef" : L"muprel",
                            use_deferred_release ? 1 : 0);
  const std::string_view payload =
      use_deferred_release ? "mup-deferred" : "mup-explicit";

  ScopedMount mount;
  ASSERT_NO_FATAL_FAILURE(MountNetworkUncAndVerifyRead(
      &mount, unc_name, payload, /*explicit_mount_point=*/L"", timeout_ms));
  const std::wstring mount_point = mount.mount_point();

  std::wstring kernel_device;
  std::string error;
  ASSERT_TRUE(FindActiveMountPoint(mount_point, &kernel_device, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(kernel_device);
  auto dev_h = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, 0u);
  ASSERT_TRUE(dev_h.ok()) << fstest::core::FormatNtStatus(dev_h.status);

  if (use_deferred_release) {
    const FsctlOutcome bad =
        SendMalformedReplyForDeferredRelease(dev_h.value->get(), timeout_ms);
    dev_h.value->reset();
    ASSERT_FALSE(bad.timed_out);
    ASSERT_EQ(bad.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(bad.status);
    // Wait for DokanDeferredReleaseWorkItem to tear down the volume before
    // calling ScopedMount::Unmount so DokanRemoveMountPoint cannot race it.
    ASSERT_EQ(
        GetDokanApi().WaitForFileSystemClosed(mount.dokan_handle(), timeout_ms),
        WAIT_OBJECT_0);
  } else {
    const FsctlOutcome rel =
        SendFsctlBounded(dev_h.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0u,
                         nullptr, 0u, timeout_ms);
    dev_h.value->reset();
    ASSERT_TRUE(rel.succeeded_strict())
        << "timed_out=" << rel.timed_out
        << " status=" << fstest::core::FormatNtStatus(rel.status);
  }

  ASSERT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  NTSTATUS last_status = STATUS_SUCCESS;
  ASSERT_TRUE(WaitForNtObjectAbsent(device_nt, timeout_ms, &last_status))
      << fstest::core::FormatNtStatus(last_status);
  ASSERT_NO_FATAL_FAILURE(UnloadAndReloadClean(reload_guard, timeout_ms));
}

struct ChildMountCleanupGuard {
  ChildHelperProcess *child = nullptr;
  std::wstring mount_point;
  SlotAbandonGuard *slot_guard = nullptr;
  DWORD timeout_ms = 15000;
  bool armed = true;

  ~ChildMountCleanupGuard() {
    if (!armed) {
      return;
    }
    static_cast<void>(GetDokanApi().RemoveMountPoint(mount_point.c_str()));
    DWORD ignored_code = 0;
    if (child != nullptr && !child->Wait(timeout_ms, &ignored_code)) {
      static_cast<void>(child->Terminate(0xBADu, 5000u));
    }
    if (slot_guard != nullptr &&
        WaitUntilMountAbsent(mount_point, timeout_ms)) {
      slot_guard->Disarm();
    }
  }
};

void RunDaemonCrashNetworkUncRound(const ScopedDriverReloadGuard &reload_guard,
                                   DWORD timeout_ms) {
  SCOPED_TRACE("daemon_crash_keepalive_close");
  {
    std::string error;
    MountSlot slot;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);
    const std::wstring unc_name = MakeUniqueTestUncName(L"mupcrash", 2);
    const std::wstring ready_name =
        MakeUniqueKernelObjectName(L"mupcrash_ready");
    fstest::core::UniqueHandle ready_ev(
        ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                       ready_name.c_str()));
    ASSERT_TRUE(ready_ev.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    ChildHelperProcess child;
    const std::vector<std::wstring> args = {
        L"--dokan-dll=" + GetDokanApi().loaded_path,
        L"--mount-point=" + slot.mount_point(),
        L"--unc-name=" + unc_name,
        L"--ready-event=" + ready_name,
    };
    // Reuses the net-mount-exit helper registered in notifications_test.cpp.
    ASSERT_TRUE(child.Launch(L"net-mount-exit", args, &error)) << error;
    ChildMountCleanupGuard cleanup{&child, slot.mount_point(), &slot_guard,
                                   timeout_ms, /*armed=*/true};

    const HANDLE wait_handles[] = {ready_ev.get(), child.process_handle()};
    const DWORD wait_rc =
        ::WaitForMultipleObjects(2u, wait_handles, FALSE, timeout_ms);
    if (wait_rc == WAIT_OBJECT_0 + 1u) {
      DWORD early_code = 0;
      static_cast<void>(child.Wait(0u, &early_code));
      FAIL() << "net-mount-exit exited early before mounting (code="
             << early_code << ")";
    }
    ASSERT_EQ(wait_rc, WAIT_OBJECT_0)
        << "net-mount-exit did not mount in time (rc=" << wait_rc << ")";

    const auto unc_read =
        fstest::core::ReadFileContents(L"\\" + unc_name + L"\\probe.txt");
    ASSERT_TRUE(unc_read.ok())
        << fstest::core::FormatWin32Error(unc_read.error);
    EXPECT_EQ(*unc_read.value, "ok");

    // TerminateProcess closes the keepalive handle inside the dying user
    // process, running DokanEventRelease from IRP_MJ_CLEANUP and queueing
    // MupDeregisterWorkItem.
    ASSERT_TRUE(child.Terminate(1u, timeout_ms));
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    cleanup.armed = false;
    slot_guard.Disarm();
  }
  ASSERT_NO_FATAL_FAILURE(UnloadAndReloadClean(reload_guard, timeout_ms));
}

// Verifies MUP UNC deregistration across explicit user-process
// FSCTL_EVENT_RELEASE (MupDeregisterWorkItem path), deferred release via
// DokanDeferredReleaseWorkItem (inline PsInitialSystemProcess path, with
// DokanDeleteDcb freeing the unused MupDeregisterWorkItem), and daemon crash
// (keepalive IRP_MJ_CLEANUP), each followed by clean FSCTL_UNLOAD and reload,
// plus a final network-UNC remount.
TEST(UnloadSuite, NetworkMountWithUncUnmountsAndUnloadsCleanly) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ScopedDriverReloadGuard reload_guard(timeout_ms);

  ASSERT_NO_FATAL_FAILURE(RunScopedNetworkUncReleaseRound(
      reload_guard, /*use_deferred_release=*/false, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunScopedNetworkUncReleaseRound(
      reload_guard, /*use_deferred_release=*/true, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunDaemonCrashNetworkUncRound(reload_guard, timeout_ms));

  ScopedMount remount;
  const std::wstring remount_unc = MakeUniqueTestUncName(L"mupre", 3);
  ASSERT_NO_FATAL_FAILURE(
      MountNetworkUncAndVerifyRead(&remount, remount_unc, "mup-remount",
                                   /*explicit_mount_point=*/L"", timeout_ms));
  const std::wstring remount_mp = remount.mount_point();
  std::string error;
  ASSERT_TRUE(remount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(remount_mp, timeout_ms));
}

void RunDllEmptyUncNetworkMount(const std::wstring &mount_point,
                                DWORD timeout_ms) {
  struct PinnedEmptyUncMount {
    std::shared_ptr<ControllableFs> fs;
    DOKAN_OPERATIONS ops{};
    DOKAN_OPTIONS opts{};
    std::wstring mount_point;
    std::wstring unc_name;
  };
  constexpr std::string_view kPayload = "no-unc-network-ok";
  auto state = std::make_unique<PinnedEmptyUncMount>();
  state->fs = ControllableFs::Create(L"NoUncNet");
  state->fs->SeedFile(L"\\probe.txt",
                      std::vector<uint8_t>(kPayload.begin(), kPayload.end()));
  state->ops = state->fs->BuildOperations();
  state->mount_point = mount_point;
  state->opts.StructSize = sizeof(state->opts);
  state->opts.Version = DOKAN_VERSION;
  state->opts.Options = DOKAN_OPTION_NETWORK;
  state->opts.GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
  state->opts.MountPoint = state->mount_point.c_str();
  // Pass explicit non-null L"" (ScopedMount leaves UNCName as nullptr when
  // empty, which dokan3.dll rejects with DOKAN_MOUNT_POINT_ERROR).
  state->opts.UNCName = state->unc_name.c_str();
  state->opts.AllocationUnitSize = 4096;
  state->opts.SectorSize = 512;

  const auto &api = GetDokanApi();
  DOKAN_HANDLE handle = nullptr;
  const int rc = api.CreateFileSystem(&state->opts, &state->ops, &handle);
  ASSERT_EQ(rc, DOKAN_SUCCESS);
  ASSERT_NE(handle, nullptr);

  const bool mounted = state->fs->WaitForMounted(timeout_ms);
  EXPECT_TRUE(mounted);
  if (mounted) {
    const auto read_res =
        fstest::core::ReadFileContents(mount_point + L"probe.txt");
    EXPECT_TRUE(read_res.ok())
        << fstest::core::FormatWin32Error(read_res.error);
    if (read_res.ok()) {
      EXPECT_EQ(*read_res.value, kPayload);
    }
  }
  EXPECT_NE(api.RemoveMountPoint(mount_point.c_str()), FALSE);
  const DWORD closed_rc = api.WaitForFileSystemClosed(handle, timeout_ms);
  if (closed_rc == WAIT_OBJECT_0) {
    api.CloseHandle(handle);
  } else {
    MarkMountAbandoned();
    static_cast<void>(state.release());
    FAIL() << "WaitForFileSystemClosed timed out (rc=" << closed_rc << ")";
  }
  ASSERT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
}

// Verifies global DOKAN_NETWORK_FILE_SYSTEM mounts with an empty UNCName skip
// MUP registration, leave MupRegisterStatus == STATUS_SUCCESS, serve I/O over
// the drive letter, and unload cleanly (both raw FSCTL_EVENT_START and
// DokanCreateFileSystem with explicit non-null L"").
TEST(UnloadSuite, NetworkMountWithoutUncStillSucceeds) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot, /*armed=*/false);
  ScopedDriverReloadGuard reload_guard(timeout_ms);

  {
    slot_guard.Arm();
    auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
    RawEventStartParams params;
    params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
    params.mount_point = slot.mount_point();
    const std::vector<uint8_t> start_in = PackEventStart(params);
    EVENT_DRIVER_INFO reply{};
    const FsctlOutcome out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_START, start_in.data(),
        static_cast<ULONG>(start_in.size()), &reply, sizeof(reply), timeout_ms);
    RawMountReleaseGuard release_guard{
        reply, slot.mount_point(), timeout_ms,
        /*armed=*/out.ok() &&
            reply.Status == static_cast<ULONG>(DOKAN_MOUNTED)};
    ASSERT_TRUE(out.succeeded_strict())
        << fstest::core::FormatNtStatus(out.status);
    ASSERT_EQ(out.information, sizeof(reply));
    ASSERT_EQ(reply.Status, static_cast<ULONG>(DOKAN_MOUNTED));
    EXPECT_NE(reply.DeviceNumber, 0u);
    EXPECT_NE(reply.MountId, 0u);
    ASSERT_TRUE(ReleaseStartedRawMount(reply, slot.mount_point(), timeout_ms));
    release_guard.armed = false;
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();
  }

  slot_guard.Arm();
  ASSERT_NO_FATAL_FAILURE(
      RunDllEmptyUncNetworkMount(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();

  slot.Release();
  ASSERT_NO_FATAL_FAILURE(UnloadAndReloadClean(reload_guard, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(VerifyFreshMountRoundTrip(timeout_ms));
}

enum class DosDeviceQueryResult { kPresent, kAbsent, kError };

DosDeviceQueryResult QueryDosDeviceFirstTarget(const std::wstring &dos_name,
                                               std::wstring *target_out,
                                               DWORD *error_out) {
  target_out->clear();
  *error_out = ERROR_SUCCESS;
  std::vector<wchar_t> buf(1024u, L'\0');
  for (int attempt = 0; attempt < 4; ++attempt) {
    ::SetLastError(ERROR_SUCCESS);
    // Reserve the trailing zero wchar_t so buf.data() is always terminated.
    const DWORD chars = ::QueryDosDeviceW(dos_name.c_str(), buf.data(),
                                          static_cast<DWORD>(buf.size() - 1u));
    if (chars > 0u) {
      *target_out = buf.data();
      return DosDeviceQueryResult::kPresent;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_FILE_NOT_FOUND) {
      *error_out = err;
      return DosDeviceQueryResult::kAbsent;
    }
    if (err != ERROR_INSUFFICIENT_BUFFER) {
      *error_out = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
      return DosDeviceQueryResult::kError;
    }
    buf.assign(buf.size() * 2u, L'\0');
  }
  *error_out = ERROR_INSUFFICIENT_BUFFER;
  return DosDeviceQueryResult::kError;
}

DosDeviceQueryResult QueryDosDeviceWithOomRetry(const std::wstring &dos_name,
                                                DWORD timeout_ms,
                                                std::wstring *target_out,
                                                DWORD *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    const DosDeviceQueryResult res =
        QueryDosDeviceFirstTarget(dos_name, target_out, error_out);
    if (res != DosDeviceQueryResult::kError ||
        !IsTransientOomWin32Error(*error_out) ||
        ::GetTickCount64() >= deadline) {
      return res;
    }
    ::Sleep(10u);
  }
}

void DeleteVerifiedNtSymbolicLink(const std::wstring &dos_name,
                                  const std::wstring &expected_target) {
  using FnOpenLink =
      NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, fstest::nt::ObjectAttributes *);
  using FnQueryLink =
      NTSTATUS(NTAPI *)(HANDLE, fstest::nt::UnicodeString *, PULONG);
  using FnMakeTemp = NTSTATUS(NTAPI *)(HANDLE);
  constexpr ACCESS_MASK kSymbolicLinkQuery = 0x0001u;
  constexpr size_t kMaxLinkChars = 32767u;
  if (expected_target.size() >= kMaxLinkChars) {
    return;
  }
  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    return;
  }
  const FARPROC open_proc = ::GetProcAddress(ntdll, "NtOpenSymbolicLinkObject");
  const FARPROC query_proc =
      ::GetProcAddress(ntdll, "NtQuerySymbolicLinkObject");
  const FARPROC temp_proc = ::GetProcAddress(ntdll, "NtMakeTemporaryObject");
  if (open_proc == nullptr || query_proc == nullptr || temp_proc == nullptr) {
    return;
  }
  FnOpenLink open_fn = nullptr;
  FnQueryLink query_fn = nullptr;
  FnMakeTemp temp_fn = nullptr;
  static_assert(sizeof(open_fn) == sizeof(FARPROC));
  static_assert(sizeof(query_fn) == sizeof(FARPROC));
  static_assert(sizeof(temp_fn) == sizeof(FARPROC));
  std::memcpy(&open_fn, &open_proc, sizeof(open_fn));
  std::memcpy(&query_fn, &query_proc, sizeof(query_fn));
  std::memcpy(&temp_fn, &temp_proc, sizeof(temp_fn));

  std::wstring nt_name = L"\\??\\" + dos_name;
  fstest::nt::UnicodeString us =
      fstest::nt::MakeUnicodeString(nt_name.data(), nt_name.size());
  fstest::nt::ObjectAttributes oa = fstest::nt::MakeObjectAttributes(&us);
  HANDLE raw = nullptr;
  if (!fstest::nt::NtSuccess(open_fn(&raw, kSymbolicLinkQuery | DELETE, &oa))) {
    return;
  }
  fstest::core::UniqueHandle link_h(raw);

  // Verify the target on the same handle used for NtMakeTemporaryObject so a
  // concurrent replacement cannot be deleted.
  const size_t buf_chars =
      (std::min)(kMaxLinkChars,
                 (std::max)(size_t{512u}, expected_target.size() + 2u));
  std::vector<wchar_t> target_buf(buf_chars, L'\0');
  fstest::nt::UnicodeString link_target{};
  link_target.length = 0u;
  link_target.maximum_length =
      static_cast<USHORT>(target_buf.size() * sizeof(wchar_t));
  link_target.buffer = target_buf.data();
  if (!fstest::nt::NtSuccess(query_fn(link_h.get(), &link_target, nullptr))) {
    return;
  }
  const std::wstring_view actual_target(link_target.buffer,
                                        link_target.length / sizeof(wchar_t));
  if (!fstest::core::EqualsIgnoreCase(actual_target, expected_target)) {
    return;
  }
  static_cast<void>(temp_fn(link_h.get()));
}

void RemoveSessionDosLink(const std::wstring &dos_name,
                          const std::wstring &expected_target) {
  static_cast<void>(::DefineDosDeviceW(
      DDD_REMOVE_DEFINITION | DDD_RAW_TARGET_PATH | DDD_EXACT_MATCH_ON_REMOVE |
          DDD_NO_BROADCAST_SYSTEM,
      dos_name.c_str(), expected_target.c_str()));
  std::wstring current;
  DWORD query_err = ERROR_SUCCESS;
  const DosDeviceQueryResult res =
      QueryDosDeviceFirstTarget(dos_name, &current, &query_err);
  if (res == DosDeviceQueryResult::kAbsent) {
    return;
  }
  if (res == DosDeviceQueryResult::kPresent &&
      !fstest::core::EqualsIgnoreCase(current, expected_target)) {
    return;
  }
  DeleteVerifiedNtSymbolicLink(dos_name, expected_target);
}

class ScopedSessionDosLink {
 public:
  ScopedSessionDosLink(std::wstring dos_name, std::wstring target)
      : dos_name_(std::move(dos_name)), target_(std::move(target)) {}
  ~ScopedSessionDosLink() { Remove(); }

  ScopedSessionDosLink(const ScopedSessionDosLink &) = delete;
  ScopedSessionDosLink &operator=(const ScopedSessionDosLink &) = delete;

  bool Create(DWORD *error_out) {
    if (::DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM,
                           dos_name_.c_str(), target_.c_str()) == FALSE) {
      *error_out = ::GetLastError();
      return false;
    }
    armed_ = true;
    return true;
  }

  void Remove() noexcept {
    if (!armed_) {
      return;
    }
    try {
      RemoveSessionDosLink(dos_name_, target_);
    } catch (...) {
      // Best-effort destructor cleanup.
    }
    armed_ = false;
  }

 private:
  std::wstring dos_name_;
  std::wstring target_;
  bool armed_ = false;
};

constexpr std::wstring_view kRedirectorLeafPrefix =
    L"DokanRedirector" DOKAN_MAJOR_API_VERSION L"{";
constexpr size_t kBracedGuidChars = 38u;  // "{8-4-4-4-12}"
constexpr uint8_t kReplyPoisonByte = 0xA5u;

bool IsWideHexDigit(wchar_t ch) noexcept {
  return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') ||
         (ch >= L'A' && ch <= L'F');
}

bool IsBracedGuidString(std::wstring_view s) noexcept {
  if (s.size() != kBracedGuidChars || s.front() != L'{' || s.back() != L'}') {
    return false;
  }
  for (size_t i = 1u; i + 1u < s.size(); ++i) {
    const bool is_dash = (i == 9u || i == 14u || i == 19u || i == 24u);
    if (is_dash ? (s[i] != L'-') : !IsWideHexDigit(s[i])) {
      return false;
    }
  }
  return true;
}

bool StartsWithRedirectorPrefix(std::wstring_view leaf) noexcept {
  return leaf.size() >= kRedirectorLeafPrefix.size() &&
         fstest::core::EqualsIgnoreCase(
             leaf.substr(0u, kRedirectorLeafPrefix.size()),
             kRedirectorLeafPrefix);
}

bool ContainsWideIgnoreCase(const std::vector<std::wstring> &items,
                            std::wstring_view needle) noexcept {
  return std::any_of(items.begin(), items.end(), [&](const std::wstring &item) {
    return fstest::core::EqualsIgnoreCase(item, needle);
  });
}

bool IsNewRedirectorDeviceTarget(
    std::wstring_view target,
    const std::vector<std::wstring> &before_devices) noexcept {
  constexpr std::wstring_view kDevicePrefix = L"\\Device\\";
  if (target.size() <= kDevicePrefix.size() ||
      !fstest::core::EqualsIgnoreCase(target.substr(0u, kDevicePrefix.size()),
                                      kDevicePrefix)) {
    return false;
  }
  const std::wstring_view leaf = target.substr(kDevicePrefix.size());
  const size_t guid_off = kRedirectorLeafPrefix.size() - 1u;
  return StartsWithRedirectorPrefix(leaf) &&
         IsBracedGuidString(leaf.substr(guid_off)) &&
         !ContainsWideIgnoreCase(before_devices, leaf);
}

bool CollectRedirectorLeaves(std::wstring_view dir,
                             std::vector<std::wstring> *leaves_out,
                             std::string *error_out) {
  leaves_out->clear();
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(dir, &entries, error_out)) {
    return false;
  }
  constexpr std::wstring_view kArrow = L" -> ";
  for (const std::wstring &entry : entries) {
    const size_t arrow = entry.find(kArrow);
    const std::wstring_view entry_name =
        (arrow == std::wstring::npos)
            ? std::wstring_view(entry)
            : std::wstring_view(entry).substr(0u, arrow);
    if (StartsWithRedirectorPrefix(entry_name)) {
      leaves_out->emplace_back(entry_name);
    }
  }
  return true;
}

std::wstring FindFirstNewLeaf(const std::vector<std::wstring> &before,
                              const std::vector<std::wstring> &after) {
  for (const std::wstring &leaf : after) {
    if (!ContainsWideIgnoreCase(before, leaf)) {
      return leaf;
    }
  }
  return {};
}

struct RedirectorSnapshot {
  std::vector<std::wstring> devices;
  std::vector<std::wstring> global_links;
  ULONG mount_count = 0u;
};

bool SnapshotRedirectorObjects(DWORD timeout_ms, RedirectorSnapshot *out,
                               std::string *error_out) {
  return CollectRedirectorLeaves(L"\\Device", &out->devices, error_out) &&
         CollectRedirectorLeaves(L"\\GLOBAL??", &out->global_links,
                                 error_out) &&
         QueryActiveMountCountWithOomRetry(timeout_ms, &out->mount_count,
                                           error_out);
}

void ExpectNoNewRedirectorObjects(const RedirectorSnapshot &before,
                                  DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  std::string error;
  std::wstring new_dev;
  std::wstring new_link;
  ULONG active_mounts = 0u;
  for (;;) {
    std::vector<std::wstring> devices;
    std::vector<std::wstring> links;
    ASSERT_TRUE(CollectRedirectorLeaves(L"\\Device", &devices, &error))
        << error;
    ASSERT_TRUE(CollectRedirectorLeaves(L"\\GLOBAL??", &links, &error))
        << error;
    new_dev = FindFirstNewLeaf(before.devices, devices);
    new_link = FindFirstNewLeaf(before.global_links, links);
    const ULONGLONG now = ::GetTickCount64();
    const DWORD rem_ms =
        (now < deadline) ? static_cast<DWORD>(deadline - now) : 0u;
    // Keep a bounded retry floor near the deadline so a single transient LRS
    // OOM on the final poll does not mask lingering device/link diagnostics.
    const DWORD query_ms =
        (std::max)(rem_ms, (std::min)(timeout_ms, DWORD{1000u}));
    ASSERT_TRUE(
        QueryActiveMountCountWithOomRetry(query_ms, &active_mounts, &error))
        << error << " new_dev=" << fstest::core::WideToUtf8(new_dev)
        << " new_link=" << fstest::core::WideToUtf8(new_link);
    if (new_dev.empty() && new_link.empty() &&
        active_mounts <= before.mount_count) {
      return;
    }
    if (::GetTickCount64() >= deadline) {
      break;
    }
    ::Sleep(25u);
  }
  EXPECT_TRUE(new_dev.empty())
      << "Lingering \\Device\\" << fstest::core::WideToUtf8(new_dev);
  EXPECT_TRUE(new_link.empty())
      << "Lingering \\GLOBAL??\\" << fstest::core::WideToUtf8(new_link);
  EXPECT_LE(active_mounts, before.mount_count);
  FAIL() << "Redirector objects or mount entries lingered after unwind";
}

void ExpectStartFailedHeader(const EVENT_DRIVER_INFO &reply) {
  EXPECT_EQ(reply.StructSize, sizeof(EVENT_DRIVER_INFO));
  EXPECT_EQ(reply.DriverVersion, static_cast<ULONG>(DOKAN_DRIVER_VERSION));
  EXPECT_EQ(reply.MinorVersion, DOKAN_DRIVER_MINOR_VERSION);
  EXPECT_EQ(reply.SupportedFeatures,
            DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS);
  EXPECT_EQ(reply.Status, static_cast<ULONG>(DOKAN_START_FAILED));
  EXPECT_EQ(reply.DeviceNumber, 0u);
  EXPECT_EQ(reply.MountId, 0u);
  EXPECT_EQ(reply.ActualDriveLetter, L'\0');
  EXPECT_EQ(reply.Reserved0, 0u);
  EXPECT_EQ(reply.ActiveFeatures, 0ULL);
  EXPECT_EQ(reply.Reserved1, 0u);
  EXPECT_FALSE(fstest::nt::NtSuccess(reply.DetailStatus))
      << fstest::core::FormatNtStatus(reply.DetailStatus);
  const bool device_name_zero =
      std::all_of(std::begin(reply.DeviceName), std::end(reply.DeviceName),
                  [](WCHAR ch) noexcept { return ch == L'\0'; });
  EXPECT_TRUE(device_name_zero);
}

// Deterministically exercises DokanEventStart's post-mount DOKAN_START_FAILED
// unwind when a network mount with a non-empty UNCName already registered with
// MUP (via a colliding per-session drive-letter symlink, which sets
// DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED). Confirms MupHandle is
// deregistered via MupDeregisterWorkItem, no mount entry or redirector
// device/symlink leaks, the sentinel symlink is preserved, a subsequent UNC
// remount on the same drive letter succeeds, and FSCTL_UNLOAD succeeds.
TEST(UnloadSuite, NetworkMountUncSymlinkCollisionUnwindsAndAllowsRemount) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP()
        << "Skipping driver unload after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  ScopedDriverReloadGuard reload_guard(timeout_ms);

  const std::wstring dos_name = std::wstring(1u, slot.drive_letter()) + L":";
  constexpr wchar_t kSentinelTarget[] = L"\\Device\\Null";
  {
    ScopedSessionDosLink sentinel(dos_name, kSentinelTarget);
    DWORD create_err = ERROR_SUCCESS;
    ASSERT_TRUE(sentinel.Create(&create_err))
        << fstest::core::FormatWin32Error(create_err);

    auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
    ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

    RedirectorSnapshot before;
    ASSERT_TRUE(SnapshotRedirectorObjects(timeout_ms, &before, &error))
        << error;

    RawEventStartParams params;
    params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    params.requested_features =
        DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS;
    params.mount_point = slot.mount_point();
    params.unc_name = MakeUniqueTestUncName(L"mupcol", 0);
    const std::vector<uint8_t> start_in = PackEventStart(params);
    EVENT_DRIVER_INFO reply{};
    std::memset(&reply, kReplyPoisonByte, sizeof(reply));
    const FsctlOutcome out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_START, start_in.data(),
        static_cast<ULONG>(start_in.size()), &reply, sizeof(reply), timeout_ms);
    RawMountReleaseGuard release_guard{
        reply, slot.mount_point(), timeout_ms,
        /*armed=*/out.ok() &&
            out.information >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
            reply.Status == static_cast<ULONG>(DOKAN_MOUNTED)};
    ASSERT_TRUE(out.succeeded_strict())
        << fstest::core::FormatNtStatus(out.status);
    ASSERT_EQ(out.information, sizeof(reply));
    ExpectStartFailedHeader(reply);
    ASSERT_EQ(reply.Status, static_cast<ULONG>(DOKAN_START_FAILED));
    EXPECT_NE(reply.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED, 0u);
    EXPECT_EQ(reply.Flags & DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED, 0u);
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectNoNewRedirectorObjects(before, timeout_ms));

    std::wstring after_target;
    DWORD after_err = ERROR_SUCCESS;
    ASSERT_EQ(QueryDosDeviceFirstTarget(dos_name, &after_target, &after_err),
              DosDeviceQueryResult::kPresent)
        << fstest::core::FormatWin32Error(after_err);
    EXPECT_TRUE(fstest::core::EqualsIgnoreCase(after_target, kSentinelTarget))
        << "target=" << fstest::core::WideToUtf8(after_target);

    sentinel.Remove();
    std::wstring removed_target;
    DWORD removed_err = ERROR_SUCCESS;
    ASSERT_EQ(
        QueryDosDeviceFirstTarget(dos_name, &removed_target, &removed_err),
        DosDeviceQueryResult::kAbsent)
        << "Sentinel symlink lingered or query failed: target="
        << fstest::core::WideToUtf8(removed_target)
        << " err=" << fstest::core::FormatWin32Error(removed_err);
  }

  {
    ScopedMount remount;
    const std::wstring unc_name = MakeUniqueTestUncName(L"mupcolre", 1);
    ASSERT_NO_FATAL_FAILURE(MountNetworkUncAndVerifyRead(
        &remount, unc_name, "after-collision", slot.mount_point(), timeout_ms));
    ASSERT_TRUE(remount.Unmount(timeout_ms, &error)) << error;
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  }

  slot_guard.Disarm();
  slot.Release();
  ASSERT_NO_FATAL_FAILURE(UnloadAndReloadClean(reload_guard, timeout_ms));
}

std::string ToLowerAsciiString(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    out.push_back(ToLowerAscii(ch));
  }
  return out;
}

std::string_view TrimLeftAsciiSpace(std::string_view s) noexcept {
  const size_t pos = s.find_first_not_of(" \t");
  return (pos == std::string_view::npos) ? std::string_view{} : s.substr(pos);
}

bool ParseHexUint64(std::string_view s, uint64_t *value_out) noexcept {
  uint64_t value = 0;
  size_t digits = 0;
  while (digits < s.size() && IsHexDigitAscii(s[digits])) {
    if (digits == 16u) {
      return false;
    }
    const char ch = ToLowerAscii(s[digits]);
    const uint64_t nibble = (ch >= '0' && ch <= '9')
                                ? static_cast<uint64_t>(ch - '0')
                                : static_cast<uint64_t>(ch - 'a' + 10);
    value = (value << 4u) | nibble;
    ++digits;
  }
  if (digits == 0u) {
    return false;
  }
  *value_out = value;
  return true;
}

bool VerifierOutputHasLrsFlag(std::string_view lower_output) noexcept {
  constexpr std::string_view kPrefix = "verifier flags:";
  constexpr uint64_t kVerifierLrsBit = 0x00000004ULL;
  const size_t pos = lower_output.find(kPrefix);
  if (pos == std::string_view::npos) {
    return false;
  }
  std::string_view rest = lower_output.substr(pos + kPrefix.size());
  const size_t non_ws = rest.find_first_not_of(" \t\r\n");
  if (non_ws == std::string_view::npos) {
    return false;
  }
  rest.remove_prefix(non_ws);
  if (!rest.starts_with("0x")) {
    return false;
  }
  rest.remove_prefix(2u);
  uint64_t flags = 0;
  return ParseHexUint64(rest, &flags) && (flags & kVerifierLrsBit) != 0ULL;
}

bool VerifierOutputListsModule(std::string_view lower_output,
                               std::string_view lower_module) noexcept {
  constexpr std::string_view kPrefix = "module:";
  size_t pos = 0;
  while (pos < lower_output.size()) {
    const size_t nl = lower_output.find_first_of("\r\n", pos);
    const std::string_view raw_line = (nl == std::string_view::npos)
                                          ? lower_output.substr(pos)
                                          : lower_output.substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? lower_output.size() : nl + 1u;
    std::string_view line = TrimLeftAsciiSpace(raw_line);
    if (!line.starts_with(kPrefix)) {
      continue;
    }
    const std::string_view after_prefix = line.substr(kPrefix.size());
    if (after_prefix.empty() ||
        (after_prefix.front() != ' ' && after_prefix.front() != '\t')) {
      continue;
    }
    line = TrimLeftAsciiSpace(after_prefix);
    if (!line.starts_with(lower_module)) {
      continue;
    }
    const std::string_view tail = line.substr(lower_module.size());
    if (tail.empty() || tail.front() == ' ' || tail.front() == '\t') {
      return true;
    }
  }
  return false;
}

// Queries live Driver Verifier state via `verifier.exe /query` (matching
// scripts/ci/vm/provisioning/verifier_helpers.ps1) rather than persisted
// next-boot registry settings.
bool IsDriverVerifierLrsActiveForDokan(DWORD timeout_ms,
                                       std::string *detail_out) {
  detail_out->clear();
  wchar_t sys_dir[MAX_PATH] = {};
  const UINT len =
      ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
  if (len == 0u || len >= std::size(sys_dir)) {
    *detail_out = "GetSystemDirectoryW failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const std::wstring verifier = std::wstring(sys_dir, len) + L"\\verifier.exe";
  DWORD exit_code = 0;
  std::string output;
  std::string error;
  if (!RunConsoleCommand(verifier, L"\"verifier.exe\" /query", timeout_ms,
                         &exit_code, &output, &error)) {
    *detail_out = "verifier.exe /query failed to run: " + error;
    return false;
  }
  if (exit_code != 0u) {
    *detail_out =
        "verifier.exe /query exited with " + std::to_string(exit_code);
    return false;
  }
  const std::string lower_output = ToLowerAsciiString(output);
  const std::string lower_target = ToLowerAsciiString(
      fstest::core::WideToUtf8(L"dokan" DOKAN_MAJOR_API_VERSION L".sys"));
  return VerifierOutputHasLrsFlag(lower_output) &&
         VerifierOutputListsModule(lower_output, lower_target);
}

bool IsLrsOomStatus(NTSTATUS status) noexcept {
  return status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_NO_MEMORY;
}

struct MupLrsStats {
  int rounds = 0;
  int oom_ioctl_failed = 0;
  int pre_publish_start_failed = 0;
  int no_mp_start_failed = 0;
  int mup_start_failed = 0;
  int mup_start_failed_symlink_clean = 0;
  int leftover_drive_symlinks = 0;
  int mounted = 0;
  int mounted_after_mup_fail = 0;
  int explicit_released = 0;
  int deferred_released = 0;
};

enum class LrsReleaseStep {
  kExplicitDone,
  kDeferredDone,
  kAlreadyGone,
  kRetry,
  kFailed,
};

LrsReleaseStep TryReleaseRawNetworkMountOnce(const std::wstring &device_nt,
                                             bool prefer_deferred,
                                             DWORD timeout_ms,
                                             std::string *error_out) {
  auto dev_h = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, 0u);
  if (!dev_h.ok()) {
    if (dev_h.status == STATUS_OBJECT_NAME_NOT_FOUND ||
        dev_h.status == STATUS_NO_SUCH_DEVICE) {
      *error_out = "Device already absent before release FSCTL: " +
                   fstest::core::FormatNtStatus(dev_h.status);
      return LrsReleaseStep::kAlreadyGone;
    }
    if (IsLrsOomStatus(dev_h.status)) {
      return LrsReleaseStep::kRetry;
    }
    *error_out =
        "OpenNtObject failed: " + fstest::core::FormatNtStatus(dev_h.status);
    return LrsReleaseStep::kFailed;
  }

  const FsctlOutcome res =
      prefer_deferred
          ? SendMalformedReplyForDeferredRelease(dev_h.value->get(), timeout_ms)
          : SendFsctlBounded(dev_h.value->get(), FSCTL_EVENT_RELEASE, nullptr,
                             0u, nullptr, 0u, timeout_ms);
  if (res.timed_out) {
    *error_out = "Release FSCTL timed out";
    return LrsReleaseStep::kFailed;
  }
  if (prefer_deferred && res.status == STATUS_INVALID_PARAMETER) {
    return LrsReleaseStep::kDeferredDone;
  }
  if (!prefer_deferred && res.status == STATUS_SUCCESS) {
    return LrsReleaseStep::kExplicitDone;
  }
  if (res.status == STATUS_OBJECT_NAME_NOT_FOUND ||
      res.status == STATUS_NO_SUCH_DEVICE) {
    *error_out = "Device already absent during release FSCTL: " +
                 fstest::core::FormatNtStatus(res.status);
    return LrsReleaseStep::kAlreadyGone;
  }
  if (IsLrsOomStatus(res.status)) {
    return LrsReleaseStep::kRetry;
  }
  *error_out =
      "Release FSCTL failed: " + fstest::core::FormatNtStatus(res.status);
  return LrsReleaseStep::kFailed;
}

LrsReleaseStep ReleaseRawNetworkMountUnderLrs(const std::wstring &device_nt,
                                              bool prefer_deferred,
                                              DWORD timeout_ms,
                                              std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    const LrsReleaseStep step = TryReleaseRawNetworkMountOnce(
        device_nt, prefer_deferred, timeout_ms, error_out);
    if (step != LrsReleaseStep::kRetry) {
      return step;
    }
    if (::GetTickCount64() >= deadline) {
      *error_out = "Timed out retrying release FSCTL under LRS";
      return LrsReleaseStep::kFailed;
    }
    ::Sleep(10u);
  }
}

void CleanupAndCheckDriveSymlinkUnderLrs(
    const std::wstring &dos_name, const std::wstring &expected_target,
    const std::vector<std::wstring> &before_devices, bool is_mup_fail,
    DWORD timeout_ms, MupLrsStats *stats) {
  if (dos_name.empty()) {
    return;
  }
  std::wstring target;
  DWORD query_err = ERROR_SUCCESS;
  const DosDeviceQueryResult res =
      QueryDosDeviceWithOomRetry(dos_name, timeout_ms, &target, &query_err);
  ASSERT_NE(res, DosDeviceQueryResult::kError)
      << "QueryDosDeviceW(" << fstest::core::WideToUtf8(dos_name)
      << ") failed: " << fstest::core::FormatWin32Error(query_err);
  if (res == DosDeviceQueryResult::kAbsent) {
    if (is_mup_fail) {
      ++stats->mup_start_failed_symlink_clean;
    }
    return;
  }
  // On DOKAN_START_FAILED, EVENT_DRIVER_INFO.DeviceName is zeroed, so verify
  // the leftover target is a newly created \Device\DokanRedirector3{GUID}.
  const bool matches_expected =
      expected_target.empty()
          ? IsNewRedirectorDeviceTarget(target, before_devices)
          : fstest::core::EqualsIgnoreCase(target, expected_target);
  ASSERT_TRUE(matches_expected)
      << "Refusing to remove unexpected DOS symlink "
      << fstest::core::WideToUtf8(dos_name) << " -> "
      << fstest::core::WideToUtf8(target) << " (expected "
      << (expected_target.empty() ? "new \\Device\\DokanRedirector3{GUID}"
                                  : fstest::core::WideToUtf8(expected_target))
      << ")";
  // Pre-existing DokanDeleteMountPoint (sys/init.c) allocates a snapshot copy
  // of Dcb->MountPoint before deleting a legacy drive-letter symlink; if LRS
  // fails that copy, remove the per-session link so it cannot linger in the
  // DOS device map or collide with later rounds, and record the count.
  ++stats->leftover_drive_symlinks;
  RemoveSessionDosLink(dos_name, target);
  std::wstring remaining;
  DWORD remaining_err = ERROR_SUCCESS;
  ASSERT_EQ(QueryDosDeviceWithOomRetry(dos_name, timeout_ms, &remaining,
                                       &remaining_err),
            DosDeviceQueryResult::kAbsent)
      << "Failed to confirm removal of leftover DOS symlink "
      << fstest::core::WideToUtf8(dos_name) << " -> "
      << fstest::core::WideToUtf8(remaining)
      << " err=" << fstest::core::FormatWin32Error(remaining_err);
}

void HandleMountedMupLrsRound(const EVENT_DRIVER_INFO &reply,
                              const std::wstring &raw_name,
                              const std::wstring &dos_name, int round,
                              DWORD timeout_ms, MupLrsStats *stats) {
  EXPECT_NE(reply.DeviceNumber, 0u);
  EXPECT_NE(reply.MountId, 0u);
  EXPECT_EQ(reply.ActiveFeatures,
            DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS);
  EXPECT_EQ(reply.DetailStatus, STATUS_SUCCESS);
  EXPECT_EQ(reply.Reserved0, 0u);
  EXPECT_EQ(reply.Reserved1, 0u);
  // Keep deferred release in Phase 1 (raw directory MountPoint without a DOS
  // symlink): for per-session drive-letter mounts, DokanDeferredReleaseWorkItem
  // runs in PsInitialSystemProcess and cannot delete a caller's per-LUID link.
  const bool prefer_deferred = dos_name.empty() && (stats->mounted % 2) == 1;
  ++stats->mounted;
  const std::wstring device_nt = KernelDeviceToNtPath(raw_name);
  std::string rel_err;
  const LrsReleaseStep rel = ReleaseRawNetworkMountUnderLrs(
      device_nt, prefer_deferred, timeout_ms, &rel_err);
  if (rel == LrsReleaseStep::kAlreadyGone) {
    FAIL() << "round=" << round << " " << rel_err;
  }
  if (rel != LrsReleaseStep::kExplicitDone &&
      rel != LrsReleaseStep::kDeferredDone) {
    MarkMountAbandoned();
    FAIL() << "round=" << round << " " << rel_err;
  }
  if (rel == LrsReleaseStep::kDeferredDone) {
    ++stats->deferred_released;
  } else {
    ++stats->explicit_released;
  }
  const bool saw_clean_mup_fail =
      dos_name.empty() ? (stats->mup_start_failed > 0)
                       : (stats->mup_start_failed_symlink_clean > 0);
  if (saw_clean_mup_fail) {
    ++stats->mounted_after_mup_fail;
  }
  ASSERT_NO_FATAL_FAILURE(
      ExpectRedirectorDeviceAndLinkGone(raw_name, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(CleanupAndCheckDriveSymlinkUnderLrs(
      dos_name, device_nt, /*before_devices=*/{}, /*is_mup_fail=*/false,
      timeout_ms, stats));
}

struct MupLrsPhase {
  std::wstring mount_point;
  std::wstring dos_name;
  ULONG64 flags = 0ULL;
  std::wstring_view tag;
  const RedirectorSnapshot *before = nullptr;
};

void RunSingleMupLrsRound(HANDLE global_handle, const MupLrsPhase &phase,
                          int round, DWORD timeout_ms, MupLrsStats *stats) {
  ++stats->rounds;
  RawEventStartParams params;
  params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
  params.flags = phase.flags;
  params.requested_features =
      DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS;
  params.mount_point = phase.mount_point;
  params.unc_name = MakeUniqueTestUncName(phase.tag, round);
  const std::vector<uint8_t> start_in = PackEventStart(params);
  EVENT_DRIVER_INFO reply{};
  std::memset(&reply, kReplyPoisonByte, sizeof(reply));
  const FsctlOutcome out = SendFsctlBounded(
      global_handle, FSCTL_EVENT_START, start_in.data(),
      static_cast<ULONG>(start_in.size()), &reply, sizeof(reply), timeout_ms);
  RawMountReleaseGuard release_guard{
      reply, phase.mount_point, timeout_ms,
      /*armed=*/out.ok() &&
          out.information >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
          reply.Status == static_cast<ULONG>(DOKAN_MOUNTED)};
  ASSERT_FALSE(out.timed_out) << "round=" << round;
  if (IsLrsOomStatus(out.status)) {
    EXPECT_EQ(out.information, 0u) << "round=" << round;
    const auto *reply_bytes = reinterpret_cast<const uint8_t *>(&reply);
    const bool reply_untouched =
        std::all_of(reply_bytes, reply_bytes + sizeof(reply),
                    [](uint8_t b) noexcept { return b == kReplyPoisonByte; });
    EXPECT_TRUE(reply_untouched) << "round=" << round;
    ++stats->oom_ioctl_failed;
    ASSERT_NO_FATAL_FAILURE(
        ExpectNoNewRedirectorObjects(*phase.before, timeout_ms));
    return;
  }
  ASSERT_EQ(out.status, STATUS_SUCCESS)
      << "round=" << round << " " << fstest::core::FormatNtStatus(out.status);
  ASSERT_EQ(out.information, sizeof(reply)) << "round=" << round;

  if (reply.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    const std::wstring raw_name = ExtractDeviceNameFromDriverInfo(reply);
    ASSERT_FALSE(raw_name.empty()) << "round=" << round;
    release_guard.armed = false;
    ASSERT_NO_FATAL_FAILURE(HandleMountedMupLrsRound(
        reply, raw_name, phase.dos_name, round, timeout_ms, stats));
    return;
  }

  ASSERT_EQ(reply.Status, static_cast<ULONG>(DOKAN_START_FAILED))
      << "round=" << round;
  ExpectStartFailedHeader(reply);
  EXPECT_NE(reply.DetailStatus, STATUS_OBJECT_NAME_COLLISION)
      << "round=" << round;
  const bool no_mp =
      (reply.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED) != 0u;
  const bool unc_fail =
      (reply.Flags & DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED) != 0u;
  const bool is_mup_only_fail = unc_fail && !no_mp;
  if (!no_mp && !unc_fail) {
    // Pre-publication OOM/device-creation failures must return Tier 1 IRP
    // errors (counted in oom_ioctl_failed above), not Tier 2
    // DOKAN_START_FAILED.
    ++stats->pre_publish_start_failed;
    std::printf(
        "[mup-lrs] round=%d unexpected pre-publish DOKAN_START_FAILED "
        "flags=0x%lX detail=%s\n",
        round, reply.Flags,
        fstest::core::FormatNtStatus(reply.DetailStatus).c_str());
  } else if (no_mp) {
    ++stats->no_mp_start_failed;
  } else {
    // Published network VCB failed solely due to Dcb->MupRegisterStatus,
    // flagged via DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED (64u).
    ++stats->mup_start_failed;
  }
  ASSERT_NO_FATAL_FAILURE(
      ExpectNoNewRedirectorObjects(*phase.before, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(CleanupAndCheckDriveSymlinkUnderLrs(
      phase.dos_name, /*expected_target=*/L"", phase.before->devices,
      is_mup_only_fail, timeout_ms, stats));
}

void RecordMupLrsStats(const char *prefix, const MupLrsStats &stats) {
  std::printf(
      "[mup-lrs:%s] rounds=%d oom_ioctl=%d pre_publish_fail=%d "
      "no_mp_fail=%d mup_fail=%d mup_fail_link_clean=%d leftover_links=%d "
      "mounted=%d mounted_after_mup_fail=%d explicit_rel=%d deferred_rel=%d\n",
      prefix, stats.rounds, stats.oom_ioctl_failed,
      stats.pre_publish_start_failed, stats.no_mp_start_failed,
      stats.mup_start_failed, stats.mup_start_failed_symlink_clean,
      stats.leftover_drive_symlinks, stats.mounted,
      stats.mounted_after_mup_fail, stats.explicit_released,
      stats.deferred_released);
  const std::string p(prefix);
  ::testing::Test::RecordProperty(p + "_rounds", std::to_string(stats.rounds));
  ::testing::Test::RecordProperty(p + "_oom_ioctl_failed",
                                  std::to_string(stats.oom_ioctl_failed));
  ::testing::Test::RecordProperty(
      p + "_pre_publish_start_failed",
      std::to_string(stats.pre_publish_start_failed));
  ::testing::Test::RecordProperty(p + "_no_mp_start_failed",
                                  std::to_string(stats.no_mp_start_failed));
  ::testing::Test::RecordProperty(p + "_mup_start_failed",
                                  std::to_string(stats.mup_start_failed));
  ::testing::Test::RecordProperty(
      p + "_mup_start_failed_symlink_clean",
      std::to_string(stats.mup_start_failed_symlink_clean));
  ::testing::Test::RecordProperty(
      p + "_leftover_drive_symlinks",
      std::to_string(stats.leftover_drive_symlinks));
  ::testing::Test::RecordProperty(p + "_mounted",
                                  std::to_string(stats.mounted));
  ::testing::Test::RecordProperty(p + "_mounted_after_mup_fail",
                                  std::to_string(stats.mounted_after_mup_fail));
  ::testing::Test::RecordProperty(p + "_explicit_released",
                                  std::to_string(stats.explicit_released));
  ::testing::Test::RecordProperty(p + "_deferred_released",
                                  std::to_string(stats.deferred_released));
}

// Exercises UNC registration failure propagation (MupDeregisterWorkItem
// pre-allocation failure -> DOKAN_START_FAILED with
// DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED (64u), non-success DetailStatus,
// without DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED, zeroed DeviceNumber /
// MountId / ActualDriveLetter / ActiveFeatures / DeviceName, full
// DokanEventRelease unwind, and subsequent remount) plus allocation-free
// MUP deregistration under Driver Verifier Low Resources Simulation (0x4).
// FsRtlRegisterUncProvider receives only the unique kernel-created
// Dcb->DiskDeviceName (not UNCName), so user mode cannot force a registration
// failure without fault injection; skips cleanly when DV LRS (0x4) is not
// active on dokan3.sys.
TEST(UnloadSuite, NetworkMountUncFailureUnwindsAndAllowsRemount) {
  if (HasAbandonedMounts() || HasHarnessLeaks()) {
    GTEST_SKIP() << "Skipping LRS probe after a prior abandoned mount or leak.";
  }
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::string lrs_detail;
  if (!IsDriverVerifierLrsActiveForDokan(timeout_ms, &lrs_detail)) {
    GTEST_SKIP() << "Requires Driver Verifier Low Resources Simulation (0x4) "
                    "active on dokan3.sys."
                 << (lrs_detail.empty() ? "" : " (" + lrs_detail + ")");
  }

  const int max_rounds = (std::max)(GetTestConfig().iterations, 1000);
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  // Phase 1: raw non-MountManager directory MountPoint isolates MUP lifecycle
  // from legacy drive-letter symlink creation and snapshot allocation in
  // DokanDeleteMountPoint (empty MountPoint is rejected by FSCTL_EVENT_START).
  std::string error;
  MountSlot dir_slot;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);
  RedirectorSnapshot dir_before;
  ASSERT_TRUE(SnapshotRedirectorObjects(timeout_ms, &dir_before, &error))
      << error;
  const MupLrsPhase dir_phase{dir_slot.mount_point(), /*dos_name=*/L"",
                              /*flags=*/0ULL, L"muplrs", &dir_before};
  MupLrsStats dir_stats;
  for (int round = 0; round < max_rounds; ++round) {
    ASSERT_NO_FATAL_FAILURE(RunSingleMupLrsRound(
        global.value->get(), dir_phase, round, timeout_ms, &dir_stats));
    if (round + 1 >= 60 && dir_stats.mup_start_failed >= 3 &&
        dir_stats.mounted_after_mup_fail >= 2 &&
        dir_stats.explicit_released >= 5 && dir_stats.deferred_released >= 5 &&
        dir_stats.oom_ioctl_failed >= 1) {
      break;
    }
  }
  RecordMupLrsStats("dir_mp", dir_stats);
  ASSERT_NO_FATAL_FAILURE(ExpectNoNewRedirectorObjects(dir_before, timeout_ms));
  EXPECT_EQ(dir_stats.pre_publish_start_failed, 0);
  EXPECT_GT(dir_stats.oom_ioctl_failed, 0);
  EXPECT_EQ(dir_stats.no_mp_start_failed, 0);
  EXPECT_GT(dir_stats.mup_start_failed, 0)
      << "No MUP pre-allocation/registration DOKAN_START_FAILED observed; "
         "confirm DV LRS boot delay has elapsed and increase --iterations.";
  EXPECT_GT(dir_stats.mounted_after_mup_fail, 0);
  EXPECT_GT(dir_stats.explicit_released, 0);
  EXPECT_GT(dir_stats.deferred_released, 0);
  if (WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms)) {
    dir_guard.Disarm();
  }

  // Phase 2: per-session drive-letter mount confirms DokanEventRelease also
  // deletes the published drive-letter symlink on a MUP-only DOKAN_START_FAILED
  // and allows a subsequent remount on the same drive letter.
  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  RedirectorSnapshot drive_before;
  ASSERT_TRUE(SnapshotRedirectorObjects(timeout_ms, &drive_before, &error))
      << error;
  const std::wstring dos_name = std::wstring(1u, slot.drive_letter()) + L":";
  const MupLrsPhase drive_phase{slot.mount_point(), dos_name,
                                DOKAN_EVENT_CURRENT_SESSION, L"muplrsd",
                                &drive_before};
  MupLrsStats drive_stats;
  for (int round = 0; round < max_rounds; ++round) {
    ASSERT_NO_FATAL_FAILURE(RunSingleMupLrsRound(
        global.value->get(), drive_phase, round, timeout_ms, &drive_stats));
    if (drive_stats.mup_start_failed_symlink_clean >= 1 &&
        drive_stats.mounted_after_mup_fail >= 1) {
      break;
    }
  }
  RecordMupLrsStats("drive_mp", drive_stats);
  ASSERT_NO_FATAL_FAILURE(
      ExpectNoNewRedirectorObjects(drive_before, timeout_ms));
  EXPECT_EQ(drive_stats.pre_publish_start_failed, 0);
  EXPECT_GT(drive_stats.mup_start_failed_symlink_clean, 0);
  EXPECT_GT(drive_stats.mounted_after_mup_fail, 0);
  if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
    slot_guard.Disarm();
  }

  ULONG active_mounts = 0;
  ASSERT_TRUE(
      QueryActiveMountCountWithOomRetry(timeout_ms, &active_mounts, &error))
      << error;
  EXPECT_EQ(active_mounts, 0u);
}

}  // namespace
}  // namespace dokan_driver_test
