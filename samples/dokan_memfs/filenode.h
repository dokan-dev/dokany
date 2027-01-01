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

#ifndef FILENODE_H_
#define FILENODE_H_

#include <dokan/dokan.h>

#include "memfs_helper.h"
#include "memfs_security.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace memfs {

// Strict global lock hierarchy across memfs:
//   1. fs_filenodes::tree_mutex_   (topology, children maps, tunnel cache)
//   2. filenode::node_mutex        (file metadata, security, streams map)
//   3. file_stream::stream_mutex   (per-stream data, sizes, VDL, share table)
//
// Callers must never acquire an earlier lock while holding a later lock, and
// must never recursively lock any mutex.

// Settable file and directory attributes shared across create, overwrite, and
// SetFileBasicInformation paths.
inline constexpr DWORD kAllowedFileAttributes =
    FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NORMAL |
    FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE |
    FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_TEMPORARY;

inline constexpr DWORD kAllowedDirAttributes =
    FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
    FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE |
    FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM;

// Access rights that write or append stream data (shared between share-mode
// accounting and FILE_ATTRIBUTE_READONLY enforcement).
inline constexpr ACCESS_MASK kWriteDataAccessMask =
    FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_WRITE | GENERIC_ALL;

// Per-handle timestamp freeze bits set by SetFileBasicInformation (> 0 or -1)
// and cleared by -2 per [MS-FSA] 2.1.5.15.2.
inline constexpr uint8_t kFreezeCreation = 0x01;
inline constexpr uint8_t kFreezeLastAccess = 0x02;
inline constexpr uint8_t kFreezeLastWrite = 0x04;
inline constexpr uint8_t kFreezeChange = 0x08;

// Attribute normalization helpers shared across create and overwrite paths.
DWORD normalize_new_file_attributes(ULONG requested_attrs);
DWORD normalize_new_dir_attributes(ULONG requested_attrs);
DWORD merge_overwrite_file_attributes(DWORD existing_attrs,
                                      ULONG requested_attrs, ULONG disposition);

// Per-stream NT share-access table implementing [MS-FSA] 2.1.5.1.2.2 /
// IoCheckShareAccess semantics. Callers must hold file_stream::stream_mutex.
struct share_access_table {
  static constexpr uint8_t kBitRead = 0x01;
  static constexpr uint8_t kBitWrite = 0x02;
  static constexpr uint8_t kBitDelete = 0x04;
  static constexpr uint8_t kBitShareRead = 0x08;
  static constexpr uint8_t kBitShareWrite = 0x10;
  static constexpr uint8_t kBitShareDelete = 0x20;
  static constexpr uint8_t kBitActive = 0x40;

  uint32_t open_count = 0;
  uint32_t readers = 0;
  uint32_t writers = 0;
  uint32_t deleters = 0;
  uint32_t shared_read = 0;
  uint32_t shared_write = 0;
  uint32_t shared_delete = 0;

  // Validates desired_access | synthesized_access against existing opens and
  // reserves desired_access + share_access on success. Pure metadata-only opens
  // (no read/write/delete data rights and no synthesized check bits) bypass
  // share-mode conflicts and reserve nothing (*reservation_out = 0).
  NTSTATUS check_and_acquire(ACCESS_MASK desired_access,
                             ACCESS_MASK synthesized_access, ULONG share_access,
                             uint8_t* reservation_out);

  // Releases the exact bits previously returned by check_and_acquire.
  void release(uint8_t reservation);

  // True when every active non-metadata open grants FILE_SHARE_DELETE.
  bool allows_delete() const { return shared_delete == open_count; }
};

// Post-write metadata captured atomically under file_stream::stream_mutex.
struct write_outcome {
  DWORD bytes_written = 0;
  LONGLONG end_offset = 0;
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
  bool eof_extended = false;
};

