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

#include "memfs_operations.h"

#include "memfs.h"
#include "filenodes.h"
#include "filenode.h"
#include "memfs_helper.h"
#include "memfs_security.h"

#include <spdlog/spdlog.h>
#include <cstdint>
#include <memory>
#include <vector>

namespace memfs {
namespace {

constexpr DWORD kVolumeSerial = 0x19831116;
constexpr ULONG kDefaultAllocationUnitSize = 4096;

memfs *get_memfs(const DOKAN_FILE_INFO *dokan_file_info) {
  if (dokan_file_info == nullptr || dokan_file_info->DokanOptions == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<memfs*>(
      static_cast<uintptr_t>(dokan_file_info->DokanOptions->GlobalContext));
}

fs_filenodes *get_fs(const DOKAN_FILE_INFO *dokan_file_info) {
  memfs* instance = get_memfs(dokan_file_info);
  if (instance == nullptr) {
    return nullptr;
  }
  return instance->tree();
}

// Resolves dokan_file_info->Context and enforces the invariant that every valid
// open_handle pins non-null node and stream references.
open_handle *get_open_handle(const DOKAN_FILE_INFO *dokan_file_info) {
  if (dokan_file_info == nullptr || dokan_file_info->Context == 0) {
    return nullptr;
  }
  auto* handle = reinterpret_cast<open_handle*>(
      static_cast<uintptr_t>(dokan_file_info->Context));
  if (handle->node == nullptr || handle->stream == nullptr) {
    return nullptr;
  }
  return handle;
}

ULONG get_allocation_unit_size(const DOKAN_FILE_INFO *dokan_file_info) {
  if (dokan_file_info != nullptr && dokan_file_info->DokanOptions != nullptr &&
      dokan_file_info->DokanOptions->AllocationUnitSize != 0) {
    return dokan_file_info->DokanOptions->AllocationUnitSize;
  }
  return kDefaultAllocationUnitSize;
}

}  // namespace

// ZwCreateFile contract: acquires the caller's requestor token snapshot before
// taking any store lock (failing closed with STATUS_ACCESS_DENIED on failure),
// delegates access checking, inheritance, and share validation to fs_filenodes,
// and stores an owned open_handle* in dokan_file_info->Context on every
// successful open/create. Always returns STATUS_SUCCESS on success and reports
// the explicit outcome in result->Information (with
// DOKAN_CREATE_RESULT_HAS_INFORMATION), effective granted access on
// MAXIMUM_ALLOWED opens (with DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS), and
// non-negative raw stream sizes for non-directory opens (with
// DOKAN_CREATE_RESULT_HAS_SIZES; never DOKAN_ALLOCATION_SIZE_ZERO).
static NTSTATUS DOKAN_CALLBACK memfs_createfile(
    LPCWSTR file_name, const DOKAN_CREATE_PARAMS *params,
    DOKAN_CREATE_RESULT *result, DOKAN_FILE_INFO *dokan_file_info) {
  fs_filenodes *fs = get_fs(dokan_file_info);
  if (fs == nullptr || params == nullptr || result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }

  scoped_handle opener_token(DokanOpenRequestorToken(dokan_file_info));
  if (!opener_token.valid()) {
    spdlog::error(L"CreateFile: DokanOpenRequestorToken failed for {}",
                  file_name);
    return STATUS_ACCESS_DENIED;
  }

  create_request req;
  req.filename = file_name;
  req.security_context = params->SecurityContext;
  req.desired_access = params->DesiredAccess;
  req.file_attributes = params->FileAttributes;
  req.share_access = params->ShareAccess;
  req.create_disposition = params->CreateDisposition;
  req.create_options = params->CreateOptions;
  req.allocation_size = params->AllocationSize.QuadPart;
  req.allocation_unit_size = get_allocation_unit_size(dokan_file_info);
  req.sd_assign_failed =
      (params->Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) != 0;
  req.sd_assign_status = params->SdAssignStatus;
  req.is_directory_hint = dokan_file_info->IsDirectory != 0;
  req.is_child_probe =
      (dokan_file_info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) != 0;
  req.request_case_sensitive = dokan_file_info->CaseSensitive != 0;

  create_outcome outcome;
  std::unique_ptr<open_handle> handle;
  const NTSTATUS status =
      fs->open_or_create(req, std::move(opener_token), &outcome, &handle);

  if (handle != nullptr) {
    result->Information = outcome.information;
    result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    if ((params->DesiredAccess & MAXIMUM_ALLOWED) != 0) {
      result->GrantedAccess = handle->granted_access;
      result->Flags |= DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
    }
    if (!outcome.is_directory && outcome.end_of_file >= 0 &&
        outcome.allocation_size >= 0) {
      result->EndOfFile.QuadPart = outcome.end_of_file;
      result->AllocationSize.QuadPart = outcome.allocation_size;
      result->Flags |= DOKAN_CREATE_RESULT_HAS_SIZES;
    }
    dokan_file_info->IsDirectory = static_cast<UCHAR>(outcome.is_directory);
    dokan_file_info->Context =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(handle.release()));
  } else {
    dokan_file_info->Context = 0;
    if (status >= 0) {
      spdlog::error(L"CreateFile invariant violated for {}: status={:#x}",
                    file_name, static_cast<ULONG>(status));
      return STATUS_INTERNAL_ERROR;
    }
  }

