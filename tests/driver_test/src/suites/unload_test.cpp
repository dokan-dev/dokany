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
#include "fstest/core/os_info.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>
#include <winsvc.h>

#include <gtest/gtest.h>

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

struct StopFlagGuard {
  std::shared_ptr<std::atomic<bool>> stop;

  explicit StopFlagGuard(std::shared_ptr<std::atomic<bool>> flag) noexcept
      : stop(std::move(flag)) {}
  ~StopFlagGuard() {
    if (stop != nullptr) {
      stop->store(true, std::memory_order_release);
    }
  }

  StopFlagGuard(const StopFlagGuard &) = delete;
  StopFlagGuard &operator=(const StopFlagGuard &) = delete;
};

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

bool EnsureDriverServiceRunning(DWORD timeout_ms, std::string *error_out) {
  ScopedScHandle scm;
  ScopedScHandle svc;
  if (!OpenDokanDriverService(SERVICE_QUERY_STATUS | SERVICE_START, &scm, &svc,
                              error_out)) {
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
    if (last_state == SERVICE_RUNNING) {
      // ZwUnloadDriver leaves SCM reporting SERVICE_RUNNING until DokanUnload
      // returns, even after the global symbolic link is deleted or marked
      // delete-pending. Probe the control device so a draining driver is not
      // mistaken for a healthy running instance.
      auto probe = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
      if (probe.ok()) {
        return true;
      }
      if (!IsExpectedUnloadingControlOpenError(probe.error)) {
        *error_out = "OpenGlobalControlDevice probe failed: " +
                     fstest::core::FormatWin32Error(probe.error);
        return false;
      }
    }
    if (last_state == SERVICE_STOPPED &&
        ::StartServiceW(svc.get(), /*dwNumServiceArgs=*/0, nullptr) == FALSE) {
      const DWORD err = ::GetLastError();
      if (err != ERROR_SERVICE_ALREADY_RUNNING &&
          err != ERROR_SERVICE_START_HANG) {
        *error_out =
            "StartServiceW failed: " + fstest::core::FormatWin32Error(err);
        return false;
      }
    }
    if (::GetTickCount64() - start >= timeout_ms) {
      *error_out =
          "Timed out waiting for Dokan driver service to restart "
          "(last state " +
          std::to_string(last_state) + ")";
      return false;
    }
    ::Sleep(kServicePollIntervalMs);
  }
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
  if (!device_name.empty()) {
    const std::wstring nt_path = KernelDeviceToNtPath(device_name);
    auto opened = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (opened.ok()) {
      const FsctlOutcome res =
          SendFsctlBounded(opened.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                           nullptr, 0, timeout_ms);
      if (res.succeeded_strict()) {
        return true;
      }
    }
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

}  // namespace
}  // namespace dokan_driver_test
