// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "fstest/core/temp_dir.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/path.h"
#include "fstest/core/security.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <set>
#include <utility>
#include <vector>

namespace fstest::core {
namespace {

std::atomic<uint32_t> g_temp_dir_seq{0};

// Per-step backoff cap and total per-retry-phase sleep budget applied on top of
// the caller-supplied CleanupOptions so huge `retries`/`initial_backoff_ms`
// values cannot stall teardown indefinitely.
constexpr DWORD kMaxBackoffMs = 500;
constexpr uint64_t kMaxTotalRetrySleepMs = 10000;

// Parent index of the root entry in RemoveTree's work stack.
constexpr size_t kNoParent = static_cast<size_t>(-1);

bool IsNotFoundError(DWORD err) noexcept {
  return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
}

bool IsRetryableDeleteError(DWORD err) noexcept {
  return err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED ||
         err == ERROR_DIR_NOT_EMPTY || err == ERROR_LOCK_VIOLATION ||
         err == ERROR_DELETE_PENDING;
}

bool IsSameOrSubpathIgnoreCase(std::wstring_view candidate,
                               std::wstring_view ancestor) noexcept {
  if (ancestor.empty() || candidate.size() < ancestor.size()) {
    return false;
  }
  if (!EqualsIgnoreCase(candidate.substr(0, ancestor.size()), ancestor)) {
    return false;
  }
  return candidate.size() == ancestor.size() ||
         candidate[ancestor.size()] == L'\\';
}

std::wstring GetEnvVarW(const wchar_t *name) {
  const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) {
    return {};
  }
  std::wstring value(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, value.data(), needed);
  if (written == 0 || written >= needed) {
    return {};
  }
  value.resize(written);
  return value;
}

bool IsAsciiAlpha(wchar_t c) noexcept {
  return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

bool IsExtendedPrefix(std::wstring_view path) noexcept {
  return path.size() >= 4 && path[0] == L'\\' && path[1] == L'\\' &&
         path[2] == L'?' && path[3] == L'\\';
}

bool IsDriveRelativePath(std::wstring_view path) noexcept {
  return path.size() >= 2 && IsAsciiAlpha(path[0]) && path[1] == L':' &&
         (path.size() == 2 || (path[2] != L'\\' && path[2] != L'/'));
}

std::wstring StripExtendedPrefixForCheck(std::wstring_view path) {
  std::wstring norm = NormalizeWin32Path(path);
  if (norm.size() >= 8 &&
      EqualsIgnoreCase(std::wstring_view(norm).substr(0, 8), L"\\\\?\\UNC\\")) {
    return L"\\\\" + norm.substr(8);
  }
  if (norm.size() >= 6 && norm.rfind(L"\\\\?\\", 0) == 0 && norm[5] == L':') {
    return NormalizeWin32Path(norm.substr(4));
  }
  return norm;
}

bool ContainsDotComponent(std::wstring_view raw_path,
                          bool include_single_dot) noexcept {
  size_t i = 0;
  while (i < raw_path.size()) {
    while (i < raw_path.size() &&
           (raw_path[i] == L'\\' || raw_path[i] == L'/')) {
      ++i;
    }
    const size_t start = i;
    while (i < raw_path.size() && raw_path[i] != L'\\' && raw_path[i] != L'/') {
      ++i;
    }
    const size_t len = i - start;
    if ((include_single_dot && len == 1 && raw_path[start] == L'.') ||
        (len == 2 && raw_path[start] == L'.' && raw_path[start + 1] == L'.')) {
      return true;
    }
  }
  return false;
}

bool StartsWithIgnoreCase(std::wstring_view text,
                          std::wstring_view prefix) noexcept {
  return text.size() >= prefix.size() &&
         EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

bool IsPathSeparator(wchar_t c) noexcept { return c == L'\\' || c == L'/'; }

// True for device-namespace paths that ForceRemoveAll must never be pointed
// at: `\\.\...`, NT `\??\...`, `//?/...` (non-canonical separators), and any
// `\\?\` path other than `\\?\X:\...`, `\\?\UNC\...` or `\\?\Volume{...}\...`
// (e.g. `\\?\GLOBALROOT\Device\HarddiskVolume1\...`).
bool IsDeviceNamespacePath(std::wstring_view p) noexcept {
  if (p.size() >= 4 && p[0] == L'\\' && p[1] == L'?' && p[2] == L'?' &&
      p[3] == L'\\') {
    return true;
  }
  if (p.size() < 4 || !IsPathSeparator(p[0]) || !IsPathSeparator(p[1]) ||
      !IsPathSeparator(p[3])) {
    return false;
  }
  if (p[2] == L'.') {
    return true;
  }
  if (p[2] != L'?') {
    return false;
  }
  if (!IsExtendedPrefix(p)) {
    return true;
  }
  const std::wstring_view rest = p.substr(4);
  if (rest.size() >= 2 && IsAsciiAlpha(rest[0]) && rest[1] == L':' &&
      (rest.size() == 2 || rest[2] == L'\\')) {
    return false;
  }
  return !StartsWithIgnoreCase(rest, L"UNC\\") &&
         !StartsWithIgnoreCase(rest, L"Volume{");
}

// True for UNC administrative shares (`\\host\C$\...`, `\\host\ADMIN$\...`,
// `\\host\IPC$`, and their `\\?\UNC\host\...` forms), which alias whole local
// volumes and system directories behind a remote-looking path.
bool IsUncAdminShare(std::wstring_view p) noexcept {
  std::wstring_view rest;
  if (StartsWithIgnoreCase(p, L"\\\\?\\UNC\\")) {
    rest = p.substr(8);
  } else if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\' &&
             !IsExtendedPrefix(p)) {
    rest = p.substr(2);
  } else {
    return false;
  }
  while (!rest.empty() && rest.front() == L'\\') {
    rest.remove_prefix(1);
  }
  const size_t host_end = rest.find(L'\\');
  if (host_end == std::wstring_view::npos) {
    return false;
  }
  std::wstring_view share = rest.substr(host_end + 1);
  while (!share.empty() && share.front() == L'\\') {
    share.remove_prefix(1);
  }
  share = share.substr(0, share.find(L'\\'));
  if (share.size() == 2 && IsAsciiAlpha(share[0]) && share[1] == L'$') {
    return true;
  }
  return EqualsIgnoreCase(share, L"ADMIN$") || EqualsIgnoreCase(share, L"IPC$");
}

DWORD GetFullPathNameString(const std::wstring &input, std::wstring *out) {
  ::SetLastError(ERROR_SUCCESS);
  const DWORD needed = ::GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
  if (needed == 0) {
    const DWORD err = ::GetLastError();
    return err != ERROR_SUCCESS ? err : ERROR_INVALID_NAME;
  }
  std::wstring full(needed, L'\0');
  ::SetLastError(ERROR_SUCCESS);
  const DWORD written =
      ::GetFullPathNameW(input.c_str(), needed, full.data(), nullptr);
  if (written == 0 || written >= needed) {
    const DWORD err = ::GetLastError();
    return err != ERROR_SUCCESS ? err : ERROR_INVALID_NAME;
  }
  full.resize(written);
  *out = std::move(full);
  return ERROR_SUCCESS;
}

/// Canonical identity of an opened directory in both the volume-GUID and DOS
/// namespaces (either may be empty: network files have no volume GUID path).
struct CanonicalDir {
  DWORD error = ERROR_SUCCESS;
  DWORD attrs = 0;
  std::wstring guid_path;
  std::wstring dos_path;
};

CanonicalDir OpenCanonicalDirectory(const std::wstring &path,
                                    bool open_reparse_point) {
  CanonicalDir info;
  DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
  if (open_reparse_point) {
    flags |= FILE_FLAG_OPEN_REPARSE_POINT;
  }
  const HANDLE raw =
      ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, flags, nullptr);
  const DWORD open_err = ::GetLastError();
  UniqueHandle h(raw);
  if (!h) {
    info.error = open_err != ERROR_SUCCESS ? open_err : ERROR_INVALID_HANDLE;
    return info;
  }
  alignas(nt::kInfoBufferAlignment) FILE_ATTRIBUTE_TAG_INFO tag_info{};
  if (::GetFileInformationByHandleEx(h.get(), FileAttributeTagInfo, &tag_info,
                                     sizeof(tag_info)) == FALSE) {
    const DWORD err = ::GetLastError();
    info.error = err != ERROR_SUCCESS ? err : ERROR_INVALID_FUNCTION;
    return info;
  }
  info.attrs = tag_info.FileAttributes;
  auto guid_res = fstest::core::QueryFinalPath(h.get(), FILE_NAME_NORMALIZED |
                                                            VOLUME_NAME_GUID);
  if (guid_res) {
    info.guid_path = std::move(*guid_res.value);
  }
  auto dos_res = fstest::core::QueryFinalPath(h.get(), FILE_NAME_NORMALIZED |
                                                           VOLUME_NAME_DOS);
  if (dos_res) {
    info.dos_path = std::move(*dos_res.value);
  }
  if (info.guid_path.empty() && info.dos_path.empty()) {
    const DWORD err =
        dos_res.error != ERROR_SUCCESS ? dos_res.error : guid_res.error;
    info.error = err != ERROR_SUCCESS ? err : ERROR_INVALID_NAME;
  }
  return info;
}

// Returns true iff some canonical form of `inner` equals or lies below some
// canonical form of `outer`.
bool CanonicalSameOrSubpath(const CanonicalDir &inner,
                            const CanonicalDir &outer) noexcept {
  const std::wstring *inner_forms[] = {&inner.guid_path, &inner.dos_path};
  const std::wstring *outer_forms[] = {&outer.guid_path, &outer.dos_path};
  for (const std::wstring *i : inner_forms) {
    for (const std::wstring *o : outer_forms) {
      if (!i->empty() && IsSameOrSubpathIgnoreCase(*i, *o)) {
        return true;
      }
    }
  }
  return false;
}

// Returns the path below the volume prefix of `\\?\Volume{...}\tail`,
// `\\?\X:\tail` or `X:\tail`, or empty for any other form.
std::wstring_view TailAfterVolumePrefix(std::wstring_view p) noexcept {
  if (StartsWithIgnoreCase(p, L"\\\\?\\Volume{")) {
    const size_t close = p.find(L"}\\");
    return close == std::wstring_view::npos ? std::wstring_view{}
                                            : p.substr(close + 2);
  }
  if (IsExtendedPrefix(p)) {
    p.remove_prefix(4);
  }
  if (p.size() >= 3 && IsAsciiAlpha(p[0]) && p[1] == L':' && p[2] == L'\\') {
    return p.substr(3);
  }
  return {};
}

constexpr std::wstring_view kProtectedTopLevelNames[] = {
    L"Windows",     L"Users", L"Program Files", L"Program Files (x86)",
    L"ProgramData",
};

bool IsProtectedTopLevelName(std::wstring_view tail) noexcept {
  for (const std::wstring_view name : kProtectedTopLevelNames) {
    if (EqualsIgnoreCase(tail, name)) {
      return true;
    }
  }
  return false;
}

std::wstring GetSystemWindowsDirectoryString() {
  wchar_t buf[MAX_PATH + 1]{};
  const UINT n = ::GetSystemWindowsDirectoryW(buf, MAX_PATH + 1);
  return (n > 0 && n <= MAX_PATH) ? std::wstring(buf, n) : std::wstring();
}

std::wstring GetSystemDirectoryString() {
  wchar_t buf[MAX_PATH + 1]{};
  const UINT n = ::GetSystemDirectoryW(buf, MAX_PATH + 1);
  return (n > 0 && n <= MAX_PATH) ? std::wstring(buf, n) : std::wstring();
}

struct ProtectedDir {
  std::wstring path;
  bool forbid_descendants = false; ///< Also reject anything below `path`.
};

void AddProtectedDir(std::vector<ProtectedDir> *dirs, std::wstring_view path,
                     bool forbid_descendants) {
  std::wstring norm = NormalizeWin32Path(path);
  if (norm.empty()) {
    return;
  }
  for (ProtectedDir &existing : *dirs) {
    if (EqualsIgnoreCase(existing.path, norm)) {
      existing.forbid_descendants =
          existing.forbid_descendants || forbid_descendants;
      return;
    }
  }
  dirs->push_back(ProtectedDir{std::move(norm), forbid_descendants});
}

std::vector<ProtectedDir> BuildProtectedDirs() {
  std::vector<ProtectedDir> dirs;

  const std::wstring windows_dirs[] = {
      GetEnvVarW(L"SystemRoot"),
      GetEnvVarW(L"windir"),
      GetSystemWindowsDirectoryString(),
  };
  for (const std::wstring &win : windows_dirs) {
    if (win.empty()) {
      continue;
    }
    AddProtectedDir(&dirs, win, /*forbid_descendants=*/false);
    for (const wchar_t *child :
         {L"System32", L"SysWOW64", L"WinSxS", L"Boot"}) {
      AddProtectedDir(&dirs, JoinPath(win, child), /*forbid_descendants=*/true);
    }
  }
  AddProtectedDir(&dirs, GetSystemDirectoryString(),
                  /*forbid_descendants=*/true);

  for (const wchar_t *env_name :
       {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432", L"ProgramData",
        L"USERPROFILE", L"ALLUSERSPROFILE", L"PUBLIC"}) {
    AddProtectedDir(&dirs, GetEnvVarW(env_name), /*forbid_descendants=*/false);
  }

  const std::wstring system_drive = GetEnvVarW(L"SystemDrive");
  if (system_drive.size() == 2 && IsAsciiAlpha(system_drive[0]) &&
      system_drive[1] == L':') {
    for (const std::wstring_view name : kProtectedTopLevelNames) {
      AddProtectedDir(&dirs, system_drive + L"\\" + std::wstring(name),
                      /*forbid_descendants=*/false);
    }
  }
  return dirs;
}

// Exponential backoff tracker enforcing both the caller's retry count and the
// per-phase step and total sleep caps without integer overflow.
class RetryBackoff {
 public:
  explicit RetryBackoff(const CleanupOptions &options) noexcept
      : max_retries_(options.retries),
        next_backoff_ms_(
            std::clamp<DWORD>(options.initial_backoff_ms, 1, kMaxBackoffMs)) {}

