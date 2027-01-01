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

#include "fstest/core/nt_types.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <limits>
#include <sstream>
#include <utility>

namespace dokan_driver_test {
namespace {

constexpr ULONGLONG kVolumeTotalBytes = 512ull * 1024ull * 1024ull;
constexpr DWORD kAllocationUnit = 4096;
constexpr DWORD kVolumeSerial = 0xD0CA3001u;
constexpr DWORD kMaxComponentLen = 255;
constexpr DWORD kDefaultFsFlags =
    FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK;

constexpr const char *kOpNames[] = {
    "Create",          "Cleanup",  "Close",       "Read",
    "Write",           "Flush",    "GetFileInfo", "FindFiles",
    "SetBasicInfo",    "SetDisp",  "MoveFile",    "SetEndOfFile",
    "SetAllocSize",    "LockFile", "UnlockFile",  "PostCreate",
    "GetFileSecurity",
};
static_assert(std::size(kOpNames) == static_cast<size_t>(FsOp::kCount));

class ScopedSrwExclusive {
 public:
  explicit ScopedSrwExclusive(SRWLOCK *lock) noexcept : lock_(lock) {
    ::AcquireSRWLockExclusive(lock_);
  }
  ~ScopedSrwExclusive() { ::ReleaseSRWLockExclusive(lock_); }
  ScopedSrwExclusive(const ScopedSrwExclusive &) = delete;
  ScopedSrwExclusive &operator=(const ScopedSrwExclusive &) = delete;

 private:
  SRWLOCK *lock_;
};

class ScopedSrwShared {
 public:
  explicit ScopedSrwShared(SRWLOCK *lock) noexcept : lock_(lock) {
    ::AcquireSRWLockShared(lock_);
  }
  ~ScopedSrwShared() { ::ReleaseSRWLockShared(lock_); }
  ScopedSrwShared(const ScopedSrwShared &) = delete;
  ScopedSrwShared &operator=(const ScopedSrwShared &) = delete;

 private:
  SRWLOCK *lock_;
};

class ScopedActiveCounter {
 public:
  explicit ScopedActiveCounter(std::atomic<int> *counter) noexcept
      : counter_(counter) {
    counter_->fetch_add(1, std::memory_order_acq_rel);
  }
  ~ScopedActiveCounter() { counter_->fetch_sub(1, std::memory_order_acq_rel); }
  ScopedActiveCounter(const ScopedActiveCounter &) = delete;
  ScopedActiveCounter &operator=(const ScopedActiveCounter &) = delete;

 private:
  std::atomic<int> *counter_;
};

std::wstring NormalizeDisplayPath(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size() + 1);
  if (raw.empty() || (raw.front() != L'\\' && raw.front() != L'/')) {
    out.push_back(L'\\');
  }
  for (wchar_t ch : raw) {
    const wchar_t slash = (ch == L'/') ? L'\\' : ch;
    if (slash == L'\\' && !out.empty() && out.back() == L'\\') {
      continue;
    }
    out.push_back(slash);
  }
  while (out.size() > 1 && out.back() == L'\\') {
    out.pop_back();
  }
  return out;
}

// Matches the volume root and its NTFS default directory index stream aliases
// after NormalizeKey() upper-casing.
bool IsVolumeRootAliasKey(std::wstring_view normalized_key) noexcept {
  return normalized_key == L"\\" ||
         normalized_key == L"\\::$INDEX_ALLOCATION" ||
         normalized_key == L"\\:$I30:$INDEX_ALLOCATION";
}

bool NonNegativeToSize(LONGLONG value, size_t *out) noexcept {
  if (value < 0) {
    return false;
  }
  const uint64_t uval = static_cast<uint64_t>(value);
  if (uval > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
    return false;
  }
  *out = static_cast<size_t>(uval);
  return true;
}

LONGLONG RoundUpAlloc(size_t size) noexcept {
  if (size == 0) {
    return 0;
  }
  const uint64_t unit = kAllocationUnit;
  const uint64_t cap = std::min<uint64_t>(
      (std::numeric_limits<size_t>::max)(),
      static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()));
  const uint64_t usize = static_cast<uint64_t>(size);
  if (usize > cap - (unit - 1)) {
    return static_cast<LONGLONG>((cap / unit) * unit);
  }
  return static_cast<LONGLONG>(((usize + unit - 1) / unit) * unit);
}

void ApplyTimestamp(LARGE_INTEGER *dst, LARGE_INTEGER value) noexcept {
  if (value.QuadPart > 0) {
    *dst = value;
  }
}

void CopyWideStringTrunc(LPWSTR dst, DWORD dst_chars, std::wstring_view src) {
  if (dst == nullptr || dst_chars == 0) {
    return;
  }
  const size_t copy_len =
      std::min(src.size(), static_cast<size_t>(dst_chars - 1));
  if (copy_len > 0) {
    std::wmemcpy(dst, src.data(), copy_len);
  }
  dst[copy_len] = L'\0';
}

ULONG ExistingOpenInformation(ULONG create_disposition) noexcept {
  if (create_disposition == FILE_SUPERSEDE) {
    return FILE_SUPERSEDED;
  }
  if (create_disposition == FILE_OVERWRITE ||
      create_disposition == FILE_OVERWRITE_IF) {
    return FILE_OVERWRITTEN;
  }
  return FILE_OPENED;
}

NTSTATUS ResolveMaxAllowedAccess(const DOKAN_CREATE_PARAMS *params,
                                 const DOKAN_FILE_INFO *info,
                                 bool existing_readonly_file,
                                 bool *has_granted_out,
                                 ACCESS_MASK *granted_out) noexcept {
  *has_granted_out = false;
  *granted_out = 0u;
  if ((params->DesiredAccess & MAXIMUM_ALLOWED) == 0u) {
    return STATUS_SUCCESS;
  }
  const bool write_protected =
      info->DokanOptions != nullptr &&
      (info->DokanOptions->Options & DOKAN_OPTION_WRITE_PROTECT) != 0u;
  ACCESS_MASK granted =
      write_protected
          ? static_cast<ACCESS_MASK>(FILE_GENERIC_READ | FILE_GENERIC_EXECUTE)
          : static_cast<ACCESS_MASK>(FILE_ALL_ACCESS);
  if (existing_readonly_file) {
    granted &= ~static_cast<ACCESS_MASK>(FILE_WRITE_DATA | FILE_APPEND_DATA |
                                         FILE_DELETE_CHILD);
  }
  ACCESS_MASK remaining = params->DesiredAccess;
  ACCESS_MASK prev = 0u;
  if (params->SecurityContext != nullptr) {
    const DOKAN_ACCESS_STATE &as = params->SecurityContext->AccessState;
    if (as.RemainingDesiredAccess != 0u || as.PreviouslyGrantedAccess != 0u) {
      remaining = as.RemainingDesiredAccess;
      prev = as.PreviouslyGrantedAccess;
    }
  }
  if (((remaining | prev) & ACCESS_SYSTEM_SECURITY) != 0u) {
    granted |= ACCESS_SYSTEM_SECURITY;
  }
  if ((remaining &
       (GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL)) != 0u) {
    GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE,
                            FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    ::MapGenericMask(&remaining, &mapping);
  }
  const ACCESS_MASK required =
      remaining & ~static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED);
  const ACCESS_MASK combined = granted | prev;
  if ((required & ~combined) != 0u || combined == 0u) {
    return STATUS_ACCESS_DENIED;
  }
  *has_granted_out = true;
  *granted_out = granted;
  return STATUS_SUCCESS;
}

