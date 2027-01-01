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

#ifndef FILENODES_H_
#define FILENODES_H_

#include <dokan/dokan.h>

#include "filenode.h"
#include "memfs_helper.h"

#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memfs {

struct dir_entry_snapshot {
  std::wstring name;
  ULONG attributes = 0;
  LONGLONG creation_time = 0;
  LONGLONG last_access_time = 0;
  LONGLONG last_write_time = 0;
  LONGLONG change_time = 0;
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
  ULONG64 file_index = 0;
};

struct stream_entry_snapshot {
  std::wstring name;
  LONGLONG size = 0;
  LONGLONG allocation_size = 0;
};

struct create_request {
  LPCWSTR filename = nullptr;
  const DOKAN_IO_SECURITY_CONTEXT *security_context = nullptr;
  ACCESS_MASK desired_access = 0;
  ULONG file_attributes = 0;
  ULONG share_access = 0;
  ULONG create_disposition = 0;
  ULONG create_options = 0;
  LONGLONG allocation_size = 0;
  ULONG allocation_unit_size = 4096;
  bool sd_assign_failed = false;
  NTSTATUS sd_assign_status = STATUS_SUCCESS;
  bool is_directory_hint = false;
  bool is_child_probe = false;
  bool request_case_sensitive = false;

  bool wants_directory() const {
    return (create_options & FILE_DIRECTORY_FILE) != 0 || is_directory_hint;
  }
  bool wants_non_directory() const {
    return (create_options & FILE_NON_DIRECTORY_FILE) != 0;
  }
  bool delete_on_close() const {
    return (create_options & FILE_DELETE_ON_CLOSE) != 0;
  }
  bool backup_intent() const {
    return (create_options & FILE_OPEN_FOR_BACKUP_INTENT) != 0;
  }
};

// Metadata returned by fs_filenodes::open_or_create on STATUS_SUCCESS.
struct create_outcome {
  bool is_directory = false;
  ULONG information = FILE_OPENED;
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
};

// Per-open context internal to filenodes_create.cpp.
struct open_context;

// In-memory directory tree owning the root filenode and namespace topology.
// One instance exists per Dokan mount.
class fs_filenodes {
 public:
  explicit fs_filenodes(bool case_sensitive = false);
  fs_filenodes(const fs_filenodes&) = delete;
  fs_filenodes& operator=(const fs_filenodes&) = delete;

  NTSTATUS open_or_create(const create_request &req, scoped_handle opener_token,
                          create_outcome *outcome_out,
                          std::unique_ptr<open_handle> *handle_out);

  // When unpromoted_open_cancelled is true (caller verified
  // DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED is set and
  // DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE is clear) and
  // kernel_delete_pending is false, clears handle->opened_delete_on_close
  // before updating node/stream delete state while preserving any
  // delete-pending state set by another handle. Trims excess preallocation back
  // to allocation_unit-aligned EndOfFile when the final open handle on a data
  // stream closes ([MS-FSA] 2.1.5.5). Returns the DOKAN_CLEANUP_OUTCOME_* value
  // to report in DOKAN_MUTATION_RESULT::Outcome for real IRP_MJ_CLEANUP calls.
  ULONG cleanup_handle(open_handle *handle, bool kernel_delete_pending,
                       bool handle_delete_on_close,
                       bool unpromoted_open_cancelled, ULONG allocation_unit);

  NTSTATUS set_disposition(open_handle* handle, ULONG disposition_flags);

  NTSTATUS list_directory(const std::shared_ptr<filenode>& dir_node,
                          std::vector<dir_entry_snapshot>* entries_out) const;

  static std::vector<stream_entry_snapshot> list_streams(
      const std::shared_ptr<filenode>& node);

  NTSTATUS move(open_handle* handle, std::wstring_view new_filename,
                ULONG rename_flags);

  // Layer 1 -> Layer 2 data-I/O timestamp seam encapsulating host last-access
  // update policy (NtfsDisableLastAccessUpdate).
  void note_data_read(const open_handle &handle) const;
  void note_data_modified(const open_handle &handle) const;

 private:
  struct tunnel_key {
    uint64_t parent_file_index = 0;
    std::wstring name_key;

    bool operator==(const tunnel_key &other) const {
      return parent_file_index == other.parent_file_index &&
             name_key == other.name_key;
    }
  };

  struct tunnel_key_hash {
    size_t operator()(const tunnel_key &key) const;
  };

  struct tunnel_entry {
    tunnel_key key;
    LONGLONG creation_time = 0;
    ULONGLONG added_tick_ms = 0;
  };