  // Sleeps for the next backoff interval and returns true iff another attempt
  // is allowed within both the retry count and total sleep budget.
  bool WaitForNextAttempt() noexcept {
    if (retries_used_ >= max_retries_ || slept_ms_ >= kMaxTotalRetrySleepMs) {
      return false;
    }
    const uint64_t remaining_ms = kMaxTotalRetrySleepMs - slept_ms_;
    const DWORD sleep_ms =
        static_cast<DWORD>(std::min<uint64_t>(next_backoff_ms_, remaining_ms));
    ::Sleep(sleep_ms);
    slept_ms_ += sleep_ms;
    ++retries_used_;
    next_backoff_ms_ = static_cast<DWORD>(std::min<uint64_t>(
        static_cast<uint64_t>(next_backoff_ms_) * 2, kMaxBackoffMs));
    return true;
  }

 private:
  uint32_t max_retries_ = 0;
  uint32_t retries_used_ = 0;
  DWORD next_backoff_ms_ = 1;
  uint64_t slept_ms_ = 0;
};

enum class NtProbeState {
  kAbsent,
  kDeletePending,
  kOther,
};

// Disambiguates Win32 ERROR_ACCESS_DENIED via native NtOpenFile (without
// following reparse points), because RtlNtStatusToDosError maps
// STATUS_DELETE_PENDING to ERROR_ACCESS_DENIED.
NtProbeState ProbePathNtState(const std::wstring &ext_path) {
  const auto res = NtOpenFilePath(
      VerbatimToNtPath(ext_path), FILE_READ_ATTRIBUTES, kShareAll,
      nt::kFileOpenForBackupIntent | nt::kFileOpenReparsePoint);
  if (res.status == STATUS_DELETE_PENDING) {
    return NtProbeState::kDeletePending;
  }
  if (res.status == STATUS_OBJECT_NAME_NOT_FOUND ||
      res.status == STATUS_OBJECT_PATH_NOT_FOUND) {
    return NtProbeState::kAbsent;
  }
  return NtProbeState::kOther;
}

enum class NodeQueryStatus {
  kOk,             ///< Node exists and attributes were retrieved.
  kAbsent,         ///< Node no longer exists.
  kDeletePending,  ///< Node is already marked delete-pending and draining.
  kFailed,         ///< Hard error; caller should handle or record failure.
};

NodeQueryStatus ClassifyAccessError(const std::wstring &ext_path, DWORD err) {
  if (IsNotFoundError(err)) {
    return NodeQueryStatus::kAbsent;
  }
  if (err == ERROR_DELETE_PENDING) {
    return NodeQueryStatus::kDeletePending;
  }
  if (err == ERROR_ACCESS_DENIED) {
    const NtProbeState probe = ProbePathNtState(ext_path);
    if (probe == NtProbeState::kAbsent) {
      return NodeQueryStatus::kAbsent;
    }
    if (probe == NtProbeState::kDeletePending) {
      return NodeQueryStatus::kDeletePending;
    }
  }
  return NodeQueryStatus::kFailed;
}

BOOL InvokeWin32Delete(const std::wstring &ext_path, bool is_dir) noexcept {
  return is_dir ? ::RemoveDirectoryW(ext_path.c_str())
                : ::DeleteFileW(ext_path.c_str());
}

// Clears R/H/S attributes if set. Returns true iff the entry is already absent.
bool ClearBlockingAttributes(const std::wstring &ext_path,
                             bool is_dir) noexcept {
  constexpr DWORD kClearMask =
      FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;

  const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    return IsNotFoundError(::GetLastError());
  }
  if ((attrs & kClearMask) != 0) {
    const DWORD desired =
        is_dir ? (attrs & ~kClearMask) : FILE_ATTRIBUTE_NORMAL;
    ::SetFileAttributesW(ext_path.c_str(),
                         desired != 0 ? desired : FILE_ATTRIBUTE_NORMAL);
  }
  return false;
}

