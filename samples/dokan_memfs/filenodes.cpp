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

#include "filenodes.h"

#include "memfs_security.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace memfs {
namespace {

constexpr LPCWSTR kFileSystemRegKey =
    L"SYSTEM\\CurrentControlSet\\Control\\FileSystem";
constexpr DWORD kDefaultTunnelAgeSeconds = 15;
constexpr size_t kDefaultTunnelEntries = 1024;
constexpr size_t kMaxTunnelEntriesCap = 65536;

bool read_filesystem_reg_dword(LPCWSTR value_name, DWORD *out) {
  DWORD value = 0;
  DWORD size = sizeof(value);
  const LSTATUS status =
      RegGetValueW(HKEY_LOCAL_MACHINE, kFileSystemRegKey, value_name,
                   RRF_RT_REG_DWORD, nullptr, &value, &size);
  if (status != ERROR_SUCCESS) {
    return false;
  }
  *out = value;
  return true;
}

// Mirrors host NtfsDisableLastAccessUpdate policy: bit 0 set disables updates
// across both legacy (0/1) and Windows 10 1803+ (0x80000000..0x80000003) forms.
bool query_last_access_updates_enabled() {
  DWORD value = 0;
  if (!read_filesystem_reg_dword(L"NtfsDisableLastAccessUpdate", &value)) {
    return false;
  }
  return (value & 1u) == 0u;
}

uint64_t query_tunnel_max_age_ms() {
  DWORD seconds = 0;
  if (!read_filesystem_reg_dword(L"MaximumTunnelEntryAgeInSeconds", &seconds)) {
    return static_cast<uint64_t>(kDefaultTunnelAgeSeconds) * 1000ULL;
  }
  return static_cast<uint64_t>(seconds) * 1000ULL;
}

size_t query_tunnel_max_entries() {
  DWORD entries = 0;
  if (!read_filesystem_reg_dword(L"MaximumTunnelEntries", &entries)) {
    return kDefaultTunnelEntries;
  }
  return (std::min)(static_cast<size_t>(entries), kMaxTunnelEntriesCap);
}

std::wstring format_data_stream_name(std::wstring_view stream_name) {
  std::wstring formatted;
  formatted.reserve(1 + stream_name.size() + kDataStreamSuffix.size());
  formatted.push_back(L':');
  formatted.append(stream_name);
  formatted.append(kDataStreamSuffix);
  return formatted;
}

dir_entry_snapshot snapshot_node_for_dir(const std::shared_ptr<filenode>& node,
                                         std::wstring entry_name) {
  dir_entry_snapshot entry;
  entry.name = std::move(entry_name);
  entry.file_index = node->file_index;

  std::shared_lock<std::shared_mutex> node_lock(node->node_mutex);
  entry.attributes = node->attributes;
  entry.creation_time = node->times.creation;
  entry.last_access_time = node->times.last_access;
  entry.last_write_time = node->times.last_write;
  entry.change_time = node->times.change;

  if (!node->is_directory) {
    auto it = node->streams.find(std::wstring());
    if (it != node->streams.end()) {
      it->second->get_sizes(&entry.end_of_file, &entry.allocation_size);
    }
  }
  return entry;
}

bool is_readonly_delete_blocked(DWORD attrs, bool delete_flag,
                                bool ignore_readonly) {
  return delete_flag && !ignore_readonly &&
         (attrs & FILE_ATTRIBUTE_READONLY) != 0;
}

void apply_disposition_flag(bool delete_flag, bool* pending, bool* confirmed) {
  if (delete_flag) {
    *pending = true;
  } else {
    *pending = false;
    *confirmed = false;
  }
}

void apply_base_disposition_flag(bool delete_flag, filenode *node,
                                 open_handle *handle) {
  apply_disposition_flag(delete_flag, &node->delete_pending,
                         &node->delete_confirmed);
  if (delete_flag) {
    if (!handle->set_base_delete_pending) {
      handle->set_base_delete_pending = true;
      ++node->delete_setter_handles;
    }
  } else if (handle->set_base_delete_pending) {
    handle->set_base_delete_pending = false;
    if (node->delete_setter_handles > 0) {
      --node->delete_setter_handles;
    }
  }
}

// FILE_DISPOSITION_ON_CLOSE targets only this handle's FILE_DELETE_ON_CLOSE
// state ([MS-FSA] 2.1.5.15.4) and leaves node/stream delete_pending intact.
NTSTATUS set_on_close_disposition(open_handle *handle, bool delete_flag) {
  std::unique_lock<std::shared_mutex> node_lock(handle->node->node_mutex);
  if (handle->node->unlinked) {
    return STATUS_FILE_DELETED;
  }
  if (delete_flag) {
    // Defensive only: dokan3.sys resolves DELETE | ON_CLOSE locally without
    // forwarding it to SetFileDisposition.
    const bool active = handle->opened_delete_on_close.load();
    return active ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
  }
  handle->opened_delete_on_close.store(false);
  return STATUS_SUCCESS;
}

bool unlink_named_stream_locked(filenode *node,
                                const std::shared_ptr<file_stream> &stream) {
  const std::wstring key = upcase_string(stream->canonical_name);
  auto it = node->streams.find(key);
  if (it != node->streams.end() && it->second == stream) {
    node->streams.erase(it);
    return true;
  }
  return false;
}

void release_handle_counts_locked(filenode *node, file_stream *stream,
                                  uint8_t share_reservation,
                                  bool plain_base_file) {
  stream->share_access.release(share_reservation);
  if (stream->open_handles > 0) {
    --stream->open_handles;
  }
  if (plain_base_file && stream->plain_base_open_handles > 0) {
    --stream->plain_base_open_handles;
  }
  if (node->total_open_handles > 0) {
    --node->total_open_handles;
  }
}

struct release_delete_state {
  bool is_named_stream = false;
  bool named_stream_unlinked = false;
  bool stream_delete_pending = false;
  bool was_delete_on_close = false;
};

bool finish_named_stream_cleanup_locked(
    filenode *node, const std::shared_ptr<file_stream> &stream,
    bool opened_delete_on_close, bool kernel_delete_pending,
    uint8_t frozen_times_mask, bool update_last_access) {
  if (opened_delete_on_close || kernel_delete_pending) {
    stream->delete_pending = true;
    stream->delete_confirmed = true;
  } else if (stream->open_handles == 0 && !stream->delete_confirmed) {
    stream->delete_pending = false;
  }
  if (stream->delete_pending && stream->open_handles == 0) {
    if (unlink_named_stream_locked(node, stream)) {
      node->apply_data_modification_locked(frozen_times_mask,
                                           update_last_access);
      return true;
    }
  }
  return false;
}

// Releases handle share state and refcounts, then updates delete state.
// delete_confirmed distinguishes a committed kernel-confirmed delete (or
// FILE_DELETE_ON_CLOSE handle) from a speculative SetFileDisposition that the
// kernel later rejected (for example MmFlushImageSection on SEC_IMAGE).
// dokan3.sys sets DeletePending on exactly one Cleanup, the last handle's
// (DokanDispatchCleanup), which may reach us before the Cleanup of another
// handle that is still in flight. So we only roll back here when the last
// handle on the stream closes without confirmation; mid-flight reconciliation
// while another plain base-file handle stays open runs in
// open_existing_node_locked.
release_delete_state release_and_update_delete_state_locked(
    open_handle *handle, bool kernel_delete_pending,
    bool handle_delete_on_close, bool clear_delete_on_close,
    bool allow_base_delete, bool update_last_access) {
  const std::shared_ptr<filenode>& node = handle->node;
  const std::shared_ptr<file_stream>& stream = handle->stream;
  if (handle->set_base_delete_pending) {
    handle->set_base_delete_pending = false;
    if (node->delete_setter_handles > 0) {
      --node->delete_setter_handles;
    }
  }
  release_handle_counts_locked(node.get(), stream.get(),
                               handle->share_reservation_mask,
                               handle->opened_plain_base_file);
  if (clear_delete_on_close) {
    handle->opened_delete_on_close.store(false);
  }
  release_delete_state state;
  // Honor dokan3.sys's authoritative HANDLE_DELETE_ON_CLOSE flag even if a
  // racing FILE_DISPOSITION_ON_CLOSE clear (later rejected by the kernel with
  // STATUS_FILE_CLOSED) already cleared opened_delete_on_close on another
  // worker thread.
  const bool delete_on_close =
      (!clear_delete_on_close && handle_delete_on_close) ||
      handle->opened_delete_on_close.load();
  state.was_delete_on_close = delete_on_close;
  if (stream->is_named_stream_locked()) {
    state.is_named_stream = true;
    state.named_stream_unlinked = finish_named_stream_cleanup_locked(
        node.get(), stream, delete_on_close, kernel_delete_pending,
        handle->frozen_times_mask.load(), update_last_access);
    state.stream_delete_pending = stream->delete_pending;
    return state;
  }
  if (delete_on_close || kernel_delete_pending) {
    if (allow_base_delete) {
      node->delete_pending = true;
      node->delete_confirmed = true;
    }
  } else if (stream->open_handles == 0 && !node->delete_confirmed) {
    node->delete_pending = false;
  }
  return state;
}

struct cleanup_outcome_input {
  bool kernel_delete_pending = false;
  bool handle_delete_on_close = false;
  bool removed = false;
  bool already_unlinked = false;
  bool delete_pending = false;
  bool declined = false;
};

// Maps final/non-final cleanup state to DOKAN_CLEANUP_OUTCOME_*. When
// kernel_delete_pending is true while delete_pending remains set without
// unlinking yet (for example, an earlier sibling Cleanup is still queued in
// user mode, or an ADS handle remains open), return UNKNOWN rather than
// ACCEPTED_PENDING so dokan3.sys still latches FinalDeleteCompleted and emits
// FILE_ACTION_REMOVED once all in-flight cleanups on the FCB complete.
ULONG classify_cleanup_outcome(const cleanup_outcome_input &in) {
  if (in.removed || in.already_unlinked) {
    return in.kernel_delete_pending ? DOKAN_CLEANUP_OUTCOME_REMOVED
                                    : DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  }
  if (in.declined && !in.delete_pending) {
    return DOKAN_CLEANUP_OUTCOME_DECLINED;
  }
  if (!in.kernel_delete_pending && in.handle_delete_on_close &&
      in.delete_pending) {
    return DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
  }
  return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
}

void push_children_locked(const filenode &parent,
                          std::vector<const filenode *> *stack) {
  for (const auto &kv : parent.children) {
    if (kv.second != nullptr) {
      stack->push_back(kv.second.get());
    }
  }
}

}  // namespace