// A data stream owned by a filenode. Every stream plays exactly one role:
//   - Default data stream (::$DATA) of a regular file: canonical_name is
//     empty and the stream is stored at filenode::streams[L""].
//   - Named alternate data stream (:name:$DATA) of a file or directory:
//     canonical_name is non-empty and the stream is stored at
//     filenode::streams[$UpCase(name)].
//   - Directory index stream (filenode::dir_share_stream): tracks share access
//     and open counts for opens of the directory itself, has an empty
//     canonical_name, holds no data, and is never listed by FindStreams.
// canonical_name.empty() tells unnamed streams from named ones, and
// filenode::is_directory_index_stream() tells the two unnamed roles apart. A
// stream rename moves the stream object between the first two roles, so every
// open of it follows the new name.
struct file_stream {
  explicit file_stream(std::wstring name);
  file_stream(const file_stream&) = delete;
  file_stream& operator=(const file_stream&) = delete;

  static LONGLONG align_allocation_size(LONGLONG size, ULONG allocation_unit);
  static LONGLONG encode_dokan_allocation_size(LONGLONG alloc_size,
                                               LONGLONG eof);

  NTSTATUS read(uint8_t *buffer, DWORD buffer_length, LONGLONG offset,
                LPDWORD read_length) const;
  NTSTATUS write(const uint8_t *buffer, DWORD bytes_to_write, LONGLONG offset,
                 bool write_to_eof, bool paging_io, ULONG allocation_unit,
                 write_outcome *outcome_out);
  NTSTATUS set_end_of_file(LONGLONG new_eof, ULONG allocation_unit,
                           bool *changed_out);
  NTSTATUS set_allocation_size(LONGLONG new_alloc, ULONG allocation_unit,
                               bool *changed_out, LONGLONG *eof_out,
                               LONGLONG *alloc_out);
  NTSTATUS set_valid_data_length(LONGLONG new_vdl);

  // Caller must hold stream_mutex.
  bool is_named_stream_locked() const { return !canonical_name.empty(); }
  NTSTATUS resize_data_locked(uint64_t target);
  void truncate_to_zero_locked();
  void trim_excess_allocation_locked(ULONG allocation_unit);
  void get_sizes_locked(LONGLONG* eof_out, LONGLONG* dokan_alloc_out) const;
  void get_sizes(LONGLONG* eof_out, LONGLONG* dokan_alloc_out) const;

  mutable std::mutex stream_mutex;
  // Written under unique filenode::node_mutex + stream_mutex (stream rename);
  // read under stream_mutex. Empty for unnamed streams (see above).
  std::wstring canonical_name;
  std::vector<uint8_t> data;
  LONGLONG allocation_size = 0;
  LONGLONG valid_data_length = 0;
  uint32_t open_handles = 0;
  uint32_t plain_base_open_handles = 0;
  bool delete_pending = false;
  bool delete_confirmed = false;
  share_access_table share_access;
};

// File timestamp metadata shared across all streams of a filenode.
// Protected by the owning filenode::node_mutex.
struct filetimes {
  LONGLONG creation = 0;
  LONGLONG last_access = 0;
  LONGLONG last_write = 0;
  LONGLONG change = 0;

  void reset();
  static LONGLONG get_current_time();
};

// Unified file/directory node owning shared MFT-level metadata and all streams.
struct filenode {
  filenode(uint64_t index, std::wstring name, bool directory, DWORD file_attr);
  filenode(const filenode&) = delete;
  filenode& operator=(const filenode&) = delete;

  // Caller must hold unique node_mutex.
  void set_archive_attribute_locked();
  void bump_change_time_locked(uint8_t frozen_mask);
  void apply_rename_locked(uint8_t frozen_mask);
  void apply_data_modification_locked(uint8_t frozen_mask,
                                      bool update_last_access);