  bool tunnel_enabled() const {
    return tunnel_max_age_ms_ > 0 && tunnel_max_entries_ > 0;
  }
  void prune_expired_tunnel_entries_locked(ULONGLONG now_ms);
  void record_tunnel_entry_locked(uint64_t parent_file_index,
                                  const std::wstring &name_key,
                                  LONGLONG creation_time);
  bool consume_tunnel_entry_locked(uint64_t parent_file_index,
                                   const std::wstring &name_key,
                                   LONGLONG *creation_time_out);
  void erase_tunnel_entry_locked(uint64_t parent_file_index,
                                 const std::wstring &name_key);

  std::wstring child_key(std::wstring_view name) const;
  std::shared_ptr<filenode> find_child_locked(
      const std::shared_ptr<filenode>& parent, std::wstring_view name,
      bool exact_case) const;
  bool unlink_child_locked(const std::shared_ptr<filenode> &parent,
                           const std::shared_ptr<filenode> &target,
                           std::wstring *unlinked_key_out) const;
  std::shared_ptr<filenode> unlink_node_from_parent_locked(
      const std::shared_ptr<filenode> &node,
      std::wstring *unlinked_key_out) const;
  static bool is_same_or_ancestor_locked(
      const std::shared_ptr<filenode>& ancestor,
      const std::shared_ptr<filenode>& node);
  static bool has_open_descendant_locked(const std::shared_ptr<filenode> &dir);

  NTSTATUS traverse_locked(const parsed_path &parsed, bool exact_case,
                           HANDLE imp_token, bool bypass_traverse,
                           std::shared_ptr<filenode> *parent_out,
                           std::shared_ptr<filenode> *target_out) const;

  NTSTATUS open_or_create_locked(bool exact_case, bool allow_create,
                                 open_context *ctx);

  NTSTATUS open_existing_node_locked(const std::shared_ptr<filenode> &parent,
                                     const std::shared_ptr<filenode> &target,
                                     open_context *ctx);

  NTSTATUS create_new_node_locked(const std::shared_ptr<filenode> &parent,
                                  open_context *ctx);

  struct unlinked_node_info {
    std::shared_ptr<filenode> parent;
    std::wstring key;
    LONGLONG creation_time = 0;
  };

  unlinked_node_info unlink_if_deleted_locked(
      const std::shared_ptr<filenode> &node, bool can_unlink) const;
  void finalize_unlinked_node_locked(const unlinked_node_info &unlinked,
                                     bool is_directory);
  ULONG cleanup_delete_directory_handle(open_handle *handle,
                                        bool kernel_delete_pending,
                                        bool handle_delete_on_close);

  static NTSTATUS validate_subtree_cycle_locked(
      const std::shared_ptr<filenode> &src,
      const std::shared_ptr<filenode> &dst_parent);
  static NTSTATUS rename_node_in_place_locked(
      const std::shared_ptr<filenode> &src,
      const std::shared_ptr<filenode> &parent, const std::wstring &dst_name,
      const std::atomic<uint8_t> &frozen_times_mask);
  void finish_move_metadata_locked(
      const std::shared_ptr<filenode> &src,
      const std::shared_ptr<filenode> &old_parent,
      const std::shared_ptr<filenode> &dst_parent, const std::wstring &old_key,
      const std::wstring &dst_key, bool replaced_existing,
      const std::atomic<uint8_t> &frozen_times_mask);
  NTSTATUS move_stream(open_handle *handle, const parsed_path *full_target,
                       stream_kind dst_kind, std::wstring_view dst_stream_name,
                       bool replace_if_existing, bool exact_case);
  NTSTATUS move_node(open_handle *handle, const parsed_path &dst_parsed,
                     ULONG rename_flags, bool exact_case, HANDLE imp_token,
                     bool bypass_traverse, bool restore_bypass);

  const bool mount_case_sensitive_;
  const bool last_access_updates_enabled_;
  const uint64_t tunnel_max_age_ms_;
  const size_t tunnel_max_entries_;
  std::atomic<uint64_t> next_file_index_{2};
  mutable std::shared_mutex tree_mutex_;
  std::shared_ptr<filenode> root_;
  // Bounded NTFS metadata tunneling cache (FsRtlAddToTunnelCache /
  // FsRtlFindInTunnelCache), protected by exclusive tree_mutex_. Briefly
  // remembers the CreationTime of a vacated regular-file name (delete or
  // rename-out) so "safe-save" delete+recreate and rename-out+recreate
  // sequences preserve the original CreationTime within
  // MaximumTunnelEntryAgeInSeconds. Entries are one-shot and regular-file-only
  // (only CreationTime is tunneled; memfs has no 8.3 short names or object
  // IDs), and occupied names never hold a live entry. Ordered oldest-first
  // (front) to newest-last (back) by added_tick_ms.
  std::list<tunnel_entry> tunnel_order_;
  std::unordered_map<tunnel_key, std::list<tunnel_entry>::iterator,
                     tunnel_key_hash>
      tunnel_index_;
};

}  // namespace memfs

#endif  // FILENODES_H_