// Attempts one Win32 delete/rmdir after clearing R/H/S attributes, recovering
// once from a restrictive DACL on genuine ERROR_ACCESS_DENIED. Returns true iff
// the entry was removed or is already absent.
bool TryDeleteEntryOnce(const std::wstring &ext_path, bool is_dir,
                        DWORD *last_error_out) {
  if (ClearBlockingAttributes(ext_path, is_dir)) {
    return true;
  }
  if (InvokeWin32Delete(ext_path, is_dir) != FALSE) {
    return true;
  }

  DWORD err = ::GetLastError();
  NodeQueryStatus status = ClassifyAccessError(ext_path, err);
  if (status == NodeQueryStatus::kFailed && err == ERROR_ACCESS_DENIED) {
    ResetDaclToFullControl(ext_path, /*is_reparse_point=*/true);
    ::SetFileAttributesW(ext_path.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (InvokeWin32Delete(ext_path, is_dir) != FALSE) {
      return true;
    }
    err = ::GetLastError();
    status = ClassifyAccessError(ext_path, err);
  }

  if (status == NodeQueryStatus::kAbsent) {
    return true;
  }
  *last_error_out = (status == NodeQueryStatus::kDeletePending)
                        ? static_cast<DWORD>(ERROR_DELETE_PENDING)
                        : err;
  return false;
}

enum class DeleteResult {
  kRemoved,                ///< Entry was deleted or already absent.
  kDeferredDeletePending,  ///< Non-root entry is delete-pending; parent drains.
  kFailed,                 ///< Removal failed; `*error_out` is populated.
};

DeleteResult DeleteSingleEntryWithRetry(const std::wstring &ext_path,
                                        bool is_dir, bool child_failed,
                                        bool defer_delete_pending,
                                        std::wstring_view deferred_child,
                                        const CleanupOptions &options,
                                        std::string *error_out) {
  RetryBackoff backoff(options);
  DWORD last_error = ERROR_SUCCESS;

  for (;;) {
    if (TryDeleteEntryOnce(ext_path, is_dir, &last_error)) {
      return DeleteResult::kRemoved;
    }

    // Non-root entries already marked delete-pending (with no failed
    // descendants) are deferred to the parent's RemoveDirectoryW retry window
    // so multiple draining children share one backoff budget.
    if (defer_delete_pending && !child_failed &&
        last_error == ERROR_DELETE_PENDING) {
      return DeleteResult::kDeferredDeletePending;
    }

    // A directory whose child already failed to delete stays non-empty, so
    // retrying ERROR_DIR_NOT_EMPTY would only burn the backoff budget.
    if (is_dir && child_failed && last_error == ERROR_DIR_NOT_EMPTY) {
      break;
    }
    if (!IsRetryableDeleteError(last_error) || !backoff.WaitForNextAttempt()) {
      break;
    }
  }

  if (error_out != nullptr) {
    *error_out = "Failed to remove '" + WideToUtf8(ext_path) +
                 "': " + FormatWin32Error(last_error);
    if (is_dir && !child_failed && last_error == ERROR_DIR_NOT_EMPTY &&
        !deferred_child.empty()) {
      *error_out += " (delete-pending child still open: '" +
                    WideToUtf8(deferred_child) + "')";
    }
  }
  return DeleteResult::kFailed;
}

// Queries attributes of `ext_path`, resetting a restrictive DACL once on
// genuine ERROR_ACCESS_DENIED (while distinguishing already delete-pending
// entries so they do not falsely trip parent `child_failed`).
NodeQueryStatus QueryNodeAttributes(const std::wstring &ext_path,
                                    DWORD *attrs_out, std::string *error_out) {
  DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES) {
    *attrs_out = attrs;
    return NodeQueryStatus::kOk;
  }

  DWORD err = ::GetLastError();
  NodeQueryStatus status = ClassifyAccessError(ext_path, err);
  if (status != NodeQueryStatus::kFailed) {
    return status;
  }

  if (err == ERROR_ACCESS_DENIED) {
    ResetDaclToFullControl(ext_path, /*is_reparse_point=*/true);
    attrs = ::GetFileAttributesW(ext_path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
      *attrs_out = attrs;
      return NodeQueryStatus::kOk;
    }
    err = ::GetLastError();
    status = ClassifyAccessError(ext_path, err);
    if (status != NodeQueryStatus::kFailed) {
      return status;
    }
  }

  *error_out = "GetFileAttributesW failed on '" + WideToUtf8(ext_path) +
               "': " + FormatWin32Error(err);
  return NodeQueryStatus::kFailed;
}