size_t fs_filenodes::tunnel_key_hash::operator()(const tunnel_key &key) const {
  const size_t h1 = std::hash<uint64_t>{}(key.parent_file_index);
  const size_t h2 = std::hash<std::wstring>{}(key.name_key);
  return h1 ^ (h2 + 0x9e3779b9u + (h1 << 6) + (h1 >> 2));
}

fs_filenodes::fs_filenodes(bool case_sensitive)
    : mount_case_sensitive_(case_sensitive),
      last_access_updates_enabled_(query_last_access_updates_enabled()),
      tunnel_max_age_ms_(query_tunnel_max_age_ms()),
      tunnel_max_entries_(query_tunnel_max_entries()) {
  constexpr bool kIsDirectory = true;
  root_ = std::make_shared<filenode>(1, L"\\", kIsDirectory,
                                     FILE_ATTRIBUTE_DIRECTORY);
  init_root_security_descriptor(&root_->security);
}

void fs_filenodes::note_data_read(const open_handle &handle) const {
  if (last_access_updates_enabled_) {
    handle.node->touch_last_access(handle.frozen_times_mask);
  }
}

void fs_filenodes::note_data_modified(const open_handle &handle) const {
  handle.node->touch_data_modification(handle.frozen_times_mask,
                                       last_access_updates_enabled_);
}