  spdlog::info(L"CreateFile: {} disposition={} status={:#x}", file_name,
               params->CreateDisposition, static_cast<ULONG>(status));
  return status;
}

// Returns true when an open was cancelled without dokan3.sys having promoted
// its FILE_DELETE_ON_CLOSE flag to the FCB. On a real non-final IRP_MJ_CLEANUP
// with FO_FILE_OPEN_CANCELLED, dokan3.sys is report-only and still sets
// DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE when promoting deletion.
static bool is_unpromoted_open_cancelled(
    const DOKAN_FILE_INFO *dokan_file_info) {
  constexpr ULONG kCancelMask = DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED |
                                DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE;
  return (dokan_file_info->Flags & kCancelMask) ==
         DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED;
}

// IRP_MJ_CLEANUP contract: runs when the last user handle closes. Immediately
// releases share reservations, trims excess preallocation on a data stream's
// final handle, unlinks delete-pending objects when the last handle closes
// (delegating unlink timestamps and tunneling to fs_filenodes), and reports the
// deletion disposition in result->Outcome (REMOVED, DECLINED on a non-empty
// directory or root, ACCEPTED_PENDING on a non-final HANDLE_DELETE_ON_CLOSE, or
// UNKNOWN), while keeping dokan_file_info->Context alive for concurrent and
// post-cleanup PagingIo until CloseFile.
static VOID DOKAN_CALLBACK
memfs_cleanup(LPCWSTR file_name, DOKAN_MUTATION_RESULT *result,
              const DOKAN_FILE_INFO *dokan_file_info) {
  fs_filenodes* fs = get_fs(dokan_file_info);
  if (fs == nullptr) {
    return;
  }
  spdlog::info(L"Cleanup: {} DeletePending={} Flags={:#x}", file_name,
               dokan_file_info->DeletePending != 0, dokan_file_info->Flags);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle != nullptr) {
    const bool handle_delete_on_close =
        (dokan_file_info->Flags &
         DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) != 0;
    const ULONG outcome = fs->cleanup_handle(
        handle, dokan_file_info->DeletePending != 0, handle_delete_on_close,
        is_unpromoted_open_cancelled(dokan_file_info),
        get_allocation_unit_size(dokan_file_info));
    if (result != nullptr) {
      result->Outcome = outcome;
    }
  }
}