NTSTATUS CheckMoveReplaceTarget(ULONG rename_flags, bool src_is_dir,
                                bool dst_is_dir, int dst_open_handles,
                                bool dst_has_children) {
  const bool replace = (rename_flags & FILE_RENAME_REPLACE_IF_EXISTS) != 0;
  const bool posix = (rename_flags & FILE_RENAME_POSIX_SEMANTICS) != 0;
  if (!replace) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (dst_is_dir || src_is_dir) {
    if (!(posix && dst_is_dir && src_is_dir)) {
      return STATUS_ACCESS_DENIED;
    }
    if (dst_has_children) {
      return STATUS_DIRECTORY_NOT_EMPTY;
    }
  }
  if (dst_open_handles > 0 && !posix) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

}  // namespace

std::shared_ptr<ControllableFs> ControllableFs::Create(
    std::wstring volume_label) {
  return std::shared_ptr<ControllableFs>(
      new ControllableFs(std::move(volume_label)));
}

ControllableFs::ControllableFs(std::wstring volume_label)
    : volume_label_(std::move(volume_label)),
      mounted_event_(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr)) {
  const LARGE_INTEGER now = CurrentFileTime();
  Node root;
  root.id = kRootNodeId;
  next_node_id_ = kRootNodeId + 1;
  root.file_index = root.id;
  root.is_directory = true;
  root.attributes = FILE_ATTRIBUTE_DIRECTORY;
  root.creation_time = now;
  root.last_access_time = now;
  root.last_write_time = now;
  root.change_time = now;
  root.display_path = L"\\";
  root.context_refs = 1;
  nodes_.emplace(root.id, std::move(root));
  path_index_.emplace(L"\\", kRootNodeId);
}

DOKAN_OPERATIONS ControllableFs::BuildOperations() noexcept {
  DOKAN_OPERATIONS ops{};
  ops.StructSize = sizeof(ops);
  ops.ZwCreateFile = &ThunkCreate;
  ops.Cleanup = &ThunkCleanup;
  ops.CloseFile = &ThunkClose;
  ops.ReadFile = &ThunkRead;
  ops.WriteFile = &ThunkWrite;
  ops.FlushFileBuffers = &ThunkFlush;
  ops.GetFileInformation = &ThunkGetFileInfo;
  ops.FindFiles = &ThunkFindFiles;
  ops.GetFileSecurity = &ThunkGetFileSecurity;
  ops.SetFileBasicInformation = &ThunkSetBasicInfo;
  ops.SetFileDisposition = &ThunkSetDisposition;
  ops.MoveFile = &ThunkMoveFile;
  ops.SetEndOfFile = &ThunkSetEndOfFile;
  ops.SetAllocationSize = &ThunkSetAllocationSize;
  ops.LockFile = &ThunkLockFile;
  ops.UnlockFile = &ThunkUnlockFile;
  ops.GetDiskFreeSpace = &ThunkGetDiskFreeSpace;
  ops.GetVolumeInformation = &ThunkGetVolumeInfo;
  ops.Mounted = &ThunkMounted;
  ops.Unmounted = &ThunkUnmounted;
  return ops;
}

std::wstring ControllableFs::NormalizeKey(std::wstring_view path) {
  const std::wstring display = NormalizeDisplayPath(path);
  const int len = static_cast<int>(display.size());
  const int needed =
      ::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, display.data(),
                      len, nullptr, 0, nullptr, nullptr, 0);
  if (needed <= 0) {
    return display;
  }
  std::wstring upper(static_cast<size_t>(needed), L'\0');
  ::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, display.data(), len,
                  upper.data(), needed, nullptr, nullptr, 0);
  return upper;
}

void ControllableFs::SeedDirectory(std::wstring_view path) {
  const std::wstring display = NormalizeDisplayPath(path);
  const std::wstring key = NormalizeKey(display);
  if (key == L"\\") {
    return;
  }
  ScopedSrwExclusive guard(&data_lock_);
  if (path_index_.contains(key)) {
    return;
  }
  const LARGE_INTEGER now = CurrentFileTime();
  Node node;
  node.id = next_node_id_++;
  node.file_index = node.id;
  node.is_directory = true;
  node.attributes = FILE_ATTRIBUTE_DIRECTORY;
  node.creation_time = now;
  node.last_access_time = now;
  node.last_write_time = now;
  node.change_time = now;
  node.display_path = display;
  const uint64_t id = node.id;
  nodes_.emplace(id, std::move(node));
  path_index_.emplace(key, id);
}

void ControllableFs::SeedFile(std::wstring_view path,
                              std::vector<uint8_t> data) {
  const std::wstring display = NormalizeDisplayPath(path);
  const std::wstring key = NormalizeKey(display);
  if (key == L"\\") {
    return;
  }
  ScopedSrwExclusive guard(&data_lock_);
  const auto existing = path_index_.find(key);
  const LARGE_INTEGER now = CurrentFileTime();
  if (existing != path_index_.end()) {
    Node &node = nodes_.at(existing->second);
    node.allocation_size = RoundUpAlloc(data.size());
    node.data = std::move(data);
    node.last_write_time = now;
    node.change_time = now;
    return;
  }
  Node node;
  node.id = next_node_id_++;
  node.file_index = node.id;
  node.is_directory = false;
  node.attributes = FILE_ATTRIBUTE_ARCHIVE;
  node.creation_time = now;
  node.last_access_time = now;
  node.last_write_time = now;
  node.change_time = now;
  node.allocation_size = RoundUpAlloc(data.size());
  node.display_path = display;
  node.data = std::move(data);
  const uint64_t id = node.id;
  nodes_.emplace(id, std::move(node));
  path_index_.emplace(key, id);
}

bool ControllableFs::IsVolumeRootPath(std::wstring_view path) {
  return IsVolumeRootAliasKey(NormalizeKey(path));
}

bool ControllableFs::SetNodeAllocationSize(std::wstring_view path,
                                           LONGLONG allocation_size) {
  const std::wstring key = NormalizeKey(path);
  ScopedSrwExclusive guard(&data_lock_);
  const auto it = path_index_.find(key);
  if (it == path_index_.end()) {
    return false;
  }
  const auto node_it = nodes_.find(it->second);
  if (node_it == nodes_.end() || node_it->second.is_directory) {
    return false;
  }
  node_it->second.allocation_size = allocation_size;
  return true;
}

