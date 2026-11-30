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

#include <mutex>
#include <utility>

namespace memfs {

NTSTATUS fs_filenodes::move_named_stream(open_handle* handle,
                                         std::wstring_view new_filename,
                                         bool replace_if_existing) {
  stream_kind dst_kind = stream_kind::kDefaultData;
  std::wstring dst_stream_name;
  parsed_path dst_parsed;
  const bool stream_only_target =
      !new_filename.empty() && new_filename.front() == L':';

  if (stream_only_target) {
    const NTSTATUS parse_status =
        parse_stream_spec(new_filename.substr(1), &dst_kind, &dst_stream_name);
    if (parse_status != STATUS_SUCCESS) {
      return parse_status;
    }
  } else {
    const NTSTATUS parse_status = parse_path(new_filename, &dst_parsed);
    if (parse_status != STATUS_SUCCESS) {
      return parse_status;
    }
    dst_kind = dst_parsed.kind;
    dst_stream_name = dst_parsed.stream_name;
  }
  if (dst_kind != stream_kind::kNamedData) {
    return STATUS_INVALID_PARAMETER;
  }

  const std::shared_ptr<filenode>& node = handle->node;
  const std::shared_ptr<file_stream>& src_stream = handle->stream;

  // Preserve strict tree_mutex_ -> node_mutex -> stream_mutex lock order when
  // verifying that a full destination path targets the same owning filenode,
  // rejecting cross-file stream renames when the target resolves to a
  // different node.
  std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_, std::defer_lock);
  if (!stream_only_target) {
    tree_lock.lock();
    std::shared_ptr<filenode> dst_parent;
    std::shared_ptr<filenode> dst_target;
    const NTSTATUS trav = traverse_locked(dst_parsed, mount_case_sensitive_,
                                          &dst_parent, &dst_target);
    if (trav != STATUS_SUCCESS || dst_target != node) {
      return STATUS_INVALID_PARAMETER;
    }
  }

  std::unique_lock<std::shared_mutex> node_lock(node->node_mutex);
  std::lock_guard<std::mutex> stream_lock(src_stream->stream_mutex);

  const std::wstring old_key = upcase_string(src_stream->canonical_name);
  const std::wstring new_key = upcase_string(dst_stream_name);

  auto dst_it = node->streams.find(new_key);
  if (dst_it != node->streams.end() && !replace_if_existing) {
    return STATUS_OBJECT_NAME_COLLISION;
  }

  if (old_key != new_key) {
    auto old_it = node->streams.find(old_key);
    if (old_it != node->streams.end() && old_it->second == src_stream) {
      node->streams.erase(old_it);
    }
    node->streams[new_key] = src_stream;
  }
  src_stream->canonical_name = std::move(dst_stream_name);
  return STATUS_SUCCESS;
}

// Moves a filenode (preserving its streams and FileIndex) within the namespace.
// Intentionally minimal sample semantics: validates root protection, subtree
// ancestry, and read-only target replacement, while leaving extended NTFS
// checks (open-handle/delete-pending source or target checks, open-descendant
// directory checks, and directory-over-file replacement) unimplemented.
NTSTATUS fs_filenodes::move_node(open_handle* handle,
                                 std::wstring_view new_filename,
                                 bool replace_if_existing) {
  parsed_path dst_parsed;
  const NTSTATUS parse_status = parse_path(new_filename, &dst_parsed);
  if (parse_status != STATUS_SUCCESS) {
    return parse_status;
  }
  if (dst_parsed.is_root()) {
    return STATUS_ACCESS_DENIED;
  }
  if (dst_parsed.kind == stream_kind::kNamedData) {
    return STATUS_INVALID_PARAMETER;
  }

  std::unique_lock<std::shared_mutex> tree_lock(tree_mutex_);
  const std::shared_ptr<filenode>& src = handle->node;
  std::shared_ptr<filenode> old_parent = src->parent.lock();
  if (old_parent == nullptr) {
    return STATUS_ACCESS_DENIED;
  }

  std::shared_ptr<filenode> dst_parent;
  std::shared_ptr<filenode> dst_node;
  const NTSTATUS trav = traverse_locked(dst_parsed, mount_case_sensitive_,
                                        &dst_parent, &dst_node);
  if (trav != STATUS_SUCCESS) {
    return trav;
  }
  if (src->is_directory && is_same_or_ancestor_locked(src, dst_parent)) {
    return STATUS_ACCESS_DENIED;
  }

  const std::wstring& dst_name = dst_parsed.components.back();
  if (dst_node == src) {
    if (src->canonical_name == dst_name) {
      if (replace_if_existing) {
        return STATUS_SUCCESS;
      }
      return STATUS_OBJECT_NAME_COLLISION;
    }
    // Case-only rename on a case-insensitive mount keeps the same $UpCase key.
    src->canonical_name = dst_name;
    return STATUS_SUCCESS;
  }

  if (dst_node != nullptr) {
    if (!replace_if_existing) {
      return STATUS_OBJECT_NAME_COLLISION;
    }
    if (src->is_directory || dst_node->is_directory) {
      return STATUS_ACCESS_DENIED;
    }
    {
      std::shared_lock<std::shared_mutex> dst_lock(dst_node->node_mutex);
      if ((dst_node->attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        return STATUS_ACCESS_DENIED;
      }
    }
    unlink_child_locked(dst_parent, dst_node);
    dst_node->parent.reset();
  }

  unlink_child_locked(old_parent, src);
  src->canonical_name = dst_name;
  src->parent = dst_parent;
  dst_parent->children[child_key(dst_name)] = src;
  return STATUS_SUCCESS;
}

NTSTATUS fs_filenodes::move(open_handle* handle, std::wstring_view new_filename,
                            ULONG rename_flags) {
  if (handle == nullptr || handle->node == nullptr ||
      handle->stream == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  if ((rename_flags & FILE_RENAME_POSIX_SEMANTICS) != 0) {
    // FILE_SUPPORTS_POSIX_UNLINK_RENAME is not advertised by this volume;
    // reject POSIX rename semantics per [MS-FSCC] 2.4.43.
    return STATUS_NOT_SUPPORTED;
  }
  const bool replace_if_existing =
      (rename_flags & FILE_RENAME_REPLACE_IF_EXISTS) != 0;
  if (handle->is_named_stream) {
    return move_named_stream(handle, new_filename, replace_if_existing);
  }
  return move_node(handle, new_filename, replace_if_existing);
}

}  // namespace memfs