enum class EnumResult {
  kOk,             ///< All children listed (or directory already absent).
  kDeletePending,  ///< Directory is already marked delete-pending and draining.
  kPartial,        ///< FindNextFileW failed mid-way; listed children are valid.
  kFailed,         ///< FindFirstFileW failed; directory cannot be processed.
};

EnumResult OpenDirFindHandle(const std::wstring &ext_path,
                             UniqueFindHandle *find_out,
                             WIN32_FIND_DATAW *find_data_out,
                             std::string *error_out) {
  const std::wstring search_pattern = JoinPath(ext_path, L"*");
  find_out->reset(::FindFirstFileW(search_pattern.c_str(), find_data_out));
  if (*find_out) {
    return EnumResult::kOk;
  }

  DWORD err = ::GetLastError();
  if (err == ERROR_NO_MORE_FILES) {
    return EnumResult::kOk;
  }
  NodeQueryStatus status = ClassifyAccessError(ext_path, err);
  if (status == NodeQueryStatus::kFailed && err == ERROR_ACCESS_DENIED) {
    ResetDaclToFullControl(ext_path, /*is_reparse_point=*/true);
    find_out->reset(::FindFirstFileW(search_pattern.c_str(), find_data_out));
    if (*find_out) {
      return EnumResult::kOk;
    }
    err = ::GetLastError();
    if (err == ERROR_NO_MORE_FILES) {
      return EnumResult::kOk;
    }
    status = ClassifyAccessError(ext_path, err);
  }

  if (status == NodeQueryStatus::kAbsent) {
    return EnumResult::kOk;
  }
  if (status == NodeQueryStatus::kDeletePending) {
    return EnumResult::kDeletePending;
  }
  *error_out = "FindFirstFileW failed on '" + WideToUtf8(ext_path) +
               "': " + FormatWin32Error(err);
  return EnumResult::kFailed;
}