void fs_filenodes::prune_expired_tunnel_entries_locked(ULONGLONG now_ms) {
  while (!tunnel_order_.empty()) {
    const tunnel_entry &oldest = tunnel_order_.front();
    if (now_ms - oldest.added_tick_ms < tunnel_max_age_ms_) {
      break;
    }
    tunnel_index_.erase(oldest.key);
    tunnel_order_.pop_front();
  }
}

void fs_filenodes::record_tunnel_entry_locked(uint64_t parent_file_index,
                                              const std::wstring &name_key,
                                              LONGLONG creation_time) {
  if (!tunnel_enabled()) {
    return;
  }
  const ULONGLONG now_ms = GetTickCount64();
  prune_expired_tunnel_entries_locked(now_ms);

  bool pushed = false;
  try {
    tunnel_key key{parent_file_index, name_key};
    auto existing = tunnel_index_.find(key);
    if (existing != tunnel_index_.end()) {
      existing->second->creation_time = creation_time;
      existing->second->added_tick_ms = now_ms;
      tunnel_order_.splice(tunnel_order_.end(), tunnel_order_,
                           existing->second);
      return;
    }

    while (tunnel_order_.size() >= tunnel_max_entries_) {
      tunnel_index_.erase(tunnel_order_.front().key);
      tunnel_order_.pop_front();
    }

    tunnel_order_.push_back(tunnel_entry{key, creation_time, now_ms});
    pushed = true;
    tunnel_index_.emplace(std::move(key), std::prev(tunnel_order_.end()));
  } catch (const std::bad_alloc &) {
    if (pushed) {
      tunnel_order_.pop_back();
    }
    // Best-effort cache: ignore allocation failures so unlink/rename commits
    // never fail after mutating the namespace tree.
  }
}

