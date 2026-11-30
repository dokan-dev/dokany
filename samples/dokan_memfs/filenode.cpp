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

#include "filenode.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <stdexcept>
#include <utility>

namespace memfs {
namespace {

constexpr ACCESS_MASK kReadShareMask = FILE_READ_DATA | FILE_EXECUTE |
                                       GENERIC_READ | GENERIC_EXECUTE |
                                       GENERIC_ALL;
constexpr ACCESS_MASK kDeleteShareMask = DELETE | GENERIC_ALL;

bool has_share_conflict(const share_access_table& table, bool eff_read,
                        bool eff_write, bool eff_delete, ULONG share_access) {
  if (table.open_count == 0) {
    return false;
  }
  if ((eff_read && table.shared_read < table.open_count) ||
      (eff_write && table.shared_write < table.open_count) ||
      (eff_delete && table.shared_delete < table.open_count)) {
    return true;
  }
  return (table.readers > 0 && (share_access & FILE_SHARE_READ) == 0) ||
         (table.writers > 0 && (share_access & FILE_SHARE_WRITE) == 0) ||
         (table.deleters > 0 && (share_access & FILE_SHARE_DELETE) == 0);
}

uint8_t record_share_reservation(share_access_table* table, bool act_read,
                                 bool act_write, bool act_delete,
                                 ULONG share_access) {
  uint8_t bits = share_access_table::kBitActive;
  ++table->open_count;
  if (act_read) {
    ++table->readers;
    bits |= share_access_table::kBitRead;
  }
  if (act_write) {
    ++table->writers;
    bits |= share_access_table::kBitWrite;
  }
  if (act_delete) {
    ++table->deleters;
    bits |= share_access_table::kBitDelete;
  }
  if ((share_access & FILE_SHARE_READ) != 0) {
    ++table->shared_read;
    bits |= share_access_table::kBitShareRead;
  }
  if ((share_access & FILE_SHARE_WRITE) != 0) {
    ++table->shared_write;
    bits |= share_access_table::kBitShareWrite;
  }
  if ((share_access & FILE_SHARE_DELETE) != 0) {
    ++table->shared_delete;
    bits |= share_access_table::kBitShareDelete;
  }
  return bits;
}

DWORD clamp_paging_write_length(uint64_t uoffset, uint64_t eof,
                                DWORD requested) {
  if (uoffset >= eof) {
    return 0;
  }
  const uint64_t remaining = eof - uoffset;
  return static_cast<DWORD>(
      (std::min)(static_cast<uint64_t>(requested), remaining));
}

}  // namespace

DWORD normalize_new_file_attributes(ULONG requested_attrs) {
  // New regular files always carry FILE_ATTRIBUTE_ARCHIVE, so
  // FILE_ATTRIBUTE_NORMAL is cleared; kAllowedFileAttributes already excludes
  // FILE_ATTRIBUTE_DIRECTORY.
  DWORD attrs =
      (requested_attrs & kAllowedFileAttributes) | FILE_ATTRIBUTE_ARCHIVE;
  attrs &= ~static_cast<DWORD>(FILE_ATTRIBUTE_NORMAL);
  return attrs;
}

DWORD normalize_new_dir_attributes(ULONG requested_attrs) {
  // kAllowedDirAttributes already excludes NORMAL and TEMPORARY.
  return FILE_ATTRIBUTE_DIRECTORY | (requested_attrs & kAllowedDirAttributes);
}

DWORD merge_overwrite_file_attributes(DWORD existing_attrs,
                                      ULONG requested_attrs,
                                      ULONG disposition) {
  DWORD merged =
      (requested_attrs & kAllowedFileAttributes) | FILE_ATTRIBUTE_ARCHIVE;
  if (disposition == FILE_SUPERSEDE) {
    // NTFS retains FILE_ATTRIBUTE_TEMPORARY across FILE_SUPERSEDE.
    merged |= (existing_attrs & FILE_ATTRIBUTE_TEMPORARY);
  } else {
    merged |= (existing_attrs & kAllowedFileAttributes);
  }
  merged &= ~static_cast<DWORD>(FILE_ATTRIBUTE_NORMAL);
  return merged;
}

NTSTATUS share_access_table::check_and_acquire(ACCESS_MASK desired_access,
                                               ACCESS_MASK synthesized_access,
                                               ULONG share_access,
                                               uint8_t* reservation_out) {
  if (reservation_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  *reservation_out = 0;

  const ACCESS_MASK effective_access = desired_access | synthesized_access;
  const bool eff_read = (effective_access & kReadShareMask) != 0;
  const bool eff_write = (effective_access & kWriteDataAccessMask) != 0;
  const bool eff_delete = (effective_access & kDeleteShareMask) != 0;

  if (!eff_read && !eff_write && !eff_delete) {
    // Metadata-only opens bypass share-mode checks and hold no share slot.
    return STATUS_SUCCESS;
  }

  if (has_share_conflict(*this, eff_read, eff_write, eff_delete,
                         share_access)) {
    return STATUS_SHARING_VIOLATION;
  }

  // Record only the handle's actual access rights (not transient synthesized
  // overwrite/supersede check rights) per [MS-FSA] 2.1.5.1.2.2.
  const bool act_read = (desired_access & kReadShareMask) != 0;
  const bool act_write = (desired_access & kWriteDataAccessMask) != 0;
  const bool act_delete = (desired_access & kDeleteShareMask) != 0;
  if (!act_read && !act_write && !act_delete) {
    return STATUS_SUCCESS;
  }

  *reservation_out = record_share_reservation(this, act_read, act_write,
                                              act_delete, share_access);
  return STATUS_SUCCESS;
}

void share_access_table::release(uint8_t reservation) {
  if ((reservation & kBitActive) == 0) {
    return;
  }
  if (open_count > 0) {
    --open_count;
  }
  if ((reservation & kBitRead) != 0 && readers > 0) {
    --readers;
  }
  if ((reservation & kBitWrite) != 0 && writers > 0) {
    --writers;
  }
  if ((reservation & kBitDelete) != 0 && deleters > 0) {
    --deleters;
  }
  if ((reservation & kBitShareRead) != 0 && shared_read > 0) {
    --shared_read;
  }
  if ((reservation & kBitShareWrite) != 0 && shared_write > 0) {
    --shared_write;
  }
  if ((reservation & kBitShareDelete) != 0 && shared_delete > 0) {
    --shared_delete;
  }
}

file_stream::file_stream(std::wstring name) : canonical_name(std::move(name)) {}

LONGLONG file_stream::align_allocation_size(LONGLONG size,
                                            ULONG allocation_unit) {
  if (size <= 0) {
    return 0;
  }
  ULONGLONG unit = 4096ULL;
  if (allocation_unit != 0) {
    unit = static_cast<ULONGLONG>(allocation_unit);
  }
  const ULONGLONG raw = static_cast<ULONGLONG>(size);
  const ULONGLONG rem = raw % unit;
  if (rem == 0) {
    return size;
  }
  const ULONGLONG add = unit - rem;
  if (raw > static_cast<ULONGLONG>(MAXLONGLONG) - add) {
    return MAXLONGLONG;
  }
  return static_cast<LONGLONG>(raw + add);
}

LONGLONG file_stream::encode_dokan_allocation_size(LONGLONG alloc_size,
                                                   LONGLONG eof) {
  if (alloc_size == 0 && eof > 0) {
    return DOKAN_ALLOCATION_SIZE_ZERO;
  }
  return alloc_size;
}

NTSTATUS file_stream::resize_data_locked(uint64_t target) {
  if (target > static_cast<uint64_t>(data.max_size())) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  try {
    data.resize(static_cast<size_t>(target), 0);
  } catch (const std::bad_alloc&) {
    return STATUS_INSUFFICIENT_RESOURCES;
  } catch (const std::length_error&) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  return STATUS_SUCCESS;
}

NTSTATUS file_stream::read(LPVOID buffer, DWORD buffer_length, LONGLONG offset,
                           LPDWORD read_length) const {
  if (read_length == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  *read_length = 0;
  if (offset < 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (buffer_length == 0) {
    return STATUS_SUCCESS;
  }
  if (buffer == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }

  std::lock_guard<std::mutex> lock(stream_mutex);
  const uint64_t uoffset = static_cast<uint64_t>(offset);
  if (uoffset >= data.size()) {
    return STATUS_SUCCESS;
  }

  const uint64_t avail = static_cast<uint64_t>(data.size()) - uoffset;
  const DWORD to_copy = static_cast<DWORD>(
      (std::min)(static_cast<uint64_t>(buffer_length), avail));
  if (to_copy > 0) {
    std::memcpy(buffer, data.data() + static_cast<size_t>(uoffset), to_copy);
  }
  *read_length = to_copy;
  return STATUS_SUCCESS;
}

NTSTATUS file_stream::write(LPCVOID buffer, DWORD bytes_to_write,
                            LONGLONG offset, bool write_to_eof, bool paging_io,
                            ULONG allocation_unit, LPDWORD bytes_written) {
  if (bytes_written == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  *bytes_written = 0;

  std::lock_guard<std::mutex> lock(stream_mutex);
  if (write_to_eof || offset == -1) {
    offset = static_cast<LONGLONG>(data.size());
  }
  if (offset < 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (bytes_to_write == 0) {
    return STATUS_SUCCESS;
  }
  if (buffer == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }

  const uint64_t uoffset = static_cast<uint64_t>(offset);
  DWORD to_write = bytes_to_write;
  if (paging_io) {
    // Paging I/O cannot extend EOF; clamp to the current file size.
    to_write = clamp_paging_write_length(uoffset, data.size(), to_write);
    if (to_write == 0) {
      return STATUS_SUCCESS;
    }
  }

  const uint64_t max_size = (std::min)(static_cast<uint64_t>(data.max_size()),
                                       static_cast<uint64_t>(MAXLONGLONG));
  if (uoffset > max_size ||
      static_cast<uint64_t>(to_write) > max_size - uoffset) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  const uint64_t end = uoffset + static_cast<uint64_t>(to_write);
  if (end > data.size()) {
    const NTSTATUS resize_status = resize_data_locked(end);
    if (resize_status != STATUS_SUCCESS) {
      return resize_status;
    }
  }

  std::memcpy(data.data() + static_cast<size_t>(uoffset), buffer, to_write);
  const LONGLONG end_ll = static_cast<LONGLONG>(end);
  if (end_ll > valid_data_length) {
    valid_data_length = end_ll;
  }
  if (end_ll > allocation_size) {
    allocation_size = align_allocation_size(end_ll, allocation_unit);
  }
  *bytes_written = to_write;
  return STATUS_SUCCESS;
}

NTSTATUS file_stream::set_end_of_file(LONGLONG new_eof, ULONG allocation_unit) {
  if (new_eof < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  std::lock_guard<std::mutex> lock(stream_mutex);
  const LONGLONG old_eof = static_cast<LONGLONG>(data.size());
  const NTSTATUS resize_status =
      resize_data_locked(static_cast<uint64_t>(new_eof));
  if (resize_status != STATUS_SUCCESS) {
    return resize_status;
  }

  // Shrinking EOF clamps VDL and releases tail allocation; extending EOF
  // zero-fills bytes without advancing VDL so SetValidDataLength can extend
  // VDL monotonically up to EOF.
  if (valid_data_length > new_eof) {
    valid_data_length = new_eof;
  }
  if (new_eof < old_eof || new_eof > allocation_size) {
    allocation_size = align_allocation_size(new_eof, allocation_unit);
  }
  return STATUS_SUCCESS;
}

NTSTATUS file_stream::set_allocation_size(LONGLONG new_alloc,
                                          ULONG allocation_unit) {
  if (new_alloc < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  std::lock_guard<std::mutex> lock(stream_mutex);
  const LONGLONG aligned = align_allocation_size(new_alloc, allocation_unit);
  allocation_size = aligned;

  const uint64_t aligned_u = static_cast<uint64_t>(aligned);
  if (aligned_u < data.size()) {
    data.resize(static_cast<size_t>(aligned_u));
    if (valid_data_length > aligned) {
      valid_data_length = aligned;
    }
  }
  return STATUS_SUCCESS;
}

NTSTATUS file_stream::set_valid_data_length(LONGLONG new_vdl) {
  if (new_vdl < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  std::lock_guard<std::mutex> lock(stream_mutex);
  const LONGLONG eof = static_cast<LONGLONG>(data.size());
  if (new_vdl > eof || new_vdl < valid_data_length) {
    return STATUS_INVALID_PARAMETER;
  }
  if (new_vdl > valid_data_length) {
    std::fill(data.begin() + static_cast<size_t>(valid_data_length),
              data.begin() + static_cast<size_t>(new_vdl),
              static_cast<uint8_t>(0));
    valid_data_length = new_vdl;
  }
  return STATUS_SUCCESS;
}

void file_stream::truncate_to_zero_locked() {
  data.clear();
  allocation_size = 0;
  valid_data_length = 0;
}

void file_stream::get_sizes_locked(LONGLONG* eof_out,
                                   LONGLONG* dokan_alloc_out) const {
  const LONGLONG eof = static_cast<LONGLONG>(data.size());
  if (eof_out != nullptr) {
    *eof_out = eof;
  }
  if (dokan_alloc_out != nullptr) {
    *dokan_alloc_out = encode_dokan_allocation_size(allocation_size, eof);
  }
}

void file_stream::get_sizes(LONGLONG* eof_out,
                            LONGLONG* dokan_alloc_out) const {
  std::lock_guard<std::mutex> lock(stream_mutex);
  get_sizes_locked(eof_out, dokan_alloc_out);
}

void filetimes::reset() {
  const LONGLONG now = get_current_time();
  creation = now;
  last_access = now;
  last_write = now;
}

LONGLONG filetimes::get_current_time() {
  FILETIME t{};
  GetSystemTimeAsFileTime(&t);
  ULARGE_INTEGER ui{};
  ui.LowPart = t.dwLowDateTime;
  ui.HighPart = t.dwHighDateTime;
  return static_cast<LONGLONG>(ui.QuadPart);
}

filenode::filenode(uint64_t index, std::wstring name, bool directory,
                   DWORD file_attr, PDOKAN_IO_SECURITY_CONTEXT security_context)
    : file_index(index),
      is_directory(directory),
      canonical_name(std::move(name)),
      attributes(file_attr) {
  times.reset();
  if (is_directory) {
    dir_share_stream = std::make_shared<file_stream>(L"");
  } else {
    streams.emplace(std::wstring(), std::make_shared<file_stream>(L""));
  }
  if (security_context != nullptr &&
      security_context->AccessState.SecurityDescriptor != nullptr) {
    security.assign(security_context->AccessState.SecurityDescriptor);
  }
}

void filenode::flush_timestamps() {
  std::unique_lock<std::shared_mutex> node_lock(node_mutex);
  const LONGLONG now = filetimes::get_current_time();
  times.last_access = now;
  times.last_write = now;
}

void filenode::fill_file_information(bool is_named_stream,
                                     const file_stream& stream,
                                     PDOKAN_FILE_INFORMATION out) const {
  if (out == nullptr) {
    return;
  }
  std::shared_lock<std::shared_mutex> node_lock(node_mutex);
  out->FileAttributes = attributes;
  out->CreationTime.QuadPart = times.creation;
  out->LastAccessTime.QuadPart = times.last_access;
  out->LastWriteTime.QuadPart = times.last_write;
  out->FileIndex = file_index;
  out->NumberOfLinks = 1;

  if (!is_directory || is_named_stream) {
    stream.get_sizes(&out->EndOfFile.QuadPart, &out->AllocationSize.QuadPart);
  } else {
    out->EndOfFile.QuadPart = 0;
    out->AllocationSize.QuadPart = 0;
  }
}

NTSTATUS filenode::set_basic_information(
    const DOKAN_BASIC_INFORMATION& basic_info) {
  std::unique_lock<std::shared_mutex> node_lock(node_mutex);

  if (basic_info.FileAttributes != 0) {
    if (is_directory &&
        (basic_info.FileAttributes & FILE_ATTRIBUTE_TEMPORARY) != 0) {
      return STATUS_INVALID_PARAMETER;
    }

    const DWORD allowed =
        is_directory ? kAllowedDirAttributes : kAllowedFileAttributes;
    const DWORD requested = basic_info.FileAttributes & allowed;
    DWORD new_attributes = (attributes & ~allowed) | requested;

    // FILE_ATTRIBUTE_NORMAL is cleared when any other attribute bit is set.
    if ((new_attributes & FILE_ATTRIBUTE_NORMAL) != 0 &&
        (new_attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_NORMAL)) != 0) {
      new_attributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_NORMAL);
    } else if (!is_directory && new_attributes == 0) {
      new_attributes = FILE_ATTRIBUTE_NORMAL;
    }
    attributes = new_attributes;
  }

  if (basic_info.CreationTime.QuadPart > 0) {
    times.creation = basic_info.CreationTime.QuadPart;
  }
  if (basic_info.LastAccessTime.QuadPart > 0) {
    times.last_access = basic_info.LastAccessTime.QuadPart;
  }
  if (basic_info.LastWriteTime.QuadPart > 0) {
    times.last_write = basic_info.LastWriteTime.QuadPart;
  }
  return STATUS_SUCCESS;
}

NTSTATUS filenode::query_security(SECURITY_INFORMATION security_information,
                                  PSECURITY_DESCRIPTOR out_buffer,
                                  ULONG buffer_length,
                                  PULONG length_needed) const {
  std::shared_lock<std::shared_mutex> node_lock(node_mutex);
  return security.query(security_information, out_buffer, buffer_length,
                        length_needed);
}

NTSTATUS filenode::set_security(SECURITY_INFORMATION security_information,
                                PSECURITY_DESCRIPTOR modification) {
  std::unique_lock<std::shared_mutex> node_lock(node_mutex);
  return security.update(security_information, modification);
}

open_handle::open_handle(std::shared_ptr<filenode> target_node,
                         std::shared_ptr<file_stream> target_stream,
                         bool named_stream, uint8_t share_reservation,
                         bool delete_on_close)
    : node(std::move(target_node)),
      stream(std::move(target_stream)),
      is_named_stream(named_stream),
      share_reservation_mask(share_reservation),
      opened_delete_on_close(delete_on_close) {}

}  // namespace memfs
