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

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>

namespace memfs {
namespace {

// A directory has no unnamed data stream: its index stream cannot be renamed,
// and its named streams cannot become ::$DATA ([MS-FSA] 2.1.5.15.12.1).
bool is_valid_stream_rename(const open_handle &handle, stream_kind dst_kind) {
  if (handle.is_directory_base_handle()) {
    return false;
  }
  if (dst_kind == stream_kind::kNamedData) {
    return true;
  }
  return dst_kind == stream_kind::kDefaultData && !handle.node->is_directory;
}

// True while stream is linked in node.streams and not delete-pending. Caller
// holds node.node_mutex and stream->stream_mutex.
bool is_live_stream_locked(const filenode &node,
                           const std::shared_ptr<file_stream> &stream) {
  if (stream->delete_pending) {
    return false;
  }
  auto it = node.streams.find(upcase_string(stream->canonical_name));
  return it != node.streams.end() && it->second == stream;
}

// Non-POSIX replacement rules for an existing target stream. Caller holds
// target.stream_mutex.
NTSTATUS check_stream_replace_locked(const file_stream &target,
                                     bool replace_if_existing) {
  if (!replace_if_existing) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (target.delete_pending || target.open_handles > 0) {
    return STATUS_ACCESS_DENIED;
  }
  if (!target.data.empty()) {
    return STATUS_INVALID_PARAMETER;
  }
  return STATUS_SUCCESS;
}

// Re-keys stream to dst_key (replacing any validated target there) and renames
// it to dst_stream_name. When ::$DATA is renamed away, a new empty ::$DATA
// stream takes its place. Allocates before mutating so std::bad_alloc leaves
// node->streams unchanged. Caller holds unique node->node_mutex and
// stream->stream_mutex.
void commit_stream_rename_locked(filenode *node,
                                 const std::shared_ptr<file_stream> &stream,
                                 const std::wstring &dst_key,
                                 std::wstring_view dst_stream_name) {
  const std::wstring old_key = upcase_string(stream->canonical_name);
  std::wstring new_name(dst_stream_name);
  std::shared_ptr<file_stream> new_default;
  if (old_key.empty()) {
    new_default = std::make_shared<file_stream>(L"");
  }
  node->streams[dst_key] = stream;
  stream->canonical_name = std::move(new_name);
  if (new_default != nullptr) {
    node->streams.at(old_key) = std::move(new_default);
  } else {
    node->streams.erase(old_key);
  }
}

// Renames stream, an open stream of node, to dst_stream_name (empty for
// ::$DATA). Per [MS-FSA] 2.1.5.15.12.1 the stream object itself is renamed, so
// every open of it (share reservations, mapped views, delete disposition)
// follows the new name. *replaced_out pins a replaced target stream so that it
// is destroyed only after the caller releases its locks. Caller holds unique
// node->node_mutex.
NTSTATUS rename_stream_locked(filenode *node,
                              const std::shared_ptr<file_stream> &stream,
                              std::wstring_view dst_stream_name,
                              bool replace_if_existing,
                              std::shared_ptr<file_stream> *replaced_out,
                              bool *renamed_out) {
  *renamed_out = false;
  const std::wstring dst_key = upcase_string(dst_stream_name);
  auto dst_it = node->streams.find(dst_key);
  if (dst_it == node->streams.end() || dst_it->second == stream) {
    std::lock_guard<std::mutex> stream_lock(stream->stream_mutex);
    if (!is_live_stream_locked(*node, stream)) {
      return STATUS_ACCESS_DENIED;
    }
    if (dst_it == node->streams.end()) {
      commit_stream_rename_locked(node, stream, dst_key, dst_stream_name);
      *renamed_out = true;
    }
    // Same stream (possibly differing only in case) is a casing-preserving
    // no-op.
    return STATUS_SUCCESS;
  }

  *replaced_out = dst_it->second;
  const file_stream &target = **replaced_out;
  std::scoped_lock<std::mutex, std::mutex> stream_locks(stream->stream_mutex,
                                                        target.stream_mutex);
  if (!is_live_stream_locked(*node, stream)) {
    return STATUS_ACCESS_DENIED;
  }
  const NTSTATUS replace_status =
      check_stream_replace_locked(target, replace_if_existing);
  if (replace_status != STATUS_SUCCESS) {
    return replace_status;
  }
  commit_stream_rename_locked(node, stream, dst_key, dst_stream_name);
  *renamed_out = true;
  return STATUS_SUCCESS;
}

bool is_node_delete_pending(const filenode &node) {
  std::shared_lock<std::shared_mutex> node_lock(node.node_mutex);
  return node.delete_pending;
}

// A node rename needs an open of the node itself or of its unnamed ::$DATA
// stream; opens of named streams can only rename streams.
NTSTATUS check_move_source(const open_handle &handle) {
  std::shared_lock<std::shared_mutex> node_lock(handle.node->node_mutex);
  std::lock_guard<std::mutex> stream_lock(handle.stream->stream_mutex);
  if (handle.stream->is_named_stream_locked()) {
    return STATUS_INVALID_PARAMETER;
  }
  if (handle.node->delete_pending) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

// Non-POSIX replacement rules for an existing target node: only a closed,
// writable, non-delete-pending regular file can be replaced.
NTSTATUS check_node_replace(const filenode &target, bool replace_if_existing) {
  if (!replace_if_existing) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (target.is_directory) {
    return STATUS_ACCESS_DENIED;
  }
  std::shared_lock<std::shared_mutex> target_lock(target.node_mutex);
  if (target.delete_pending || target.total_open_handles > 0 ||
      (target.attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

}  // namespace

// Keeps children acyclic when moving a directory. Renaming a directory into
// itself fails with STATUS_INVALID_PARAMETER per [MS-FSA] 2.1.5.15.12 (on
// Windows builds prior to 26100, SL_OPEN_TARGET_DIRECTORY hits a share
// conflict before MoveFile is called; on 26100+ MoveFile is reached). Moving
// it beneath a deeper descendant fails with STATUS_ACCESS_DENIED; through
// Dokan that descendant is the open target parent, so the open-descendant
// check would return the same status, matching how NTFS arrives at it.
NTSTATUS fs_filenodes::validate_subtree_cycle_locked(
    const std::shared_ptr<filenode> &src,
    const std::shared_ptr<filenode> &dst_parent) {
  if (!src->is_directory) {
    return STATUS_SUCCESS;
  }
  if (dst_parent == src) {
    return STATUS_INVALID_PARAMETER;
  }
  if (is_same_or_ancestor_locked(src, dst_parent)) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

NTSTATUS fs_filenodes::rename_node_in_place_locked(
    const std::shared_ptr<filenode> &src,
    const std::shared_ptr<filenode> &parent, const std::wstring &dst_name,
    const std::atomic<uint8_t> &frozen_times_mask) {
  if (src->canonical_name == dst_name) {
    return STATUS_SUCCESS;
  }
  if (src->is_directory && has_open_descendant_locked(src)) {
    return STATUS_ACCESS_DENIED;
  }
  // Case-only rename on a case-insensitive mount keeps the same $UpCase key.
  src->canonical_name = dst_name;
  src->touch_renamed(frozen_times_mask);
  parent->touch_directory_modified();
  return STATUS_SUCCESS;
}

void fs_filenodes::finish_move_metadata_locked(
    const std::shared_ptr<filenode> &src,
    const std::shared_ptr<filenode> &old_parent,
    const std::shared_ptr<filenode> &dst_parent, const std::wstring &old_key,
    const std::wstring &dst_key, bool replaced_existing,
    const std::atomic<uint8_t> &frozen_times_mask) {
  // Consume any tunneled CreationTime at the destination before recording the
  // vacated source name, so moving a -> b applies b's tunneled CreationTime to
  // src while caching src's original CreationTime at a. Atomic replacing
  // renames skip destination lookup (src keeps its own CreationTime, and an
  // occupied target has no live entry). Directories never tunnel; erasing any
  // stale entry on directory rename-in prevents a deleted file's CreationTime
  // from leaking across a directory occupying that name.
  LONGLONG tunneled_creation = 0;
  bool has_tunneled_creation = false;
  if (!replaced_existing) {
    if (src->is_directory) {
      erase_tunnel_entry_locked(dst_parent->file_index, dst_key);
    } else {
      has_tunneled_creation = consume_tunnel_entry_locked(
          dst_parent->file_index, dst_key, &tunneled_creation);
    }
  }

  LONGLONG src_orig_creation = 0;
  {
    std::unique_lock<std::shared_mutex> src_lock(src->node_mutex);
    // Capture pre-move CreationTime before applying any tunneled value so the
    // vacated source name records src's original CreationTime.
    src_orig_creation = src->times.creation;
    const uint8_t frozen = frozen_times_mask.load(std::memory_order_acquire);
    if (has_tunneled_creation && (frozen & kFreezeCreation) == 0) {
      src->times.creation = tunneled_creation;
    }
    src->apply_rename_locked(frozen);
  }

  if (!src->is_directory) {
    record_tunnel_entry_locked(old_parent->file_index, old_key,
                               src_orig_creation);
  }
  old_parent->touch_directory_modified();
  if (dst_parent != old_parent) {
    dst_parent->touch_directory_modified();
  }
}

NTSTATUS fs_filenodes::move_stream(open_handle *handle,
                                   const parsed_path *full_target,
                                   stream_kind dst_kind,
                                   std::wstring_view dst_stream_name,
                                   bool replace_if_existing, bool exact_case) {
  if (!is_valid_stream_rename(*handle, dst_kind)) {
    return STATUS_INVALID_PARAMETER;
  }
  const std::shared_ptr<filenode> &node = handle->node;
  // Declared before the locks so a replaced stream is destroyed after unlock.
  std::shared_ptr<file_stream> replaced_stream;

  // A full target path must name the handle's own file; shared tree_mutex_
  // keeps that resolution valid until the rename commits.
  std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_, std::defer_lock);
  if (full_target != nullptr) {
    tree_lock.lock();
    std::shared_ptr<filenode> dst_parent;
    std::shared_ptr<filenode> dst_node;
    const NTSTATUS trav =
        traverse_locked(*full_target, exact_case, &dst_parent, &dst_node);
    if (trav != STATUS_SUCCESS || dst_node != node) {
      return STATUS_INVALID_PARAMETER;
    }
  }

  std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
  if (node->delete_pending) {
    return STATUS_ACCESS_DENIED;
  }
  bool renamed = false;
  const NTSTATUS status =
      rename_stream_locked(node.get(), handle->stream, dst_stream_name,
                           replace_if_existing, &replaced_stream, &renamed);
  if (status == STATUS_SUCCESS && renamed) {
    node->bump_change_time_locked(
        handle->frozen_times_mask.load(std::memory_order_acquire));
  }
  return status;
}

// Moves a filenode, with its streams and FileIndex, following the non-POSIX
// rename rules of [MS-FSA] 2.1.5.15.12.
NTSTATUS fs_filenodes::move_node(open_handle *handle,
                                 const parsed_path &dst_parsed,
                                 bool replace_if_existing, bool exact_case) {
  // Declared before tree_lock so a replaced node is destroyed after unlock.
  std::shared_ptr<filenode> old_parent;
  std::shared_ptr<filenode> dst_parent;
  std::shared_ptr<filenode> dst_node;
  std::unique_lock<std::shared_mutex> tree_lock(tree_mutex_);

  const std::shared_ptr<filenode> &src = handle->node;
  const NTSTATUS src_status = check_move_source(*handle);
  if (src_status != STATUS_SUCCESS) {
    return src_status;
  }
  old_parent = src->parent.lock();
  if (old_parent == nullptr || dst_parsed.is_root()) {
    return STATUS_ACCESS_DENIED;
  }

  const NTSTATUS trav =
      traverse_locked(dst_parsed, exact_case, &dst_parent, &dst_node);
  if (trav != STATUS_SUCCESS) {
    return trav;
  }
  const NTSTATUS cycle_status = validate_subtree_cycle_locked(src, dst_parent);
  if (cycle_status != STATUS_SUCCESS) {
    return cycle_status;
  }
  if (is_node_delete_pending(*dst_parent)) {
    return STATUS_DELETE_PENDING;
  }

  const std::wstring &dst_name = dst_parsed.components.back();
  if (dst_node == nullptr && !mount_case_sensitive_) {
    // On a case-insensitive mount, an SL_CASE_SENSITIVE open (exact_case ==
    // true) misses a sibling whose name differs only in case, yet the
    // $UpCase-keyed children map can hold only one of them.
    dst_node = find_child_locked(dst_parent, dst_name, /*exact_case=*/false);
    if (dst_node != nullptr && dst_node != src) {
      return STATUS_OBJECT_NAME_COLLISION;
    }
  }
  if (dst_node == src) {
    return rename_node_in_place_locked(src, old_parent, dst_name,
                                       handle->frozen_times_mask);
  }
  if (src->is_directory && has_open_descendant_locked(src)) {
    return STATUS_ACCESS_DENIED;
  }
  if (dst_node != nullptr) {
    const NTSTATUS replace_status =
        check_node_replace(*dst_node, replace_if_existing);
    if (replace_status != STATUS_SUCCESS) {
      return replace_status;
    }
  }

  // Allocate the old key, new key, new name, and map slot before mutating
  // anything so std::bad_alloc leaves the tree unchanged.
  const bool replaced_existing = dst_node != nullptr;
  const std::wstring old_key = child_key(src->canonical_name);
  const std::wstring dst_key = child_key(dst_name);
  std::wstring new_name = dst_name;
  std::shared_ptr<filenode> &slot = dst_parent->children[dst_key];
  if (slot != nullptr) {
    slot->parent.reset();  // Unlink the replaced target.
  }
  slot = src;
  old_parent->children.erase(old_key);
  src->canonical_name = std::move(new_name);
  src->parent = dst_parent;
  finish_move_metadata_locked(src, old_parent, dst_parent, old_key, dst_key,
                              replaced_existing, handle->frozen_times_mask);
  return STATUS_SUCCESS;
}

NTSTATUS fs_filenodes::move(open_handle *handle, std::wstring_view new_filename,
                            ULONG rename_flags) {
  if (handle == nullptr || handle->node == nullptr ||
      handle->stream == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  if (new_filename.empty()) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((rename_flags & FILE_RENAME_POSIX_SEMANTICS) != 0) {
    // FILE_SUPPORTS_POSIX_UNLINK_RENAME is not advertised by this volume;
    // reject POSIX rename semantics per [MS-FSCC] 2.4.43.
    return STATUS_NOT_SUPPORTED;
  }

  // Only FILE_RENAME_REPLACE_IF_EXISTS is honored; read-only targets are
  // always rejected.
  const bool replace_if_existing =
      (rename_flags & FILE_RENAME_REPLACE_IF_EXISTS) != 0;
  // DokanFileInfo->CaseSensitive is only populated during ZwCreateFile, so use
  // the value captured on the handle.
  const bool exact_case =
      mount_case_sensitive_ || handle->request_case_sensitive;

  if (new_filename.front() == L':') {
    // Stream-only target such as ":new" or "::$DATA".
    stream_kind dst_kind = stream_kind::kDefaultData;
    std::wstring dst_stream_name;
    const NTSTATUS parse_status =
        parse_stream_spec(new_filename.substr(1), &dst_kind, &dst_stream_name);
    if (parse_status != STATUS_SUCCESS) {
      return parse_status;
    }
    return move_stream(handle, nullptr, dst_kind, dst_stream_name,
                       replace_if_existing, exact_case);
  }

  parsed_path dst_parsed;
  const NTSTATUS parse_status = parse_path(new_filename, &dst_parsed);
  if (parse_status != STATUS_SUCCESS) {
    return parse_status;
  }
  // dokan3.sys expands stream-only targets against the source path, so a full
  // path with stream syntax ("\dir\file:new") is also a stream rename.
  if (dst_parsed.explicit_stream_syntax) {
    return move_stream(handle, &dst_parsed, dst_parsed.kind,
                       dst_parsed.stream_name, replace_if_existing, exact_case);
  }
  return move_node(handle, dst_parsed, replace_if_existing, exact_case);
}

}  // namespace memfs