  // Thread-safe metadata and security operations (acquire node_mutex
  // internally in strict lock order). Methods take frozen_times_mask by atomic
  // reference so the mask is loaded under node_mutex, serializing auto-updates
  // against concurrent SetFileBasicInformation calls on the same handle.
  void touch_data_modification(const std::atomic<uint8_t> &frozen_times_mask,
                               bool update_last_access);
  void touch_last_access(const std::atomic<uint8_t> &frozen_times_mask);
  void touch_renamed(const std::atomic<uint8_t> &frozen_times_mask);
  void touch_directory_modified();
  NTSTATUS fill_file_information(const file_stream &stream, HANDLE opener_token,
                                 PDOKAN_FILE_INFORMATION out) const;
  NTSTATUS set_basic_information(const DOKAN_BASIC_INFORMATION &basic_info,
                                 std::atomic<uint8_t> &frozen_times_mask);
  NTSTATUS query_security(SECURITY_INFORMATION security_information,
                          ACCESS_MASK granted_access,
                          PSECURITY_DESCRIPTOR out_buffer, ULONG buffer_length,
                          PULONG length_needed) const;
  NTSTATUS set_security(SECURITY_INFORMATION security_information,
                        const VOID *modification, ACCESS_MASK granted_access,
                        HANDLE opener_token,
                        const std::atomic<uint8_t> &frozen_times_mask);

  // True if stream is this directory's index stream (lock-free: identity
  // fields are immutable after construction).
  bool is_directory_index_stream(const file_stream &stream) const {
    return is_directory && &stream == dir_share_stream.get();
  }

  // Immutable identity.
  const uint64_t file_index;
  const bool is_directory;

  // Protected by fs_filenodes::tree_mutex_.
  std::wstring canonical_name;
  std::weak_ptr<filenode> parent;
  // Direct children keyed by canonical_name on case-sensitive (/b) mounts and
  // by $UpCase(canonical_name) on default case-insensitive mounts.
  std::unordered_map<std::wstring, std::shared_ptr<filenode>> children;

  // Protected by node_mutex.
  mutable std::shared_mutex node_mutex;
  DWORD attributes = 0;
  filetimes times;
  security_descriptor security;
  bool delete_pending = false;
  bool delete_confirmed = false;
  // True once detached from its parent directory (POSIX rename replacement or
  // final delete unlink); reported as NumberOfLinks == 0.
  bool unlinked = false;
  uint32_t delete_setter_handles = 0;
  uint32_t total_open_handles = 0;
  // Data streams keyed by $UpCase(stream_name). Regular files always hold an
  // entry at key L"" for ::$DATA; directories store only named ADS here.
  std::unordered_map<std::wstring, std::shared_ptr<file_stream>> streams;
  // Directory index stream (null for regular files). Set once at construction;
  // see file_stream.
  std::shared_ptr<file_stream> dir_share_stream;
};

// Per-open handle context stored in DOKAN_FILE_INFO::Context.
// Keeps the owning filenode and file_stream alive across post-cleanup paging
// I/O (such as active memory-mapped views after rename replacement) until
// CloseFile destroys the handle.
struct open_handle {
  open_handle(std::shared_ptr<filenode> target_node,
              std::shared_ptr<file_stream> target_stream, scoped_handle token,
              ACCESS_MASK granted, uint8_t share_reservation,
              bool delete_on_close, bool backup_intent, bool case_sensitive,
              bool plain_base_file);
  ~open_handle() = default;

  open_handle(const open_handle&) = delete;
  open_handle& operator=(const open_handle&) = delete;

  // True for opens of a directory itself (not of one of its named streams).
  bool is_directory_base_handle() const {
    return node->is_directory_index_stream(*stream);
  }

  const std::shared_ptr<filenode> node;
  const std::shared_ptr<file_stream> stream;
  const scoped_handle opener_token;
  const ACCESS_MASK granted_access;
  const uint8_t share_reservation_mask;
  // Initialized from FILE_DELETE_ON_CLOSE at open time; transitions only from
  // true to false under node_mutex when cleared via FILE_DISPOSITION_ON_CLOSE
  // or on unpromoted cancelled-open cleanup.
  std::atomic<bool> opened_delete_on_close;
  const bool opened_for_backup_intent;
  const bool request_case_sensitive;
  const bool opened_plain_base_file;
  std::atomic<bool> cleaned_up{false};
  std::atomic<uint8_t> frozen_times_mask{0};
  // Protected by node->node_mutex: tracks whether this handle set base
  // node->delete_pending via SetFileDisposition (paired with
  // filenode::delete_setter_handles).
  bool set_base_delete_pending = false;
};

}  // namespace memfs

#endif  // FILENODE_H_