// Lists the children of a regular directory (resetting the DACL once on
// genuine access denied), preserving exact case so case-distinct names in
// case-sensitive directories (e.g. "foo.txt" and "FOO.txt") are all deleted.
EnumResult EnumerateChildren(const std::wstring &ext_path,
                             std::vector<std::wstring> *children,
                             std::string *error_out) {
  WIN32_FIND_DATAW find_data{};
  UniqueFindHandle find;
  const EnumResult open_res =
      OpenDirFindHandle(ext_path, &find, &find_data, error_out);
  if (open_res != EnumResult::kOk || !find) {
    return open_res;
  }

  std::set<std::wstring> seen_exact;
  do {
    const std::wstring_view name(find_data.cFileName);
    if (name == L"." || name == L"..") {
      continue;
    }
    std::wstring name_str(name);
    if (seen_exact.insert(name_str).second) {
      children->push_back(std::move(name_str));
    }
  } while (::FindNextFileW(find.get(), &find_data) != FALSE);
  const DWORD find_err = ::GetLastError();
  find.reset();
  if (find_err != ERROR_NO_MORE_FILES) {
    *error_out = "FindNextFileW failed on '" + WideToUtf8(ext_path) +
                 "': " + FormatWin32Error(find_err);
    return EnumResult::kPartial;
  }
  return EnumResult::kOk;
}

struct TreeRemoveState {
  struct WorkItem {
    std::wstring path;
    size_t parent = kNoParent; ///< Stack index of the parent directory.
    bool expanded = false;     ///< Children have been pushed.
    bool child_failed = false; ///< Some descendant could not be removed.
    /// First direct child deferred while delete-pending (for diagnostics).
    std::wstring first_deferred_delete_pending{};
  };

  std::vector<WorkItem> stack;
  std::string first_error;
  bool all_ok = true;

  // Records a failure and marks the directory at `dir_index` as non-empty.
  void RecordFailure(size_t dir_index, std::string err) {
    all_ok = false;
    if (first_error.empty()) {
      first_error = std::move(err);
    }
    if (dir_index != kNoParent) {
      stack[dir_index].child_failed = true;
    }
  }

  // Records the first deferred delete-pending direct child of `dir_index`.
  void RecordDeferredDeletePending(size_t dir_index,
                                   const std::wstring &child_path) {
    if (dir_index != kNoParent &&
        stack[dir_index].first_deferred_delete_pending.empty()) {
      stack[dir_index].first_deferred_delete_pending = child_path;
    }
  }
};

void ExpandOrDeleteNode(TreeRemoveState *state, const CleanupOptions &options) {
  const size_t top = state->stack.size() - 1;
  std::string err;

  DWORD attrs = 0;
  const NodeQueryStatus query_status =
      QueryNodeAttributes(state->stack[top].path, &attrs, &err);
  if (query_status == NodeQueryStatus::kFailed) {
    const size_t parent = state->stack[top].parent;
    state->stack.pop_back();
    state->RecordFailure(parent, std::move(err));
    return;
  }
  if (query_status == NodeQueryStatus::kAbsent) {
    state->stack.pop_back();
    return;
  }
  if (query_status == NodeQueryStatus::kDeletePending) {
    // Draining delete-pending: record for diagnostics and leave parent
    // `child_failed` false so parent `RemoveDirectoryW` retries in one shared
    // window (or VerifyZeroDebrisWithRetry waits if this node is the root).
    const TreeRemoveState::WorkItem item = std::move(state->stack[top]);
    state->stack.pop_back();
    state->RecordDeferredDeletePending(item.parent, item.path);
    return;
  }

  const bool is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (is_reparse || !is_dir) {
    const TreeRemoveState::WorkItem item = std::move(state->stack[top]);
    state->stack.pop_back();
    const DeleteResult del_res = DeleteSingleEntryWithRetry(
        item.path, is_dir, /*child_failed=*/false,
        /*defer_delete_pending=*/item.parent != kNoParent,
        /*deferred_child=*/{}, options, &err);
    if (del_res == DeleteResult::kDeferredDeletePending) {
      state->RecordDeferredDeletePending(item.parent, item.path);
    } else if (del_res == DeleteResult::kFailed) {
      state->RecordFailure(item.parent, std::move(err));
    }
    return;
  }

  std::vector<std::wstring> children;
  const EnumResult enum_result =
      EnumerateChildren(state->stack[top].path, &children, &err);
  if (enum_result == EnumResult::kFailed) {
    const size_t parent = state->stack[top].parent;
    state->stack.pop_back();
    state->RecordFailure(parent, std::move(err));
    return;
  }
  if (enum_result == EnumResult::kDeletePending) {
    const TreeRemoveState::WorkItem item = std::move(state->stack[top]);
    state->stack.pop_back();
    state->RecordDeferredDeletePending(item.parent, item.path);
    return;
  }
  if (enum_result == EnumResult::kPartial) {
    state->RecordFailure(top, std::move(err));
  }

  state->stack[top].expanded = true;
  // Copy: push_back below may reallocate and invalidate state->stack[top].
  const std::wstring dir_path = state->stack[top].path;
  for (auto it = children.rbegin(); it != children.rend(); ++it) {
    state->stack.push_back(
        TreeRemoveState::WorkItem{JoinPath(dir_path, *it), top});
  }
}