bool fs_filenodes::consume_tunnel_entry_locked(uint64_t parent_file_index,
                                               const std::wstring &name_key,
                                               LONGLONG *creation_time_out) {
  if (!tunnel_enabled() || tunnel_index_.empty()) {
    return false;
  }
  const ULONGLONG now_ms = GetTickCount64();
  prune_expired_tunnel_entries_locked(now_ms);
  if (tunnel_index_.empty()) {
    return false;
  }

  try {
    auto it = tunnel_index_.find(tunnel_key{parent_file_index, name_key});
    if (it == tunnel_index_.end()) {
      return false;
    }
    *creation_time_out = it->second->creation_time;
    tunnel_order_.erase(it->second);
    tunnel_index_.erase(it);
    return true;
  } catch (const std::bad_alloc &) {
    return false;
  }
}

void fs_filenodes::erase_tunnel_entry_locked(uint64_t parent_file_index,
                                             const std::wstring &name_key) {
  if (tunnel_index_.empty()) {
    return;
  }
  try {
    auto it = tunnel_index_.find(tunnel_key{parent_file_index, name_key});
    if (it != tunnel_index_.end()) {
      tunnel_order_.erase(it->second);
      tunnel_index_.erase(it);
    }
  } catch (const std::bad_alloc &) {
    // Best-effort cache invalidation.
  }
}

std::wstring fs_filenodes::child_key(std::wstring_view name) const {
  if (mount_case_sensitive_) {
    return std::wstring(name);
  }
  return upcase_string(name);
}

std::shared_ptr<filenode> fs_filenodes::find_child_locked(
    const std::shared_ptr<filenode>& parent, std::wstring_view name,
    bool exact_case) const {
  auto it = parent->children.find(child_key(name));
  if (it == parent->children.end()) {
    return nullptr;
  }
  if (exact_case && it->second->canonical_name != name) {
    return nullptr;
  }
  return it->second;
}

bool fs_filenodes::unlink_child_locked(const std::shared_ptr<filenode> &parent,
                                       const std::shared_ptr<filenode> &target,
                                       std::wstring *unlinked_key_out) const {
  std::wstring key = child_key(target->canonical_name);
  auto it = parent->children.find(key);
  if (it != parent->children.end() && it->second == target) {
    parent->children.erase(it);
    *unlinked_key_out = std::move(key);
    return true;
  }
  return false;
}

std::shared_ptr<filenode> fs_filenodes::unlink_node_from_parent_locked(
    const std::shared_ptr<filenode> &node,
    std::wstring *unlinked_key_out) const {
  std::shared_ptr<filenode> parent = node->parent.lock();
  bool removed = false;
  if (parent != nullptr) {
    removed = unlink_child_locked(parent, node, unlinked_key_out);
  }
  node->parent.reset();
  if (!removed) {
    return nullptr;
  }
  return parent;
}

bool fs_filenodes::is_same_or_ancestor_locked(
    const std::shared_ptr<filenode>& ancestor,
    const std::shared_ptr<filenode>& node) {
  std::shared_ptr<filenode> cur = node;
  while (cur != nullptr) {
    if (cur == ancestor) {
      return true;
    }
    cur = cur->parent.lock();
  }
  return false;
}