// IRP_MJ_CLOSE contract: runs once all kernel references (including memory
// manager sections) drop. Releases the pinned filenode/file_stream and frees
// the open_handle stored in dokan_file_info->Context.
static VOID DOKAN_CALLBACK
memfs_closefile(LPCWSTR file_name, const DOKAN_FILE_INFO *dokan_file_info) {
  spdlog::info(L"CloseFile: {}", file_name);
  // Re-adopt the open_handle released into Context by memfs_createfile.
  std::unique_ptr<open_handle> handle(get_open_handle(dokan_file_info));
  if (handle == nullptr) {
    return;
  }
  fs_filenodes* fs = get_fs(dokan_file_info);
  if (fs != nullptr) {
    // Idempotent fallback in case CloseFile runs after abnormal teardown
    // without a prior Cleanup. CloseFile receives a fresh descriptor with
    // DeletePending cleared; OPEN_CANCELLED is preserved on orphaned or
    // locally rejected create retirement.
    fs->cleanup_handle(handle.get(), /*kernel_delete_pending=*/false,
                       /*handle_delete_on_close=*/false,
                       is_unpromoted_open_cancelled(dokan_file_info),
                       get_allocation_unit_size(dokan_file_info));
  }
}

// ReadFile contract: reads from the pinned stream; on non-PagingIo reads that
// return bytes, delegates to fs_filenodes::note_data_read to advance unfrozen
// LastAccessTime when host policy enables last-access updates.
static NTSTATUS DOKAN_CALLBACK memfs_readfile(
    LPCWSTR file_name, LPVOID buffer, DWORD buffer_length, LPDWORD read_length,
    LONGLONG offset, const DOKAN_FILE_INFO *dokan_file_info) {
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  const bool paging_io = dokan_file_info->PagingIo != 0;
  const NTSTATUS status = handle->stream->read(
      static_cast<uint8_t *>(buffer), buffer_length, offset, read_length);
  const DWORD bytes_read = read_length != nullptr ? *read_length : 0;
  if (status == STATUS_SUCCESS && !paging_io && bytes_read > 0) {
    fs_filenodes *fs = get_fs(dokan_file_info);
    if (fs != nullptr) {
      fs->note_data_read(*handle);
    }
  }
  spdlog::info(L"ReadFile: {} BufferLength={} Offset={} ReadLength={}",
               file_name, buffer_length, offset, bytes_read);
  return status;
}