// Post-order tree removal driven by an explicit heap-allocated work stack, so
// arbitrarily deep `\\?\` trees cannot overflow the thread stack. A directory
// entry stays on the stack (expanded) beneath its children and is removed once
// all of them have been popped. Reparse points are NEVER descended into: only
// the link itself is removed so junction/symlink targets are untouched.
bool RemoveTree(const std::wstring &root, const CleanupOptions &options,
                std::string *error_out) {
  TreeRemoveState state;
  state.stack.push_back(TreeRemoveState::WorkItem{root, kNoParent});

  while (!state.stack.empty()) {
    if (state.stack.back().expanded) {
      const TreeRemoveState::WorkItem item = std::move(state.stack.back());
      state.stack.pop_back();
      std::string err;
      const DeleteResult del_res = DeleteSingleEntryWithRetry(
          item.path, /*is_dir=*/true, item.child_failed,
          /*defer_delete_pending=*/item.parent != kNoParent,
          item.first_deferred_delete_pending, options, &err);
      if (del_res == DeleteResult::kDeferredDeletePending) {
        state.RecordDeferredDeletePending(item.parent, item.path);
      } else if (del_res == DeleteResult::kFailed) {
        state.RecordFailure(item.parent, std::move(err));
      }
    } else {
      ExpandOrDeleteNode(&state, options);
    }
  }

  if (!state.all_ok && error_out != nullptr) {
    *error_out = std::move(state.first_error);
  }
  return state.all_ok;
}

// Probes whether `ext_path` is absent after removal. Returns kAbsent when
// verified gone, kDeletePending while a pending deletion is still draining, or
// kFailed with `*error_out` populated on remaining debris or a hard error.
NodeQueryStatus ProbeZeroDebrisOnce(const std::wstring &ext_path,
                                    std::string *error_out) {
  const DWORD verify_attrs = ::GetFileAttributesW(ext_path.c_str());
  if (verify_attrs != INVALID_FILE_ATTRIBUTES) {
    const NtProbeState probe = ProbePathNtState(ext_path);
    if (probe == NtProbeState::kAbsent) {
      return NodeQueryStatus::kAbsent;
    }
    if (probe == NtProbeState::kDeletePending) {
      return NodeQueryStatus::kDeletePending;
    }
    if (error_out != nullptr) {
      *error_out =
          "Zero-debris check failed: path still exists after removal: " +
          WideToUtf8(ext_path);
    }
    return NodeQueryStatus::kFailed;
  }

  const DWORD verify_err = ::GetLastError();
  const NodeQueryStatus status = ClassifyAccessError(ext_path, verify_err);
  if (status == NodeQueryStatus::kFailed && error_out != nullptr) {
    *error_out = "Zero-debris check unexpected error on '" +
                 WideToUtf8(ext_path) + "': " + FormatWin32Error(verify_err);
  }
  return status;
}

bool VerifyZeroDebrisWithRetry(const std::wstring &ext_path,
                               const CleanupOptions &options,
                               std::string *error_out) {
  RetryBackoff backoff(options);
  for (;;) {
    const NodeQueryStatus status = ProbeZeroDebrisOnce(ext_path, error_out);
    if (status == NodeQueryStatus::kAbsent) {
      return true;
    }
    if (status != NodeQueryStatus::kDeletePending) {
      return false;
    }
    if (!backoff.WaitForNextAttempt()) {
      if (error_out != nullptr) {
        *error_out = "Zero-debris check failed: '" + WideToUtf8(ext_path) +
                     "' still delete-pending after retry budget: " +
                     FormatWin32Error(ERROR_DELETE_PENDING);
      }
      return false;
    }
  }
}

bool RejectCleanupTarget(std::string *reason_out, std::string reason) {
  if (reason_out != nullptr) {
    *reason_out = std::move(reason);
  }
  return false;
}

bool IsRootPathKind(RootKind kind) noexcept {
  return kind == RootKind::kDriveLetter || kind == RootKind::kVolumeGuid ||
         kind == RootKind::kUncShare;
}

bool IsSubdirectoryKind(RootKind kind) noexcept {
  return kind == RootKind::kSubdirectory || kind == RootKind::kUncSubdirectory;
}

bool ValidateRawCleanupPath(const std::wstring &path, std::string *reason_out) {
  if (path.empty()) {
    return RejectCleanupTarget(reason_out, "Cleanup target path is empty.");
  }
  if (ContainsDotComponent(path, /*include_single_dot=*/false)) {
    return RejectCleanupTarget(
        reason_out, "Cleanup target path must not contain '..' components.");
  }
  if (IsDriveRelativePath(path)) {
    return RejectCleanupTarget(reason_out,
                               "Refusing drive-relative cleanup target path: " +
                                   WideToUtf8(path));
  }
  if (IsExtendedPrefix(path) &&
      StartsWithIgnoreCase(std::wstring_view(path).substr(4), L"GLOBALROOT")) {
    return RejectCleanupTarget(
        reason_out,
        "Refusing \\\\?\\GLOBALROOT cleanup target path: " + WideToUtf8(path));
  }
  if (IsDeviceNamespacePath(path)) {
    return RejectCleanupTarget(
        reason_out,
        "Refusing device-namespace cleanup target path: " + WideToUtf8(path));
  }
  return true;
}

// Canonicalizes every non-verbatim path so `C:\x\.`, `C:\x.` and rooted `\x`
// resolve to the directory that will actually be deleted.
bool ResolveCleanupPathToFull(const std::wstring &path,
                              std::wstring *resolved_out,
                              std::string *reason_out) {
  if (IsExtendedPrefix(path)) {
    if (ContainsDotComponent(path, /*include_single_dot=*/true)) {
      return RejectCleanupTarget(
          reason_out, "Extended cleanup target path must not contain '.' or "
                      "'..' components.");
    }
    *resolved_out = path;
    return true;
  }
  const DWORD err = GetFullPathNameString(path, resolved_out);
  if (err != ERROR_SUCCESS) {
    return RejectCleanupTarget(reason_out,
                               "Failed to resolve cleanup target path: " +
                                   FormatWin32Error(err));
  }
  if (IsDeviceNamespacePath(*resolved_out)) {
    return RejectCleanupTarget(
        reason_out, "Refusing device-namespace cleanup target path: " +
                        WideToUtf8(*resolved_out));
  }
  return true;
}

