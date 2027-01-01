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

// Per-open state threaded through fs_filenodes::open_or_create helpers.
struct open_context {
  const create_request &req;
  const parsed_path &parsed;
  // Borrowed TokenImpersonation handle (at least SecurityIdentification) owned
  // by open_or_create's stack frame; valid for the duration of this call only.
  HANDLE imp_token = nullptr;
  bool bypass_traverse = false;
  // Requestor token snapshot from DokanOpenRequestorToken; moved into
  // open_handle by acquire_open_handle_locked on success, otherwise closed when
  // ctx ends.
  scoped_handle opener_token;
  create_outcome *outcome_out = nullptr;
  std::unique_ptr<open_handle> *handle_out = nullptr;
};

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

ULONG existing_open_information(ULONG disposition) {
  if (disposition == FILE_SUPERSEDE) {
    return FILE_SUPERSEDED;
  }
  if (is_overwrite_disposition(disposition)) {
    return FILE_OVERWRITTEN;
  }
  return FILE_OPENED;
}

void record_stream_outcome_locked(const file_stream &stream, ULONG information,
                                  create_outcome *outcome) {
  outcome->information = information;
  outcome->end_of_file = static_cast<LONGLONG>(stream.data.size());
  outcome->allocation_size = stream.allocation_size;
}

void apply_initial_allocation_locked(const create_request &req,
                                     file_stream *stream) {
  if (req.allocation_size > 0) {
    stream->allocation_size = file_stream::align_allocation_size(
        req.allocation_size, req.allocation_unit_size);
  }
}

// Matches NTFS (verified on Windows 11 build 26300): MAXIMUM_ALLOWED on an
// existing FILE_ATTRIBUTE_READONLY file strips FILE_WRITE_DATA,
// FILE_APPEND_DATA, and FILE_DELETE_CHILD (0x001F01FF -> 0x001F01B9), including
// on FILE_SUPERSEDE (evaluated before clearing FILE_ATTRIBUTE_READONLY).
NTSTATUS narrow_readonly_max_allowed(const create_request &req,
                                     DWORD existing_attrs,
                                     ACCESS_MASK *granted_access) {
  if ((existing_attrs & FILE_ATTRIBUTE_READONLY) == 0 ||
      (req.desired_access & MAXIMUM_ALLOWED) == 0) {
    return STATUS_SUCCESS;
  }
  constexpr ACCESS_MASK kReadOnlyStrippedMask =
      FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_DELETE_CHILD;
  *granted_access &= ~kReadOnlyStrippedMask;
  ACCESS_MASK remaining = req.desired_access;
  ACCESS_MASK prev = 0;
  if (req.security_context != nullptr) {
    const DOKAN_ACCESS_STATE &as = req.security_context->AccessState;
    if (as.RemainingDesiredAccess != 0 || as.PreviouslyGrantedAccess != 0) {
      remaining = as.RemainingDesiredAccess;
      prev = as.PreviouslyGrantedAccess;
    }
  }
  const ACCESS_MASK required = map_generic_file_access(remaining) &
                               ~static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED);
  const ACCESS_MASK combined = *granted_access | prev;
  if ((required & ~combined) != 0 || combined == 0) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

