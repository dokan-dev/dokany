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
namespace {

enum class open_kind {
  kFileDefault,
  kNamedStream,
  kDirectory,
};

bool is_overwrite_disposition(ULONG disposition) {
  return disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF;
}

bool is_overwrite_or_supersede(ULONG disposition) {
  return is_overwrite_disposition(disposition) || disposition == FILE_SUPERSEDE;
}

NTSTATUS existing_open_success_status(ULONG disposition) {
  if (disposition_uses_collision_for_existing_open(disposition)) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  return STATUS_SUCCESS;
}

ACCESS_MASK synthesized_share_access_for_disposition(ULONG disposition) {
  if (disposition == FILE_SUPERSEDE) {
    return DELETE;
  }
  if (is_overwrite_disposition(disposition)) {
    return FILE_WRITE_DATA;
  }
  return 0;
}

bool has_protected_attr_mismatch(DWORD existing_attrs, ULONG requested_attrs,
                                 ULONG disposition) {
  if (!is_overwrite_or_supersede(disposition)) {
    return false;
  }
  const bool missing_hidden = (existing_attrs & FILE_ATTRIBUTE_HIDDEN) != 0 &&
                              (requested_attrs & FILE_ATTRIBUTE_HIDDEN) == 0;
  const bool missing_system = (existing_attrs & FILE_ATTRIBUTE_SYSTEM) != 0 &&
                              (requested_attrs & FILE_ATTRIBUTE_SYSTEM) == 0;
  return missing_hidden || missing_system;
}

// Acquires a share reservation on stream (caller holds node_mutex and
// stream_mutex, or owns an unpublished node/stream), increments handle counts,
// and allocates the open_handle.
NTSTATUS acquire_open_handle_locked(const create_request& req,
                                    const std::shared_ptr<filenode>& target,
                                    const std::shared_ptr<file_stream>& stream,
                                    open_kind kind,
                                    ACCESS_MASK synthesized_access,
                                    bool* is_directory_out,
                                    std::unique_ptr<open_handle>* handle_out) {
  uint8_t reservation = 0;
  const NTSTATUS share_status = stream->share_access.check_and_acquire(
      req.desired_access, synthesized_access, req.share_access, &reservation);
  if (share_status != STATUS_SUCCESS) {
    return share_status;
  }

  const bool is_directory_open = kind == open_kind::kDirectory;
  auto new_handle = std::make_unique<open_handle>(target, stream, reservation,
                                                  req.delete_on_close(),
                                                  req.request_case_sensitive);
  ++stream->open_handles;
  ++target->total_open_handles;
  *is_directory_out = is_directory_open;
  *handle_out = std::move(new_handle);
  return STATUS_SUCCESS;
}

NTSTATUS validate_readonly_and_overwrite_file(const create_request& req,
                                              DWORD existing_attrs) {
  const bool existing_ro = (existing_attrs & FILE_ATTRIBUTE_READONLY) != 0;
  const bool req_ro = (req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0;
  const bool overwriting = is_overwrite_or_supersede(req.create_disposition);

  if (req.delete_on_close() && (existing_ro || (overwriting && req_ro))) {
    return STATUS_CANNOT_DELETE;
  }
  if (has_protected_attr_mismatch(existing_attrs, req.file_attributes,
                                  req.create_disposition)) {
    return STATUS_ACCESS_DENIED;
  }
  if (existing_ro &&
      (overwriting || (req.desired_access & kWriteDataAccessMask) != 0)) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

NTSTATUS open_existing_directory_locked(
    const create_request& req, const parsed_path& parsed,
    const std::shared_ptr<filenode>& target, bool* is_directory_out,
    std::unique_ptr<open_handle>* handle_out) {
  if (parsed.kind == stream_kind::kDefaultData &&
      parsed.explicit_stream_syntax) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (req.wants_non_directory()) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (req.create_disposition == FILE_CREATE) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (is_overwrite_or_supersede(req.create_disposition)) {
    if (req.wants_directory()) {
      return STATUS_INVALID_PARAMETER;
    }
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (req.delete_on_close() &&
      (target->attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_CANNOT_DELETE;
  }

  const std::shared_ptr<file_stream>& dir_stream = target->dir_share_stream;
  std::lock_guard<std::mutex> stream_lock(dir_stream->stream_mutex);
  const NTSTATUS status =
      acquire_open_handle_locked(req, target, dir_stream, open_kind::kDirectory,
                                 0, is_directory_out, handle_out);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  return existing_open_success_status(req.create_disposition);
}

NTSTATUS open_existing_data_stream_locked(
    const create_request &req, const parsed_path &parsed,
    const std::shared_ptr<filenode> &target,
    const std::shared_ptr<file_stream> &stream, open_kind kind,
    bool last_access_updates_enabled, bool *is_directory_out,
    std::unique_ptr<open_handle> *handle_out) {
  std::lock_guard<std::mutex> stream_lock(stream->stream_mutex);
  if (stream->delete_pending) {
    return STATUS_DELETE_PENDING;
  }
  if (req.create_disposition == FILE_CREATE) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (kind == open_kind::kFileDefault &&
      (parsed.kind == stream_kind::kDirectoryIndex || req.wants_directory())) {
    return STATUS_NOT_A_DIRECTORY;
  }

  if (!target->is_directory) {
    const NTSTATUS attr_status =
        validate_readonly_and_overwrite_file(req, target->attributes);
    if (attr_status != STATUS_SUCCESS) {
      return attr_status;
    }
  }

  const ACCESS_MASK synth =
      synthesized_share_access_for_disposition(req.create_disposition);
  const NTSTATUS status = acquire_open_handle_locked(
      req, target, stream, kind, synth, is_directory_out, handle_out);
  if (status != STATUS_SUCCESS) {
    return status;
  }

  if (is_overwrite_or_supersede(req.create_disposition)) {
    stream->truncate_to_zero_locked();
    if (!target->is_directory) {
      target->attributes = merge_overwrite_file_attributes(
          target->attributes, req.file_attributes, req.create_disposition);
    }
    target->apply_data_modification_locked(/*frozen_mask=*/0,
                                           last_access_updates_enabled);
  }
  return existing_open_success_status(req.create_disposition);
}

NTSTATUS open_or_create_named_stream_locked(
    const create_request &req, const parsed_path &parsed,
    const std::shared_ptr<filenode> &target, bool last_access_updates_enabled,
    bool *is_directory_out, std::unique_ptr<open_handle> *handle_out) {
  const std::wstring stream_key = upcase_string(parsed.stream_name);
  auto it = target->streams.find(stream_key);
  if (it != target->streams.end()) {
    return open_existing_data_stream_locked(
        req, parsed, target, it->second, open_kind::kNamedStream,
        last_access_updates_enabled, is_directory_out, handle_out);
  }

  if (req.create_disposition == FILE_OPEN ||
      req.create_disposition == FILE_OVERWRITE) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }

  if (!target->is_directory) {
    if ((target->attributes & FILE_ATTRIBUTE_READONLY) != 0) {
      return STATUS_ACCESS_DENIED;
    }
    if (req.delete_on_close() &&
        (req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0) {
      return STATUS_CANNOT_DELETE;
    }
  }

  auto new_stream = std::make_shared<file_stream>(parsed.stream_name);
  const NTSTATUS status = acquire_open_handle_locked(
      req, target, new_stream, open_kind::kNamedStream, 0, is_directory_out,
      handle_out);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  target->streams.emplace(stream_key, std::move(new_stream));
  target->apply_data_modification_locked(/*frozen_mask=*/0,
                                         last_access_updates_enabled);
  return STATUS_SUCCESS;
}

NTSTATUS create_new_directory_locked(const create_request& req,
                                     const parsed_path& parsed,
                                     const std::shared_ptr<filenode>& parent,
                                     const std::wstring& child_map_key,
                                     uint64_t new_index, bool* is_directory_out,
                                     std::unique_ptr<open_handle>* handle_out) {
  if (parsed.kind == stream_kind::kDefaultData &&
      parsed.explicit_stream_syntax) {
    return STATUS_OBJECT_NAME_INVALID;
  }
  if (req.create_disposition != FILE_CREATE &&
      req.create_disposition != FILE_OPEN_IF) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((req.file_attributes & FILE_ATTRIBUTE_TEMPORARY) != 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (req.delete_on_close() &&
      (req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_CANNOT_DELETE;
  }

  const DWORD dir_attrs = normalize_new_dir_attributes(req.file_attributes);
  constexpr bool kIsDirectory = true;
  auto new_dir =
      std::make_shared<filenode>(new_index, parsed.components.back(),
                                 kIsDirectory, dir_attrs, req.security_context);
  new_dir->parent = parent;

  const NTSTATUS status = acquire_open_handle_locked(
      req, new_dir, new_dir->dir_share_stream, open_kind::kDirectory, 0,
      is_directory_out, handle_out);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  parent->children.emplace(child_map_key, std::move(new_dir));
  return STATUS_SUCCESS;
}

NTSTATUS create_new_file_locked(const create_request& req,
                                const parsed_path& parsed,
                                const std::shared_ptr<filenode>& parent,
                                const std::wstring& child_map_key,
                                uint64_t new_index, bool* is_directory_out,
                                std::unique_ptr<open_handle>* handle_out) {
  if (req.delete_on_close() &&
      (req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_CANNOT_DELETE;
  }

  const DWORD file_attrs = normalize_new_file_attributes(req.file_attributes);
  constexpr bool kIsDirectory = false;
  auto new_file = std::make_shared<filenode>(
      new_index, parsed.components.back(), kIsDirectory, file_attrs,
      req.security_context);
  new_file->parent = parent;

  std::shared_ptr<file_stream> opened_stream;
  open_kind kind = open_kind::kFileDefault;
  if (parsed.kind == stream_kind::kNamedData) {
    opened_stream = std::make_shared<file_stream>(parsed.stream_name);
    new_file->streams.emplace(upcase_string(parsed.stream_name), opened_stream);
    kind = open_kind::kNamedStream;
  } else {
    opened_stream = new_file->streams.at(std::wstring());
  }

  const NTSTATUS status = acquire_open_handle_locked(
      req, new_file, opened_stream, kind, 0, is_directory_out, handle_out);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  parent->children.emplace(child_map_key, std::move(new_file));
  return STATUS_SUCCESS;
}

}  // namespace

NTSTATUS fs_filenodes::open_existing_node_locked(
    const create_request& req, const parsed_path& parsed,
    const std::shared_ptr<filenode>& target, bool* is_directory_out,
    std::unique_ptr<open_handle>* handle_out) {
  std::unique_lock<std::shared_mutex> node_lock(target->node_mutex);
  if (target->delete_pending) {
    return STATUS_DELETE_PENDING;
  }
  if (parsed.kind == stream_kind::kNamedData) {
    return open_or_create_named_stream_locked(req, parsed, target,
                                              last_access_updates_enabled_,
                                              is_directory_out, handle_out);
  }
  if (target->is_directory) {
    return open_existing_directory_locked(req, parsed, target, is_directory_out,
                                          handle_out);
  }
  auto stream_it = target->streams.find(std::wstring());
  if (stream_it == target->streams.end()) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  return open_existing_data_stream_locked(
      req, parsed, target, stream_it->second, open_kind::kFileDefault,
      last_access_updates_enabled_, is_directory_out, handle_out);
}

NTSTATUS fs_filenodes::create_new_node_locked(
    const create_request& req, const parsed_path& parsed,
    const std::shared_ptr<filenode>& parent, bool* is_directory_out,
    std::unique_ptr<open_handle>* handle_out) {
  if (req.create_disposition == FILE_OPEN ||
      req.create_disposition == FILE_OVERWRITE) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }

  {
    std::shared_lock<std::shared_mutex> parent_lock(parent->node_mutex);
    if (parent->delete_pending) {
      return STATUS_DELETE_PENDING;
    }
  }

  const std::wstring key = child_key(parsed.components.back());
  if (!mount_case_sensitive_ &&
      parent->children.find(key) != parent->children.end()) {
    // Dokan treats STATUS_OBJECT_NAME_COLLISION as a successful existing-open
    // signal for FILE_OPEN_IF / FILE_OVERWRITE_IF / FILE_SUPERSEDE; only
    // return it for FILE_CREATE when no handle is created.
    if (req.create_disposition == FILE_CREATE) {
      return STATUS_OBJECT_NAME_COLLISION;
    }
    return STATUS_ACCESS_DENIED;
  }

  const bool req_dir =
      req.wants_directory() || parsed.kind == stream_kind::kDirectoryIndex;
  const uint64_t new_index = next_file_index_.fetch_add(1);
  NTSTATUS status = STATUS_SUCCESS;
  if (req_dir) {
    status = create_new_directory_locked(req, parsed, parent, key, new_index,
                                         is_directory_out, handle_out);
  } else {
    status = create_new_file_locked(req, parsed, parent, key, new_index,
                                    is_directory_out, handle_out);
  }
  if (status != STATUS_SUCCESS) {
    return status;
  }

  if (req_dir) {
    // Directories do not consume tunneled CreationTime; clear any stale entry
    // left by a deleted file at this name so it cannot leak across
    // rmdir+create.
    erase_tunnel_entry_locked(parent->file_index, key);
  } else {
    LONGLONG tunneled_creation = 0;
    if (consume_tunnel_entry_locked(parent->file_index, key,
                                    &tunneled_creation)) {
      std::unique_lock<std::shared_mutex> child_lock(
          (*handle_out)->node->node_mutex);
      (*handle_out)->node->times.creation = tunneled_creation;
    }
  }
  parent->touch_directory_modified();
  return STATUS_SUCCESS;
}

NTSTATUS fs_filenodes::open_or_create_locked(
    const create_request& req, const parsed_path& parsed, bool exact_case,
    bool allow_create, bool* is_directory_out,
    std::unique_ptr<open_handle>* handle_out) {
  std::shared_ptr<filenode> parent;
  std::shared_ptr<filenode> target;
  const NTSTATUS trav = traverse_locked(parsed, exact_case, &parent, &target);
  if (trav != STATUS_SUCCESS) {
    return trav;
  }
  if (target != nullptr) {
    return open_existing_node_locked(req, parsed, target, is_directory_out,
                                     handle_out);
  }
  if (!allow_create) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  return create_new_node_locked(req, parsed, parent, is_directory_out,
                                handle_out);
}

NTSTATUS fs_filenodes::open_or_create(
    const create_request& req, bool* is_directory_out,
    std::unique_ptr<open_handle>* handle_out) {
  if (req.filename == nullptr || is_directory_out == nullptr ||
      handle_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  handle_out->reset();

  if (req.create_disposition > FILE_MAXIMUM_DISPOSITION) {
    return STATUS_INVALID_PARAMETER;
  }

  parsed_path parsed;
  const NTSTATUS parse_status = parse_path(req.filename, &parsed);
  if (parse_status != STATUS_SUCCESS) {
    return parse_status;
  }

  if (req.wants_directory() && req.wants_non_directory()) {
    return STATUS_INVALID_PARAMETER;
  }
  if (parsed.kind == stream_kind::kDirectoryIndex &&
      req.wants_non_directory()) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (parsed.kind == stream_kind::kNamedData && req.wants_directory()) {
    return STATUS_NOT_A_DIRECTORY;
  }
  if (req.delete_on_close() &&
      (req.desired_access & (DELETE | GENERIC_ALL)) == 0) {
    return STATUS_INVALID_PARAMETER;
  }

  const bool exact_case = mount_case_sensitive_ || req.request_case_sensitive;
  const bool allow_create = req.create_disposition != FILE_OPEN &&
                            req.create_disposition != FILE_OVERWRITE;
  if (!allow_create) {
    std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_);
    return open_or_create_locked(req, parsed, exact_case, allow_create,
                                 is_directory_out, handle_out);
  }

  std::unique_lock<std::shared_mutex> tree_lock(tree_mutex_);
  return open_or_create_locked(req, parsed, exact_case, allow_create,
                               is_directory_out, handle_out);
}

}  // namespace memfs