bool ControllableFs::SetNodeReparseTag(std::wstring_view path,
                                       ULONG reparse_tag) {
  const std::wstring key = NormalizeKey(path);
  ScopedSrwExclusive guard(&data_lock_);
  const auto it = path_index_.find(key);
  if (it == path_index_.end()) {
    return false;
  }
  const auto node_it = nodes_.find(it->second);
  if (node_it == nodes_.end()) {
    return false;
  }
  node_it->second.reparse_tag = reparse_tag;
  if (reparse_tag != 0) {
    node_it->second.attributes =
        (node_it->second.attributes & ~FILE_ATTRIBUTE_NORMAL) |
        FILE_ATTRIBUTE_REPARSE_POINT;
  } else {
    node_it->second.attributes &= ~FILE_ATTRIBUTE_REPARSE_POINT;
    if (!node_it->second.is_directory && node_it->second.attributes == 0) {
      node_it->second.attributes = FILE_ATTRIBUTE_NORMAL;
    }
  }
  return true;
}

bool ControllableFs::ReadNodeBytes(std::wstring_view path,
                                   std::vector<uint8_t> *out) const {
  const std::wstring key = NormalizeKey(path);
  ScopedSrwShared guard(&data_lock_);
  const auto it = path_index_.find(key);
  if (it == path_index_.end()) {
    return false;
  }
  const auto node_it = nodes_.find(it->second);
  if (node_it == nodes_.end() || node_it->second.is_directory) {
    return false;
  }
  *out = node_it->second.data;
  return true;
}

void ControllableFs::TrackGate(const std::shared_ptr<CallbackGate> &gate) {
  if (!gate) {
    return;
  }
  ScopedSrwExclusive guard(&hook_lock_);
  if (hooks_disarmed_) {
    gate->DisarmAndReleaseAll();
    return;
  }
  tracked_gates_.push_back(gate);
}

void ControllableFs::SetHook(FsOp op, OpHook hook) {
  ScopedSrwExclusive guard(&hook_lock_);
  if (hooks_disarmed_) {
    return;
  }
  hooks_[static_cast<size_t>(op)] = std::move(hook);
}

void ControllableFs::ClearHooks() {
  std::vector<std::shared_ptr<CallbackGate>> gates_to_release;
  {
    ScopedSrwExclusive guard(&hook_lock_);
    for (auto &hook : hooks_) {
      hook = nullptr;
    }
    for (const auto &weak_gate : tracked_gates_) {
      if (auto gate = weak_gate.lock()) {
        gates_to_release.push_back(std::move(gate));
      }
    }
    tracked_gates_.clear();
  }
  for (const auto &gate : gates_to_release) {
    gate->ReleaseAll();
  }
}

void ControllableFs::DisarmAndReleaseAllHooks() {
  std::vector<std::shared_ptr<CallbackGate>> gates_to_release;
  {
    ScopedSrwExclusive guard(&hook_lock_);
    hooks_disarmed_ = true;
    for (auto &hook : hooks_) {
      hook = nullptr;
    }
    for (const auto &weak_gate : tracked_gates_) {
      if (auto gate = weak_gate.lock()) {
        gates_to_release.push_back(std::move(gate));
      }
    }
    tracked_gates_.clear();
  }
  for (const auto &gate : gates_to_release) {
    gate->DisarmAndReleaseAll();
  }
}

int ControllableFs::ActiveCallbacks(FsOp op) const noexcept {
  return active_ops_[static_cast<size_t>(op)].load(std::memory_order_acquire);
}

std::string ControllableFs::FormatActiveCallbacks() const {
  std::ostringstream out;
  bool first = true;
  for (size_t i = 0; i < static_cast<size_t>(FsOp::kCount); ++i) {
    const int count = active_ops_[i].load(std::memory_order_acquire);
    if (count > 0) {
      if (!first) {
        out << ", ";
      }
      out << kOpNames[i] << "=" << count;
      first = false;
    }
  }
  return first ? std::string("none") : out.str();
}

std::vector<CleanupRecord> ControllableFs::SnapshotCleanupRecords() const {
  ScopedSrwShared guard(&data_lock_);
  return cleanup_records_;
}

void ControllableFs::ClearCleanupRecords() {
  ScopedSrwExclusive guard(&data_lock_);
  cleanup_records_.clear();
}

bool ControllableFs::WaitForMounted(DWORD timeout_ms) const {
  if (!mounted_event_.valid()) {
    return false;
  }
  return ::WaitForSingleObject(mounted_event_.get(), timeout_ms) ==
         WAIT_OBJECT_0;
}

std::wstring ControllableFs::MountedPoint() const {
  ScopedSrwShared guard(&data_lock_);
  return mounted_point_;
}

ControllableFs *ControllableFs::FromInfo(const DOKAN_FILE_INFO *info) noexcept {
  if (info == nullptr || info->DokanOptions == nullptr ||
      info->DokanOptions->GlobalContext == 0) {
    return nullptr;
  }
  auto *holder = reinterpret_cast<std::shared_ptr<ControllableFs> *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
  return holder->get();
}

LARGE_INTEGER ControllableFs::CurrentFileTime() noexcept {
  FILETIME ft{};
  ::GetSystemTimeAsFileTime(&ft);
  LARGE_INTEGER li{};
  li.LowPart = ft.dwLowDateTime;
  li.HighPart = static_cast<LONG>(ft.dwHighDateTime);
  return li;
}

std::wstring ControllableFs::ParentKey(std::wstring_view normalized_key) {
  if (normalized_key.size() <= 1) {
    return L"\\";
  }
  const size_t slash = normalized_key.find_last_of(L'\\');
  if (slash == std::wstring_view::npos || slash == 0) {
    return L"\\";
  }
  return std::wstring(normalized_key.substr(0, slash));
}

std::wstring ControllableFs::LeafName(std::wstring_view display_path) {
  const size_t slash = display_path.find_last_of(L'\\');
  if (slash == std::wstring_view::npos) {
    return std::wstring(display_path);
  }
  return std::wstring(display_path.substr(slash + 1));
}

void ControllableFs::SetUserData(std::shared_ptr<void> user_data) {
  ScopedSrwExclusive guard(&hook_lock_);
  user_data_.swap(user_data);
}

std::shared_ptr<void> ControllableFs::UserDataFromInfo(
    const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  if (self == nullptr) {
    return {};
  }
  ScopedSrwShared guard(&self->hook_lock_);
  return self->user_data_;
}

OpHook ControllableFs::LookupHook(FsOp op) const {
  ScopedSrwShared guard(&hook_lock_);
  if (hooks_disarmed_) {
    return {};
  }
  return hooks_[static_cast<size_t>(op)];
}

OpContext ControllableFs::MakeOpContext(FsOp op, LPCWSTR raw_path,
                                        const DOKAN_FILE_INFO *info) {
  OpContext ctx;
  ctx.op = op;
  ctx.normalized_path =
      NormalizeKey(raw_path != nullptr ? std::wstring_view(raw_path) : L"");
  ctx.raw_file_name = raw_path;
  ctx.file_info = info;
  return ctx;
}

