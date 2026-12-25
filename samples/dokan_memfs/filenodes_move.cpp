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

// Replacement rules for an existing target stream ([MS-FSA] 2.1.5.15.12.1).
// NTFS also rejects replacing an open, delete-pending, or non-empty stream with
// STATUS_INVALID_PARAMETER when FILE_RENAME_POSIX_SEMANTICS is set. Caller
// holds target.stream_mutex.
NTSTATUS check_stream_replace_locked(const file_stream &target,
                                     bool replace_if_existing) {
  if (!replace_if_existing) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (target.delete_pending || target.open_handles > 0 ||
      !target.data.empty()) {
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

// Acquires unique node_mutex, renames handle's stream, and bumps ChangeTime
// when the rename commits. *replaced_out must outlive the caller's locks.
NTSTATUS rename_stream_on_node(const open_handle &handle,
                               std::wstring_view dst_stream_name,
                               bool replace_if_existing,
                               std::shared_ptr<file_stream> *replaced_out) {
  filenode &node = *handle.node;
  std::unique_lock<std::shared_mutex> node_lock(node.node_mutex);
  if (node.delete_pending || node.unlinked) {
    return STATUS_ACCESS_DENIED;
  }
  bool renamed = false;
  const NTSTATUS status =
      rename_stream_locked(&node, handle.stream, dst_stream_name,
                           replace_if_existing, replaced_out, &renamed);
  if (status == STATUS_SUCCESS && renamed) {
    node.bump_change_time_locked(handle.frozen_times_mask.load());
  }
  return status;
}

// A node rename needs an open of the node itself or of its unnamed ::$DATA
// stream; opens of named streams can only rename streams.
NTSTATUS check_move_source(const open_handle &handle) {
  std::shared_lock<std::shared_mutex> node_lock(handle.node->node_mutex);
  std::lock_guard<std::mutex> stream_lock(handle.stream->stream_mutex);
  if (handle.stream->is_named_stream_locked()) {
    return STATUS_INVALID_PARAMETER;
  }
  if (handle.node->delete_pending || handle.node->unlinked) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

// True when every active non-metadata open on target (directory index stream,
// default ::$DATA stream, and all named streams) grants FILE_SHARE_DELETE.
// Caller holds target.node_mutex.
bool all_streams_share_delete_locked(const filenode &target) {
  if (target.dir_share_stream != nullptr) {
    std::lock_guard<std::mutex> lock(target.dir_share_stream->stream_mutex);
    if (!target.dir_share_stream->share_access.allows_delete()) {
      return false;
    }
  }
  for (const auto &kv : target.streams) {
    std::lock_guard<std::mutex> lock(kv.second->stream_mutex);
    if (!kv.second->share_access.allows_delete()) {
      return false;
    }
  }
  return true;
}

// Validates DELETE (or parent FILE_DELETE_CHILD) and, for read-only targets,
// FILE_WRITE_ATTRIBUTES (or SeRestorePrivilege with backup intent). Caller
// holds target.node_mutex.
NTSTATUS check_target_replace_access_locked(const filenode &target,
                                            bool target_readonly,
                                            HANDLE imp_token,
                                            bool parent_allows_delete_child,
                                            bool restore_bypass) {
  if (!parent_allows_delete_child &&
      !target.security.check_single_right(imp_token, DELETE)) {
    return STATUS_ACCESS_DENIED;
  }
  if (target_readonly && !restore_bypass &&
      !target.security.check_single_right(imp_token, FILE_WRITE_ATTRIBUTES)) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

// POSIX replacement state checks in NTFS precedence order: type mismatch,
// FILE_SHARE_DELETE across all streams, non-empty directory, read-only
// attribute, then legacy delete-pending on the node (a delete-pending named
// stream does not block replacing the base file). Caller holds tree_mutex_ and
// target.node_mutex.
NTSTATUS check_posix_node_replace_state_locked(const filenode &target,
                                               bool src_is_directory,
                                               bool target_readonly,
                                               bool ignore_readonly) {
  if (!src_is_directory && target.is_directory) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (src_is_directory && !target.is_directory) {
    return STATUS_NOT_A_DIRECTORY;
  }
  if (!all_streams_share_delete_locked(target)) {
    return STATUS_SHARING_VIOLATION;
  }
  if (target.is_directory && !target.children.empty()) {
    return STATUS_DIRECTORY_NOT_EMPTY;
  }
  if (target_readonly && !ignore_readonly) {
    return STATUS_ACCESS_DENIED;
  }
  if (target.delete_pending) {
    return STATUS_DELETE_PENDING;
  }
  return STATUS_SUCCESS;
}

// Replacement rules for an existing target node (both legacy and POSIX).
// Caller holds tree_mutex_ and target.node_mutex.
NTSTATUS check_node_replace_locked(const filenode &target,
                                   bool src_is_directory, ULONG rename_flags,
                                   HANDLE imp_token,
                                   bool parent_allows_delete_child,
                                   bool restore_bypass) {
  if ((rename_flags & FILE_RENAME_REPLACE_IF_EXISTS) == 0) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  const bool posix = (rename_flags & FILE_RENAME_POSIX_SEMANTICS) != 0;
  const bool ignore_readonly =
      (rename_flags & FILE_RENAME_IGNORE_READONLY_ATTRIBUTE) != 0;
  const bool target_readonly =
      (target.attributes & FILE_ATTRIBUTE_READONLY) != 0;

  if (posix) {
    const NTSTATUS state_status = check_posix_node_replace_state_locked(
        target, src_is_directory, target_readonly, ignore_readonly);
    if (state_status != STATUS_SUCCESS) {
      return state_status;
    }
  } else {
    if (target.is_directory || target.delete_pending ||
        target.total_open_handles > 0) {
      return STATUS_ACCESS_DENIED;
    }
    if (target_readonly && !ignore_readonly) {
      return STATUS_ACCESS_DENIED;
    }
  }
  return check_target_replace_access_locked(target, target_readonly, imp_token,
                                            parent_allows_delete_child,
                                            restore_bypass);
}

NTSTATUS check_dst_parent_move_access(const filenode &dst_parent,
                                      bool src_is_directory, bool check_add,
                                      bool check_delete_child, HANDLE imp_token,
                                      bool restore_bypass,
                                      bool *delete_child_allowed_out) {
  *delete_child_allowed_out = restore_bypass;
  std::shared_lock<std::shared_mutex> parent_lock(dst_parent.node_mutex);
  if (dst_parent.delete_pending) {
    return STATUS_DELETE_PENDING;
  }
  if (check_add && !restore_bypass) {
    const ACCESS_MASK add_right =
        src_is_directory ? static_cast<ACCESS_MASK>(FILE_ADD_SUBDIRECTORY)
                         : static_cast<ACCESS_MASK>(FILE_ADD_FILE);
    if (!dst_parent.security.check_single_right(imp_token, add_right)) {
      return STATUS_ACCESS_DENIED;
    }
  }
  if (check_delete_child && !restore_bypass) {
    *delete_child_allowed_out =
        dst_parent.security.check_single_right(imp_token, FILE_DELETE_CHILD);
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
    const uint8_t frozen = frozen_times_mask.load();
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
  // Declared before the locks so a replaced stream is destroyed after unlock.
  std::shared_ptr<file_stream> replaced_stream;

  // A full target path must name the handle's own file; shared tree_mutex_
  // keeps that resolution valid until the rename commits. Skip ancestor
  // FILE_TRAVERSE here because dokan3.sys expands bare stream-only targets
  // (":new") into full paths, and [MS-FSA] 2.1.5.15.12.1 does not re-traverse
  // ancestor directories for stream renames on an already-open handle.
  if (full_target != nullptr) {
    std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_);
    std::shared_ptr<filenode> dst_parent;
    std::shared_ptr<filenode> dst_node;
    const NTSTATUS trav =
        traverse_locked(*full_target, exact_case, /*imp_token=*/nullptr,
                        /*bypass_traverse=*/true, &dst_parent, &dst_node);
    if (trav != STATUS_SUCCESS || dst_node != handle->node) {
      return STATUS_INVALID_PARAMETER;
    }
    return rename_stream_on_node(*handle, dst_stream_name, replace_if_existing,
                                 &replaced_stream);
  }

  // Bare ":new" target: nothing to resolve, so tree_mutex_ is not taken.
  return rename_stream_on_node(*handle, dst_stream_name, replace_if_existing,
                               &replaced_stream);
}

// Moves a filenode, with its streams and FileIndex, following the legacy and
// POSIX rename rules of [MS-FSA] 2.1.5.15.12 and [MS-FSCC] 2.4.43.
NTSTATUS fs_filenodes::move_node(open_handle *handle,
                                 const parsed_path &dst_parsed,
                                 ULONG rename_flags, bool exact_case,
                                 HANDLE imp_token, bool bypass_traverse,
                                 bool restore_bypass) {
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
      traverse_locked(dst_parsed, exact_case, imp_token, bypass_traverse,
                      &dst_parent, &dst_node);
  if (trav != STATUS_SUCCESS) {
    return trav;
  }
  const NTSTATUS cycle_status = validate_subtree_cycle_locked(src, dst_parent);
  if (cycle_status != STATUS_SUCCESS) {
    return cycle_status;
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

  const bool moving_entry = dst_node != src;
  bool dst_parent_allows_delete_child = false;
  const NTSTATUS parent_status = check_dst_parent_move_access(
      *dst_parent, src->is_directory, /*check_add=*/moving_entry,
      /*check_delete_child=*/moving_entry && dst_node != nullptr, imp_token,
      restore_bypass, &dst_parent_allows_delete_child);
  if (parent_status != STATUS_SUCCESS) {
    return parent_status;
  }

  if (!moving_entry) {
    return rename_node_in_place_locked(src, old_parent, dst_name,
                                       handle->frozen_times_mask);
  }
  if (src->is_directory && has_open_descendant_locked(src)) {
    return STATUS_ACCESS_DENIED;
  }
  // Allocate the old key, new key, and new name before mutating anything so
  // std::bad_alloc leaves the tree unchanged.
  const bool replaced_existing = dst_node != nullptr;
  const std::wstring old_key = child_key(src->canonical_name);
  const std::wstring dst_key = child_key(dst_name);
  std::wstring new_name = dst_name;
  if (dst_node != nullptr) {
    // Hold unique dst_node->node_mutex across validation, unlinking, and the
    // slot swap to serialize against concurrent set_disposition on regular
    // files (which does not acquire tree_mutex_). Release before
    // finish_move_metadata_locked so only one node_mutex is held at a time.
    std::unique_lock<std::shared_mutex> dst_lock(dst_node->node_mutex);
    const NTSTATUS replace_status = check_node_replace_locked(
        *dst_node, src->is_directory, rename_flags, imp_token,
        dst_parent_allows_delete_child, restore_bypass);
    if (replace_status != STATUS_SUCCESS) {
      return replace_status;
    }
    std::shared_ptr<filenode> &slot = dst_parent->children[dst_key];
    dst_node->unlinked = true;
    dst_node->parent.reset();
    slot = src;
  } else {
    dst_parent->children[dst_key] = src;
  }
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
  if ((handle->granted_access & DELETE) == 0) {
    return STATUS_ACCESS_DENIED;
  }

  // FILE_RENAME_REPLACE_IF_EXISTS, FILE_RENAME_POSIX_SEMANTICS, and
  // FILE_RENAME_IGNORE_READONLY_ATTRIBUTE are honored below.
  // FILE_SUPPORTS_POSIX_UNLINK_RENAME stays off until
  // FILE_DISPOSITION_POSIX_SEMANTICS is also supported. Pin-state (0x04) and
  // storage-reserve (0x08, 0x1B0) flags are no-ops because memfs has neither
  // pin-state inheritance nor storage reserves; bits outside 0x1FF are
  // rejected by dokan3.sys and dokan3.dll.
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

  scoped_handle imp_token;
  const NTSTATUS dup_status =
      duplicate_to_impersonation_token(handle->opener_token.get(), &imp_token);
  if (dup_status != STATUS_SUCCESS) {
    return dup_status;
  }
  const bool restore_bypass =
      handle->opened_for_backup_intent &&
      has_enabled_privilege(imp_token.get(), privilege_kind::kRestore);
  const bool bypass_traverse =
      can_bypass_traverse(imp_token.get(), handle->opened_for_backup_intent);
  return move_node(handle, dst_parsed, rename_flags, exact_case,
                   imp_token.get(), bypass_traverse, restore_bypass);
}

}  // namespace memfs