// WriteFile contract: honors WriteToEndOfFile (append at current EOF) and
// clamps PagingIo writes to current EOF without extending the stream or
// modifying metadata. On non-PagingIo writes of > 0 bytes (default or named
// stream), populates result with the resolved EndOffset, raw non-negative
// EndOfFile/AllocationSize (never DOKAN_ALLOCATION_SIZE_ZERO), and
// GROWTH_KNOWN/EOF_EXTENDED captured atomically under stream_mutex, and notes
// data modification (unfrozen LastWriteTime/ChangeTime, policy-gated
// LastAccessTime, and FILE_ATTRIBUTE_ARCHIVE on regular files).
static NTSTATUS DOKAN_CALLBACK memfs_writefile(
    LPCWSTR file_name, LPCVOID buffer, DWORD number_of_bytes_to_write,
    LONGLONG offset, DOKAN_WRITE_RESULT *result,
    const DOKAN_FILE_INFO *dokan_file_info) {
  if (result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  const bool paging_io = dokan_file_info->PagingIo != 0;
  write_outcome outcome;
  const NTSTATUS status = handle->stream->write(
      static_cast<const uint8_t *>(buffer), number_of_bytes_to_write, offset,
      dokan_file_info->WriteToEndOfFile != 0, paging_io,
      get_allocation_unit_size(dokan_file_info), &outcome);
  if (status == STATUS_SUCCESS) {
    result->BytesWritten = outcome.bytes_written;
  }
  if (status == STATUS_SUCCESS && !paging_io && outcome.bytes_written > 0) {
    result->EndOffset.QuadPart = outcome.end_offset;
    result->Flags |=
        DOKAN_WRITE_RESULT_HAS_END_OFFSET | DOKAN_WRITE_RESULT_GROWTH_KNOWN;
    if (outcome.eof_extended) {
      result->Flags |= DOKAN_WRITE_RESULT_EOF_EXTENDED;
    }
    if (outcome.end_of_file >= 0 && outcome.allocation_size >= 0) {
      result->EndOfFile.QuadPart = outcome.end_of_file;
      result->AllocationSize.QuadPart = outcome.allocation_size;
      result->Flags |= DOKAN_WRITE_RESULT_HAS_SIZES;
    }
    fs_filenodes *fs = get_fs(dokan_file_info);
    if (fs != nullptr) {
      fs->note_data_modified(*handle);
    }
  }
  spdlog::info(L"WriteFile: {} BytesToWrite={} Offset={} Written={}", file_name,
               number_of_bytes_to_write, offset, outcome.bytes_written);
  return status;
}

// FlushFileBuffers contract: validates the open handle and succeeds without
// mutating timestamps; in-memory writes commit data and unfrozen timestamps
// synchronously, so flushing must preserve per-handle frozen timestamps.
static NTSTATUS DOKAN_CALLBACK memfs_flushfilebuffers(
    LPCWSTR file_name, const DOKAN_FILE_INFO *dokan_file_info) {
  spdlog::info(L"FlushFileBuffers: {}", file_name);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  return STATUS_SUCCESS;
}

// GetFileInformation contract: reports all four independent timestamps
// (including ChangeTime), independent AllocationSize (using
// DOKAN_ALLOCATION_SIZE_ZERO when AllocationSize == 0 and EndOfFile > 0 so
// dokan3.dll does not auto-align EndOfFile), and EffectiveAccess evaluated
// against the node's security descriptor via AccessCheck(..., MAXIMUM_ALLOWED)
// with DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS set (preserving literal 0).
static NTSTATUS DOKAN_CALLBACK
memfs_getfileinformation(LPCWSTR file_name, PDOKAN_FILE_INFORMATION buffer,
                         const DOKAN_FILE_INFO *dokan_file_info) {
  if (buffer == nullptr ||
      buffer->StructSize < DOKAN_FILE_INFORMATION_V3_0_SIZE) {
    return STATUS_INVALID_PARAMETER;
  }
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }

  const NTSTATUS status = handle->node->fill_file_information(
      *handle->stream, handle->opener_token.get(), buffer);
  if (status != STATUS_SUCCESS) {
    spdlog::warn(L"GetFileInformation: {} failed status={:#x}", file_name,
                 static_cast<ULONG>(status));
    return status;
  }
  spdlog::info(L"GetFileInformation: {} Attrs={:#x} Size={} Alloc={}",
               file_name, buffer->FileAttributes, buffer->EndOfFile.QuadPart,
               buffer->AllocationSize.QuadPart);
  return STATUS_SUCCESS;
}

// FindFiles contract: with FindFilesWithPattern == nullptr, emits "." / ".."
// (for non-root directories) and all children (including independent
// ChangeTime) in one pass, stopping and returning fill_find_data's NTSTATUS if
// it returns anything other than STATUS_SUCCESS.
static NTSTATUS DOKAN_CALLBACK
memfs_findfiles(LPCWSTR file_name, PFillFindData fill_find_data,
                ULONG /*find_flags*/, const DOKAN_FILE_INFO *dokan_file_info) {
  if (fill_find_data == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  fs_filenodes* fs = get_fs(dokan_file_info);
  if (fs == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"FindFiles: {}", file_name);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }

  std::vector<dir_entry_snapshot> entries;
  const NTSTATUS status = fs->list_directory(handle->node, &entries);
  if (status != STATUS_SUCCESS) {
    return status;
  }

  DOKAN_FIND_DATA find_data;
  for (const auto& entry : entries) {
    ZeroMemory(&find_data, sizeof(DOKAN_FIND_DATA));
    find_data.StructSize = sizeof(find_data);
    find_data.FileName = entry.name.c_str();
    find_data.FileAttributes = entry.attributes;
    find_data.CreationTime.QuadPart = entry.creation_time;
    find_data.LastAccessTime.QuadPart = entry.last_access_time;
    find_data.LastWriteTime.QuadPart = entry.last_write_time;
    find_data.ChangeTime.QuadPart = entry.change_time;
    find_data.EndOfFile.QuadPart = entry.end_of_file;
    find_data.AllocationSize.QuadPart = entry.allocation_size;
    find_data.FileIndex = entry.file_index;
    const NTSTATUS fill_status = fill_find_data(&find_data, dokan_file_info);
    if (fill_status != STATUS_SUCCESS) {
      return fill_status;
    }
  }
  return STATUS_SUCCESS;
}