ACCESS_MASK synthesized_access_for_disposition(ULONG disposition) {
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
NTSTATUS acquire_open_handle_locked(const std::shared_ptr<filenode> &target,
                                    const std::shared_ptr<file_stream> &stream,
                                    open_kind kind,
                                    ACCESS_MASK synthesized_access,
                                    ACCESS_MASK granted_access,
                                    open_context *ctx) {
  uint8_t reservation = 0;
  const NTSTATUS share_status = stream->share_access.check_and_acquire(
      granted_access, synthesized_access, ctx->req.share_access, &reservation);
  if (share_status != STATUS_SUCCESS) {
    return share_status;
  }

  const bool is_directory_open = kind == open_kind::kDirectory;
  const bool plain_base_file = !target->is_directory &&
                               kind == open_kind::kFileDefault &&
                               !ctx->parsed.explicit_stream_syntax;
  auto new_handle = std::make_unique<open_handle>(
      target, stream, std::move(ctx->opener_token), granted_access, reservation,
      ctx->req.delete_on_close(), ctx->req.backup_intent(),
      ctx->req.request_case_sensitive, plain_base_file);
  ++stream->open_handles;
  if (plain_base_file) {
    ++stream->plain_base_open_handles;
  }
  ++target->total_open_handles;
  ctx->outcome_out->is_directory = is_directory_open;
  *ctx->handle_out = std::move(new_handle);
  return STATUS_SUCCESS;
}

// Reconciles an unconfirmed speculative delete_pending flag on a regular file.
// In dokan3.sys, DokanCheckShareAccess (sys/create.c:294-295, 1012) rejects any
// create on a delete-pending FCB whenever fcb->OpenCount > 1. Therefore, when
// a real plain base-file open (not an SL_OPEN_TARGET_DIRECTORY existence probe
// from DokanProbeTargetDirectoryChild in dokan/create.c) reaches memfs while
// another plain base-file handle
// is open on the same FCB and no handle that called SetFileDisposition remains
// open, the kernel FCB is guaranteed not delete-pending (for example, an
// earlier SetFileDisposition was rejected due to an active SEC_IMAGE section
// while another reader kept the stream open).
void reconcile_unconfirmed_delete_pending_locked(
    const std::shared_ptr<filenode> &target, const open_context &ctx) {
  if (!target->delete_pending || target->delete_confirmed ||
      target->is_directory || target->delete_setter_handles > 0) {
    return;
  }
  if (ctx.parsed.kind != stream_kind::kDefaultData ||
      ctx.parsed.explicit_stream_syntax || ctx.req.is_child_probe) {
    return;
  }
  auto def_it = target->streams.find(std::wstring());
  if (def_it == target->streams.end()) {
    return;
  }
  std::lock_guard<std::mutex> stream_lock(def_it->second->stream_mutex);
  if (def_it->second->plain_base_open_handles > 0) {
    target->delete_pending = false;
  }
}

// Evaluates parent-derived child rights before locking target->node_mutex so
// two node_mutexes are never held simultaneously: parent FILE_DELETE_CHILD
// grants DELETE and parent FILE_LIST_DIRECTORY grants FILE_READ_ATTRIBUTES per
// [MS-FSA] 2.1.5.1.2.1.
ACCESS_MASK compute_parent_granted_rights(
    const std::shared_ptr<filenode> &parent, const open_context &ctx) {
  if (parent == nullptr) {
    return 0;
  }
  const ACCESS_MASK mapped =
      map_generic_file_access(ctx.req.desired_access) |
      synthesized_access_for_disposition(ctx.req.create_disposition);
  const bool check_delete = (mapped & (DELETE | MAXIMUM_ALLOWED)) != 0;
  const bool check_read_attrs =
      (mapped & (FILE_READ_ATTRIBUTES | MAXIMUM_ALLOWED)) != 0;
  if (!check_delete && !check_read_attrs) {
    return 0;
  }
  ACCESS_MASK granted = 0;
  std::shared_lock<std::shared_mutex> parent_lock(parent->node_mutex);
  if (check_delete &&
      parent->security.check_single_right(ctx.imp_token, FILE_DELETE_CHILD)) {
    granted |= DELETE;
  }
  if (check_read_attrs &&
      parent->security.check_single_right(ctx.imp_token, FILE_LIST_DIRECTORY)) {
    granted |= FILE_READ_ATTRIBUTES;
  }
  return granted;
}

NTSTATUS init_child_security(const std::shared_ptr<filenode> &parent,
                             const open_context &ctx, bool is_directory,
                             filenode *child) {
  if (ctx.req.sd_assign_failed) {
    return ctx.req.sd_assign_status;
  }
  const VOID *creator_sd =
      ctx.req.security_context != nullptr
          ? ctx.req.security_context->AccessState.SecurityDescriptor
          : nullptr;
  std::shared_lock<std::shared_mutex> parent_lock(parent->node_mutex);
  return child->security.init_for_child(parent->security.get(), creator_sd,
                                        is_directory, ctx.imp_token);
}

// Enforces [MS-FSA] 2.1.5.1.2 / 2.1.5.1.2.1 attribute and delete-on-close
// rules against an existing regular file before opening or superseding it:
// - FILE_ATTRIBUTE_READONLY blocks data-write access (explicit or synthesized
//   by FILE_OVERWRITE / FILE_OVERWRITE_IF). FILE_SUPERSEDE synthesizes DELETE
//   rather than FILE_WRITE_DATA, so it succeeds on a read-only file unless the
//   caller also requests write/append data access.
// - FILE_OVERWRITE / FILE_OVERWRITE_IF / FILE_SUPERSEDE of the default data
//   stream must re-specify any existing HIDDEN or SYSTEM attributes.
// - FILE_DELETE_ON_CLOSE on an already-read-only file fails
//   STATUS_CANNOT_DELETE after access and protected-attribute checks.
NTSTATUS validate_readonly_and_overwrite_file(const create_request &req,
                                              open_kind kind,
                                              ACCESS_MASK synthesized_access,
                                              DWORD existing_attrs) {
  const bool existing_ro = (existing_attrs & FILE_ATTRIBUTE_READONLY) != 0;
  const ACCESS_MASK effective_access = req.desired_access | synthesized_access;

  if (existing_ro && (effective_access & kWriteDataAccessMask) != 0) {
    return STATUS_ACCESS_DENIED;
  }
  if (kind == open_kind::kFileDefault &&
      has_protected_attr_mismatch(existing_attrs, req.file_attributes,
                                  req.create_disposition)) {
    return STATUS_ACCESS_DENIED;
  }
  if (req.delete_on_close() && existing_ro) {
    return STATUS_CANNOT_DELETE;
  }
  return STATUS_SUCCESS;
}

NTSTATUS open_existing_directory_locked(const std::shared_ptr<filenode> &target,
                                        ACCESS_MASK parent_granted_rights,
                                        open_context *ctx) {
  if (ctx->parsed.kind == stream_kind::kDefaultData &&
      ctx->parsed.explicit_stream_syntax) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (ctx->req.wants_non_directory()) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  if (ctx->req.create_disposition == FILE_CREATE) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (is_overwrite_or_supersede(ctx->req.create_disposition)) {
    if (ctx->req.wants_directory()) {
      return STATUS_INVALID_PARAMETER;
    }
    return STATUS_FILE_IS_A_DIRECTORY;
  }

  ACCESS_MASK granted_access = 0;
  const NTSTATUS access_status = target->security.check_open_access(
      ctx->imp_token, ctx->req.desired_access, /*synthesized_access=*/0,
      ctx->req.create_options, parent_granted_rights, &granted_access);
  if (access_status != STATUS_SUCCESS) {
    return access_status;
  }

  if (ctx->req.delete_on_close() &&
      (target->attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_CANNOT_DELETE;
  }

  const std::shared_ptr<file_stream> &dir_stream = target->dir_share_stream;
  std::lock_guard<std::mutex> stream_lock(dir_stream->stream_mutex);
  const NTSTATUS status =
      acquire_open_handle_locked(target, dir_stream, open_kind::kDirectory,
                                 /*synthesized_access=*/0, granted_access, ctx);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  ctx->outcome_out->information = FILE_OPENED;
  ctx->outcome_out->end_of_file = 0;
  ctx->outcome_out->allocation_size = 0;
  return STATUS_SUCCESS;
}

NTSTATUS open_existing_data_stream_locked(
    const std::shared_ptr<filenode> &target,
    const std::shared_ptr<file_stream> &stream, open_kind kind,
    bool last_access_updates_enabled, ACCESS_MASK parent_granted_rights,
    open_context *ctx) {
  std::lock_guard<std::mutex> stream_lock(stream->stream_mutex);
  if (stream->delete_pending) {
    return STATUS_DELETE_PENDING;
  }
  if (ctx->req.create_disposition == FILE_CREATE) {
    return STATUS_OBJECT_NAME_COLLISION;
  }
  if (kind == open_kind::kFileDefault &&
      (ctx->parsed.kind == stream_kind::kDirectoryIndex ||
       ctx->req.wants_directory())) {
    return STATUS_NOT_A_DIRECTORY;
  }

  const ACCESS_MASK synth =
      synthesized_access_for_disposition(ctx->req.create_disposition);
  ACCESS_MASK granted_access = 0;
  const NTSTATUS access_status = target->security.check_open_access(
      ctx->imp_token, ctx->req.desired_access, synth, ctx->req.create_options,
      parent_granted_rights, &granted_access);
  if (access_status != STATUS_SUCCESS) {
    return access_status;
  }

  if (!target->is_directory) {
    const NTSTATUS attr_status = validate_readonly_and_overwrite_file(
        ctx->req, kind, synth, target->attributes);
    if (attr_status != STATUS_SUCCESS) {
      return attr_status;
    }
    const NTSTATUS ro_status = narrow_readonly_max_allowed(
        ctx->req, target->attributes, &granted_access);
    if (ro_status != STATUS_SUCCESS) {
      return ro_status;
    }
  }

  const NTSTATUS status = acquire_open_handle_locked(
      target, stream, kind, synth, granted_access, ctx);
  if (status != STATUS_SUCCESS) {
    return status;
  }

  if (is_overwrite_or_supersede(ctx->req.create_disposition)) {
    stream->truncate_to_zero_locked();
    apply_initial_allocation_locked(ctx->req, stream.get());
    // File attributes belong to the base file, not individual alternate data
    // streams: overwriting or superseding a named stream truncates only that
    // stream and leaves existing base attributes intact (only ARCHIVE is set
    // below via apply_data_modification_locked) per [MS-FSA] 2.1.5.1.2.
    if (!target->is_directory && kind == open_kind::kFileDefault) {
      target->attributes = merge_overwrite_file_attributes(
          target->attributes, ctx->req.file_attributes,
          ctx->req.create_disposition);
    }
    target->apply_data_modification_locked(/*frozen_mask=*/0,
                                           last_access_updates_enabled);
  }
  record_stream_outcome_locked(
      *stream, existing_open_information(ctx->req.create_disposition),
      ctx->outcome_out);
  return STATUS_SUCCESS;
}

NTSTATUS open_or_create_named_stream_locked(
    const std::shared_ptr<filenode> &target, bool last_access_updates_enabled,
    ACCESS_MASK parent_granted_rights, open_context *ctx) {
  const std::wstring stream_key = upcase_string(ctx->parsed.stream_name);
  auto it = target->streams.find(stream_key);
  if (it != target->streams.end()) {
    return open_existing_data_stream_locked(
        target, it->second, open_kind::kNamedStream,
        last_access_updates_enabled, parent_granted_rights, ctx);
  }

  if (ctx->req.create_disposition == FILE_OPEN ||
      ctx->req.create_disposition == FILE_OVERWRITE) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }

  // Creating a new alternate stream on an existing file requires
  // FILE_WRITE_DATA on the owning filenode's security descriptor.
  ACCESS_MASK granted_access = 0;
  const NTSTATUS access_status = target->security.check_open_access(
      ctx->imp_token, ctx->req.desired_access, FILE_WRITE_DATA,
      ctx->req.create_options, parent_granted_rights, &granted_access);
  if (access_status != STATUS_SUCCESS) {
    return access_status;
  }

  if (!target->is_directory) {
    if ((target->attributes & FILE_ATTRIBUTE_READONLY) != 0) {
      return STATUS_ACCESS_DENIED;
    }
    if (ctx->req.delete_on_close() &&
        (ctx->req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0) {
      return STATUS_CANNOT_DELETE;
    }
  }

  // In Dokan 3.0.0, dokan3.dll and dokan3.sys reject every FILE_CREATED reply
  // when DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED is set; return SdAssignStatus
  // before inserting the stream so no orphan alternate stream is left behind.
  if (ctx->req.sd_assign_failed) {
    return ctx->req.sd_assign_status;
  }

  auto new_stream = std::make_shared<file_stream>(ctx->parsed.stream_name);
  apply_initial_allocation_locked(ctx->req, new_stream.get());
  const NTSTATUS status =
      acquire_open_handle_locked(target, new_stream, open_kind::kNamedStream,
                                 /*synthesized_access=*/0, granted_access, ctx);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  record_stream_outcome_locked(*new_stream, FILE_CREATED, ctx->outcome_out);
  target->streams.emplace(stream_key, std::move(new_stream));
  target->apply_data_modification_locked(/*frozen_mask=*/0,
                                         last_access_updates_enabled);
  return STATUS_SUCCESS;
}

NTSTATUS create_new_directory_locked(const std::shared_ptr<filenode> &parent,
                                     const std::wstring &child_map_key,
                                     uint64_t new_index, open_context *ctx) {
  if (ctx->parsed.kind == stream_kind::kDefaultData &&
      ctx->parsed.explicit_stream_syntax) {
    return STATUS_OBJECT_NAME_INVALID;
  }
  if (ctx->req.create_disposition != FILE_CREATE &&
      ctx->req.create_disposition != FILE_OPEN_IF) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((ctx->req.file_attributes & FILE_ATTRIBUTE_TEMPORARY) != 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (ctx->req.delete_on_close() &&
      (ctx->req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_CANNOT_DELETE;
  }

  const DWORD dir_attrs =
      normalize_new_dir_attributes(ctx->req.file_attributes);
  constexpr bool kIsDirectory = true;
  auto new_dir = std::make_shared<filenode>(
      new_index, ctx->parsed.components.back(), kIsDirectory, dir_attrs);
  const NTSTATUS sd_status =
      init_child_security(parent, *ctx, kIsDirectory, new_dir.get());
  if (sd_status != STATUS_SUCCESS) {
    return sd_status;
  }
  new_dir->parent = parent;

  ACCESS_MASK granted_access = 0;
  const NTSTATUS grant_status =
      resolve_create_granted_access(ctx->req.desired_access, &granted_access);
  if (grant_status != STATUS_SUCCESS) {
    return grant_status;
  }
  const NTSTATUS status = acquire_open_handle_locked(
      new_dir, new_dir->dir_share_stream, open_kind::kDirectory,
      /*synthesized_access=*/0, granted_access, ctx);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  ctx->outcome_out->information = FILE_CREATED;
  ctx->outcome_out->end_of_file = 0;
  ctx->outcome_out->allocation_size = 0;
  parent->children.emplace(child_map_key, std::move(new_dir));
  return STATUS_SUCCESS;
}

NTSTATUS create_new_file_locked(const std::shared_ptr<filenode> &parent,
                                const std::wstring &child_map_key,
                                uint64_t new_index, open_context *ctx) {
  if (ctx->req.delete_on_close() &&
      (ctx->req.file_attributes & FILE_ATTRIBUTE_READONLY) != 0) {
    return STATUS_CANNOT_DELETE;
  }

  const DWORD file_attrs =
      normalize_new_file_attributes(ctx->req.file_attributes);
  constexpr bool kIsDirectory = false;
  auto new_file = std::make_shared<filenode>(
      new_index, ctx->parsed.components.back(), kIsDirectory, file_attrs);
  const NTSTATUS sd_status =
      init_child_security(parent, *ctx, kIsDirectory, new_file.get());
  if (sd_status != STATUS_SUCCESS) {
    return sd_status;
  }
  new_file->parent = parent;

  std::shared_ptr<file_stream> opened_stream;
  open_kind kind = open_kind::kFileDefault;
  if (ctx->parsed.kind == stream_kind::kNamedData) {
    opened_stream = std::make_shared<file_stream>(ctx->parsed.stream_name);
    new_file->streams.emplace(upcase_string(ctx->parsed.stream_name),
                              opened_stream);
    kind = open_kind::kNamedStream;
  } else {
    opened_stream = new_file->streams.at(std::wstring());
  }

  apply_initial_allocation_locked(ctx->req, opened_stream.get());
  ACCESS_MASK granted_access = 0;
  const NTSTATUS grant_status =
      resolve_create_granted_access(ctx->req.desired_access, &granted_access);
  if (grant_status != STATUS_SUCCESS) {
    return grant_status;
  }
  const NTSTATUS status =
      acquire_open_handle_locked(new_file, opened_stream, kind,
                                 /*synthesized_access=*/0, granted_access, ctx);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  record_stream_outcome_locked(*opened_stream, FILE_CREATED, ctx->outcome_out);
  parent->children.emplace(child_map_key, std::move(new_file));
  return STATUS_SUCCESS;
}

}  // namespace

NTSTATUS fs_filenodes::open_existing_node_locked(
    const std::shared_ptr<filenode> &parent,
    const std::shared_ptr<filenode> &target, open_context *ctx) {
  const ACCESS_MASK parent_granted_rights =
      compute_parent_granted_rights(parent, *ctx);

  std::unique_lock<std::shared_mutex> node_lock(target->node_mutex);
  reconcile_unconfirmed_delete_pending_locked(target, *ctx);
  if (target->delete_pending) {
    return STATUS_DELETE_PENDING;
  }
  if (ctx->parsed.kind == stream_kind::kNamedData) {
    return open_or_create_named_stream_locked(
        target, last_access_updates_enabled_, parent_granted_rights, ctx);
  }
  if (target->is_directory) {
    return open_existing_directory_locked(target, parent_granted_rights, ctx);
  }
  auto stream_it = target->streams.find(std::wstring());
  if (stream_it == target->streams.end()) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  return open_existing_data_stream_locked(
      target, stream_it->second, open_kind::kFileDefault,
      last_access_updates_enabled_, parent_granted_rights, ctx);
}

NTSTATUS fs_filenodes::create_new_node_locked(
    const std::shared_ptr<filenode> &parent, open_context *ctx) {
  if (ctx->req.create_disposition == FILE_OPEN ||
      ctx->req.create_disposition == FILE_OVERWRITE) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  if ((ctx->req.desired_access & ACCESS_SYSTEM_SECURITY) != 0 &&
      !has_enabled_privilege(ctx->imp_token, privilege_kind::kSecurity)) {
    return STATUS_PRIVILEGE_NOT_HELD;
  }

  const bool req_dir = ctx->req.wants_directory() ||
                       ctx->parsed.kind == stream_kind::kDirectoryIndex;
  {
    std::shared_lock<std::shared_mutex> parent_lock(parent->node_mutex);
    if (parent->delete_pending) {
      return STATUS_DELETE_PENDING;
    }
    const bool restore_bypass =
        ctx->req.backup_intent() &&
        has_enabled_privilege(ctx->imp_token, privilege_kind::kRestore);
    const ACCESS_MASK required_right =
        req_dir ? static_cast<ACCESS_MASK>(FILE_ADD_SUBDIRECTORY)
                : static_cast<ACCESS_MASK>(FILE_ADD_FILE);
    if (!restore_bypass &&
        !parent->security.check_single_right(ctx->imp_token, required_right)) {
      return STATUS_ACCESS_DENIED;
    }
  }

  const std::wstring key = child_key(ctx->parsed.components.back());
  if (!mount_case_sensitive_ &&
      parent->children.find(key) != parent->children.end()) {
    return STATUS_OBJECT_NAME_COLLISION;
  }

  const uint64_t new_index = next_file_index_.fetch_add(1);
  NTSTATUS status = STATUS_SUCCESS;
  if (req_dir) {
    status = create_new_directory_locked(parent, key, new_index, ctx);
  } else {
    status = create_new_file_locked(parent, key, new_index, ctx);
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
          (*ctx->handle_out)->node->node_mutex);
      (*ctx->handle_out)->node->times.creation = tunneled_creation;
    }
  }
  parent->touch_directory_modified();
  return STATUS_SUCCESS;
}

NTSTATUS fs_filenodes::open_or_create_locked(bool exact_case, bool allow_create,
                                             open_context *ctx) {
  std::shared_ptr<filenode> parent;
  std::shared_ptr<filenode> target;
  const NTSTATUS trav = traverse_locked(ctx->parsed, exact_case, ctx->imp_token,
                                        ctx->bypass_traverse, &parent, &target);
  if (trav != STATUS_SUCCESS) {
    return trav;
  }
  if (target != nullptr) {
    return open_existing_node_locked(parent, target, ctx);
  }
  if (!allow_create) {
    return STATUS_OBJECT_NAME_NOT_FOUND;
  }
  return create_new_node_locked(parent, ctx);
}

NTSTATUS fs_filenodes::open_or_create(
    const create_request &req, scoped_handle opener_token,
    create_outcome *outcome_out, std::unique_ptr<open_handle> *handle_out) {
  if (req.filename == nullptr || outcome_out == nullptr ||
      handle_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  *outcome_out = create_outcome{};
  handle_out->reset();

  if (req.create_disposition > FILE_MAXIMUM_DISPOSITION ||
      req.allocation_size < 0 ||
      (req.sd_assign_failed && req.sd_assign_status >= 0)) {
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

  scoped_handle imp_token;
  const NTSTATUS dup_status =
      duplicate_to_impersonation_token(opener_token.get(), &imp_token);
  if (dup_status != STATUS_SUCCESS) {
    return dup_status;
  }
  const bool bypass_traverse =
      can_bypass_traverse(imp_token.get(), req.backup_intent());

  open_context ctx{req,
                   parsed,
                   imp_token.get(),
                   bypass_traverse,
                   std::move(opener_token),
                   outcome_out,
                   handle_out};

  const bool exact_case = mount_case_sensitive_ || req.request_case_sensitive;
  const bool allow_create = req.create_disposition != FILE_OPEN &&
                            req.create_disposition != FILE_OVERWRITE;
  if (!allow_create) {
    std::shared_lock<std::shared_mutex> tree_lock(tree_mutex_);
    return open_or_create_locked(exact_case, allow_create, &ctx);
  }

  std::unique_lock<std::shared_mutex> tree_lock(tree_mutex_);
  return open_or_create_locked(exact_case, allow_create, &ctx);
}

}  // namespace memfs