bool ValidateNormalizedCleanupRoot(const std::wstring &norm,
                                   std::wstring *plain_out,
                                   std::string *reason_out) {
  if (IsUncAdminShare(norm)) {
    return RejectCleanupTarget(
        reason_out, "Refusing UNC administrative share cleanup target: " +
                        WideToUtf8(norm));
  }
  const RootKind kind = ClassifyPathKind(norm);
  if (kind == RootKind::kDriveLetter) {
    return RejectCleanupTarget(
        reason_out, "Refusing to clean up a drive root: " + WideToUtf8(norm));
  }
  if (kind == RootKind::kVolumeGuid) {
    return RejectCleanupTarget(reason_out,
                               "Refusing to clean up a volume GUID root: " +
                                   WideToUtf8(norm));
  }
  if (kind == RootKind::kUncShare) {
    return RejectCleanupTarget(reason_out,
                               "Refusing to clean up a UNC share root: " +
                                   WideToUtf8(norm));
  }

  const std::wstring plain = StripExtendedPrefixForCheck(norm);
  if (!IsSubdirectoryKind(ClassifyPathKind(plain))) {
    return RejectCleanupTarget(
        reason_out, "Refusing to clean up a root path: " + WideToUtf8(plain));
  }
  if (DetectIsVolumeRoot(plain)) {
    return RejectCleanupTarget(reason_out,
                               "Refusing to clean up a mounted volume root: " +
                                   WideToUtf8(plain));
  }
  if (IsProtectedTopLevelName(TailAfterVolumePrefix(plain))) {
    return RejectCleanupTarget(
        reason_out, "Refusing to clean up protected top-level OS directory: " +
                        WideToUtf8(plain));
  }
  *plain_out = plain;
  return true;
}

bool MatchesProtectedDirLexically(
    const std::wstring &plain,
    const std::vector<ProtectedDir> &protected_dirs) noexcept {
  for (const ProtectedDir &dir : protected_dirs) {
    if (IsSameOrSubpathIgnoreCase(dir.path, plain) ||
        (dir.forbid_descendants &&
         IsSameOrSubpathIgnoreCase(plain, dir.path))) {
      return true;
    }
  }
  return false;
}

bool ValidateAndNormalizeLexicalTarget(
    const std::wstring &path, const std::vector<ProtectedDir> &protected_dirs,
    std::wstring *norm_out, std::string *reason_out) {
  if (!ValidateRawCleanupPath(path, reason_out)) {
    return false;
  }
  std::wstring resolved;
  if (!ResolveCleanupPathToFull(path, &resolved, reason_out)) {
    return false;
  }
  const std::wstring norm = NormalizeWin32Path(resolved);
  std::wstring plain;
  if (!ValidateNormalizedCleanupRoot(norm, &plain, reason_out)) {
    return false;
  }

  // Lexical pre-checks against the protected set (also covers targets that do
  // not exist yet, and hosts where a protected directory cannot be opened).
  if (MatchesProtectedDirLexically(plain, protected_dirs)) {
    return RejectCleanupTarget(
        reason_out, "Refusing to clean up protected system directory: " +
                        WideToUtf8(plain));
  }
  *norm_out = norm;
  return true;
}