// SetFileBasicInformation contract: rejects timestamps < -2 and
// FILE_ATTRIBUTE_TEMPORARY on directories atomically; FileAttributes == 0
// leaves attributes unchanged; per timestamp, 0 is a no-op, -1 freezes and -2
// unfreezes automatic updates on this handle, and > 0 stores the exact 100ns
// value and freezes that field; bumps unfrozen ChangeTime when attributes or
// another timestamp are set and ChangeTime <= 0.
static NTSTATUS DOKAN_CALLBACK memfs_setfilebasicinformation(
    LPCWSTR file_name, const DOKAN_BASIC_INFORMATION *basic_info,
    const DOKAN_FILE_INFO *dokan_file_info) {
  if (basic_info == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }

  spdlog::info(L"SetFileBasicInformation: {} FileAttributes={:#x}", file_name,
               basic_info->FileAttributes);
  return handle->node->set_basic_information(*basic_info,
                                             handle->frozen_times_mask);
}

// SetFileDisposition contract: marks or clears delete_pending on the pinned
// directory, base file, or named stream (honoring FILE_DISPOSITION_DELETE and
// FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE), or clears this handle's
// FILE_DELETE_ON_CLOSE state under FILE_DISPOSITION_ON_CLOSE without changing
// delete_pending; actual unlinking runs in Cleanup when the last handle closes.
static NTSTATUS DOKAN_CALLBACK
memfs_setfiledisposition(LPCWSTR file_name, ULONG disposition_flags,
                         const DOKAN_FILE_INFO *dokan_file_info) {
  fs_filenodes* fs = get_fs(dokan_file_info);
  if (fs == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"SetFileDisposition: {} flags={:#x} is_dir={}", file_name,
               disposition_flags, dokan_file_info->IsDirectory != 0);
  return fs->set_disposition(get_open_handle(dokan_file_info),
                             disposition_flags);
}