bool ControllableFs::RunHook(FsOp op, LPCWSTR raw_path,
                             const DOKAN_FILE_INFO *info, NTSTATUS *status_out,
                             int64_t offset, uint32_t length,
                             ULONG rename_flags) {
  OpHook hook = LookupHook(op);
  if (!hook) {
    return false;
  }
  OpContext ctx = MakeOpContext(op, raw_path, info);
  ctx.offset = offset;
  ctx.length = length;
  ctx.rename_flags = rename_flags;
  return hook(ctx, status_out);
}

void ControllableFs::ReleaseNodeRefLocked(uint64_t node_id) {
  const auto it = nodes_.find(node_id);
  if (it == nodes_.end()) {
    return;
  }
  if (it->second.context_refs > 0) {
    --it->second.context_refs;
  }
  if (it->second.unlinked && it->second.context_refs == 0 &&
      node_id != kRootNodeId) {
    nodes_.erase(it);
  }
}

bool ControllableFs::DirectoryHasChildrenLocked(
    std::wstring_view dir_key) const {
  const std::wstring prefix =
      (dir_key == L"\\") ? L"\\" : (std::wstring(dir_key) + L"\\");
  for (const auto &entry : path_index_) {
    if (entry.first.size() > prefix.size() && entry.first.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

void ControllableFs::RelocateDescendantsLocked(std::wstring_view old_key,
                                               std::wstring_view old_display,
                                               std::wstring_view new_display) {
  const std::wstring old_prefix = std::wstring(old_key) + L"\\";
  std::vector<std::pair<std::wstring, uint64_t>> moved;
  for (const auto &entry : path_index_) {
    if (entry.first.starts_with(old_prefix)) {
      moved.push_back(entry);
    }
  }
  for (const auto &entry : moved) {
    path_index_.erase(entry.first);
  }
  for (const auto &entry : moved) {
    Node &child = nodes_.at(entry.second);
    const std::wstring suffix = child.display_path.substr(old_display.size());
    child.display_path = std::wstring(new_display) + suffix;
    path_index_[NormalizeKey(child.display_path)] = child.id;
  }
}

ControllableFs::Node *ControllableFs::ResolveNodeLocked(
    LPCWSTR raw_path, const DOKAN_FILE_INFO *info) {
  if (info != nullptr && info->Context != 0) {
    const auto it = nodes_.find(info->Context);
    return (it != nodes_.end()) ? &it->second : nullptr;
  }
  if (raw_path == nullptr) {
    return nullptr;
  }
  const auto path_it = path_index_.find(NormalizeKey(raw_path));
  if (path_it == path_index_.end()) {
    return nullptr;
  }
  const auto node_it = nodes_.find(path_it->second);
  return (node_it != nodes_.end()) ? &node_it->second : nullptr;
}

NTSTATUS ControllableFs::OpenExistingNodeLocked(
    Node *node, const DOKAN_CREATE_PARAMS *params, bool want_dir,
    bool want_non_dir, DOKAN_CREATE_RESULT *result, DOKAN_FILE_INFO *info) {
  const ULONG create_disposition = params->CreateDisposition;
  const bool is_truncating = create_disposition == FILE_SUPERSEDE ||
                             create_disposition == FILE_OVERWRITE ||
                             create_disposition == FILE_OVERWRITE_IF;
  if (want_dir && !node->is_directory) {
    return STATUS_NOT_A_DIRECTORY;
  }
  if (want_non_dir && node->is_directory) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (create_disposition == FILE_CREATE) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (node->is_directory && is_truncating) {
    return want_dir ? STATUS_INVALID_PARAMETER : STATUS_FILE_IS_A_DIRECTORY;
  }

  const bool existing_ro_file =
      !node->is_directory && (node->attributes & FILE_ATTRIBUTE_READONLY) != 0u;
  bool has_granted = false;
  ACCESS_MASK granted = 0u;
  const NTSTATUS access_status = ResolveMaxAllowedAccess(
      params, info, existing_ro_file, &has_granted, &granted);
  if (access_status != STATUS_SUCCESS) {
    return access_status;
  }

  if (node->is_directory) {
    info->IsDirectory = TRUE;
  } else if (is_truncating) {
    node->data.clear();
    node->allocation_size = (params->AllocationSize.QuadPart > 0)
                                ? params->AllocationSize.QuadPart
                                : 0;
    const LARGE_INTEGER now = CurrentFileTime();
    node->last_write_time = now;
    node->change_time = now;
    const ULONG clean_attrs =
        params->FileAttributes & ~FILE_ATTRIBUTE_DIRECTORY;
    if (clean_attrs != 0) {
      node->attributes = (create_disposition == FILE_SUPERSEDE)
                             ? clean_attrs
                             : (node->attributes | clean_attrs);
    }
  }
  ++node->open_handles;
  ++node->context_refs;
  info->Context = node->id;
  result->Information = ExistingOpenInformation(create_disposition);
  result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
  if (has_granted) {
    result->GrantedAccess = granted;
    result->Flags |= DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::CreateNewNodeLocked(const std::wstring &display,
                                             const std::wstring &key,
                                             const DOKAN_CREATE_PARAMS *params,
                                             bool want_dir,
                                             DOKAN_CREATE_RESULT *result,
                                             DOKAN_FILE_INFO *info) {
  const ULONG create_disposition = params->CreateDisposition;
  const auto parent_it = path_index_.find(ParentKey(key));
  if (parent_it == path_index_.end() ||
      !nodes_.at(parent_it->second).is_directory) {
    return STATUS_OBJECT_PATH_NOT_FOUND;
  }
  if (create_disposition == FILE_OPEN || create_disposition == FILE_OVERWRITE) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if ((params->Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) != 0u) {
    return params->SdAssignStatus;
  }
  bool has_granted = false;
  ACCESS_MASK granted = 0u;
  const NTSTATUS access_status = ResolveMaxAllowedAccess(
      params, info, /*existing_readonly_file=*/false, &has_granted, &granted);
  if (access_status != STATUS_SUCCESS) {
    return access_status;
  }
  const ULONG file_attributes = params->FileAttributes;
  const LARGE_INTEGER now = CurrentFileTime();
  Node node;
  node.id = next_node_id_++;
  node.file_index = node.id;
  node.is_directory = want_dir;
  if (want_dir) {
    node.attributes = file_attributes | FILE_ATTRIBUTE_DIRECTORY;
  } else {
    node.attributes =
        (file_attributes != 0) ? file_attributes : FILE_ATTRIBUTE_ARCHIVE;
    if (params->AllocationSize.QuadPart > 0) {
      node.allocation_size = params->AllocationSize.QuadPart;
    }
  }
  node.creation_time = now;
  node.last_access_time = now;
  node.last_write_time = now;
  node.change_time = now;
  node.display_path = display;
  node.open_handles = 1;
  node.context_refs = 1;
  const uint64_t id = node.id;
  nodes_.emplace(id, std::move(node));
  path_index_.emplace(key, id);
  info->IsDirectory = static_cast<UCHAR>(want_dir);
  info->Context = id;
  result->Information = FILE_CREATED;
  result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
  if (has_granted) {
    result->GrantedAccess = granted;
    result->Flags |= DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleCreate(LPCWSTR file_name,
                                      const DOKAN_CREATE_PARAMS *params,
                                      DOKAN_CREATE_RESULT *result,
                                      DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(FsOp::kCreate)]);
  if (params == nullptr || result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }

  auto run_create_hook = [&](FsOp op, NTSTATUS *status_out) {
    OpHook hook = LookupHook(op);
    if (!hook) {
      return false;
    }
    OpContext ctx = MakeOpContext(op, file_name, info);
    ctx.security_context = params->SecurityContext;
    ctx.create_params = params;
    ctx.create_result = result;
    ctx.mutable_file_info = info;
    ctx.desired_access = params->DesiredAccess;
    ctx.create_options = params->CreateOptions;
    ctx.create_disposition = params->CreateDisposition;
    return hook(ctx, status_out);
  };

  NTSTATUS hook_status = STATUS_SUCCESS;
  if (run_create_hook(FsOp::kCreate, &hook_status)) {
    return hook_status;
  }
  if (params->AllocationSize.QuadPart < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  const std::wstring display =
      NormalizeDisplayPath(file_name != nullptr ? file_name : L"");
  const std::wstring key = NormalizeKey(display);
  const bool want_dir = (params->CreateOptions & FILE_DIRECTORY_FILE) != 0;
  const bool want_non_dir =
      (params->CreateOptions & FILE_NON_DIRECTORY_FILE) != 0;

  NTSTATUS status = STATUS_SUCCESS;
  {
    ScopedSrwExclusive guard(&data_lock_);
    const std::wstring lookup_key =
        IsVolumeRootAliasKey(key) ? std::wstring(L"\\") : key;
    const auto existing = path_index_.find(lookup_key);
    if (existing != path_index_.end()) {
      status = OpenExistingNodeLocked(&nodes_.at(existing->second), params,
                                      want_dir, want_non_dir, result, info);
    } else {
      status =
          CreateNewNodeLocked(display, key, params, want_dir, result, info);
    }
  }
  if (status == STATUS_SUCCESS) {
    NTSTATUS ignored_status = status;
    static_cast<void>(run_create_hook(FsOp::kPostCreate, &ignored_status));
  }
  return status;
}

void ControllableFs::HandleCleanup(LPCWSTR file_name,
                                   DOKAN_MUTATION_RESULT *result,
                                   const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(FsOp::kCleanup)]);

  if (OpHook hook = LookupHook(FsOp::kCleanup)) {
    OpContext ctx = MakeOpContext(FsOp::kCleanup, file_name, info);
    ctx.mutation_result = result;
    NTSTATUS ignored = STATUS_SUCCESS;
    static_cast<void>(hook(ctx, &ignored));
  }
  const bool hook_set_outcome =
      result != nullptr && result->Outcome != DOKAN_CLEANUP_OUTCOME_UNKNOWN;

  ScopedSrwExclusive guard(&data_lock_);
  Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return;
  }
  if (node->open_handles > 0) {
    --node->open_handles;
  }
  const bool delete_pending = info->DeletePending != FALSE;
  const bool handle_doc =
      (info->Flags & DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) != 0u;
  CleanupRecord record;
  record.node_id = node->id;
  record.path = (file_name != nullptr) ? file_name : node->display_path;
  record.delete_pending = delete_pending;
  record.remaining_open_handles = node->open_handles;
  cleanup_records_.push_back(std::move(record));

  const std::wstring key = NormalizeKey(node->display_path);
  const bool cannot_delete =
      node->id == kRootNodeId || (node->is_directory && !node->unlinked &&
                                  DirectoryHasChildrenLocked(key));
  ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  if (delete_pending && cannot_delete) {
    outcome = DOKAN_CLEANUP_OUTCOME_DECLINED;
  } else if (delete_pending) {
    if (!node->unlinked) {
      const auto it = path_index_.find(key);
      if (it != path_index_.end() && it->second == node->id) {
        path_index_.erase(it);
      }
      node->unlinked = true;
    }
    outcome = DOKAN_CLEANUP_OUTCOME_REMOVED;
  } else if (handle_doc && !node->unlinked) {
    outcome = cannot_delete ? DOKAN_CLEANUP_OUTCOME_DECLINED
                            : DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
  }
  if (result != nullptr && !hook_set_outcome) {
    result->Outcome = outcome;
  }
}

void ControllableFs::HandleClose(LPCWSTR file_name,
                                 const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(FsOp::kClose)]);

  NTSTATUS ignored = STATUS_SUCCESS;
  RunHook(FsOp::kClose, file_name, info, &ignored);

  if (info == nullptr || info->Context == 0) {
    return;
  }
  const uint64_t node_id = info->Context;
  ScopedSrwExclusive guard(&data_lock_);
  ReleaseNodeRefLocked(node_id);
}

NTSTATUS ControllableFs::HandleRead(LPCWSTR file_name, LPVOID buffer,
                                    DWORD buffer_length, LPDWORD read_length,
                                    LONGLONG offset,
                                    const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(FsOp::kRead)]);
  *read_length = 0;

  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kRead, file_name, info, &hook_status, offset,
              buffer_length)) {
    return hook_status;
  }
  if (offset < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  ScopedSrwShared guard(&data_lock_);
  const Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if (node->is_directory) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  size_t start = 0;
  if (!NonNegativeToSize(offset, &start)) {
    return STATUS_END_OF_FILE;
  }
  if (start >= node->data.size()) {
    return STATUS_END_OF_FILE;
  }
  const size_t available = node->data.size() - start;
  const size_t to_copy =
      std::min(available, static_cast<size_t>(buffer_length));
  if (to_copy > 0) {
    std::memcpy(buffer, node->data.data() + start, to_copy);
  }
  *read_length = static_cast<DWORD>(to_copy);
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleWrite(LPCWSTR file_name, LPCVOID buffer,
                                     DWORD bytes_to_write, LONGLONG offset,
                                     DOKAN_WRITE_RESULT *result,
                                     const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(FsOp::kWrite)]);
  if (result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  result->BytesWritten = 0;

  if (OpHook hook = LookupHook(FsOp::kWrite)) {
    OpContext ctx = MakeOpContext(FsOp::kWrite, file_name, info);
    ctx.offset = offset;
    ctx.length = bytes_to_write;
    ctx.write_result = result;
    NTSTATUS hook_status = STATUS_SUCCESS;
    if (hook(ctx, &hook_status)) {
      return hook_status;
    }
  }

  ScopedSrwExclusive guard(&data_lock_);
  Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if (node->is_directory) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }

  const bool paging = info->PagingIo != FALSE;
  const bool append = info->WriteToEndOfFile != FALSE || offset == -1;
  const size_t current_size = node->data.size();
  size_t start = current_size;
  if (!append && !NonNegativeToSize(offset, &start)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (bytes_to_write > (std::numeric_limits<size_t>::max)() - start) {
    return STATUS_INVALID_PARAMETER;
  }

  size_t to_write = bytes_to_write;
  bool eof_extended = false;
  if (paging) {
    // Paging I/O must not extend logical EndOfFile.
    if (start >= current_size) {
      return STATUS_SUCCESS;
    }
    to_write = std::min(to_write, current_size - start);
  } else if (start + to_write > current_size) {
    eof_extended = true;
    node->data.resize(start + to_write, 0);
    const LONGLONG min_alloc = RoundUpAlloc(node->data.size());
    if (node->allocation_size < min_alloc) {
      node->allocation_size = min_alloc;
    }
  }

  if (to_write > 0) {
    std::memcpy(node->data.data() + start, buffer, to_write);
  }
  if (!paging) {
    const LARGE_INTEGER now = CurrentFileTime();
    node->last_write_time = now;
    node->change_time = now;
  }
  result->BytesWritten = static_cast<ULONG>(to_write);
  if (paging || to_write == 0) {
    return STATUS_SUCCESS;
  }
  result->EndOffset.QuadPart = static_cast<LONGLONG>(start + to_write);
  result->Flags |= DOKAN_WRITE_RESULT_HAS_END_OFFSET;
  if (!report_write_growth_and_sizes_.load(std::memory_order_acquire)) {
    return STATUS_SUCCESS;
  }
  result->Flags |=
      DOKAN_WRITE_RESULT_GROWTH_KNOWN | DOKAN_WRITE_RESULT_HAS_SIZES;
  if (eof_extended) {
    result->Flags |= DOKAN_WRITE_RESULT_EOF_EXTENDED;
  }
  result->EndOfFile.QuadPart = static_cast<LONGLONG>(node->data.size());
  // Guard DOKAN_ALLOCATION_SIZE_ZERO (-1) overrides: result structs take raw
  // non-negative AllocationSize.
  result->AllocationSize.QuadPart =
      (node->allocation_size >= 0) ? node->allocation_size : 0;
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleFlush(LPCWSTR file_name,
                                     const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(FsOp::kFlush)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kFlush, file_name, info, &hook_status)) {
    return hook_status;
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleGetFileInfo(LPCWSTR file_name,
                                           PDOKAN_FILE_INFORMATION buffer,
                                           const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kGetFileInfo)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kGetFileInfo, file_name, info, &hook_status)) {
    return hook_status;
  }

  ScopedSrwShared guard(&data_lock_);
  const Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  buffer->FileAttributes = node->attributes;
  buffer->NumberOfLinks = node->unlinked ? 0u : 1u;
  buffer->CreationTime = node->creation_time;
  buffer->LastAccessTime = node->last_access_time;
  buffer->LastWriteTime = node->last_write_time;
  buffer->ChangeTime = node->change_time;
  buffer->EndOfFile.QuadPart = static_cast<LONGLONG>(node->data.size());
  buffer->AllocationSize.QuadPart =
      node->is_directory ? 0 : node->allocation_size;
  buffer->FileIndex = node->file_index;
  buffer->ReparseTag = node->reparse_tag;
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleFindFiles(LPCWSTR file_name,
                                         PFillFindData fill_find_data,
                                         ULONG find_flags,
                                         const DOKAN_FILE_INFO *info) {
  UNREFERENCED_PARAMETER(find_flags);
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kFindFiles)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kFindFiles, file_name, info, &hook_status)) {
    return hook_status;
  }

  struct SnapshotEntry {
    DOKAN_FIND_DATA data{};
    std::wstring name;
  };
  std::vector<SnapshotEntry> entries;
  {
    ScopedSrwShared guard(&data_lock_);
    const Node *dir = ResolveNodeLocked(file_name, info);
    if (dir == nullptr) {
      return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (!dir->is_directory) {
      return STATUS_NOT_A_DIRECTORY;
    }
    const std::wstring dir_key = NormalizeKey(dir->display_path);
    for (const auto &entry : path_index_) {
      if (entry.first == dir_key || ParentKey(entry.first) != dir_key) {
        continue;
      }
      const Node &child = nodes_.at(entry.second);
      SnapshotEntry item;
      item.name = LeafName(child.display_path);
      item.data.StructSize = sizeof(item.data);
      item.data.FileAttributes = child.attributes;
      item.data.CreationTime = child.creation_time;
      item.data.LastAccessTime = child.last_access_time;
      item.data.LastWriteTime = child.last_write_time;
      item.data.ChangeTime = child.change_time;
      item.data.EndOfFile.QuadPart = static_cast<LONGLONG>(child.data.size());
      item.data.AllocationSize.QuadPart =
          child.is_directory ? 0 : child.allocation_size;
      item.data.FileIndex = child.file_index;
      item.data.ReparseTag = child.reparse_tag;
      entries.push_back(std::move(item));
    }
  }
  for (auto &item : entries) {
    item.data.FileName = item.name.c_str();
    const NTSTATUS fill_status = fill_find_data(&item.data, info);
    if (fill_status != STATUS_SUCCESS) {
      return fill_status;
    }
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleSetBasicInfo(
    LPCWSTR file_name, const DOKAN_BASIC_INFORMATION *basic_info,
    const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kSetBasicInfo)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kSetBasicInfo, file_name, info, &hook_status)) {
    return hook_status;
  }

  ScopedSrwExclusive guard(&data_lock_);
  Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  ApplyTimestamp(&node->creation_time, basic_info->CreationTime);
  ApplyTimestamp(&node->last_access_time, basic_info->LastAccessTime);
  ApplyTimestamp(&node->last_write_time, basic_info->LastWriteTime);
  ApplyTimestamp(&node->change_time, basic_info->ChangeTime);
  if (basic_info->FileAttributes != 0) {
    node->attributes = basic_info->FileAttributes;
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleSetDisposition(LPCWSTR file_name,
                                              ULONG disposition_flags,
                                              const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kSetDisposition)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kSetDisposition, file_name, info, &hook_status)) {
    return hook_status;
  }

  ScopedSrwExclusive guard(&data_lock_);
  Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if (node->id == kRootNodeId) {
    return STATUS_CANNOT_DELETE;
  }
  const bool want_delete = (disposition_flags & FILE_DISPOSITION_DELETE) != 0;
  if (want_delete && node->is_directory && !node->unlinked &&
      DirectoryHasChildrenLocked(NormalizeKey(node->display_path))) {
    return STATUS_DIRECTORY_NOT_EMPTY;
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleMoveFile(LPCWSTR file_name,
                                        LPCWSTR new_file_name,
                                        ULONG rename_flags,
                                        const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kMoveFile)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kMoveFile, file_name, info, &hook_status, /*offset=*/0,
              /*length=*/0, rename_flags)) {
    return hook_status;
  }
  if (new_file_name == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  const std::wstring new_display = NormalizeDisplayPath(new_file_name);
  const std::wstring new_key = NormalizeKey(new_display);
  const bool posix = (rename_flags & FILE_RENAME_POSIX_SEMANTICS) != 0;

  ScopedSrwExclusive guard(&data_lock_);
  Node *src = ResolveNodeLocked(file_name, info);
  if (src == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  const std::wstring old_display = src->display_path;
  const std::wstring old_key = NormalizeKey(old_display);
  if (!src->unlinked && old_key == new_key) {
    src->display_path = new_display;
    return STATUS_SUCCESS;
  }

  const auto parent_it = path_index_.find(ParentKey(new_key));
  if (parent_it == path_index_.end() ||
      !nodes_.at(parent_it->second).is_directory) {
    return STATUS_OBJECT_PATH_NOT_FOUND;
  }

  const auto dst_it = path_index_.find(new_key);
  if (dst_it != path_index_.end() && dst_it->second != src->id) {
    Node &dst = nodes_.at(dst_it->second);
    const bool dst_has_children = posix && src->is_directory &&
                                  dst.is_directory &&
                                  DirectoryHasChildrenLocked(new_key);
    const NTSTATUS replace_status = CheckMoveReplaceTarget(
        rename_flags, src->is_directory, dst.is_directory, dst.open_handles,
        dst_has_children);
    if (replace_status != STATUS_SUCCESS) {
      return replace_status;
    }
    const uint64_t displaced_id = dst.id;
    dst.unlinked = true;
    path_index_.erase(dst_it);
    if (dst.context_refs == 0) {
      nodes_.erase(displaced_id);
    }
  }

  if (!src->unlinked) {
    const auto src_path_it = path_index_.find(old_key);
    if (src_path_it != path_index_.end() && src_path_it->second == src->id) {
      path_index_.erase(src_path_it);
    }
  }
  const bool was_directory = src->is_directory;
  const bool was_unlinked = src->unlinked;
  src->display_path = new_display;
  src->unlinked = false;
  src->change_time = CurrentFileTime();
  path_index_[new_key] = src->id;
  if (was_directory && !was_unlinked) {
    RelocateDescendantsLocked(old_key, old_display, new_display);
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleSetEndOfFile(LPCWSTR file_name,
                                            LONGLONG byte_offset,
                                            const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kSetEndOfFile)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kSetEndOfFile, file_name, info, &hook_status,
              byte_offset)) {
    return hook_status;
  }
  if (byte_offset < 0) {
    return STATUS_INVALID_PARAMETER;
  }
  ScopedSrwExclusive guard(&data_lock_);
  Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if (node->is_directory) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  size_t new_size = 0;
  if (!NonNegativeToSize(byte_offset, &new_size)) {
    return STATUS_INVALID_PARAMETER;
  }
  node->data.resize(new_size, 0);
  node->allocation_size = RoundUpAlloc(node->data.size());
  const LARGE_INTEGER now = CurrentFileTime();
  node->last_write_time = now;
  node->change_time = now;
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleSetAllocationSize(LPCWSTR file_name,
                                                 LONGLONG alloc_size,
                                                 DOKAN_MUTATION_RESULT *result,
                                                 const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kSetAllocationSize)]);
  if (result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (OpHook hook = LookupHook(FsOp::kSetAllocationSize)) {
    OpContext ctx = MakeOpContext(FsOp::kSetAllocationSize, file_name, info);
    ctx.offset = alloc_size;
    ctx.mutation_result = result;
    NTSTATUS hook_status = STATUS_SUCCESS;
    if (hook(ctx, &hook_status)) {
      return hook_status;
    }
  }
  if (alloc_size < 0) {
    return STATUS_INVALID_PARAMETER;
  }
  ScopedSrwExclusive guard(&data_lock_);
  Node *node = ResolveNodeLocked(file_name, info);
  if (node == nullptr) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if (node->is_directory) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  size_t new_alloc = 0;
  if (!NonNegativeToSize(alloc_size, &new_alloc)) {
    return STATUS_INVALID_PARAMETER;
  }
  node->allocation_size = RoundUpAlloc(new_alloc);
  if (static_cast<LONGLONG>(node->data.size()) > node->allocation_size) {
    node->data.resize(static_cast<size_t>(node->allocation_size));
  }
  node->change_time = CurrentFileTime();
  result->EndOfFile.QuadPart = static_cast<LONGLONG>(node->data.size());
  result->AllocationSize.QuadPart = node->allocation_size;
  result->Flags |= DOKAN_MUTATION_RESULT_HAS_SIZES;
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleGetDiskFreeSpace(PULONGLONG free_bytes,
                                                PULONGLONG total_bytes,
                                                PULONGLONG total_free_bytes,
                                                const DOKAN_FILE_INFO *info) {
  UNREFERENCED_PARAMETER(info);
  *total_bytes = kVolumeTotalBytes;
  *free_bytes = kVolumeTotalBytes / 2;
  *total_free_bytes = kVolumeTotalBytes / 2;
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleGetVolumeInfo(
    DOKAN_VOLUME_INFORMATION *volume_info, const DOKAN_FILE_INFO *info) {
  UNREFERENCED_PARAMETER(info);
  if (volume_info == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  ScopedSrwShared guard(&data_lock_);
  if (volume_info->VolumeNameBuffer != nullptr &&
      volume_info->VolumeNameSize > 0u) {
    CopyWideStringTrunc(volume_info->VolumeNameBuffer,
                        volume_info->VolumeNameSize, volume_label_);
  }
  volume_info->VolumeSerialNumber = kVolumeSerial;
  volume_info->MaximumComponentLength = kMaxComponentLen;
  volume_info->FileSystemFlags = kDefaultFsFlags;
  if (volume_info->FileSystemNameBuffer != nullptr &&
      volume_info->FileSystemNameSize > 0u) {
    CopyWideStringTrunc(volume_info->FileSystemNameBuffer,
                        volume_info->FileSystemNameSize, L"NTFS");
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleMounted(LPCWSTR mount_point,
                                       const DOKAN_FILE_INFO *info) {
  UNREFERENCED_PARAMETER(info);
  {
    ScopedSrwExclusive guard(&data_lock_);
    mounted_point_ = (mount_point != nullptr) ? mount_point : L"";
  }
  mounted_count_.fetch_add(1, std::memory_order_release);
  if (mounted_event_.valid()) {
    ::SetEvent(mounted_event_.get());
  }
  return STATUS_SUCCESS;
}

NTSTATUS ControllableFs::HandleUnmounted(const DOKAN_FILE_INFO *info) {
  UNREFERENCED_PARAMETER(info);
  unmounted_count_.fetch_add(1, std::memory_order_release);
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkCreate(
    LPCWSTR file_name, const DOKAN_CREATE_PARAMS *params,
    DOKAN_CREATE_RESULT *result, DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleCreate(file_name, params, result, info)
                           : STATUS_DEVICE_REMOVED;
}

VOID DOKAN_CALLBACK ControllableFs::ThunkCleanup(LPCWSTR file_name,
                                                 DOKAN_MUTATION_RESULT *result,
                                                 const DOKAN_FILE_INFO *info) {
  if (ControllableFs *self = FromInfo(info); self != nullptr) {
    self->HandleCleanup(file_name, result, info);
  }
}

VOID DOKAN_CALLBACK ControllableFs::ThunkClose(LPCWSTR file_name,
                                               const DOKAN_FILE_INFO *info) {
  if (ControllableFs *self = FromInfo(info); self != nullptr) {
    self->HandleClose(file_name, info);
  }
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkRead(
    LPCWSTR file_name, LPVOID buffer, DWORD buffer_length, LPDWORD read_length,
    LONGLONG offset, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleRead(file_name, buffer, buffer_length,
                                              read_length, offset, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkWrite(
    LPCWSTR file_name, LPCVOID buffer, DWORD bytes_to_write, LONGLONG offset,
    DOKAN_WRITE_RESULT *result, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr)
             ? self->HandleWrite(file_name, buffer, bytes_to_write, offset,
                                 result, info)
             : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK
ControllableFs::ThunkFlush(LPCWSTR file_name, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleFlush(file_name, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkGetFileInfo(
    LPCWSTR file_name, PDOKAN_FILE_INFORMATION buffer,
    const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleGetFileInfo(file_name, buffer, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS ControllableFs::HandleGetFileSecurity(
    LPCWSTR file_name, SECURITY_INFORMATION security_info,
    PSECURITY_DESCRIPTOR security_descriptor, ULONG buffer_length,
    PULONG length_needed, const DOKAN_FILE_INFO *info) {
  UNREFERENCED_PARAMETER(security_info);
  UNREFERENCED_PARAMETER(security_descriptor);
  UNREFERENCED_PARAMETER(buffer_length);
  ScopedActiveCounter active(
      &active_ops_[static_cast<size_t>(FsOp::kGetFileSecurity)]);
  NTSTATUS hook_status = STATUS_SUCCESS;
  if (RunHook(FsOp::kGetFileSecurity, file_name, info, &hook_status)) {
    return hook_status;
  }
  if (length_needed != nullptr) {
    *length_needed = 0;
  }
  return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS DOKAN_CALLBACK
ControllableFs::ThunkFindFiles(LPCWSTR file_name, PFillFindData fill_find_data,
                               ULONG find_flags, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleFindFiles(file_name, fill_find_data,
                                                   find_flags, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkGetFileSecurity(
    LPCWSTR file_name, SECURITY_INFORMATION security_info,
    PSECURITY_DESCRIPTOR security_descriptor, ULONG buffer_length,
    PULONG length_needed, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  if (self == nullptr) {
    return STATUS_DEVICE_REMOVED;
  }
  return self->HandleGetFileSecurity(file_name, security_info,
                                     security_descriptor, buffer_length,
                                     length_needed, info);
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkSetBasicInfo(
    LPCWSTR file_name, const DOKAN_BASIC_INFORMATION *basic_info,
    const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr)
             ? self->HandleSetBasicInfo(file_name, basic_info, info)
             : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkSetDisposition(
    LPCWSTR file_name, ULONG disposition_flags, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr)
             ? self->HandleSetDisposition(file_name, disposition_flags, info)
             : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK
ControllableFs::ThunkMoveFile(LPCWSTR file_name, LPCWSTR new_file_name,
                              ULONG rename_flags, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleMoveFile(file_name, new_file_name,
                                                  rename_flags, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkSetEndOfFile(
    LPCWSTR file_name, LONGLONG byte_offset, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr)
             ? self->HandleSetEndOfFile(file_name, byte_offset, info)
             : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkSetAllocationSize(
    LPCWSTR file_name, LONGLONG alloc_size, DOKAN_MUTATION_RESULT *result,
    const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleSetAllocationSize(
                                 file_name, alloc_size, result, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS ControllableFs::HandleLockOp(FsOp op, LPCWSTR file_name,
                                      ULONGLONG byte_offset, ULONGLONG length,
                                      ULONG key, ULONG lock_flags,
                                      const DOKAN_FILE_INFO *info) {
  ScopedActiveCounter active(&active_ops_[static_cast<size_t>(op)]);
  if (OpHook hook = LookupHook(op)) {
    const uint32_t clamped_len = static_cast<uint32_t>(
        (std::min<ULONGLONG>)(length,
                              static_cast<ULONGLONG>(
                                  (std::numeric_limits<uint32_t>::max)())));
    OpContext ctx = MakeOpContext(op, file_name, info);
    ctx.offset = static_cast<int64_t>(byte_offset);
    ctx.length = clamped_len;
    ctx.lock_offset = byte_offset;
    ctx.lock_length = length;
    ctx.lock_key = key;
    ctx.lock_flags = lock_flags;
    NTSTATUS hook_status = STATUS_SUCCESS;
    if (hook(ctx, &hook_status)) {
      return hook_status;
    }
  }
  return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS ControllableFs::HandleLockFile(LPCWSTR file_name,
                                        ULONGLONG byte_offset, ULONGLONG length,
                                        ULONG key, ULONG lock_flags,
                                        const DOKAN_FILE_INFO *info) {
  return HandleLockOp(FsOp::kLockFile, file_name, byte_offset, length, key,
                      lock_flags, info);
}

NTSTATUS ControllableFs::HandleUnlockFile(LPCWSTR file_name,
                                          ULONGLONG byte_offset,
                                          ULONGLONG length, ULONG key,
                                          const DOKAN_FILE_INFO *info) {
  return HandleLockOp(FsOp::kUnlockFile, file_name, byte_offset, length, key,
                      /*lock_flags=*/0u, info);
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkLockFile(
    LPCWSTR file_name, ULONGLONG byte_offset, ULONGLONG length, ULONG key,
    ULONG lock_flags, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleLockFile(file_name, byte_offset,
                                                  length, key, lock_flags, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkUnlockFile(
    LPCWSTR file_name, ULONGLONG byte_offset, ULONGLONG length, ULONG key,
    const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr)
             ? self->HandleUnlockFile(file_name, byte_offset, length, key, info)
             : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkGetDiskFreeSpace(
    PULONGLONG free_bytes, PULONGLONG total_bytes, PULONGLONG total_free_bytes,
    const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr)
             ? self->HandleGetDiskFreeSpace(free_bytes, total_bytes,
                                            total_free_bytes, info)
             : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK ControllableFs::ThunkGetVolumeInfo(
    DOKAN_VOLUME_INFORMATION *volume_info, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleGetVolumeInfo(volume_info, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK
ControllableFs::ThunkMounted(LPCWSTR mount_point, const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleMounted(mount_point, info)
                           : STATUS_DEVICE_REMOVED;
}

NTSTATUS DOKAN_CALLBACK
ControllableFs::ThunkUnmounted(const DOKAN_FILE_INFO *info) {
  ControllableFs *self = FromInfo(info);
  return (self != nullptr) ? self->HandleUnmounted(info)
                           : STATUS_DEVICE_REMOVED;
}

}  // namespace dokan_driver_test