// Opens the target itself (never its reparse target) and verifies it is a
// non-reparse directory. Sets *not_found_out = true when nothing exists.
bool OpenExistingCleanupTarget(const std::wstring &norm,
                               CanonicalDir *target_out, bool *not_found_out,
                               std::string *reason_out) {
  *not_found_out = false;
  CanonicalDir target = OpenCanonicalDirectory(ToExtendedWin32Path(norm),
                                               /*open_reparse_point=*/true);
  if (target.error != ERROR_SUCCESS) {
    if (IsNotFoundError(target.error)) {
      *not_found_out = true;
      return true;
    }
    return RejectCleanupTarget(
        reason_out, "Failed to open cleanup target '" + WideToUtf8(norm) +
                        "': " + FormatWin32Error(target.error));
  }
  if ((target.attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return RejectCleanupTarget(
        reason_out,
        "Refusing to clean up a reparse point (junction/symlink): " +
            WideToUtf8(norm));
  }
  if ((target.attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    return RejectCleanupTarget(
        reason_out, "Cleanup target is not a directory: " + WideToUtf8(norm));
  }
  *target_out = std::move(target);
  return true;
}

bool ValidateCanonicalTargetForms(const CanonicalDir &target,
                                  std::string *reason_out) {
  for (const std::wstring *form : {&target.guid_path, &target.dos_path}) {
    if (form->empty()) {
      continue;
    }
    if (IsUncAdminShare(*form)) {
      return RejectCleanupTarget(
          reason_out,
          "Cleanup target resolves to a UNC administrative share: " +
              WideToUtf8(*form));
    }
    if (IsRootPathKind(ClassifyPathKind(*form))) {
      return RejectCleanupTarget(
          reason_out, "Cleanup target resolves to a volume or share root: " +
                          WideToUtf8(*form));
    }
    if (IsProtectedTopLevelName(TailAfterVolumePrefix(*form))) {
      return RejectCleanupTarget(
          reason_out,
          "Cleanup target resolves to a protected top-level OS directory: " +
              WideToUtf8(*form));
    }
  }
  return true;
}

bool ValidateCanonicalAgainstProtectedDirs(
    const std::wstring &norm, const std::wstring &canonical,
    const CanonicalDir &target, const std::vector<ProtectedDir> &protected_dirs,
    std::string *reason_out) {
  for (const ProtectedDir &dir : protected_dirs) {
    const CanonicalDir prot =
        OpenCanonicalDirectory(ToExtendedWin32Path(dir.path),
                               /*open_reparse_point=*/false);
    if (prot.error != ERROR_SUCCESS) {
      continue;
    }
    if (CanonicalSameOrSubpath(prot, target) ||
        (dir.forbid_descendants && CanonicalSameOrSubpath(target, prot))) {
      return RejectCleanupTarget(
          reason_out, "Cleanup target '" + WideToUtf8(norm) +
                          "' resolves to protected system directory '" +
                          WideToUtf8(dir.path) + "' (canonical '" +
                          WideToUtf8(canonical) + "').");
    }
  }
  return true;
}

} // namespace

bool ResolveSafeCleanupTarget(const std::wstring &path,
                              std::wstring *canonical_out,
                              std::string *reason_out) {
  if (canonical_out != nullptr) {
    canonical_out->clear();
  }
  const std::vector<ProtectedDir> protected_dirs = BuildProtectedDirs();
  std::wstring norm;
  if (!ValidateAndNormalizeLexicalTarget(path, protected_dirs, &norm,
                                         reason_out)) {
    return false;
  }

  // Filesystem identity checks: open the target itself (never its reparse
  // target) and compare final paths, defeating 8.3 short names, volume GUID
  // aliases, mapped drives, and junction/symlink ancestors.
  CanonicalDir target;
  bool not_found = false;
  if (!OpenExistingCleanupTarget(norm, &target, &not_found, reason_out)) {
    return false;
  }
  if (not_found) {
    return true; // Nothing to delete; *canonical_out stays empty.
  }
  if (!ValidateCanonicalTargetForms(target, reason_out)) {
    return false;
  }
  const std::wstring &canonical =
      !target.guid_path.empty() ? target.guid_path : target.dos_path;
  if (!ValidateCanonicalAgainstProtectedDirs(norm, canonical, target,
                                             protected_dirs, reason_out)) {
    return false;
  }
  if (canonical_out != nullptr) {
    *canonical_out = canonical;
  }
  return true;
}

bool IsSafeCleanupTarget(std::wstring_view path, std::string *reason_out) {
  return ResolveSafeCleanupTarget(std::wstring(path), nullptr, reason_out);
}

bool ForceRemoveAll(std::wstring_view path, const CleanupOptions &options,
                    std::string *error_out) {
  if (path.empty()) {
    if (error_out != nullptr) {
      *error_out = "ForceRemoveAll called with empty path.";
    }
    return false;
  }

  // ToExtendedWin32Path keeps `\\?\Volume{GUID}\...` (as returned by
  // ResolveSafeCleanupTarget) and `\\?\UNC\...` verbatim.
  const std::wstring ext_path = ToExtendedWin32Path(path);
  std::string remove_err;
  const bool removed = RemoveTree(ext_path, options, &remove_err);
  if (!removed) {
    if (error_out != nullptr) {
      *error_out = remove_err;
    }
    return false;
  }

  // Zero-debris verification (waits if the root itself is still draining
  // delete-pending, but fails immediately on remaining debris or hard errors).
  return VerifyZeroDebrisWithRetry(ext_path, options, error_out);
}

ScopedTempDir::~ScopedTempDir() {
  if (active_) {
    std::string ignored;
    Cleanup(&ignored);
  }
}

ScopedTempDir::ScopedTempDir(ScopedTempDir &&other) noexcept
    : path_(std::move(other.path_)),
      extended_path_(std::move(other.extended_path_)),
      basename_(std::move(other.basename_)),
      cleanup_options_(other.cleanup_options_),
      active_(std::exchange(other.active_, false)) {}

ScopedTempDir &ScopedTempDir::operator=(ScopedTempDir &&other) {
  if (this != &other) {
    if (active_) {
      std::string ignored;
      Cleanup(&ignored);
    }
    path_ = std::move(other.path_);
    extended_path_ = std::move(other.extended_path_);
    basename_ = std::move(other.basename_);
    cleanup_options_ = other.cleanup_options_;
    active_ = std::exchange(other.active_, false);
  }
  return *this;
}

Win32Result<ScopedTempDir>
ScopedTempDir::Create(std::wstring_view parent_dir, std::wstring_view prefix,
                      CleanupOptions cleanup_options) {
  Win32Result<ScopedTempDir> result{};
  if (parent_dir.empty()) {
    result.error = ERROR_INVALID_PARAMETER;
    return result;
  }

  const std::wstring norm_parent = NormalizeWin32Path(parent_dir);
  const std::wstring effective_prefix =
      prefix.empty() ? L"fst" : std::wstring(prefix);
  const DWORD pid = ::GetCurrentProcessId();

  for (int attempt = 0; attempt < 64; ++attempt) {
    const uint32_t seq =
        g_temp_dir_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    wchar_t suffix[32];
    std::swprintf(suffix, sizeof(suffix) / sizeof(suffix[0]), L"_%lu_%04u",
                  static_cast<unsigned long>(pid),
                  static_cast<unsigned int>(seq));
    const std::wstring basename = effective_prefix + suffix;
    const std::wstring full_path = JoinPath(norm_parent, basename);
    const std::wstring ext_path = ToExtendedWin32Path(full_path);

    if (::CreateDirectoryW(ext_path.c_str(), nullptr) != FALSE) {
      // Best-effort clear inherited NOT_CONTENT_INDEXED (0x2000) policy bit so
      // core attribute tests run cleanly on Windows Server temp volumes.
      const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
      if (attrs != INVALID_FILE_ATTRIBUTES &&
          (attrs & nt::kFileAttributeNotContentIndexed) != 0) {
        ::SetFileAttributesW(ext_path.c_str(),
                             attrs & ~nt::kFileAttributeNotContentIndexed);
      }

      ScopedTempDir dir;
      dir.path_ = full_path;
      dir.extended_path_ = ext_path;
      dir.basename_ = basename;
      dir.cleanup_options_ = cleanup_options;
      dir.active_ = true;

      result.error = ERROR_SUCCESS;
      result.value = std::move(dir);
      return result;
    }

    const DWORD err = ::GetLastError();
    if (err != ERROR_ALREADY_EXISTS) {
      result.error = err;
      return result;
    }
  }

  result.error = ERROR_ALREADY_EXISTS;
  return result;
}

bool ScopedTempDir::Cleanup(std::string *error_out) {
  if (!active_) {
    return true;
  }
  active_ = false;
  return ForceRemoveAll(extended_path_, cleanup_options_, error_out);
}

std::wstring ScopedTempDir::ChildPath(std::wstring_view rel) const {
  return JoinPath(path_, rel);
}

std::wstring ScopedTempDir::ChildExtendedPath(std::wstring_view rel) const {
  return JoinPath(extended_path_, rel);
}

} // namespace fstest::core