// Walks the subtree under exclusive tree_mutex_ to detect any open descendant
// handle. Scanning on directory rename is a deliberate sample trade-off: it
// keeps cleanup_handle free of tree_mutex_ (no parent-chain open counts to
// update on every close), whereas a large production tree would track
// descendant handle counts or index open handles separately.
bool fs_filenodes::has_open_descendant_locked(
    const std::shared_ptr<filenode> &dir) {
  if (dir == nullptr) {
    return false;
  }
  std::vector<const filenode *> stack;
  stack.reserve(dir->children.size());
  push_children_locked(*dir, &stack);
  while (!stack.empty()) {
    const filenode *cur = stack.back();
    stack.pop_back();
    {
      std::shared_lock<std::shared_mutex> node_lock(cur->node_mutex);
      if (cur->total_open_handles > 0) {
        return true;
      }
    }
    if (cur->is_directory) {
      push_children_locked(*cur, &stack);
    }
  }
  return false;
}

NTSTATUS fs_filenodes::traverse_locked(
    const parsed_path &parsed, bool exact_case, HANDLE imp_token,
    bool bypass_traverse, std::shared_ptr<filenode> *parent_out,
    std::shared_ptr<filenode> *target_out) const {
  if (parsed.is_root()) {
    *parent_out = nullptr;
    *target_out = root_;
    return STATUS_SUCCESS;
  }

  auto check_traverse = [&](const filenode &dir) {
    if (bypass_traverse) {
      return true;
    }
    std::shared_lock<std::shared_mutex> node_lock(dir.node_mutex);
    return dir.security.check_single_right(imp_token, FILE_TRAVERSE);
  };

  std::shared_ptr<filenode> cur = root_;
  for (size_t i = 0; i + 1 < parsed.components.size(); ++i) {
    if (!check_traverse(*cur)) {
      return STATUS_ACCESS_DENIED;
    }
    std::shared_ptr<filenode> next =
        find_child_locked(cur, parsed.components[i], exact_case);
    if (next == nullptr || !next->is_directory) {
      return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    cur = std::move(next);
  }

  if (!check_traverse(*cur)) {
    return STATUS_ACCESS_DENIED;
  }
  *parent_out = cur;
  *target_out = find_child_locked(cur, parsed.components.back(), exact_case);
  return STATUS_SUCCESS;
}

// Unlinks node (or clears stale delete-pending on a non-empty directory /
// root). Caller holds exclusive tree_mutex_ and node->node_mutex.
fs_filenodes::unlinked_node_info fs_filenodes::unlink_if_deleted_locked(
    const std::shared_ptr<filenode> &node, bool can_unlink) const {
  unlinked_node_info result;
  if (node->unlinked || !node->delete_pending ||
      node->total_open_handles != 0) {
    return result;
  }
  if (can_unlink) {
    result.creation_time = node->times.creation;
    result.parent = unlink_node_from_parent_locked(node, &result.key);
    if (result.parent != nullptr) {
      node->unlinked = true;
    }
  } else {
    // Non-empty directory (or root) survives FILE_DELETE_ON_CLOSE /
    // NtDeleteFile intact and must not remain poisoned as delete-pending.
    node->delete_pending = false;
    node->delete_confirmed = false;
  }
  return result;
}

// Updates the tunnel cache (regular files only) and parent directory timestamps
// after unlink_if_deleted_locked. Caller holds exclusive tree_mutex_ and must
// have released the unlinked node's node_mutex first (this locks
// unlinked.parent->node_mutex).
void fs_filenodes::finalize_unlinked_node_locked(
    const unlinked_node_info &unlinked, bool is_directory) {
  if (unlinked.parent == nullptr) {
    return;
  }
  if (!is_directory) {
    record_tunnel_entry_locked(unlinked.parent->file_index, unlinked.key,
                               unlinked.creation_time);
  }
  unlinked.parent->touch_directory_modified();
}

ULONG fs_filenodes::cleanup_delete_directory_handle(
    open_handle *handle, bool kernel_delete_pending,
    bool handle_delete_on_close) {
  const std::shared_ptr<filenode> &node = handle->node;
  const std::shared_ptr<file_stream> &stream = handle->stream;

  // Strict lock order: tree_mutex_ -> node_mutex -> stream_mutex. Holding
  // tree_mutex_ ensures non-empty directories are never transiently marked
  // delete-pending on FILE_DELETE_ON_CLOSE or NtDeleteFile.
  std::unique_lock<std::shared_mutex> tree_lock(tree_mutex_);
  unlinked_node_info unlinked;
  ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  {
    std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
    const bool can_delete_dir = node != root_ && node->children.empty();
    release_delete_state state;
    {
      std::lock_guard<std::mutex> stream_lock(stream->stream_mutex);
      state = release_and_update_delete_state_locked(
          handle, kernel_delete_pending, handle_delete_on_close,
          /*clear_delete_on_close=*/false, can_delete_dir,
          last_access_updates_enabled_);
    }
    unlinked = unlink_if_deleted_locked(node, can_delete_dir);
    cleanup_outcome_input in;
    in.kernel_delete_pending = kernel_delete_pending;
    in.handle_delete_on_close =
        handle_delete_on_close || state.was_delete_on_close;
    in.removed = unlinked.parent != nullptr;
    in.already_unlinked = node->unlinked;
    in.delete_pending = node->delete_pending;
    in.declined = !can_delete_dir;
    outcome = classify_cleanup_outcome(in);
  }
  finalize_unlinked_node_locked(unlinked, node->is_directory);
  return outcome;
}

ULONG fs_filenodes::cleanup_handle(open_handle *handle,
                                   bool kernel_delete_pending,
                                   bool handle_delete_on_close,
                                   bool unpromoted_open_cancelled,
                                   ULONG allocation_unit) {
  if (handle == nullptr || handle->node == nullptr ||
      handle->stream == nullptr) {
    return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  }
  if (handle->cleaned_up.exchange(true)) {
    return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  }

  const std::shared_ptr<filenode> &node = handle->node;
  const std::shared_ptr<file_stream> &stream = handle->stream;

  const bool clear_delete_on_close =
      unpromoted_open_cancelled && !kernel_delete_pending;

  // Take exclusive tree_mutex_ upfront only for directory base handles that
  // actively confirm deletion; ordinary directory/file/stream cleanups avoid
  // tree_mutex_ unless the last handle triggers an unlink.
  const bool active_handle_doc =
      !clear_delete_on_close &&
      (handle_delete_on_close || handle->opened_delete_on_close.load());
  if (handle->is_directory_base_handle() &&
      (active_handle_doc || kernel_delete_pending)) {
    return cleanup_delete_directory_handle(handle, kernel_delete_pending,
                                           handle_delete_on_close);
  }

  bool need_tree_cleanup = false;
  bool node_unlinked = false;
  bool node_delete_pending = false;
  release_delete_state state;
  {
    std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
    std::lock_guard<std::mutex> stream_lock(stream->stream_mutex);
    constexpr bool kAllowBaseDelete = true;
    state = release_and_update_delete_state_locked(
        handle, kernel_delete_pending, handle_delete_on_close,
        clear_delete_on_close, kAllowBaseDelete, last_access_updates_enabled_);
    // Trim unused preallocation once the final handle on a data stream closes
    // ([MS-FSA] 2.1.5.5), covering both create-time AllocationSize and
    // FileAllocationInformation without shrinking data for post-cleanup
    // PagingIo.
    if (!handle->is_directory_base_handle() && stream->open_handles == 0) {
      stream->trim_excess_allocation_locked(allocation_unit);
    }
    node_unlinked = node->unlinked;
    node_delete_pending = node->delete_pending;
    need_tree_cleanup =
        !node_unlinked && node_delete_pending && node->total_open_handles == 0;
  }

  bool removed_node = false;
  if (need_tree_cleanup) {
    // Acquire tree_mutex_ -> node_mutex in strict hierarchy order to unlink.
    std::unique_lock<std::shared_mutex> tree_lock(tree_mutex_);
    unlinked_node_info unlinked;
    {
      std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
      const bool can_unlink =
          !node->is_directory || (node != root_ && node->children.empty());
      unlinked = unlink_if_deleted_locked(node, can_unlink);
      node_unlinked = node->unlinked;
      node_delete_pending = node->delete_pending;
    }
    removed_node = unlinked.parent != nullptr;
    finalize_unlinked_node_locked(unlinked, node->is_directory);
  }

  cleanup_outcome_input in;
  in.kernel_delete_pending = kernel_delete_pending;
  in.handle_delete_on_close =
      handle_delete_on_close || state.was_delete_on_close;
  if (state.is_named_stream) {
    in.removed = state.named_stream_unlinked;
    in.delete_pending = state.stream_delete_pending;
  } else {
    in.removed = removed_node;
    in.already_unlinked = node_unlinked;
    in.delete_pending = node_delete_pending;
  }
  return classify_cleanup_outcome(in);
}

NTSTATUS fs_filenodes::set_disposition(open_handle* handle,
                                       ULONG disposition_flags) {
  if (handle == nullptr || handle->node == nullptr ||
      handle->stream == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  if ((handle->granted_access & DELETE) == 0) {
    return STATUS_ACCESS_DENIED;
  }
  const bool delete_flag = (disposition_flags & FILE_DISPOSITION_DELETE) != 0;
  const bool on_close = (disposition_flags & FILE_DISPOSITION_ON_CLOSE) != 0;
  const bool ignore_readonly =
      (disposition_flags & FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE) != 0;
  const std::shared_ptr<filenode>& node = handle->node;

  if (on_close) {
    return set_on_close_disposition(handle, delete_flag);
  }

  if (handle->is_directory_base_handle()) {
    // Shared tree_mutex_ keeps node->children stable for the emptiness check.
    std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_);
    std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
    if (node->unlinked) {
      return STATUS_FILE_DELETED;
    }
    if (is_readonly_delete_blocked(node->attributes, delete_flag,
                                   ignore_readonly)) {
      return STATUS_CANNOT_DELETE;
    }
    if (delete_flag && !node->children.empty()) {
      return STATUS_DIRECTORY_NOT_EMPTY;
    }
    if (delete_flag && node == root_) {
      return STATUS_CANNOT_DELETE;
    }
    apply_base_disposition_flag(delete_flag, node.get(), handle);
    return STATUS_SUCCESS;
  }

  // Data stream handles take unique node_mutex -> stream_mutex: a stream rename
  // can switch the handle's stream between named and unnamed, and deleting the
  // unnamed ::$DATA stream deletes the whole file.
  std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
  if (node->unlinked) {
    return STATUS_FILE_DELETED;
  }
  if (is_readonly_delete_blocked(node->attributes, delete_flag,
                                 ignore_readonly)) {
    return STATUS_CANNOT_DELETE;
  }
  file_stream &stream = *handle->stream;
  std::lock_guard<std::mutex> stream_lock(stream.stream_mutex);
  if (stream.is_named_stream_locked()) {
    apply_disposition_flag(delete_flag, &stream.delete_pending,
                           &stream.delete_confirmed);
  } else {
    apply_base_disposition_flag(delete_flag, node.get(), handle);
  }
  return STATUS_SUCCESS;
}

NTSTATUS fs_filenodes::list_directory(
    const std::shared_ptr<filenode>& dir_node,
    std::vector<dir_entry_snapshot>* entries_out) const {
  if (dir_node == nullptr || entries_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (!dir_node->is_directory) {
    return STATUS_NOT_A_DIRECTORY;
  }
  entries_out->clear();

  std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_);
  if (dir_node != root_) {
    entries_out->push_back(snapshot_node_for_dir(dir_node, L"."));
    std::shared_ptr<filenode> parent = dir_node->parent.lock();
    if (parent == nullptr) {
      parent = dir_node;
    }
    entries_out->push_back(snapshot_node_for_dir(parent, L".."));
  }

  for (const auto& kv : dir_node->children) {
    entries_out->push_back(
        snapshot_node_for_dir(kv.second, kv.second->canonical_name));
  }
  return STATUS_SUCCESS;
}

std::vector<stream_entry_snapshot> fs_filenodes::list_streams(
    const std::shared_ptr<filenode>& node) {
  std::vector<stream_entry_snapshot> result;
  if (node == nullptr) {
    return result;
  }

  std::shared_lock<std::shared_mutex> node_lock(node->node_mutex);
  result.reserve(node->streams.size());

  if (!node->is_directory) {
    auto def_it = node->streams.find(std::wstring());
    if (def_it != node->streams.end()) {
      stream_entry_snapshot snap;
      snap.name = format_data_stream_name(L"");
      def_it->second->get_sizes(&snap.size, &snap.allocation_size);
      result.push_back(std::move(snap));
    }
  }

  for (const auto& kv : node->streams) {
    if (kv.first.empty()) {
      continue;
    }
    stream_entry_snapshot snap;
    {
      std::lock_guard<std::mutex> stream_lock(kv.second->stream_mutex);
      snap.name = format_data_stream_name(kv.second->canonical_name);
      kv.second->get_sizes_locked(&snap.size, &snap.allocation_size);
    }
    result.push_back(std::move(snap));
  }
  return result;
}

}  // namespace memfs