// MoveFile contract: moves or renames the open handle in Context (file_name is
// logged only). dokan3.sys expands stream-only ":name" targets against the
// source path (for example "\dir\file:name"), so both bare ':' and full-path
// stream targets rename a stream of the open file while other targets move the
// filenode. DokanFileInfo->CaseSensitive is only populated during ZwCreateFile
// and is captured on open_handle. Honors FILE_RENAME_REPLACE_IF_EXISTS,
// FILE_RENAME_POSIX_SEMANTICS (unlinking replaced open files and empty
// directories while keeping FILE_SUPPORTS_POSIX_UNLINK_RENAME off until POSIX
// delete lands), and FILE_RENAME_IGNORE_READONLY_ATTRIBUTE (requiring
// FILE_WRITE_ATTRIBUTES on a replaced read-only target, or SeRestorePrivilege
// with backup intent), and treats pin-state (0x04) and storage-reserve (0x08,
// 0x1B0) flags as no-ops; rename timestamp, archive, and tunneling rules are
// implemented in fs_filenodes::finish_move_metadata_locked.
static NTSTATUS DOKAN_CALLBACK
memfs_movefile(LPCWSTR file_name, LPCWSTR new_file_name, ULONG rename_flags,
               const DOKAN_FILE_INFO *dokan_file_info) {
  if (new_file_name == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  fs_filenodes* fs = get_fs(dokan_file_info);
  if (fs == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"MoveFile: {} to {} flags={:#x}", file_name, new_file_name,
               rename_flags);
  return fs->move(get_open_handle(dokan_file_info), new_file_name,
                  rename_flags);
}

// SetEndOfFile contract: resizes the pinned stream and, on non-PagingIo size
// changes, notes data modification (unfrozen LastWriteTime/ChangeTime,
// policy-gated LastAccessTime, and FILE_ATTRIBUTE_ARCHIVE on regular files).
static NTSTATUS DOKAN_CALLBACK
memfs_setendoffile(LPCWSTR file_name, LONGLONG byte_offset,
                   const DOKAN_FILE_INFO *dokan_file_info) {
  spdlog::info(L"SetEndOfFile: {} ByteOffset={}", file_name, byte_offset);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  const bool paging_io = dokan_file_info->PagingIo != 0;
  bool changed = false;
  const NTSTATUS status = handle->stream->set_end_of_file(
      byte_offset, get_allocation_unit_size(dokan_file_info), &changed);
  if (status == STATUS_SUCCESS && changed && !paging_io) {
    fs_filenodes *fs = get_fs(dokan_file_info);
    if (fs != nullptr) {
      fs->note_data_modified(*handle);
    }
  }
  return status;
}

// SetAllocationSize contract: handles explicit FileAllocationInformation
// requests by updating aligned allocation size (truncating EOF only when the
// rounded allocation falls below EOF), reports the effective raw non-negative
// EndOfFile/AllocationSize via DOKAN_MUTATION_RESULT_HAS_SIZES, and, on
// non-PagingIo allocation or EOF changes, notes data modification (unfrozen
// LastWriteTime/ChangeTime, policy-gated LastAccessTime, and
// FILE_ATTRIBUTE_ARCHIVE on regular files).
static NTSTATUS DOKAN_CALLBACK memfs_setallocationsize(
    LPCWSTR file_name, LONGLONG alloc_size, DOKAN_MUTATION_RESULT *result,
    const DOKAN_FILE_INFO *dokan_file_info) {
  if (result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"SetAllocationSize: {} AllocSize={}", file_name, alloc_size);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  const bool paging_io = dokan_file_info->PagingIo != 0;
  bool changed = false;
  LONGLONG eof = 0;
  LONGLONG effective_alloc = 0;
  const NTSTATUS status = handle->stream->set_allocation_size(
      alloc_size, get_allocation_unit_size(dokan_file_info), &changed, &eof,
      &effective_alloc);
  if (status == STATUS_SUCCESS && eof >= 0 && effective_alloc >= 0) {
    result->EndOfFile.QuadPart = eof;
    result->AllocationSize.QuadPart = effective_alloc;
    result->Flags |= DOKAN_MUTATION_RESULT_HAS_SIZES;
  }
  if (status == STATUS_SUCCESS && changed && !paging_io) {
    fs_filenodes *fs = get_fs(dokan_file_info);
    if (fs != nullptr) {
      fs->note_data_modified(*handle);
    }
  }
  return status;
}

// SetValidDataLength contract: enforces monotonic 0 <= VDL <= EOF and
// zero-fills newly exposed bytes; per [MS-FSA] 2.1.5.15.15, extending valid
// data length does not update timestamps or FILE_ATTRIBUTE_ARCHIVE.
static NTSTATUS DOKAN_CALLBACK
memfs_setvaliddatalength(LPCWSTR file_name, LONGLONG valid_data_length,
                         const DOKAN_FILE_INFO *dokan_file_info) {
  spdlog::info(L"SetValidDataLength: {} Vdl={}", file_name, valid_data_length);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  return handle->stream->set_valid_data_length(valid_data_length);
}

static NTSTATUS DOKAN_CALLBACK memfs_lockfile(
    LPCWSTR file_name, ULONGLONG byte_offset, ULONGLONG length, ULONG key,
    ULONG lock_flags, const DOKAN_FILE_INFO * /*dokan_file_info*/) {
  spdlog::info(
      L"LockFile: {} ByteOffset={} Length={} Key={:#x} LockFlags={:#x}",
      file_name, byte_offset, length, key, lock_flags);
  return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS DOKAN_CALLBACK
memfs_unlockfile(LPCWSTR file_name, ULONGLONG byte_offset, ULONGLONG length,
                 ULONG key, const DOKAN_FILE_INFO * /*dokan_file_info*/) {
  spdlog::info(L"UnlockFile: {} ByteOffset={} Length={} Key={:#x}", file_name,
               byte_offset, length, key);
  return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS DOKAN_CALLBACK memfs_getdiskfreespace(
    PULONGLONG free_bytes_available, PULONGLONG total_number_of_bytes,
    PULONGLONG total_number_of_free_bytes,
    const DOKAN_FILE_INFO * /*dokan_file_info*/) {
  spdlog::info(L"GetDiskFreeSpace");
  if (free_bytes_available != nullptr) {
    *free_bytes_available = static_cast<ULONGLONG>(512ULL * 1024ULL * 1024ULL);
  }
  if (total_number_of_bytes != nullptr) {
    *total_number_of_bytes = MAXLONGLONG;
  }
  if (total_number_of_free_bytes != nullptr) {
    *total_number_of_free_bytes = MAXLONGLONG;
  }
  return STATUS_SUCCESS;
}

// GetVolumeInformation contract: advertises FILE_CASE_SENSITIVE_SEARCH because
// memfs honors per-request SL_CASE_SENSITIVE (DokanFileInfo->CaseSensitive) as
// well as mount-wide /b, alongside case preservation, persistent ACLs, and
// alternate streams.
static NTSTATUS DOKAN_CALLBACK
memfs_getvolumeinformation(DOKAN_VOLUME_INFORMATION *volume_info,
                           const DOKAN_FILE_INFO * /*dokan_file_info*/) {
  spdlog::info(L"GetVolumeInformation");
  if (volume_info == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (volume_info->VolumeNameBuffer != nullptr &&
      volume_info->VolumeNameSize > 0u) {
    wcsncpy_s(volume_info->VolumeNameBuffer, volume_info->VolumeNameSize,
              L"Dokan MemFS", _TRUNCATE);
  }
  volume_info->VolumeSerialNumber = kVolumeSerial;
  volume_info->MaximumComponentLength = static_cast<ULONG>(kMaxComponentLength);
  volume_info->FileSystemFlags =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
      FILE_UNICODE_ON_DISK | FILE_PERSISTENT_ACLS |
      FILE_SUPPORTS_REMOTE_STORAGE | FILE_NAMED_STREAMS;
  if (volume_info->FileSystemNameBuffer != nullptr &&
      volume_info->FileSystemNameSize > 0u) {
    wcsncpy_s(volume_info->FileSystemNameBuffer,
              volume_info->FileSystemNameSize, L"NTFS", _TRUNCATE);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK
memfs_mounted(LPCWSTR mount_point, const DOKAN_FILE_INFO *dokan_file_info) {
  spdlog::info(L"Mounted as {}", mount_point);
  memfs* instance = get_memfs(dokan_file_info);
  if (instance != nullptr) {
    instance->set_mounted_point(mount_point);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK
memfs_unmounted(const DOKAN_FILE_INFO * /*dokan_file_info*/) {
  spdlog::info(L"Unmounted");
  return STATUS_SUCCESS;
}

// GetFileSecurity contract: enforces READ_CONTROL / ACCESS_SYSTEM_SECURITY on
// the open handle and queries the owning filenode's persistent self-relative
// descriptor via GetPrivateObjectSecurity, returning STATUS_BUFFER_OVERFLOW
// with *length_needed set when the caller buffer is too small.
static NTSTATUS DOKAN_CALLBACK memfs_getfilesecurity(
    LPCWSTR file_name, SECURITY_INFORMATION security_information,
    PSECURITY_DESCRIPTOR security_descriptor, ULONG buffer_length,
    PULONG length_needed, const DOKAN_FILE_INFO *dokan_file_info) {
  if (length_needed == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"GetFileSecurity: {}", file_name);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  return handle->node->query_security(
      security_information, handle->granted_access, security_descriptor,
      buffer_length, length_needed);
}

// SetFileSecurity contract: enforces handle WRITE_DAC / WRITE_OWNER /
// ACCESS_SYSTEM_SECURITY, validates OWNER_SECURITY_INFORMATION assignability
// against a duplicated handle to opener_token, updates the node's
// persistent descriptor via SetPrivateObjectSecurityEx, and advances unfrozen
// ChangeTime without modifying LastWriteTime on success.
static NTSTATUS DOKAN_CALLBACK memfs_setfilesecurity(
    LPCWSTR file_name, SECURITY_INFORMATION security_information,
    const VOID *security_descriptor, ULONG /*buffer_length*/,
    const DOKAN_FILE_INFO *dokan_file_info) {
  if (security_descriptor == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"SetFileSecurity: {}", file_name);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }
  return handle->node->set_security(
      security_information, security_descriptor, handle->granted_access,
      handle->opener_token.get(), handle->frozen_times_mask);
}

// FindStreams contract: enumerates "::$DATA" (for regular files) and all named
// ":name:$DATA" alternate streams on the owning filenode. Returns
// STATUS_SUCCESS with zero entries for directories without named streams, and
// stops to return fill_find_stream_data's NTSTATUS (such as
// STATUS_BUFFER_OVERFLOW when the output buffer is full) if it is not
// STATUS_SUCCESS.
static NTSTATUS DOKAN_CALLBACK
memfs_findstreams(LPCWSTR file_name, PFillFindStreamData fill_find_stream_data,
                  const DOKAN_FILE_INFO *dokan_file_info) {
  if (fill_find_stream_data == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  spdlog::info(L"FindStreams: {}", file_name);
  open_handle* handle = get_open_handle(dokan_file_info);
  if (handle == nullptr) {
    return STATUS_INVALID_HANDLE;
  }

  const std::vector<stream_entry_snapshot> streams =
      fs_filenodes::list_streams(handle->node);

  DOKAN_STREAM_DATA stream_data;
  for (const auto& stream : streams) {
    ZeroMemory(&stream_data, sizeof(DOKAN_STREAM_DATA));
    stream_data.StructSize = sizeof(stream_data);
    stream_data.StreamName = stream.name.c_str();
    stream_data.StreamSize.QuadPart = stream.size;
    stream_data.StreamAllocationSize.QuadPart = stream.allocation_size;
    const NTSTATUS fill_status =
        fill_find_stream_data(&stream_data, dokan_file_info);
    if (fill_status != STATUS_SUCCESS) {
      return fill_status;
    }
  }
  return STATUS_SUCCESS;
}

DOKAN_OPERATIONS make_memfs_operations() {
  DOKAN_OPERATIONS ops{};
  ops.StructSize = sizeof(ops);
  ops.ZwCreateFile = memfs_createfile;
  ops.Cleanup = memfs_cleanup;
  ops.CloseFile = memfs_closefile;
  ops.ReadFile = memfs_readfile;
  ops.WriteFile = memfs_writefile;
  ops.FlushFileBuffers = memfs_flushfilebuffers;
  ops.GetFileInformation = memfs_getfileinformation;
  ops.FindFiles = memfs_findfiles;
  ops.FindFilesWithPattern = nullptr;
  ops.SetFileBasicInformation = memfs_setfilebasicinformation;
  ops.SetFileDisposition = memfs_setfiledisposition;
  ops.MoveFile = memfs_movefile;
  ops.SetEndOfFile = memfs_setendoffile;
  ops.SetAllocationSize = memfs_setallocationsize;
  ops.SetValidDataLength = memfs_setvaliddatalength;
  ops.LockFile = memfs_lockfile;
  ops.UnlockFile = memfs_unlockfile;
  ops.GetDiskFreeSpace = memfs_getdiskfreespace;
  ops.GetVolumeInformation = memfs_getvolumeinformation;
  ops.Mounted = memfs_mounted;
  ops.Unmounted = memfs_unmounted;
  ops.GetFileSecurity = memfs_getfilesecurity;
  ops.SetFileSecurity = memfs_setfilesecurity;
  ops.FindStreams = memfs_findstreams;
  return ops;
}

}  // namespace memfs
