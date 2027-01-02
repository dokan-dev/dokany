/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "harness/async_io.h"
#include "harness/controllable_fs.h"
#include "harness/dokan_headers.h"
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/notify_helpers.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/os_info.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <ios>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjQueryInformation = 0x05;
constexpr UCHAR kIrpMjSetInformation = 0x06;
constexpr UCHAR kIrpMjQueryVolumeInformation = 0x0A;
constexpr UCHAR kIrpMjCleanup = 0x12;

constexpr ULONG64 kDefaultContext = 1;
constexpr ULONG64 kRenameTargetContext = 2;
constexpr ULONG64 kRootRenameTargetContext = 3;
constexpr ULONG64 kRenameMapContext = 4;
constexpr size_t kMaxUnhandledTrace = 32;

constexpr ULONG kFileBasicInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileBasicInformation);
constexpr ULONG kFileStandardInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileStandardInformation);
constexpr ULONG kFileAttributeTagInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileAttributeTagInformation);
constexpr ULONG kFileRenameInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileRenameInformation);
constexpr ULONG kFileRenameInfoExClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileRenameInformationEx);
constexpr ULONG kFileDispositionInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileDispositionInformation);
constexpr ULONG kFileDispositionInfoExClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileDispositionInformationEx);
constexpr ULONG kFileFsAttributeInfoClass =
    static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);

constexpr NTSTATUS kStatusReparse = static_cast<NTSTATUS>(0x00000104L);

enum class RawRenameReplyMode : uint8_t {
  kEmpty = 0,
  kSpoofed,
  kFailAccessDenied,
  kNonZeroSuccess,
};

struct CapturedWireRename {
  ULONG info_class = 0;
  ULONG flags = 0;
  ULONG buffer_length = 0;
  ULONG file_name_length = 0;
  BOOLEAN replace_if_exists = FALSE;
  bool payload_truncated = false;
  std::wstring dest_name;
};

struct RawRenameSetFileFields {
  ULONG flags = 0;
  ULONG outcome = 0;
  ULONG notify_filter = 0;
  ULONG reserved0 = 0;
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
};

struct RawRenameHeldEvent {
  bool valid = false;
  ULONG64 serial = 0;
  ULONG64 context = 0;
};

struct RawRenamePumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  fstest::core::UniqueHandle dispatch_ready;
  fstest::core::UniqueHandle std_info_held;
  fstest::core::UniqueHandle rename_held;
  DWORD self_pid = 0;
  DWORD timeout_ms = 15000;
  bool advertise_named_streams = false;
  std::atomic<RawRenameReplyMode> rename_reply_mode{RawRenameReplyMode::kEmpty};
  std::atomic<bool> reply_basic_with_payload{false};
  std::atomic<bool> stop{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<NTSTATUS> trailing_status{STATUS_SUCCESS};
  std::atomic<bool> trailing_timed_out{false};
  std::atomic<size_t> unexpected_rename_events{0};
  std::atomic<size_t> disposition_events{0};
  std::mutex mu;
  std::wstring tracked_src_path;
  std::wstring tracked_dst_path;
  ULONG64 last_src_fcb_id = 0;
  ULONG64 last_dst_fcb_id = 0;
  bool hold_dst_std_info = false;
  bool hold_next_rename = false;
  LONGLONG dst_std_info_eof = 4096;
  RawRenameHeldEvent held_std_info{};
  RawRenameHeldEvent held_rename{};
  RawRenameSetFileFields rename_setfile_override{};
  std::vector<CapturedWireRename> captures;
  std::vector<std::string> unhandled_trace;
};

struct RawReplyBuffer {
  std::vector<uint64_t> words;
  ULONG byte_size = 0;

  EVENT_INFORMATION *Reset(ULONG64 serial_number, ULONG64 context,
                           ULONG payload_bytes = 0) {
    constexpr size_t kBufOffset = offsetof(EVENT_INFORMATION, Buffer);
    const size_t total =
        (std::max)(sizeof(EVENT_INFORMATION),
                   kBufOffset + static_cast<size_t>(payload_bytes));
    const size_t word_count =
        (total + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
    words.assign(word_count, 0u);
    byte_size = static_cast<ULONG>(total);
    auto *reply = reinterpret_cast<EVENT_INFORMATION *>(words.data());
    reply->Length = byte_size;
    reply->SerialNumber = serial_number;
    reply->Context = context;
    reply->BufferLength = payload_bytes;
    return reply;
  }

  uint8_t *payload() noexcept {
    return reinterpret_cast<uint8_t *>(words.data()) +
           offsetof(EVENT_INFORMATION, Buffer);
  }

  EVENT_INFORMATION *header() noexcept {
    return reinterpret_cast<EVENT_INFORMATION *>(words.data());
  }

  const void *data() const noexcept { return words.data(); }
};

std::wstring MakeStepName(size_t step) {
  return L"step_" + std::to_wstring(step) + L".bin";
}

// Issues legacy FileRenameInformation with explicit non-zero padding in bytes
// [1, 4) ahead of RootDirectory to verify PopulateRenameFlags does not copy
// uninitialized padding into DOKAN_RENAME_INFORMATION::Flags.
fstest::core::NtResult<void> SendLegacyRenameWithDirtyPadding(
    HANDLE handle, std::wstring_view target_name, bool replace_if_exists) {
  fstest::core::NtResult<void> result{};
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtSetInformationFile == nullptr) {
    result.status = STATUS_NOT_IMPLEMENTED;
    return result;
  }

  constexpr size_t kHeaderOffset =
      offsetof(fstest::nt::FileRenameInfo, file_name);
  static_assert(offsetof(fstest::nt::FileRenameInfo, replace_if_exists) == 0);
  static_assert(offsetof(fstest::nt::FileRenameInfo, root_directory) >=
                sizeof(ULONG));
  const size_t name_bytes = target_name.size() * sizeof(wchar_t);
  const size_t total_size = (std::max)(sizeof(fstest::nt::FileRenameInfo),
                                       kHeaderOffset + name_bytes);
  const size_t word_count =
      (total_size + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> storage(word_count, 0u);
  auto *bytes = reinterpret_cast<uint8_t *>(storage.data());
  auto *info = reinterpret_cast<fstest::nt::FileRenameInfo *>(bytes);
  info->replace_if_exists = static_cast<BOOLEAN>(replace_if_exists);
  bytes[1] = 0xA5u;
  bytes[2] = 0x5Au;
  bytes[3] = 0x3Cu;
  info->root_directory = nullptr;
  info->file_name_length = static_cast<ULONG>(name_bytes);
  if (name_bytes > 0u) {
    std::memcpy(info->file_name, target_name.data(), name_bytes);
  }

  fstest::nt::IoStatusBlock iosb{};
  iosb.information = 0x1234u;
  result.status = ntdll.NtSetInformationFile(
      handle, &iosb, bytes, static_cast<ULONG>(total_size),
      fstest::nt::FileInfoClass::FileRenameInformation);
  result.information = iosb.information;
  return result;
}

void RecordUnhandledEvent(RawRenamePumpState *st, const EVENT_CONTEXT *ev,
                          ULONG info_class) {
  if (ev->ProcessId != st->self_pid &&
      ev->MajorFunction != kIrpMjSetInformation) {
    return;
  }
  char line[128];
  std::snprintf(line, sizeof(line), "mj=0x%02x cls=%lu pid=%lu ctx=%llu",
                static_cast<unsigned>(ev->MajorFunction),
                static_cast<unsigned long>(info_class),
                static_cast<unsigned long>(ev->ProcessId),
                static_cast<unsigned long long>(ev->Context));
  std::lock_guard<std::mutex> lock(st->mu);
  if (st->unhandled_trace.size() < kMaxUnhandledTrace) {
    st->unhandled_trace.emplace_back(line);
  }
}

std::string FormatUnhandledTrace(RawRenamePumpState *st) {
  std::lock_guard<std::mutex> lock(st->mu);
  std::string out;
  for (const std::string &line : st->unhandled_trace) {
    if (!out.empty()) {
      out += "; ";
    }
    out += line;
  }
  return out;
}

void FillFixedQueryReply(const EVENT_CONTEXT *ev, const void *payload,
                         ULONG payload_bytes, RawReplyBuffer *reply_buf) {
  if (ev->Operation.File.BufferLength < payload_bytes) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Status = STATUS_INFO_LENGTH_MISMATCH;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, 0u, payload_bytes);
  std::memcpy(reply_buf->payload(), payload, payload_bytes);
  reply->Status = STATUS_SUCCESS;
}

// On observed builds (Windows 10 build 19045 and Windows 11 build 26200),
// Windows issues pre-rename query IRPs and aborts NtSetInformationFile before
// IRP_MJ_SET_INFORMATION if these queries fail with STATUS_NOT_IMPLEMENTED.
bool HandleRawQueryInformation(RawRenamePumpState *st, const EVENT_CONTEXT *ev,
                               RawReplyBuffer *reply_buf) {
  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const bool is_dir = (ev->Context == kRootRenameTargetContext);
  const ULONG attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
  if (info_class == kFileBasicInfoClass) {
    fstest::nt::FileBasicInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return true;
  }
  if (info_class == kFileStandardInfoClass) {
    LONGLONG eof = 0;
    if (ev->Context == kRenameMapContext &&
        ev->Operation.File.BufferLength >=
            static_cast<ULONG>(sizeof(fstest::nt::FileStandardInfo))) {
      bool held = false;
      {
        std::lock_guard<std::mutex> lock(st->mu);
        eof = st->dst_std_info_eof;
        if (st->hold_dst_std_info && !st->held_std_info.valid) {
          st->hold_dst_std_info = false;
          st->held_std_info = {true, ev->SerialNumber, ev->Context};
          held = true;
        }
      }
      if (held) {
        ::SetEvent(st->std_info_held.get());
        return false;
      }
    }
    fstest::nt::FileStandardInfo info{};
    info.allocation_size.QuadPart = eof;
    info.end_of_file.QuadPart = eof;
    info.number_of_links = 1;
    info.directory = is_dir ? TRUE : FALSE;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return true;
  }
  if (info_class == kFileAttributeTagInfoClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return true;
  }
  RecordUnhandledEvent(st, ev, info_class);
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

void HandleRawQueryVolumeInformation(RawRenamePumpState *st,
                                     const EVENT_CONTEXT *ev,
                                     RawReplyBuffer *reply_buf) {
  const ULONG fs_class = ev->Operation.Volume.FsInformationClass;
  if (fs_class != kFileFsAttributeInfoClass) {
    RecordUnhandledEvent(st, ev, fs_class);
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kFsNameBytes =
      static_cast<ULONG>((std::size(kFsName) - 1u) * sizeof(wchar_t));
  constexpr size_t kNameOffset =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  constexpr ULONG kRequired = static_cast<ULONG>(kNameOffset + kFsNameBytes);
  if (ev->Operation.Volume.BufferLength < kRequired) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_BUFFER_TOO_SMALL;
    return;
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u, kRequired);
  fstest::nt::FileFsAttributeInfo header{};
  header.file_system_attributes =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
      (st->advertise_named_streams ? FILE_NAMED_STREAMS : 0UL);
  header.maximum_component_name_length = 255;
  header.file_system_name_length = kFsNameBytes;
  uint8_t *out = reply_buf->payload();
  std::memcpy(out, &header, kNameOffset);
  std::memcpy(out + kNameOffset, kFsName, kFsNameBytes);
  reply->Status = STATUS_SUCCESS;
}

void ApplyRenameSetFileFields(EVENT_INFORMATION *reply,
                              const RawRenameSetFileFields &fields) noexcept {
  reply->Operation.SetFile.Flags = fields.flags;
  reply->Operation.SetFile.Outcome = fields.outcome;
  reply->Operation.SetFile.NotifyFilter = fields.notify_filter;
  reply->Operation.SetFile.Reserved0 = fields.reserved0;
  reply->Operation.SetFile.EndOfFile.QuadPart = fields.end_of_file;
  reply->Operation.SetFile.AllocationSize.QuadPart = fields.allocation_size;
}

bool HandleRawRename(RawRenamePumpState *st, const uint8_t *buf,
                     ULONG_PTR bytes_received, const EVENT_CONTEXT *ev,
                     RawReplyBuffer *reply_buf) {
  CapturedWireRename entry{};
  entry.info_class = ev->Operation.SetFile.FileInformationClass;
  entry.buffer_length = ev->Operation.SetFile.BufferLength;
  const size_t offset = ev->Operation.SetFile.BufferOffset;
  constexpr size_t kMinRenameBytes =
      offsetof(DOKAN_RENAME_INFORMATION, FileName);
  ULONG name_bytes = 0;
  if (offset <= bytes_received && bytes_received - offset >= kMinRenameBytes) {
    DOKAN_RENAME_INFORMATION wire{};
    std::memcpy(&wire, buf + offset, kMinRenameBytes);
    entry.flags = wire.Flags;
    entry.replace_if_exists = wire.ReplaceIfExists;
    const size_t remaining = bytes_received - offset - kMinRenameBytes;
    if (wire.FileNameLength > 0u && wire.FileNameLength <= remaining &&
        wire.FileNameLength <= UINT16_MAX - sizeof(WCHAR) &&
        (wire.FileNameLength % sizeof(WCHAR)) == 0u) {
      name_bytes = wire.FileNameLength;
      entry.file_name_length = wire.FileNameLength;
      entry.dest_name.resize(wire.FileNameLength / sizeof(WCHAR));
      std::memcpy(entry.dest_name.data(), buf + offset + kMinRenameBytes,
                  wire.FileNameLength);
    } else {
      entry.payload_truncated = true;
    }
  } else {
    entry.payload_truncated = true;
  }
  RawRenameSetFileFields fields{};
  bool held = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->captures.push_back(entry);
    fields = st->rename_setfile_override;
    if (name_bytes > 0u && st->hold_next_rename && !st->held_rename.valid) {
      st->hold_next_rename = false;
      st->held_rename = {true, ev->SerialNumber, ev->Context};
      held = true;
    }
  }
  if (held) {
    ::SetEvent(st->rename_held.get());
    return false;
  }
  if (name_bytes == 0u) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_INVALID_PARAMETER;
    return true;
  }
  const RawRenameReplyMode mode =
      st->rename_reply_mode.load(std::memory_order_acquire);
  if (mode == RawRenameReplyMode::kSpoofed ||
      mode == RawRenameReplyMode::kFailAccessDenied) {
    constexpr wchar_t kSpoofed[] = L"\\spoofed.bin";
    constexpr ULONG kSpoofedBytes =
        static_cast<ULONG>((std::size(kSpoofed) - 1u) * sizeof(wchar_t));
    EVENT_INFORMATION *reply =
        reply_buf->Reset(ev->SerialNumber, 0u, kSpoofedBytes);
    std::memcpy(reply_buf->payload(), kSpoofed, kSpoofedBytes);
    reply->Status = (mode == RawRenameReplyMode::kSpoofed)
                        ? STATUS_SUCCESS
                        : STATUS_ACCESS_DENIED;
    ApplyRenameSetFileFields(reply, fields);
    return true;
  }
  // Default rename reply carries zero echoed payload (BufferLength == 0).
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u, 0u);
  reply->Status = (mode == RawRenameReplyMode::kNonZeroSuccess)
                      ? kStatusReparse
                      : STATUS_SUCCESS;
  ApplyRenameSetFileFields(reply, fields);
  return true;
}

bool IsSelfRenameEvent(const EVENT_CONTEXT *ev, DWORD self_pid) noexcept {
  if (ev->MajorFunction != kIrpMjSetInformation || ev->ProcessId != self_pid) {
    return false;
  }
  const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
  return info_class == kFileRenameInfoClass ||
         info_class == kFileRenameInfoExClass;
}

bool IsSelfDispositionEvent(const EVENT_CONTEXT *ev, DWORD self_pid) noexcept {
  if (ev->MajorFunction != kIrpMjSetInformation || ev->ProcessId != self_pid) {
    return false;
  }
  const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
  return info_class == kFileDispositionInfoClass ||
         info_class == kFileDispositionInfoExClass;
}

bool ExtractRawRenameCreatePath(const uint8_t *buf, ULONG_PTR bytes_received,
                                const EVENT_CONTEXT *ev,
                                std::wstring *name_out) {
  const ULONG hdr = ev->HeaderSize;
  const ULONG off = ev->Operation.Create.FileNameOffset;
  const ULONG len = ev->Operation.Create.FileNameLength;
  if (hdr < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr > bytes_received ||
      (len % sizeof(WCHAR)) != 0u) {
    return false;
  }
  if (len == 0u) {
    name_out->clear();
    return off == 0u;
  }
  if (off < hdr || off > bytes_received || len > bytes_received - off) {
    return false;
  }
  name_out->assign(len / sizeof(WCHAR), L'\0');
  std::memcpy(name_out->data(), buf + off, len);
  return true;
}

bool HandleRawRenameCreate(RawRenamePumpState *st, const uint8_t *buf,
                           ULONG_PTR bytes_received, const EVENT_CONTEXT *ev,
                           RawReplyBuffer *reply_buf) {
  ::SetEvent(st->dispatch_ready.get());
  const ACCESS_MASK desired =
      ev->Operation.Create.SecurityContext.DesiredAccess;
  const bool is_self = (ev->ProcessId == st->self_pid);
  const bool wants_delete = is_self && (desired & DELETE) != 0u;
  std::wstring name;
  const bool has_name =
      ExtractRawRenameCreatePath(buf, bytes_received, ev, &name);
  const ULONG create_opts = ev->Operation.Create.CreateOptions;
  // Always report the volume root as a directory so a background open without
  // FILE_DIRECTORY_FILE cannot leave the root FCB open as a regular file.
  const bool is_root = has_name && (name.empty() || name == L"\\");
  if (is_root && (create_opts & FILE_NON_DIRECTORY_FILE) != 0u) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_FILE_IS_A_DIRECTORY;
    return true;
  }
  const bool is_dir = is_root || (create_opts & FILE_DIRECTORY_FILE) != 0u;
  ULONG64 ctx = kDefaultContext;
  if (wants_delete) {
    ctx = is_dir ? kRootRenameTargetContext : kRenameTargetContext;
  }
  if (has_name) {
    std::lock_guard<std::mutex> lock(st->mu);
    const bool is_src =
        !st->tracked_src_path.empty() &&
        fstest::core::EqualsIgnoreCase(name, st->tracked_src_path);
    const bool is_dst =
        !st->tracked_dst_path.empty() &&
        fstest::core::EqualsIgnoreCase(name, st->tracked_dst_path);
    if ((is_src || is_dst) && !is_self) {
      EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
      reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
      reply->Status = STATUS_ACCESS_DENIED;
      return true;
    }
    if (is_src) {
      st->last_src_fcb_id = ev->Operation.Create.FcbId;
    } else if (is_dst) {
      st->last_dst_fcb_id = ev->Operation.Create.FcbId;
      if (!wants_delete && (desired & FILE_READ_DATA) != 0u) {
        ctx = kRenameMapContext;
      }
    }
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ctx);
  reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
  reply->Status = STATUS_SUCCESS;
  if (is_dir) {
    reply->Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
  }
  reply->Operation.Create.Information =
      static_cast<ULONG>(fstest::nt::kFileOpened);
  return true;
}

bool HandleRawEvent(RawRenamePumpState *st, const uint8_t *buf,
                    ULONG_PTR bytes_received, const EVENT_CONTEXT *ev,
                    RawReplyBuffer *reply_buf) {
  if (ev->MajorFunction == kIrpMjCreate) {
    return HandleRawRenameCreate(st, buf, bytes_received, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
    return true;
  }
  if (ev->MajorFunction == kIrpMjQueryInformation) {
    return HandleRawQueryInformation(st, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjQueryVolumeInformation) {
    HandleRawQueryVolumeInformation(st, ev, reply_buf);
    return true;
  }
  if (IsSelfRenameEvent(ev, st->self_pid)) {
    if (ev->Context == kRenameTargetContext) {
      return HandleRawRename(st, buf, bytes_received, ev, reply_buf);
    }
    st->unexpected_rename_events.fetch_add(1u, std::memory_order_acq_rel);
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_UNSUCCESSFUL;
    return true;
  }
  if (IsSelfDispositionEvent(ev, st->self_pid)) {
    st->disposition_events.fetch_add(1u, std::memory_order_acq_rel);
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Status = STATUS_SUCCESS;
    return true;
  }
  if (ev->MajorFunction == kIrpMjSetInformation &&
      ev->ProcessId == st->self_pid &&
      ev->Operation.SetFile.FileInformationClass == kFileBasicInfoClass &&
      st->reply_basic_with_payload.load(std::memory_order_acquire)) {
    constexpr uint8_t kDummy[4] = {0xAAu, 0xBBu, 0xCCu, 0xDDu};
    EVENT_INFORMATION *reply = reply_buf->Reset(
        ev->SerialNumber, 0u, static_cast<ULONG>(sizeof(kDummy)));
    std::memcpy(reply_buf->payload(), kDummy, sizeof(kDummy));
    reply->Status = STATUS_SUCCESS;
    return true;
  }
  const ULONG info_class = (ev->MajorFunction == kIrpMjSetInformation)
                               ? ev->Operation.SetFile.FileInformationClass
                               : 0UL;
  RecordUnhandledEvent(st, ev, info_class);
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

void RunRawRenamePump(const std::shared_ptr<RawRenamePumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0u);
  RawReplyBuffer reply_buf;
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->last_status.store(res.status, std::memory_order_release);
      }
      if (res.timed_out) {
        st->last_timed_out.store(true, std::memory_order_release);
      }
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data());
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    if (HandleRawEvent(st.get(), out_buf.data(), res.information, ev,
                       &reply_buf)) {
      in_ptr = reply_buf.data();
      in_size = reply_buf.byte_size;
    }
  }
  if (in_ptr != nullptr) {
    EVENT_INFORMATION *hdr = reply_buf.header();
    hdr->Flags |= DOKAN_EVENT_INFO_NO_PULL;
    EVENT_CONTEXT orphan_out{};
    const bool needs_orphan_buf =
        (hdr->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
        fstest::nt::NtSuccess(hdr->Status);
    const FsctlOutcome trailing = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        needs_orphan_buf ? &orphan_out : nullptr,
        needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, st->timeout_ms);
    st->trailing_status.store(trailing.status, std::memory_order_release);
    st->trailing_timed_out.store(trailing.timed_out, std::memory_order_release);
  }
}

void WaitForRawDispatch(const std::shared_ptr<RawRenamePumpState> &st,
                        const std::wstring &nt_prefix, DWORD timeout_ms) {
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  NTSTATUS last_probe_status = STATUS_UNSUCCESSFUL;
  while (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0 &&
         ::GetTickCount64() < deadline) {
    auto probe = OpenNtObject(nt_prefix + L"rename_probe.bin",
                              FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                              FILE_SYNCHRONOUS_IO_NONALERT);
    last_probe_status = probe.status;
    if (probe.ok()) {
      probe.value->reset();
    }
    if (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0) {
      WaitBoundedMs(10);
    }
  }
  ASSERT_EQ(::WaitForSingleObject(st->dispatch_ready.get(), 0), WAIT_OBJECT_0)
      << "Raw pump did not observe IRP_MJ_CREATE before timeout; last probe="
      << fstest::core::FormatNtStatus(last_probe_status);
}

constexpr std::array<ULONG, 12> kValidExFlagCases = {
    0x00000000UL,
    fstest::nt::kFileRenameReplaceIfExists,
    fstest::nt::kFileRenamePosixSemantics,
    fstest::nt::kFileRenameSuppressPinStateInheritance,
    fstest::nt::kFileRenameSuppressStorageReserveInheritance,
    fstest::nt::kFileRenameNoIncreaseAvailableSpace,
    fstest::nt::kFileRenameNoDecreaseAvailableSpace,
    fstest::nt::kFileRenameIgnoreReadonlyAttribute,
    fstest::nt::kFileRenameForceResizeTargetSr,
    fstest::nt::kFileRenameForceResizeSourceSr,
    fstest::nt::kFileRenameReplaceIfExists |
        fstest::nt::kFileRenameIgnoreReadonlyAttribute |
        fstest::nt::kFileRenameForceResizeSourceSr,
    0x000001FFUL,
};

constexpr std::array<ULONG, 4> kInvalidExFlagCases = {
    0x00000200UL,
    0x00000400UL,
    0x80000000UL,
    fstest::nt::kFileRenameReplaceIfExists |
        fstest::nt::kFileRenameIgnoreReadonlyAttribute | 0x00000400UL |
        0x80000000UL,
};

constexpr std::array<bool, 2> kLegacyReplaceCases = {false, true};

void ExerciseRenameFlagCases(HANDLE handle, RawRenamePumpState *trace_state) {
  auto format_unhandled = [trace_state]() -> std::string {
    if (trace_state == nullptr) {
      return {};
    }
    return "; unhandled=" + FormatUnhandledTrace(trace_state);
  };
  size_t step = 0;
  for (const ULONG flags : kValidExFlagCases) {
    SCOPED_TRACE(testing::Message()
                 << "valid ex flags=0x" << std::hex << flags);
    const std::wstring target = MakeStepName(++step);
    const auto res =
        fstest::core::SetRenameInfoEx(handle, target, nullptr, flags);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status) << format_unhandled();
    EXPECT_EQ(res.information, 0u);
  }
  for (const ULONG flags : kInvalidExFlagCases) {
    SCOPED_TRACE(testing::Message()
                 << "invalid ex flags=0x" << std::hex << flags);
    const std::wstring target = MakeStepName(++step);
    const auto res =
        fstest::core::SetRenameInfoEx(handle, target, nullptr, flags);
    EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(res.status) << format_unhandled();
  }
  for (const bool replace : kLegacyReplaceCases) {
    SCOPED_TRACE(testing::Message()
                 << "legacy replace=" << static_cast<unsigned>(replace));
    const std::wstring target = MakeStepName(++step);
    const auto res = SendLegacyRenameWithDirtyPadding(handle, target, replace);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status) << format_unhandled();
    EXPECT_EQ(res.information, 0u);
  }
}

// 10,000 WCHARs (20,000 bytes; destination "\z..." is 20,002 bytes): fits
// inside EVENT_CONTEXT_MAX_SIZE (32,768) under single-pass sizing (~20,192
// bytes), whereas the prior sizeof(EVENT_CONTEXT) + SetFile.Length + destBytes
// calculation (~40,198 bytes) exceeded EVENT_CONTEXT_MAX_SIZE and failed.
constexpr size_t kLargeSingleCountedLeafChars = 10000u;

void ExerciseRawLargeAndRootRename(HANDLE file_handle,
                                   const std::wstring &nt_prefix,
                                   RawRenamePumpState *st) {
  const std::wstring large_leaf(kLargeSingleCountedLeafChars, L'z');
  const auto large_res =
      fstest::core::SetRenameInfo(file_handle, large_leaf, nullptr, false);
  EXPECT_EQ(large_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(large_res.status)
      << "; unhandled=" << FormatUnhandledTrace(st);
  EXPECT_EQ(large_res.information, 0u);

  // Volume-root rename must fail at kernel dispatch without emitting a rename
  // event to the raw pump (bypassing dokan3.dll's own root check).
  auto root_handle =
      OpenNtObject(nt_prefix, DELETE | SYNCHRONIZE, kShareAll,
                   FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(root_handle.ok())
      << fstest::core::FormatNtStatus(root_handle.status);
  const auto root_res = fstest::core::SetRenameInfo(
      root_handle.value->get(), L"not_root", nullptr, false);
  EXPECT_EQ(root_res.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(root_res.status)
      << "; unhandled=" << FormatUnhandledTrace(st);
}

template <typename Body>
void RunWithRawRenameSession(ULONG64 event_flags,
                             std::shared_ptr<RawRenamePumpState> *state_out,
                             Body &&body) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  auto opened_disk = OpenNtObject(
      KernelDeviceToNtPath(session.info().device_name),
      FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<RawRenamePumpState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->dispatch_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                          /*bInitialState=*/FALSE, nullptr));
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid() && st->dispatch_ready.valid());

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawRenamePump(st); }))
      << fstest::core::FormatWin32Error(pump.last_error());

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  ASSERT_NO_FATAL_FAILURE(WaitForRawDispatch(st, nt_prefix, timeout_ms));

  body(st.get(), nt_prefix);

  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms))
      << fstest::core::FormatWin32Error(pump.last_error());
  EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->last_status.load(std::memory_order_acquire));
  EXPECT_FALSE(st->trailing_timed_out.load(std::memory_order_acquire));
  const NTSTATUS trailing_st =
      st->trailing_status.load(std::memory_order_acquire);
  EXPECT_TRUE(trailing_st == STATUS_SUCCESS ||
              trailing_st == STATUS_NO_SUCH_DEVICE ||
              trailing_st == STATUS_DEVICE_REMOVED)
      << fstest::core::FormatNtStatus(trailing_st);
  ASSERT_TRUE(release_guard.released);
  slot_guard.Disarm();
  *state_out = std::move(st);
}

void VerifyPosixDispositionRejectedOnRawMount(HANDLE file_handle,
                                              RawRenamePumpState *st) {
  const DWORD build = fstest::core::GetOsInfo().build;
  if (build < fstest::core::kBuildWin10_1709) {
    return;
  }
  const size_t before = st->disposition_events.load(std::memory_order_acquire);
  std::vector<ULONG> posix_flags = {
      fstest::nt::kFileDispositionPosixSemantics,
      fstest::nt::kFileDispositionDelete |
          fstest::nt::kFileDispositionPosixSemantics,
  };
  if (build >= fstest::core::kBuildWin10_1809) {
    posix_flags.push_back(fstest::nt::kFileDispositionOnClose |
                          fstest::nt::kFileDispositionPosixSemantics);
    posix_flags.push_back(fstest::nt::kFileDispositionDelete |
                          fstest::nt::kFileDispositionOnClose |
                          fstest::nt::kFileDispositionPosixSemantics);
    posix_flags.push_back(fstest::nt::kFileDispositionDelete |
                          fstest::nt::kFileDispositionForceImageSectionCheck |
                          fstest::nt::kFileDispositionPosixSemantics);
  }
  for (const ULONG flags : posix_flags) {
    SCOPED_TRACE(testing::Message()
                 << "posix disposition flags=0x" << std::hex << flags);
    const auto res = fstest::core::SetDispositionEx(file_handle, flags);
    EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(res.status);
  }
  EXPECT_EQ(st->disposition_events.load(std::memory_order_acquire), before)
      << "FILE_DISPOSITION_POSIX_SEMANTICS reached raw user-mode pump";

  // Confirm non-POSIX FILE_DISPOSITION_DELETE still reaches the pump, then
  // verify FILE_DISPOSITION_POSIX_SEMANTICS stays rejected while DeletePending.
  const auto del_res = fstest::core::SetDispositionEx(
      file_handle, fstest::nt::kFileDispositionDelete);
  EXPECT_EQ(del_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(del_res.status);
  EXPECT_EQ(st->disposition_events.load(std::memory_order_acquire),
            before + 1u);

  const auto after_del = fstest::core::SetDispositionEx(
      file_handle, fstest::nt::kFileDispositionDelete |
                       fstest::nt::kFileDispositionPosixSemantics);
  EXPECT_EQ(after_del.status, STATUS_NOT_SUPPORTED)
      << fstest::core::FormatNtStatus(after_del.status);
  EXPECT_EQ(st->disposition_events.load(std::memory_order_acquire),
            before + 1u);
}

// Verifies on the raw FSCTL_EVENT_PROCESS_N_PULL wire payload that, with
// DOKAN_EVENT_POSIX_UNLINK_RENAME set, dokan3.sys forwards all defined
// FileRenameInformationEx flags (including bits >= 8), rejects undefined flag
// bits at dispatch with STATUS_NOT_SUPPORTED before reaching user mode, copies
// only byte-0 ReplaceIfExists (leaving upper bytes zero even when input padding
// is non-zero) for legacy FileRenameInformation, sizes rename frames in a
// single pass without double-counting SetFile.Length, and rejects volume-root
// renames with STATUS_ACCESS_DENIED before emitting a wire event.
// Each valid rename completes with STATUS_SUCCESS to a fresh target name
// because on observed builds (Windows 10 build 19045 and Windows 11 build
// 26200), Windows retries failing rename IRPs when
// FILE_RENAME_REPLACE_IF_EXISTS is set.
TEST(RenameFlagsSuite, RawWirePreservesExFlagsAndZeroesLegacyUpperBytes) {
  std::shared_ptr<RawRenamePumpState> st;
  ASSERT_NO_FATAL_FAILURE(RunWithRawRenameSession(
      DOKAN_EVENT_POSIX_UNLINK_RENAME, &st,
      [](RawRenamePumpState *pump_st, const std::wstring &nt_prefix) {
        auto handle = OpenNtObject(
            nt_prefix + MakeStepName(0), DELETE | SYNCHRONIZE, kShareAll,
            FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
        ASSERT_TRUE(handle.ok()) << fstest::core::FormatNtStatus(handle.status);

        ExerciseRenameFlagCases(handle.value->get(), pump_st);
        ExerciseRawLargeAndRootRename(handle.value->get(), nt_prefix, pump_st);
      }));

  std::vector<CapturedWireRename> captures;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    captures = st->captures;
  }
  EXPECT_EQ(st->unexpected_rename_events.load(std::memory_order_acquire), 0u)
      << "volume-root rename reached raw user-mode pump";
  ASSERT_EQ(captures.size(),
            kValidExFlagCases.size() + kLegacyReplaceCases.size() + 1u)
      << "unhandled=" << FormatUnhandledTrace(st.get());
  for (size_t i = 0; i < kValidExFlagCases.size(); ++i) {
    EXPECT_FALSE(captures[i].payload_truncated) << "index=" << i;
    EXPECT_EQ(captures[i].info_class, kFileRenameInfoExClass) << "index=" << i;
    EXPECT_EQ(captures[i].flags, kValidExFlagCases[i]) << "index=" << i;
  }
  for (size_t i = 0; i < kLegacyReplaceCases.size(); ++i) {
    const size_t idx = kValidExFlagCases.size() + i;
    EXPECT_FALSE(captures[idx].payload_truncated) << "index=" << idx;
    EXPECT_EQ(captures[idx].info_class, kFileRenameInfoClass)
        << "index=" << idx;
    EXPECT_EQ(captures[idx].replace_if_exists,
              static_cast<BOOLEAN>(kLegacyReplaceCases[i]))
        << "index=" << idx;
    EXPECT_EQ(captures[idx].flags, static_cast<ULONG>(kLegacyReplaceCases[i]))
        << "index=" << idx;
  }
  const CapturedWireRename &large_cap = captures.back();
  constexpr ULONG kExpectedLargeNameBytes =
      static_cast<ULONG>((1u + kLargeSingleCountedLeafChars) * sizeof(WCHAR));
  constexpr ULONG kExpectedLargeBufBytes = static_cast<ULONG>(
      offsetof(DOKAN_RENAME_INFORMATION, FileName) + kExpectedLargeNameBytes);
  EXPECT_FALSE(large_cap.payload_truncated);
  EXPECT_EQ(large_cap.info_class, kFileRenameInfoClass);
  EXPECT_EQ(large_cap.file_name_length, kExpectedLargeNameBytes);
  EXPECT_EQ(large_cap.buffer_length, kExpectedLargeBufBytes);
}

// Verifies DOKAN_EVENT_POSIX_UNLINK_RENAME (bit 13) gates
// FILE_RENAME_POSIX_SEMANTICS in dokan3.sys before root checks and before
// emitting any wire event, while FILE_DISPOSITION_POSIX_SEMANTICS is rejected
// with STATUS_NOT_SUPPORTED without forwarding regardless of bit 13.
TEST(RenameFlagsSuite, RawWireGatesPosixRenameAndRejectsPosixDisposition) {
  constexpr std::array<ULONG, 3> kPosixRenameFlags = {
      fstest::nt::kFileRenamePosixSemantics,
      fstest::nt::kFileRenameReplaceIfExists |
          fstest::nt::kFileRenamePosixSemantics,
      0x000001FFUL,
  };
  constexpr std::array<ULONG, 3> kNonPosixRenameFlags = {
      0x00000000UL,
      fstest::nt::kFileRenameReplaceIfExists,
      fstest::nt::kFileRenameIgnoreReadonlyAttribute,
  };

  {
    SCOPED_TRACE("without_posix_flag");
    std::shared_ptr<RawRenamePumpState> st;
    ASSERT_NO_FATAL_FAILURE(RunWithRawRenameSession(
        /*event_flags=*/0ULL, &st,
        [&](RawRenamePumpState *pump_st, const std::wstring &nt_prefix) {
          auto handle = OpenNtObject(
              nt_prefix + L"gate_src.bin",
              DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
              FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
          ASSERT_TRUE(handle.ok())
              << fstest::core::FormatNtStatus(handle.status);

          size_t step = 0;
          for (const ULONG flags : kPosixRenameFlags) {
            SCOPED_TRACE(testing::Message()
                         << "posix rename flags=0x" << std::hex << flags);
            const auto res = fstest::core::SetRenameInfoEx(
                handle.value->get(), MakeStepName(++step), nullptr, flags);
            EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED)
                << fstest::core::FormatNtStatus(res.status);
          }

          // Rejected in DokanValidateRenameInput before the volume-root
          // STATUS_ACCESS_DENIED check.
          auto root =
              OpenNtObject(nt_prefix, DELETE | SYNCHRONIZE, kShareAll,
                           FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
          ASSERT_TRUE(root.ok()) << fstest::core::FormatNtStatus(root.status);
          const auto root_res = fstest::core::SetRenameInfoEx(
              root.value->get(), L"not_root", nullptr,
              fstest::nt::kFileRenamePosixSemantics);
          EXPECT_EQ(root_res.status, STATUS_NOT_SUPPORTED)
              << fstest::core::FormatNtStatus(root_res.status);

          for (const ULONG flags : kNonPosixRenameFlags) {
            SCOPED_TRACE(testing::Message()
                         << "non-posix rename flags=0x" << std::hex << flags);
            const auto res = fstest::core::SetRenameInfoEx(
                handle.value->get(), MakeStepName(++step), nullptr, flags);
            EXPECT_EQ(res.status, STATUS_SUCCESS)
                << fstest::core::FormatNtStatus(res.status);
          }

          VerifyPosixDispositionRejectedOnRawMount(handle.value->get(),
                                                   pump_st);
        }));

    EXPECT_EQ(st->unexpected_rename_events.load(std::memory_order_acquire), 0u);
    std::lock_guard<std::mutex> lock(st->mu);
    ASSERT_EQ(st->captures.size(), kNonPosixRenameFlags.size());
    for (size_t i = 0; i < kNonPosixRenameFlags.size(); ++i) {
      EXPECT_EQ(st->captures[i].info_class, kFileRenameInfoExClass);
      EXPECT_EQ(st->captures[i].flags, kNonPosixRenameFlags[i]);
    }
  }

  {
    SCOPED_TRACE("with_posix_flag");
    std::shared_ptr<RawRenamePumpState> st;
    ASSERT_NO_FATAL_FAILURE(RunWithRawRenameSession(
        DOKAN_EVENT_POSIX_UNLINK_RENAME, &st,
        [&](RawRenamePumpState *pump_st, const std::wstring &nt_prefix) {
          auto handle = OpenNtObject(
              nt_prefix + L"gate_on.bin",
              DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
              FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
          ASSERT_TRUE(handle.ok())
              << fstest::core::FormatNtStatus(handle.status);

          size_t step = 0;
          for (const ULONG flags : kPosixRenameFlags) {
            SCOPED_TRACE(testing::Message()
                         << "posix rename flags=0x" << std::hex << flags);
            const auto res = fstest::core::SetRenameInfoEx(
                handle.value->get(), MakeStepName(++step), nullptr, flags);
            EXPECT_EQ(res.status, STATUS_SUCCESS)
                << fstest::core::FormatNtStatus(res.status);
          }

          VerifyPosixDispositionRejectedOnRawMount(handle.value->get(),
                                                   pump_st);
        }));

    EXPECT_EQ(st->unexpected_rename_events.load(std::memory_order_acquire), 0u);
    std::lock_guard<std::mutex> lock(st->mu);
    ASSERT_EQ(st->captures.size(), kPosixRenameFlags.size());
    for (size_t i = 0; i < kPosixRenameFlags.size(); ++i) {
      EXPECT_EQ(st->captures[i].info_class, kFileRenameInfoExClass);
      EXPECT_EQ(st->captures[i].flags, kPosixRenameFlags[i]);
    }
  }
}

// Verifies end-to-end delivery through dokan3.sys and dokan3.dll into
// DOKAN_OPERATIONS::MoveFile for both FileRenameInformationEx and legacy
// FileRenameInformation, while undefined FileRenameInformationEx flags fail
// STATUS_NOT_SUPPORTED at kernel dispatch without invoking MoveFile.
TEST(RenameFlagsSuite, MoveFileReceivesExFlagsAndLegacyReplaceFlag) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenameFlagsVol");
  fs->SeedFile(L"\\" + MakeStepName(0), {'a', 'b', 'c'});

  struct CaptureState {
    std::mutex mu;
    std::vector<ULONG> flags;
  };
  auto captured = std::make_shared<CaptureState>();
  fs->SetHook(FsOp::kMoveFile, [captured](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path.starts_with(L"\\STEP_")) {
      std::lock_guard<std::mutex> lock(captured->mu);
      captured->flags.push_back(ctx.rename_flags);
    }
    return false;
  });

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    fstest::core::UniqueHandle handle(::CreateFileW(
        mount.Path(MakeStepName(0)).c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(handle.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    ExerciseRenameFlagCases(handle.get(), nullptr);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  std::vector<ULONG> observed;
  {
    std::lock_guard<std::mutex> lock(captured->mu);
    observed = captured->flags;
  }
  std::vector<ULONG> expected(kValidExFlagCases.begin(),
                              kValidExFlagCases.end());
  for (const bool replace : kLegacyReplaceCases) {
    expected.push_back(replace ? fstest::nt::kFileRenameReplaceIfExists : 0UL);
  }
  EXPECT_EQ(observed, expected);
}

std::wstring GetHostTempDirectory() {
  std::wstring buf(MAX_PATH + 1u, L'\0');
  for (;;) {
    const DWORD n = ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
    if (n == 0u) {
      return {};
    }
    if (n < buf.size()) {
      buf.resize(n);
      return buf;
    }
    buf.resize(static_cast<size_t>(n) + 1u);
  }
}

// Verifies cross-filesystem FILE_RENAME_INFORMATION.RootDirectory handling:
// (1) as an I/O-manager precondition, a plain NTFS directory handle as
// RootDirectory fails with STATUS_NOT_SAME_DEVICE (rejected by the I/O manager
// before IRP_MJ_SET_INFORMATION reaches DokanDispatchSetInformation; the
// driver's own DokanIsTargetFileObjectOnVolume check is defense-in-depth for
// kernel-built IRPs), and (2) an NTFS directory handle containing an NTFS
// junction reparsing onto the Dokan mount reaches DokanDispatchSetInformation
// with a foreign RootDirectory handle and succeeds by resolving
// targetFileObject's Dokan parent FCB without calling ObReferenceObjectByHandle
// or touching the NTFS RootDirectory handle's FsContext2.
TEST(RenameFlagsSuite, CrossFsRootDirectoryHandleAndJunctionTargetSafe) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"CrossFsRenameVol");
  fs->SeedDirectory(L"\\src_dir");
  fs->SeedDirectory(L"\\junc_dst");
  fs->SeedFile(L"\\src_dir\\item.txt", {'j', 'u', 'n', 'c'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring host_temp_root = GetHostTempDirectory();
  ASSERT_FALSE(host_temp_root.empty());
  auto host_temp =
      fstest::core::ScopedTempDir::Create(host_temp_root, L"dokan_xfs_ren");
  ASSERT_TRUE(host_temp.ok())
      << fstest::core::FormatWin32Error(host_temp.error);

  const std::wstring ntfs_junc = host_temp.value->ChildPath(L"to_dokan");
  auto junc_res =
      fstest::core::CreateDirectoryJunction(ntfs_junc, mount.Path(L"junc_dst"));
  ASSERT_TRUE(junc_res.ok()) << fstest::core::FormatWin32Error(junc_res.error);

  struct JunctionGuard {
    std::wstring path;
    ~JunctionGuard() {
      if (!path.empty()) {
        ::RemoveDirectoryW(path.c_str());
      }
    }
  } junc_guard{ntfs_junc};

  fstest::core::UniqueHandle h_ntfs_dir(::CreateFileW(
      host_temp.value->Path().c_str(),
      FILE_LIST_DIRECTORY | FILE_TRAVERSE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(h_ntfs_dir.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  {
    fstest::core::UniqueHandle h_src(::CreateFileW(
        mount.Path(L"src_dir\\item.txt").c_str(), DELETE | SYNCHRONIZE,
        kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h_src.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    // 1. I/O-manager precondition: direct target on an NTFS RootDirectory fails
    // STATUS_NOT_SAME_DEVICE before entering DokanDispatchSetInformation.
    const auto cross_res = fstest::core::SetRenameInfo(
        h_src.get(), L"cross_fs_target.txt", h_ntfs_dir.get(),
        /*replace_if_exists=*/false);
    EXPECT_EQ(cross_res.status, STATUS_NOT_SAME_DEVICE)
        << fstest::core::FormatNtStatus(cross_res.status);

    // 2. Relative path through an NTFS junction reparsing onto Dokan passes an
    // NTFS RootDirectory handle alongside a Dokan targetFileObject.
    const auto junc_ren = fstest::core::SetRenameInfo(
        h_src.get(), L"to_dokan\\moved_via_junc.txt", h_ntfs_dir.get(),
        /*replace_if_exists=*/false);
    EXPECT_EQ(junc_ren.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(junc_ren.status);
  }

  h_ntfs_dir.reset();
  ::RemoveDirectoryW(ntfs_junc.c_str());
  junc_guard.path.clear();

  std::vector<uint8_t> moved_bytes;
  EXPECT_FALSE(fs->ReadNodeBytes(L"\\src_dir\\item.txt", &moved_bytes));
  ASSERT_TRUE(
      fs->ReadNodeBytes(L"\\junc_dst\\moved_via_junc.txt", &moved_bytes));
  EXPECT_EQ(moved_bytes, (std::vector<uint8_t>{'j', 'u', 'n', 'c'}));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  std::string cleanup_err;
  EXPECT_TRUE(host_temp.value->Cleanup(&cleanup_err)) << cleanup_err;
}

struct BidirRenameStressState {
  // Owned inside the shared state so a worker abandoned by ScopedWorker on
  // teardown timeout can never wait on or signal a closed stack handle.
  fstest::core::UniqueHandle all_ready;
  fstest::core::UniqueHandle start;
  fstest::core::UniqueHandle touch_a_active;
  fstest::core::UniqueHandle touch_b_active;
  size_t expected_workers = 0;
  std::atomic<size_t> ready_workers{0};
  std::atomic<bool> stop{false};
  std::atomic<size_t> touch_a_ok{0};
  std::atomic<size_t> touch_b_ok{0};
  std::atomic<size_t> dir_a_hooks{0};
  std::atomic<size_t> dir_b_hooks{0};
  std::atomic<size_t> errors{0};
  std::mutex mu;
  std::string first_error;

  bool InitEvents(size_t worker_count) {
    expected_workers = worker_count;
    all_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    start.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    touch_a_active.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    touch_b_active.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return all_ready.valid() && start.valid() && touch_a_active.valid() &&
           touch_b_active.valid();
  }

  void MarkReady() {
    if (ready_workers.fetch_add(1u, std::memory_order_acq_rel) + 1u ==
            expected_workers &&
        all_ready.valid()) {
      ::SetEvent(all_ready.get());
    }
  }

  void SignalStop() {
    stop.store(true, std::memory_order_release);
    if (all_ready.valid()) {
      ::SetEvent(all_ready.get());
    }
    if (start.valid()) {
      ::SetEvent(start.get());
    }
    if (touch_a_active.valid()) {
      ::SetEvent(touch_a_active.get());
    }
    if (touch_b_active.valid()) {
      ::SetEvent(touch_b_active.get());
    }
  }

  void RecordError(const std::string &msg) {
    if (errors.fetch_add(1u, std::memory_order_acq_rel) == 0u) {
      std::lock_guard<std::mutex> lock(mu);
      first_error = msg;
    }
  }

  std::string FirstError() {
    std::lock_guard<std::mutex> lock(mu);
    return first_error;
  }
};

bool WaitForBothTouchUpdates(const BidirRenameStressState &shared,
                             DWORD timeout_ms) {
  return ::WaitForSingleObject(shared.touch_a_active.get(), timeout_ms) ==
             WAIT_OBJECT_0 &&
         ::WaitForSingleObject(shared.touch_b_active.get(), timeout_ms) ==
             WAIT_OBJECT_0;
}

void RunBidirDirRenameWorker(
    const std::shared_ptr<BidirRenameStressState> &shared,
    const std::wstring &src_dir_path, const std::wstring &dst_dir_path,
    const std::wstring &probe_name, size_t iterations, DWORD timeout_ms) {
  fstest::core::UniqueHandle h_src(::CreateFileW(
      src_dir_path.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  fstest::core::UniqueHandle h_dst(::CreateFileW(
      dst_dir_path.c_str(),
      FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY |
          FILE_TRAVERSE | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  if (!h_src.valid() || !h_dst.valid()) {
    shared->RecordError("open dir handles failed: " +
                        fstest::core::FormatWin32Error(::GetLastError()));
    shared->MarkReady();
    return;
  }
  shared->MarkReady();
  if (::WaitForSingleObject(shared->start.get(), timeout_ms) != WAIT_OBJECT_0) {
    shared->RecordError("rename worker start event wait failed");
    return;
  }
  for (size_t iter = 0; iter < iterations; ++iter) {
    if (shared->stop.load(std::memory_order_acquire)) {
      return;
    }
    // Wait at the midpoint until both touch workers have completed at least one
    // SetFileTime after start, ensuring both touch workers make progress before
    // the second half of renames even on constrained vCPU counts.
    if (iter == iterations / 2u &&
        !WaitForBothTouchUpdates(*shared, timeout_ms)) {
      shared->RecordError("touch workers did not report active updates");
      return;
    }
    if (shared->stop.load(std::memory_order_acquire)) {
      return;
    }
    const auto res = fstest::core::SetRenameInfo(
        h_src.get(), probe_name, h_dst.get(), /*replace_if_exists=*/false);
    if (res.status != STATUS_OBJECT_NAME_COLLISION) {
      shared->RecordError("cyclic dir rename unexpected status at iter " +
                          std::to_string(iter) + ": " +
                          fstest::core::FormatNtStatus(res.status));
      return;
    }
  }
}

void RunBidirTouchWorker(const std::shared_ptr<BidirRenameStressState> &shared,
                         const std::wstring &dir_path, bool is_dir_a,
                         DWORD timeout_ms) {
  HANDLE active_ev =
      is_dir_a ? shared->touch_a_active.get() : shared->touch_b_active.get();
  std::atomic<size_t> &ok_count =
      is_dir_a ? shared->touch_a_ok : shared->touch_b_ok;
  struct ActiveSignalGuard {
    HANDLE ev;
    ~ActiveSignalGuard() {
      if (ev != nullptr) {
        ::SetEvent(ev);
      }
    }
  } signal_guard{active_ev};

  fstest::core::UniqueHandle h_dir(::CreateFileW(
      dir_path.c_str(), FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  if (!h_dir.valid()) {
    shared->RecordError("touch open dir failed: " +
                        fstest::core::FormatWin32Error(::GetLastError()));
    shared->MarkReady();
    return;
  }
  shared->MarkReady();
  if (::WaitForSingleObject(shared->start.get(), timeout_ms) != WAIT_OBJECT_0) {
    shared->RecordError("touch worker start event wait failed");
    return;
  }
  FILETIME ft{};
  ::GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER ticks{};
  ticks.LowPart = ft.dwLowDateTime;
  ticks.HighPart = ft.dwHighDateTime;
  while (!shared->stop.load(std::memory_order_acquire)) {
    ticks.QuadPart += 10000ULL;
    ft.dwLowDateTime = ticks.LowPart;
    ft.dwHighDateTime = ticks.HighPart;
    if (!::SetFileTime(h_dir.get(), nullptr, nullptr, &ft)) {
      shared->RecordError("SetFileTime failed: " +
                          fstest::core::FormatWin32Error(::GetLastError()));
      return;
    }
    if (ok_count.fetch_add(1u, std::memory_order_acq_rel) == 0u) {
      ::SetEvent(active_ev);
    }
  }
}

// Verifies concurrent reciprocal RootDirectory-relative directory renames
// (dir_a with RootDirectory=dir_b vs. dir_b with RootDirectory=dir_a) paired
// with two independent SetFileTime workers (supplying concurrent exclusive
// DokanFCBLockRW waiters on both dir_a and dir_b at completion) complete
// without an AB-BA dual-FCB lock deadlock. A MoveFile hook fails each rename
// with STATUS_OBJECT_NAME_COLLISION so both empty directories stay in place
// across iterations while exercising full kernel rename dispatch. Skipped below
// build 26100 (Win11 24H2 / Server 2025) because on earlier builds (observed
// through Server 2022 build 20348) SL_OPEN_TARGET_DIRECTORY conflicts with an
// existing DELETE handle on the target parent directory and fails with
// STATUS_SHARING_VIOLATION before reaching IRP_MJ_SET_INFORMATION.
TEST(RenameFlagsSuite, ConcurrentBidirectionalRelativeRenamesNoDeadlock) {
  const auto &os = fstest::core::GetOsInfo();
  if (!os.version_probe_error.empty()) {
    RecordFatalSetupFailure();
    FAIL() << "Failed to query OS build: " << os.version_probe_error;
  }
  if (os.build < fstest::core::kBuildWin11_24H2) {
    GTEST_SKIP()
        << "Requires build >= 26100 (current " << os.version_string
        << "): earlier builds' SL_OPEN_TARGET_DIRECTORY conflicts with an "
           "existing DELETE handle on the target parent directory "
           "(STATUS_SHARING_VIOLATION before IRP_MJ_SET_INFORMATION)";
  }

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"BidirRenameVol");
  fs->SeedDirectory(L"\\dir_a");
  fs->SeedDirectory(L"\\dir_b");

  constexpr size_t kMoveWorkers = 4u;
  constexpr size_t kTouchWorkers = 2u;
  constexpr size_t kIterations = 80u;

  auto shared = std::make_shared<BidirRenameStressState>();
  ASSERT_TRUE(shared->InitEvents(kMoveWorkers + kTouchWorkers));

  fs->SetHook(FsOp::kMoveFile,
              [shared](const OpContext &ctx, NTSTATUS *status_out) {
                if (ctx.normalized_path == L"\\DIR_A") {
                  shared->dir_a_hooks.fetch_add(1u, std::memory_order_acq_rel);
                  *status_out = STATUS_OBJECT_NAME_COLLISION;
                  return true;
                }
                if (ctx.normalized_path == L"\\DIR_B") {
                  shared->dir_b_hooks.fetch_add(1u, std::memory_order_acq_rel);
                  *status_out = STATUS_OBJECT_NAME_COLLISION;
                  return true;
                }
                return false;
              });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dir_a_path = mount.Path(L"dir_a");
  const std::wstring dir_b_path = mount.Path(L"dir_b");

  std::array<ScopedWorker, kMoveWorkers> move_workers{
      ScopedWorker(timeout_ms), ScopedWorker(timeout_ms),
      ScopedWorker(timeout_ms), ScopedWorker(timeout_ms)};
  std::array<ScopedWorker, kTouchWorkers> touch_workers{
      ScopedWorker(timeout_ms), ScopedWorker(timeout_ms)};

  // Declared after the ScopedWorkers so early ASSERT unwinds unblock parked
  // workers and stop touch workers before ~ScopedWorker() joins them.
  struct BidirStopGuard {
    std::shared_ptr<BidirRenameStressState> state;
    ~BidirStopGuard() { state->SignalStop(); }
  } stop_guard{shared};

  for (size_t idx = 0; idx < kMoveWorkers; ++idx) {
    const bool a_to_b = (idx % 2u == 0u);
    const std::wstring src = a_to_b ? dir_a_path : dir_b_path;
    const std::wstring dst = a_to_b ? dir_b_path : dir_a_path;
    const std::wstring probe = L"probe_" + std::to_wstring(idx);
    ASSERT_TRUE(move_workers[idx].Start([shared, src, dst, probe, timeout_ms] {
      RunBidirDirRenameWorker(shared, src, dst, probe, kIterations, timeout_ms);
    })) << fstest::core::FormatWin32Error(move_workers[idx].last_error());
  }

  ASSERT_TRUE(touch_workers[0].Start([shared, dir_a_path, timeout_ms] {
    RunBidirTouchWorker(shared, dir_a_path, /*is_dir_a=*/true, timeout_ms);
  })) << fstest::core::FormatWin32Error(touch_workers[0].last_error());
  ASSERT_TRUE(touch_workers[1].Start([shared, dir_b_path, timeout_ms] {
    RunBidirTouchWorker(shared, dir_b_path, /*is_dir_a=*/false, timeout_ms);
  })) << fstest::core::FormatWin32Error(touch_workers[1].last_error());

  ASSERT_EQ(::WaitForSingleObject(shared->all_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_EQ(shared->errors.load(std::memory_order_acquire), 0u)
      << shared->FirstError();
  ASSERT_TRUE(::SetEvent(shared->start.get()));

  for (size_t idx = 0; idx < kMoveWorkers; ++idx) {
    ASSERT_TRUE(move_workers[idx].Join(timeout_ms))
        << "move worker " << idx << " timed out (possible dual-FCB deadlock)";
  }
  shared->stop.store(true, std::memory_order_release);
  for (size_t idx = 0; idx < kTouchWorkers; ++idx) {
    ASSERT_TRUE(touch_workers[idx].Join(timeout_ms))
        << "touch worker " << idx << " timed out";
  }

  EXPECT_EQ(shared->errors.load(std::memory_order_acquire), 0u)
      << shared->FirstError();
  constexpr size_t kMinHooksPerDir = (kMoveWorkers / 2u) * kIterations;
  EXPECT_GE(shared->dir_a_hooks.load(std::memory_order_acquire),
            kMinHooksPerDir);
  EXPECT_GE(shared->dir_b_hooks.load(std::memory_order_acquire),
            kMinHooksPerDir);
  EXPECT_GE(shared->touch_a_ok.load(std::memory_order_acquire), 1u);
  EXPECT_GE(shared->touch_b_ok.load(std::memory_order_acquire), 1u);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies rename dispatch logging with DOKAN_OPTION_DISPATCH_DRIVER_LOGS
// formats UNICODE_STRING arguments safely via %wZ (exercising simple,
// qualified, RootDirectory-relative, and >128-WCHAR heap-snapshot paths).
TEST(RenameFlagsSuite, RenameWithDriverLogEnabledFormatsSafely) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenameLogVol");
  fs->SeedDirectory(L"\\dest_dir");
  const std::wstring long_dir =
      L"\\" + std::wstring(100u, L'p') + L"\\" + std::wstring(100u, L'q');
  fs->SeedDirectory(L"\\" + std::wstring(100u, L'p'));
  fs->SeedDirectory(long_dir);
  fs->SeedFile(L"\\log_src.dat", {'l', 'o', 'g'});

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_DISPATCH_DRIVER_LOGS | DOKAN_OPTION_DEBUG;

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring nt_root =
      L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":";

  // 1. Simple same-directory rename.
  {
    fstest::core::UniqueHandle h(::CreateFileW(
        mount.Path(L"log_src.dat").c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    const auto res =
        fstest::core::SetRenameInfo(h.get(), L"log_simple.dat", nullptr, false);
    ASSERT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
  }

  // 2. Qualified NT path rename.
  {
    fstest::core::UniqueHandle h(::CreateFileW(
        mount.Path(L"log_simple.dat").c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    const auto res = fstest::core::SetRenameInfo(
        h.get(), nt_root + L"\\dest_dir\\log_qual.dat", nullptr, false);
    ASSERT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
  }

  // 3. RootDirectory-relative rename into a >128-WCHAR parent (exercises
  // heap-backed parent snapshot + %wZ logging).
  {
    auto h_long_dir = fstest::core::NtCreateFilePath(
        nt_root + long_dir,
        FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_TRAVERSE | SYNCHRONIZE,
        FILE_ATTRIBUTE_DIRECTORY, kShareAll, fstest::nt::kFileOpen,
        fstest::nt::kFileDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert);
    ASSERT_EQ(h_long_dir.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(h_long_dir.status);

    fstest::core::UniqueHandle h(::CreateFileW(
        mount.Path(L"dest_dir\\log_qual.dat").c_str(), DELETE | SYNCHRONIZE,
        kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    const auto res = fstest::core::SetRenameInfo(
        h.get(), L"log_long.dat", h_long_dir.value->get(), false);
    ASSERT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
  }

  std::vector<uint8_t> data;
  ASSERT_TRUE(fs->ReadNodeBytes(long_dir + L"\\log_long.dat", &data));
  EXPECT_EQ(data, (std::vector<uint8_t>{'l', 'o', 'g'}));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies externally observable rejection of oversized SetInformation inputs
// (> EVENT_CONTEXT_MAX_SIZE) for both non-rename and rename classes: each call
// fails with STATUS_INVALID_PARAMETER, increments LargeIRPRegistrationCanceled,
// and does not invoke user-mode callbacks. Also verifies end-to-end volume-root
// rename rejection (STATUS_ACCESS_DENIED without invoking MoveFile);
// kernel-dispatch-level root rejection (bypassing dokan3.dll) and
// single-counted rename frame sizing are verified on the raw wire in
// RawWirePreservesExFlagsAndZeroesLegacyUpperBytes.
TEST(RenameFlagsSuite, OversizedSetInformationAndVolumeRootRenameRejected) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"OversizeSetInfoVol");
  fs->SeedFile(L"\\target.dat", {'o', 'k'});

  struct CallbackCounts {
    std::atomic<size_t> basic_calls{0};
    std::atomic<size_t> move_calls{0};
  };
  auto counts = std::make_shared<CallbackCounts>();
  fs->SetHook(FsOp::kSetBasicInfo, [counts](const OpContext &, NTSTATUS *) {
    counts->basic_calls.fetch_add(1u, std::memory_order_acq_rel);
    return false;
  });
  fs->SetHook(FsOp::kMoveFile, [counts](const OpContext &, NTSTATUS *) {
    counts->move_calls.fetch_add(1u, std::memory_order_acq_rel);
    return false;
  });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring kernel_device;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &kernel_device, &error))
      << error;
  VolumeMetricsSnapshot before{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(kernel_device, &before, timeout_ms, &error))
      << error;

  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtSetInformationFile, nullptr);

  {
    fstest::core::UniqueHandle h(
        ::CreateFileW(mount.Path(L"target.dat").c_str(),
                      FILE_WRITE_ATTRIBUTES | DELETE | SYNCHRONIZE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

    // 1. Oversized non-rename SetInformation (> EVENT_CONTEXT_MAX_SIZE).
    std::vector<uint8_t> huge_basic(EVENT_CONTEXT_MAX_SIZE + 4096u, 0u);
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS basic_st = ntdll.NtSetInformationFile(
        h.get(), &iosb, huge_basic.data(),
        static_cast<ULONG>(huge_basic.size()),
        fstest::nt::FileInfoClass::FileBasicInformation);
    EXPECT_EQ(basic_st, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(basic_st);
    VolumeMetricsSnapshot after_basic{};
    ASSERT_TRUE(
        QueryVolumeMetricsRaw(kernel_device, &after_basic, timeout_ms, &error))
        << error;
    EXPECT_GE(after_basic.large_irp_canceled, before.large_irp_canceled + 1u);

    // 2. Oversized simple rename whose frame exceeds EVENT_CONTEXT_MAX_SIZE by
    // one WCHAR once sizeof(EVENT_CONTEXT), the DOKAN_RENAME_INFORMATION
    // header, the leading '\', and the trailing NUL are counted (matching
    // DokanCoreCalcRenameEventLength; leaf stays <= 65534 max UNICODE_STRING).
    constexpr size_t kRenameOverheadBytes =
        sizeof(EVENT_CONTEXT) + offsetof(DOKAN_RENAME_INFORMATION, FileName) +
        2u * sizeof(WCHAR);
    constexpr size_t kOversizedLeafChars =
        (EVENT_CONTEXT_MAX_SIZE - kRenameOverheadBytes) / sizeof(WCHAR) + 1u;
    const std::wstring huge_leaf(kOversizedLeafChars, L'z');
    const auto ren_st =
        fstest::core::SetRenameInfo(h.get(), huge_leaf, nullptr, false);
    EXPECT_EQ(ren_st.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(ren_st.status);
    VolumeMetricsSnapshot after_rename{};
    ASSERT_TRUE(
        QueryVolumeMetricsRaw(kernel_device, &after_rename, timeout_ms, &error))
        << error;
    EXPECT_GE(after_rename.large_irp_canceled,
              after_basic.large_irp_canceled + 1u);
  }

  // 3. Volume-root rename source rejected with STATUS_ACCESS_DENIED.
  {
    fstest::core::UniqueHandle h_root(::CreateFileW(
        mount.mount_point().c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(h_root.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    const auto root_ren =
        fstest::core::SetRenameInfo(h_root.get(), L"not_root", nullptr, false);
    EXPECT_EQ(root_ren.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(root_ren.status);
  }

  EXPECT_EQ(counts->basic_calls.load(std::memory_order_acquire), 0u);
  EXPECT_EQ(counts->move_calls.load(std::memory_order_acquire), 0u);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr DWORD kSectionPageSize = 4096u;
constexpr DWORD kMaxDriverIrpTimeoutMs = 300000u;
constexpr DWORD kRenameNotifyBufSize = 4096u;

MountConfig MakeLongRenameIrpTimeoutConfig(DWORD wait_ms) noexcept {
  MountConfig cfg;
  const uint64_t scaled = static_cast<uint64_t>(wait_ms) * 3u;
  cfg.timeout_ms = static_cast<ULONG>(
      (std::min)(scaled, static_cast<uint64_t>(kMaxDriverIrpTimeoutMs)));
  return cfg;
}

MountConfig MakePosixRenameConfig(ULONG64 extra_options = 0ULL) noexcept {
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME | extra_options;
  return cfg;
}

MountConfig MakePosixLongRenameIrpTimeoutConfig(
    DWORD wait_ms, ULONG64 extra_options = 0ULL) noexcept {
  MountConfig cfg = MakeLongRenameIrpTimeoutConfig(wait_ms);
  cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME | extra_options;
  return cfg;
}

bool AllViewBytesEqual(const void *ptr, size_t len, uint8_t expected) noexcept {
  const auto *bytes = static_cast<const volatile uint8_t *>(ptr);
  for (size_t i = 0; i < len; ++i) {
    if (bytes[i] != expected) {
      return false;
    }
  }
  return len > 0u;
}

fstest::core::NtResult<void> SendRenameWithSeededIosb(
    HANDLE handle, fstest::nt::FileInfoClass info_class,
    std::wstring_view target_name, ULONG_PTR iosb_seed) {
  fstest::core::NtResult<void> result{};
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtSetInformationFile == nullptr) {
    result.status = STATUS_NOT_IMPLEMENTED;
    return result;
  }
  constexpr size_t kHeaderOffset =
      offsetof(fstest::nt::FileRenameInfo, file_name);
  const size_t name_bytes = target_name.size() * sizeof(wchar_t);
  const size_t total_size = (std::max)(sizeof(fstest::nt::FileRenameInfo),
                                       kHeaderOffset + name_bytes);
  const size_t word_count =
      (total_size + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> storage(word_count, 0u);
  auto *bytes = reinterpret_cast<uint8_t *>(storage.data());
  auto *info = reinterpret_cast<fstest::nt::FileRenameInfo *>(bytes);
  info->file_name_length = static_cast<ULONG>(name_bytes);
  if (name_bytes > 0u) {
    std::memcpy(bytes + kHeaderOffset, target_name.data(), name_bytes);
  }
  fstest::nt::IoStatusBlock iosb{};
  iosb.information = iosb_seed;
  result.status = ntdll.NtSetInformationFile(
      handle, &iosb, bytes, static_cast<ULONG>(total_size), info_class);
  result.information = iosb.information;
  return result;
}

void ExpectHandleFileName(HANDLE handle, std::wstring_view expected) {
  const auto queried = fstest::core::QueryFileNameInfo(handle);
  ASSERT_EQ(queried.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(queried.status);
  ASSERT_TRUE(queried.value.has_value());
  EXPECT_EQ(*queried.value, expected);
}

void ExerciseRawStagedRenameReplies(HANDLE handle, RawRenamePumpState *st) {
  // 1. Spoofed echoed filename on FileRenameInformation is ignored and
  // IoStatus.Information is overwritten with 0.
  st->rename_reply_mode.store(RawRenameReplyMode::kSpoofed,
                              std::memory_order_release);
  const auto r1 = SendRenameWithSeededIosb(
      handle, fstest::nt::FileInfoClass::FileRenameInformation, L"staged_1.bin",
      0x1234u);
  EXPECT_EQ(r1.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(r1.status);
  EXPECT_EQ(r1.information, 0u);
  ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(handle, L"\\staged_1.bin"));

  // 2. Empty reply payload (BufferLength == 0) on FileRenameInformationEx
  // succeeds using the dispatch-staged buffer and zeroes IoStatus.Information.
  st->rename_reply_mode.store(RawRenameReplyMode::kEmpty,
                              std::memory_order_release);
  const auto r2 = SendRenameWithSeededIosb(
      handle, fstest::nt::FileInfoClass::FileRenameInformationEx,
      L"staged_2.bin", 0x5678u);
  EXPECT_EQ(r2.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(r2.status);
  EXPECT_EQ(r2.information, 0u);
  ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(handle, L"\\staged_2.bin"));

  // 3. Trailing :$DATA is trimmed in the staged FCB key while remaining
  // untrimmed on the outbound wire event, even with a spoofed reply payload.
  st->rename_reply_mode.store(RawRenameReplyMode::kSpoofed,
                              std::memory_order_release);
  const auto r3 = SendRenameWithSeededIosb(
      handle, fstest::nt::FileInfoClass::FileRenameInformation, L":ads:$DATA",
      0x9ABCu);
  EXPECT_EQ(r3.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(r3.status);
  EXPECT_EQ(r3.information, 0u);
  ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(handle, L"\\staged_2.bin:ads"));

  // 4. Failed rename reply with non-zero BufferLength leaves FCB name intact
  // and frees the staged rename context.
  st->rename_reply_mode.store(RawRenameReplyMode::kFailAccessDenied,
                              std::memory_order_release);
  const auto r4 = SendRenameWithSeededIosb(
      handle, fstest::nt::FileInfoClass::FileRenameInformation, L":rejected",
      0xCDEu);
  EXPECT_EQ(r4.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(r4.status);
  ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(handle, L"\\staged_2.bin:ads"));

  // 5. Non-zero NT_SUCCESS reply (STATUS_REPARSE, BufferLength == 0, matching
  // dokan/setfile.c when MoveFile returns != STATUS_SUCCESS) is normalized to
  // STATUS_INVALID_PARAMETER without renaming the FCB, and frees the staged
  // rename context.
  st->rename_reply_mode.store(RawRenameReplyMode::kNonZeroSuccess,
                              std::memory_order_release);
  const auto r5 = SendRenameWithSeededIosb(
      handle, fstest::nt::FileInfoClass::FileRenameInformation, L":reparse",
      0xDEFu);
  EXPECT_EQ(r5.status, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(r5.status);
  ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(handle, L"\\staged_2.bin:ads"));

  // 6. Non-rename SetInformation also zeroes IoStatus.Information regardless of
  // EventInfo->BufferLength.
  ASSERT_NE(fstest::core::Ntdll().NtSetInformationFile, nullptr);
  st->reply_basic_with_payload.store(true, std::memory_order_release);
  fstest::nt::FileBasicInfo basic{};
  fstest::nt::IoStatusBlock basic_iosb{};
  basic_iosb.information = 0xBEEFu;
  const NTSTATUS basic_st = fstest::core::Ntdll().NtSetInformationFile(
      handle, &basic_iosb, &basic, static_cast<ULONG>(sizeof(basic)),
      fstest::nt::FileInfoClass::FileBasicInformation);
  EXPECT_EQ(basic_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(basic_st);
  EXPECT_EQ(basic_iosb.information, 0u);
}

FsctlOutcome SendRawRenameStdInfoReply(HANDLE disk,
                                       const RawRenameHeldEvent &ev,
                                       LONGLONG eof, DWORD timeout_ms) {
  fstest::nt::FileStandardInfo info{};
  info.allocation_size.QuadPart = eof;
  info.end_of_file.QuadPart = eof;
  info.number_of_links = 1;
  RawReplyBuffer buf;
  EVENT_INFORMATION *reply =
      buf.Reset(ev.serial, /*context=*/0u, static_cast<ULONG>(sizeof(info)));
  std::memcpy(buf.payload(), &info, sizeof(info));
  reply->Status = STATUS_SUCCESS;
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, buf.data(),
                          buf.byte_size, nullptr, 0, timeout_ms);
}

struct ContendedRenameUnwindGuard {
  std::shared_ptr<RawRenamePumpState> st;
  HANDLE reply_disk = INVALID_HANDLE_VALUE;
  DWORD timeout_ms = 0;
  RawRenameHeldEvent std_info{};
  RawRenameHeldEvent rename{};

  ~ContendedRenameUnwindGuard() {
    RawRenameHeldEvent extra_std{};
    RawRenameHeldEvent extra_ren{};
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->hold_dst_std_info = false;
      st->hold_next_rename = false;
      st->rename_setfile_override = {};
      st->dst_std_info_eof = 0;
      extra_std = st->held_std_info;
      st->held_std_info = {};
      extra_ren = st->held_rename;
      st->held_rename = {};
    }
    if (std_info.valid) {
      static_cast<void>(
          SendRawRenameStdInfoReply(reply_disk, std_info, 0, timeout_ms));
    }
    if (extra_std.valid) {
      static_cast<void>(
          SendRawRenameStdInfoReply(reply_disk, extra_std, 0, timeout_ms));
    }
    for (const RawRenameHeldEvent &ev : {rename, extra_ren}) {
      if (!ev.valid) {
        continue;
      }
      EVENT_INFORMATION cancel{};
      cancel.Length = DOKAN_EVENT_INFO_HEADER_SIZE;
      cancel.SerialNumber = ev.serial;
      cancel.Status = STATUS_CANCELLED;
      static_cast<void>(SendFsctlBounded(reply_disk, FSCTL_EVENT_PROCESS_N_PULL,
                                         &cancel, DOKAN_EVENT_INFO_HEADER_SIZE,
                                         nullptr, 0, timeout_ms));
    }
  }
};

bool WaitForLockedDstStdInfo(
    const std::shared_ptr<RawRenamePumpState> &st, HANDLE reply_disk,
    const std::shared_ptr<fstest::core::UniqueHandle> &probe_h, HANDLE map_done,
    DWORD timeout_ms, ContendedRenameUnwindGuard *guard,
    ScopedWorker *probe_worker,
    std::shared_ptr<fstest::core::UniqueHandle> *probe_done_out) {
  for (int attempt = 0; attempt < 6; ++attempt) {
    HANDLE waits[2] = {st->std_info_held.get(), map_done};
    if (::WaitForMultipleObjects(2u, waits, FALSE, timeout_ms) !=
        WAIT_OBJECT_0) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      guard->std_info = st->held_std_info;
      st->held_std_info = {};
    }
    if (!guard->std_info.valid) {
      return false;
    }
    auto probe_started = std::make_shared<fstest::core::UniqueHandle>(
        ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    auto probe_done = std::make_shared<fstest::core::UniqueHandle>(
        ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!probe_started->valid() || !probe_done->valid()) {
      return false;
    }
    if (!probe_worker->Start([probe_h, probe_started, probe_done] {
          ::SetEvent(probe_started->get());
          static_cast<void>(fstest::core::QueryFileNameInfo(probe_h->get()));
          ::SetEvent(probe_done->get());
        })) {
      return false;
    }
    if (::WaitForSingleObject(probe_started->get(), timeout_ms) !=
        WAIT_OBJECT_0) {
      return false;
    }
    if (::WaitForSingleObject(probe_done->get(), 150u) == WAIT_TIMEOUT) {
      *probe_done_out = std::move(probe_done);
      return true;
    }
    if (!probe_worker->Join(timeout_ms)) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      ::ResetEvent(st->std_info_held.get());
      st->hold_dst_std_info = true;
    }
    if (!SendRawRenameStdInfoReply(reply_disk, guard->std_info, 4096,
                                   timeout_ms)
             .succeeded_strict()) {
      return false;
    }
    guard->std_info = {};
  }
  return false;
}

void RunContendedPosixRenameAttempt(
    const std::shared_ptr<RawRenamePumpState> &st, HANDLE reply_disk,
    const std::shared_ptr<fstest::core::UniqueHandle> &src_h,
    const std::shared_ptr<fstest::core::UniqueHandle> &dst_map_h,
    const std::shared_ptr<fstest::core::UniqueHandle> &dst_probe_h,
    const RawRenameSetFileFields &fields, bool expect_valid, DWORD timeout_ms) {
  constexpr ULONG kPosixReplace = fstest::nt::kFileRenameReplaceIfExists |
                                  fstest::nt::kFileRenamePosixSemantics;
  auto ren_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto ren_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto ren_info = std::make_shared<std::atomic<ULONG_PTR>>(0xBEEFu);
  ASSERT_TRUE(ren_done->valid() && map_done->valid());

  ScopedWorker ren_worker(timeout_ms);
  ScopedWorker map_worker(timeout_ms);
  ScopedWorker probe_worker(timeout_ms);
  ContendedRenameUnwindGuard guard{st, reply_disk, timeout_ms};

  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->dst_std_info_eof = 4096;
    // Keep the override active for the entire attempt so any OS retry of a
    // failing FILE_RENAME_REPLACE_IF_EXISTS IRP receives the same fields.
    st->rename_setfile_override = fields;
    ::ResetEvent(st->rename_held.get());
    st->hold_next_rename = true;
  }
  ASSERT_TRUE(ren_worker.Start([src_h, ren_done, ren_status, ren_info] {
    const auto res = fstest::core::SetRenameInfoEx(
        src_h->get(), L"posix_dst.bin", nullptr, kPosixReplace);
    ren_status->store(res.status, std::memory_order_release);
    ren_info->store(res.information, std::memory_order_release);
    ::SetEvent(ren_done->get());
  }));
  HANDLE ren_waits[2] = {st->rename_held.get(), ren_done->get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, ren_waits, FALSE, timeout_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    guard.rename = st->held_rename;
    st->held_rename = {};
  }
  ASSERT_TRUE(guard.rename.valid);

  {
    std::lock_guard<std::mutex> lock(st->mu);
    ::ResetEvent(st->std_info_held.get());
    st->hold_dst_std_info = true;
  }
  ASSERT_TRUE(map_worker.Start([dst_map_h, map_done] {
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        dst_map_h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    ::SetEvent(map_done->get());
  }));
  std::shared_ptr<fstest::core::UniqueHandle> probe_done;
  ASSERT_TRUE(WaitForLockedDstStdInfo(st, reply_disk, dst_probe_h,
                                      map_done->get(), timeout_ms, &guard,
                                      &probe_worker, &probe_done));

  // Send a 128-byte zero-echo (BufferLength == 0) POSIX rename reply on a
  // worker thread while the target FCB's MainResource is held exclusively so
  // ContendedRenameUnwindGuard can still release std_info if a regression
  // blocks the reply FSCTL.
  EVENT_INFORMATION reply{};
  reply.Length = DOKAN_EVENT_INFO_HEADER_SIZE;
  reply.SerialNumber = guard.rename.serial;
  reply.Status = STATUS_SUCCESS;
  ApplyRenameSetFileFields(&reply, fields);
  const DWORD probe_ms = (std::min)(timeout_ms, DWORD{5000});
  auto ack_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto ack_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto ack_timed_out = std::make_shared<std::atomic<bool>>(false);
  ASSERT_TRUE(ack_done->valid());
  ScopedWorker ack_worker(timeout_ms);
  const bool ack_started = ack_worker.Start(
      [reply_disk, reply, timeout_ms, ack_done, ack_status, ack_timed_out] {
        const FsctlOutcome sent = SendFsctlBounded(
            reply_disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
            DOKAN_EVENT_INFO_HEADER_SIZE, nullptr, 0, timeout_ms);
        ack_timed_out->store(sent.timed_out, std::memory_order_release);
        ack_status->store(sent.status, std::memory_order_release);
        ::SetEvent(ack_done->get());
      });
  if (ack_started) {
    guard.rename = {};
  }
  ASSERT_TRUE(ack_started);
  if (::WaitForSingleObject(ack_done->get(), probe_ms) != WAIT_OBJECT_0) {
    // Release std_info before ack_worker's destructor joins it.
    const RawRenameHeldEvent held_std = guard.std_info;
    guard.std_info = {};
    if (held_std.valid) {
      static_cast<void>(
          SendRawRenameStdInfoReply(reply_disk, held_std, 0, timeout_ms));
    }
    FAIL() << "POSIX rename reply blocked on contended target MainResource";
  }
  ASSERT_TRUE(ack_worker.Join(timeout_ms));
  ASSERT_FALSE(ack_timed_out->load(std::memory_order_acquire));
  ASSERT_EQ(ack_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             ack_status->load(std::memory_order_acquire));

  if (!expect_valid) {
    // Invalid Operation.SetFile fails immediately before target detachment or
    // deferral, while dst->MainResource RW remains held.
    ASSERT_EQ(::WaitForSingleObject(ren_done->get(), probe_ms), WAIT_OBJECT_0);
    EXPECT_EQ(::WaitForSingleObject(probe_done->get(), 0u), WAIT_TIMEOUT);
    EXPECT_EQ(ren_status->load(std::memory_order_acquire),
              STATUS_INVALID_PARAMETER);
  } else {
    // Valid zero-SetFile reply defers onto DokanCompletePosixRenameWorkItem
    // until dst->MainResource RW is released.
    EXPECT_EQ(::WaitForSingleObject(ren_done->get(), 50u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(probe_done->get(), 0u), WAIT_TIMEOUT);
  }

  const RawRenameHeldEvent held_std = guard.std_info;
  guard.std_info = {};
  ASSERT_TRUE(SendRawRenameStdInfoReply(reply_disk, held_std, 0, timeout_ms)
                  .succeeded_strict());
  ASSERT_TRUE(map_worker.Join(timeout_ms));
  ASSERT_TRUE(probe_worker.Join(timeout_ms));
  ASSERT_TRUE(ren_worker.Join(timeout_ms));
  if (expect_valid) {
    EXPECT_EQ(ren_status->load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               ren_status->load(std::memory_order_acquire));
    EXPECT_EQ(ren_info->load(std::memory_order_acquire), ULONG_PTR{0});
  }
}

// Verifies raw rename replies reject non-zero Operation.SetFile fields
// (including on a contended POSIX node-replacing rename, without blocking or
// detaching the target FCB), and that a valid 128-byte zero-echo POSIX rename
// reply defers cleanly across target MainResource RW contention.
TEST(RenameFlagsSuite,
     RawPosixRenameRejectsInvalidSetFileFieldsAndDefersZeroEcho) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_POSIX_UNLINK_RENAME,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto pump_disk =
      OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  auto reply_disk =
      OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);
  ASSERT_TRUE(reply_disk.ok())
      << fstest::core::FormatNtStatus(reply_disk.status);

  auto st = std::make_shared<RawRenamePumpState>();
  st->disk = std::move(*pump_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->dispatch_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->std_info_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->rename_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  st->tracked_src_path = L"\\posix_src.bin";
  st->tracked_dst_path = L"\\posix_dst.bin";
  ASSERT_TRUE(st->pump_ready.valid() && st->dispatch_ready.valid() &&
              st->std_info_held.valid() && st->rename_held.valid());

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawRenamePump(st); }));

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  ASSERT_NO_FATAL_FAILURE(WaitForRawDispatch(st, nt_prefix, timeout_ms));

  constexpr ULONG kFileOpts =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  auto src_open = OpenNtObject(nt_prefix + L"posix_src.bin",
                               DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               kShareAll, kFileOpts);
  ASSERT_TRUE(src_open.ok()) << fstest::core::FormatNtStatus(src_open.status);
  auto dst_map_open =
      OpenNtObject(nt_prefix + L"posix_dst.bin",
                   FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   kShareAll, kFileOpts);
  ASSERT_TRUE(dst_map_open.ok())
      << fstest::core::FormatNtStatus(dst_map_open.status);
  auto dst_probe_open =
      OpenNtObject(nt_prefix + L"posix_dst.bin",
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, kFileOpts);
  ASSERT_TRUE(dst_probe_open.ok())
      << fstest::core::FormatNtStatus(dst_probe_open.status);

  ULONG64 orig_src_fcb_id = 0;
  ULONG64 orig_dst_fcb_id = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    orig_src_fcb_id = st->last_src_fcb_id;
    orig_dst_fcb_id = st->last_dst_fcb_id;
  }
  ASSERT_NE(orig_src_fcb_id, 0ULL);
  ASSERT_NE(orig_dst_fcb_id, 0ULL);
  ASSERT_NE(orig_src_fcb_id, orig_dst_fcb_id);

  auto src_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*src_open.value));
  auto dst_map_h = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*dst_map_open.value));
  auto dst_probe_h = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*dst_probe_open.value));

  // Uncontended invalid SetFile fields are rejected without renaming source.
  struct BadCase {
    const char *name;
    RawRenameSetFileFields fields;
  };
  const BadCase kBadCases[] = {
      {"flags_has_sizes", {DOKAN_SETFILE_REPLY_HAS_SIZES, 0u, 0u, 0u, 0, 0}},
      {"flags_bit1", {2u, 0u, 0u, 0u, 0, 0}},
      {"flags_bit2", {4u, 0u, 0u, 0u, 0, 0}},
      {"outcome", {0u, 1u, 0u, 0u, 0, 0}},
      {"notify_filter", {0u, 0u, 1u, 0u, 0, 0}},
      {"reserved0", {0u, 0u, 0u, 1u, 0, 0}},
      {"eof_nonzero", {0u, 0u, 0u, 0u, 1, 0}},
      {"alloc_nonzero", {0u, 0u, 0u, 0u, 0, 1}},
  };
  for (const auto &tc : kBadCases) {
    SCOPED_TRACE(tc.name);
    size_t captures_before = 0u;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      captures_before = st->captures.size();
      st->rename_setfile_override = tc.fields;
    }
    const auto res = fstest::core::SetRenameInfoEx(
        src_h->get(), L"posix_dst.bin", nullptr,
        fstest::nt::kFileRenameReplaceIfExists |
            fstest::nt::kFileRenamePosixSemantics);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    {
      std::lock_guard<std::mutex> lock(st->mu);
      EXPECT_GT(st->captures.size(), captures_before);
    }
    ASSERT_NO_FATAL_FAILURE(
        ExpectHandleFileName(src_h->get(), L"\\posix_src.bin"));
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->rename_setfile_override = {};
  }

  // Contended POSIX node-replacing rename rejects non-zero SetFile fields
  // immediately without detaching the target FCB.
  const BadCase kContendedBad[] = {
      {"contended_flags_1", {DOKAN_SETFILE_REPLY_HAS_SIZES, 0u, 0u, 0u, 0, 0}},
      {"contended_flags_2", {2u, 0u, 0u, 0u, 0, 0}},
      {"contended_outcome", {0u, 1u, 0u, 0u, 0, 0}},
      {"contended_notify", {0u, 0u, 1u, 0u, 0, 0}},
      {"contended_reserved0", {0u, 0u, 0u, 1u, 0, 0}},
  };
  for (const auto &tc : kContendedBad) {
    SCOPED_TRACE(tc.name);
    ASSERT_NO_FATAL_FAILURE(RunContendedPosixRenameAttempt(
        st, reply_disk.value->get(), src_h, dst_map_h, dst_probe_h, tc.fields,
        /*expect_valid=*/false, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        ExpectHandleFileName(src_h->get(), L"\\posix_src.bin"));
    auto check_dst =
        OpenNtObject(nt_prefix + L"posix_dst.bin",
                     FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, kFileOpts);
    ASSERT_TRUE(check_dst.ok())
        << fstest::core::FormatNtStatus(check_dst.status);
    std::lock_guard<std::mutex> lock(st->mu);
    EXPECT_EQ(st->last_dst_fcb_id, orig_dst_fcb_id);
  }

  // Contended POSIX node-replacing rename with zeroed SetFile and zero echo
  // defers and completes cleanly, replacing the target FCB with src.
  ASSERT_NO_FATAL_FAILURE(RunContendedPosixRenameAttempt(
      st, reply_disk.value->get(), src_h, dst_map_h, dst_probe_h,
      RawRenameSetFileFields{}, /*expect_valid=*/true, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      ExpectHandleFileName(src_h->get(), L"\\posix_dst.bin"));
  {
    auto check_dst =
        OpenNtObject(nt_prefix + L"posix_dst.bin",
                     FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, kFileOpts);
    ASSERT_TRUE(check_dst.ok())
        << fstest::core::FormatNtStatus(check_dst.status);
    std::lock_guard<std::mutex> lock(st->mu);
    EXPECT_EQ(st->last_dst_fcb_id, orig_src_fcb_id);
  }

  dst_probe_h.reset();
  dst_map_h.reset();
  src_h.reset();
  reply_disk.value->reset();
  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->last_status.load(std::memory_order_acquire));
  ASSERT_TRUE(release_guard.released);
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

// Verifies DokanCompleteSetInformation consumes the canonical destination
// buffer staged at dispatch (ignoring spoofed or empty EVENT_INFORMATION.Buffer
// replies and trimming :$DATA while forwarding the untrimmed wire name),
// releases the staged buffer on failure and non-zero NT_SUCCESS replies
// (normalizing the latter to STATUS_INVALID_PARAMETER), and unconditionally
// zeroes IoStatus.Information for both rename and non-rename SetInformation
// classes.
TEST(RenameFlagsSuite, RawRenameCompletionUsesStagedNameAndZeroesInformation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(),
                            DOKAN_EVENT_ALTERNATIVE_STREAM_ON,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  auto opened_disk = OpenNtObject(
      KernelDeviceToNtPath(session.info().device_name),
      FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<RawRenamePumpState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->dispatch_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                          /*bInitialState=*/FALSE, nullptr));
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  st->advertise_named_streams = true;
  ASSERT_TRUE(st->pump_ready.valid() && st->dispatch_ready.valid());

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawRenamePump(st); }))
      << fstest::core::FormatWin32Error(pump.last_error());

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  ASSERT_NO_FATAL_FAILURE(WaitForRawDispatch(st, nt_prefix, timeout_ms));

  auto handle = OpenNtObject(
      nt_prefix + L"staged_0.bin",
      DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(handle.ok()) << fstest::core::FormatNtStatus(handle.status);

  ExerciseRawStagedRenameReplies(handle.value->get(), st.get());
  handle.value->reset();

  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms))
      << fstest::core::FormatWin32Error(pump.last_error());
  EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->last_status.load(std::memory_order_acquire));
  EXPECT_FALSE(st->trailing_timed_out.load(std::memory_order_acquire));
  const NTSTATUS trailing_st =
      st->trailing_status.load(std::memory_order_acquire);
  EXPECT_TRUE(trailing_st == STATUS_SUCCESS ||
              trailing_st == STATUS_NO_SUCH_DEVICE ||
              trailing_st == STATUS_DEVICE_REMOVED)
      << fstest::core::FormatNtStatus(trailing_st);
  ASSERT_TRUE(release_guard.released);
  slot_guard.Disarm();

  std::vector<CapturedWireRename> captures;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    captures = st->captures;
  }
  EXPECT_EQ(st->unexpected_rename_events.load(std::memory_order_acquire), 0u);
  ASSERT_EQ(captures.size(), 5u)
      << "unhandled=" << FormatUnhandledTrace(st.get());
  EXPECT_EQ(captures[2].dest_name, L"\\staged_2.bin:ads:$DATA");
}

bool CancelRenameWorkerUntilDone(HANDLE file_handle, HANDLE worker_thread,
                                 DWORD wait_ms, std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  while (::GetTickCount64() < deadline) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelIoEx(file_handle, nullptr) == FALSE) {
      const DWORD err = ::GetLastError();
      if (err != ERROR_NOT_FOUND) {
        *error_out =
            "CancelIoEx failed: " + fstest::core::FormatWin32Error(err);
        return false;
      }
    }
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelSynchronousIo(worker_thread) == FALSE) {
      const DWORD err = ::GetLastError();
      if (err != ERROR_NOT_FOUND) {
        *error_out = "CancelSynchronousIo failed: " +
                     fstest::core::FormatWin32Error(err);
        return false;
      }
    }
    const DWORD rc = ::WaitForSingleObject(worker_thread, 10u);
    if (rc == WAIT_OBJECT_0) {
      return true;
    }
    if (rc != WAIT_TIMEOUT) {
      *error_out = "WaitForSingleObject failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
  }
  return false;
}

bool WaitForMoveCallbackIdle(const std::shared_ptr<ControllableFs> &fs,
                             DWORD wait_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  while (fs->ActiveCallbacks(FsOp::kMoveFile) > 0) {
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    WaitBoundedMs(10u);
  }
  return true;
}

void VerifyFreshFcbAndNoSectionAliasing(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const void *old_view_ptr, fstest::core::UniqueHandle *new_handle_out) {
  const std::wstring old_path = mount.Path(L"old.bin");
  // CREATE_NEW (FILE_CREATE) must succeed while the old handle remains open:
  // RenameOutcomeUnknown causes DokanGetFCB to detach the stale FCB instead of
  // failing with STATUS_OBJECT_NAME_COLLISION or sharing SectionObjectPointers.
  fstest::core::UniqueHandle new_h(
      ::CreateFileW(old_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(new_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const std::vector<uint8_t> replacement(kSectionPageSize, 0x22u);
  DWORD written = 0;
  ASSERT_NE(::WriteFile(new_h.get(), replacement.data(), kSectionPageSize,
                        &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, kSectionPageSize);

  fstest::core::UniqueHandle new_sec(::CreateFileMappingW(
      new_h.get(), nullptr, PAGE_READWRITE, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(new_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile new_view(::MapViewOfFile(
      new_sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kSectionPageSize));
  ASSERT_TRUE(new_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  EXPECT_TRUE(AllViewBytesEqual(new_view.get(), kSectionPageSize, 0x22u));
  EXPECT_TRUE(AllViewBytesEqual(old_view_ptr, kSectionPageSize, 0x11u));

  std::memset(new_view.get(), 0x33u, kSectionPageSize);
  ASSERT_NE(::FlushViewOfFile(new_view.get(), kSectionPageSize), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_TRUE(AllViewBytesEqual(old_view_ptr, kSectionPageSize, 0x11u));

  std::vector<uint8_t> moved_bytes;
  std::vector<uint8_t> old_bytes;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\moved.bin", &moved_bytes));
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\old.bin", &old_bytes));
  EXPECT_EQ(moved_bytes, std::vector<uint8_t>(kSectionPageSize, 0x11u));
  EXPECT_EQ(old_bytes, std::vector<uint8_t>(kSectionPageSize, 0x33u));
  *new_handle_out = std::move(new_h);
}

// Faults in an RO mapping of ro_handle at initial_byte, then writes
// updated_byte (unflushed) through an RW mapping of rw_handle; ro_handle's
// already-resident view reflects updated_byte iff both handles share the same
// FCB DataSectionObject.
void ExpectHandlesShareDataSection(HANDLE ro_handle, HANDLE rw_handle,
                                   uint8_t initial_byte, uint8_t updated_byte) {
  fstest::core::UniqueHandle ro_sec(::CreateFileMappingW(
      ro_handle, nullptr, PAGE_READONLY, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(ro_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle rw_sec(::CreateFileMappingW(
      rw_handle, nullptr, PAGE_READWRITE, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(rw_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile ro_view(
      ::MapViewOfFile(ro_sec.get(), FILE_MAP_READ, 0, 0, kSectionPageSize));
  ASSERT_TRUE(ro_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile rw_view(::MapViewOfFile(
      rw_sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kSectionPageSize));
  ASSERT_TRUE(rw_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_TRUE(AllViewBytesEqual(ro_view.get(), kSectionPageSize, initial_byte));
  std::memset(rw_view.get(), updated_byte, kSectionPageSize);
  EXPECT_TRUE(AllViewBytesEqual(ro_view.get(), kSectionPageSize, updated_byte));
}

void RunAbortedRenameDetachesFcbCase(bool use_timeout) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs =
      ControllableFs::Create(use_timeout ? L"RenTimeoutVol" : L"RenCancelVol");
  fs->SeedFile(L"\\old.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const DWORD open_flags =
      use_timeout ? FILE_ATTRIBUTE_NORMAL : FILE_FLAG_OVERLAPPED;
  const DWORD open_access = use_timeout ? (GENERIC_READ | DELETE | SYNCHRONIZE)
                                        : (GENERIC_READ | DELETE);
  auto old_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(mount.Path(L"old.bin").c_str(), open_access, kShareAll,
                    nullptr, OPEN_EXISTING, open_flags, nullptr));
  ASSERT_TRUE(old_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  fstest::core::UniqueHandle old_sec(::CreateFileMappingW(
      old_h->get(), nullptr, PAGE_READONLY, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(old_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile old_view(
      ::MapViewOfFile(old_sec.get(), FILE_MAP_READ, 0, 0, kSectionPageSize));
  ASSERT_TRUE(old_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_TRUE(AllViewBytesEqual(old_view.get(), kSectionPageSize, 0x11u));

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto reset_ok = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kMoveFile, [gate, reset_ok, self_pid, use_timeout](
                                   const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\OLD.BIN") {
      if (use_timeout &&
          GetDokanApi().ResetTimeout(/*timeout=*/1u, ctx.file_info) != FALSE) {
        reset_ok->store(true, std::memory_order_release);
      }
      gate->Enter();
    }
    // Return false so HandleMoveFile commits \old.bin -> \moved.bin
    // after the kernel has already canceled or timed out the IRP.
    return false;
  });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    ScopedWorker worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(worker.Start([old_h, rename_status] {
      const auto res = fstest::core::SetRenameInfo(old_h->get(), L"moved.bin",
                                                   nullptr, false);
      rename_status->store(res.status, std::memory_order_release);
    })) << fstest::core::FormatWin32Error(worker.last_error());

    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
    if (use_timeout) {
      EXPECT_TRUE(reset_ok->load(std::memory_order_acquire));
      ASSERT_TRUE(worker.Join(wait_ms))
          << fstest::core::FormatWin32Error(worker.last_error());
    } else {
      std::string cancel_err;
      const bool canceled = CancelRenameWorkerUntilDone(
          old_h->get(), worker.native_handle(), wait_ms, &cancel_err);
      ASSERT_TRUE(cancel_err.empty()) << cancel_err;
      ASSERT_TRUE(canceled)
          << "Timed out canceling in-flight FileRenameInformation IRP";
    }

    gate->ReleaseAll();
    if (worker.joinable()) {
      ASSERT_TRUE(worker.Join(wait_ms))
          << fstest::core::FormatWin32Error(worker.last_error());
    }
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();

  const NTSTATUS observed = rename_status->load(std::memory_order_acquire);
  const NTSTATUS expected =
      use_timeout ? STATUS_INSUFFICIENT_RESOURCES : STATUS_CANCELLED;
  ASSERT_EQ(observed, expected) << fstest::core::FormatNtStatus(observed);

  std::vector<uint8_t> stale_old;
  ASSERT_FALSE(fs->ReadNodeBytes(L"\\old.bin", &stale_old));

  fstest::core::UniqueHandle new_h;
  ASSERT_NO_FATAL_FAILURE(
      VerifyFreshFcbAndNoSectionAliasing(fs, mount, old_view.get(), &new_h));

  // Closing the detached old FCB must not evict the replacement FCB at
  // \old.bin; verify reopen still shares new_h's DataSectionObject.
  old_view.reset();
  old_sec.reset();
  old_h->reset();
  {
    fstest::core::UniqueHandle reopen(
        ::CreateFileW(mount.Path(L"old.bin").c_str(), GENERIC_READ, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(reopen.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(
        ExpectHandlesShareDataSection(reopen.get(), new_h.get(), 0x33u, 0x44u));
  }
  new_h.reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies an in-flight rename IRP expired by the kernel timeout sweep frees
// its staged rename context and latches RenameOutcomeUnknown so a subsequent
// CREATE_NEW at the old path (after user mode commits MoveFile late) allocates
// a fresh FCB with no cross-file SectionObjectPointers aliasing.
TEST(RenameFlagsSuite, TimedOutRenameDetachesFcbBeforeLateMoveCommit) {
  ASSERT_NO_FATAL_FAILURE(
      RunAbortedRenameDetachesFcbCase(/*use_timeout=*/true));
}

// Verifies canceling an in-flight rename IRP (DokanIrpCancelRoutine) frees its
// staged rename context and latches RenameOutcomeUnknown before user mode
// commits MoveFile late, preventing FILE_CREATE collision and section aliasing.
TEST(RenameFlagsSuite, CanceledRenameDetachesFcbBeforeLateMoveCommit) {
  ASSERT_NO_FATAL_FAILURE(
      RunAbortedRenameDetachesFcbCase(/*use_timeout=*/false));
}

// Verifies that when an in-flight rename of an open child times out, user mode
// ultimately fails MoveFile (leaving the child in place), and an intervening
// open/close detaches the original RenameOutcomeUnknown FCB onto
// Vcb->ReplacedFcbList, DokanHasOpenDescendantFcb still rejects renaming the
// parent directory with STATUS_ACCESS_DENIED until the original child handle
// closes.
TEST(RenameFlagsSuite,
     TimedOutFailedChildRenameStillBlocksParentRenameAfterReopen) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(L"RenTimeoutChildVol");
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\child.bin",
               std::vector<uint8_t>(kSectionPageSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto child_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(mount.Path(L"dir\\child.bin").c_str(),
                    GENERIC_READ | DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(child_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto reset_ok = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kMoveFile, [gate, reset_ok, self_pid](
                                   const OpContext &ctx, NTSTATUS *status_out) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\DIR\\CHILD.BIN") {
      if (GetDokanApi().ResetTimeout(/*timeout=*/1u, ctx.file_info) != FALSE) {
        reset_ok->store(true, std::memory_order_release);
      }
      gate->Enter();
      if (status_out != nullptr) {
        *status_out = STATUS_ACCESS_DENIED;
      }
      return true;
    }
    return false;
  });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    ScopedWorker worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(worker.Start([child_h, rename_status] {
      const auto res = fstest::core::SetRenameInfo(child_h->get(), L"moved.bin",
                                                   nullptr, false);
      rename_status->store(res.status, std::memory_order_release);
    })) << fstest::core::FormatWin32Error(worker.last_error());

    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
    EXPECT_TRUE(reset_ok->load(std::memory_order_acquire));
    ASSERT_TRUE(worker.Join(wait_ms))
        << fstest::core::FormatWin32Error(worker.last_error());

    gate->ReleaseAll();
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();

  const NTSTATUS observed = rename_status->load(std::memory_order_acquire);
  ASSERT_EQ(observed, STATUS_INSUFFICIENT_RESOURCES)
      << fstest::core::FormatNtStatus(observed);

  std::vector<uint8_t> child_bytes;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\dir\\child.bin", &child_bytes));
  std::vector<uint8_t> moved_bytes;
  ASSERT_FALSE(fs->ReadNodeBytes(L"\\dir\\moved.bin", &moved_bytes));

  // Reopen without FILE_SHARE_DELETE and immediately close: ControllableFs
  // ignores share_access, so succeeding while child_h holds DELETE proves
  // DokanGetFCB detached child_h's RenameOutcomeUnknown FCB onto
  // Vcb->ReplacedFcbList and installed a fresh FCB (whose cleanup clears only
  // the replacement's HasOpenOrPendingCreate).
  {
    fstest::core::UniqueHandle reopen(::CreateFileW(
        mount.Path(L"dir\\child.bin").c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(reopen.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  auto dir_move_calls = std::make_shared<std::atomic<uint32_t>>(0u);
  fs->SetHook(FsOp::kMoveFile, [dir_move_calls, self_pid](const OpContext &ctx,
                                                          NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\DIR") {
      dir_move_calls->fetch_add(1u, std::memory_order_acq_rel);
    }
    return false;
  });

  fstest::core::UniqueHandle dir_h(::CreateFileW(
      mount.Path(L"dir").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(dir_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const auto blocked =
      fstest::core::SetRenameInfo(dir_h.get(), L"dir_renamed", nullptr, false);
  EXPECT_EQ(blocked.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(blocked.status);
  EXPECT_EQ(dir_move_calls->load(std::memory_order_acquire), 0u);
  EXPECT_TRUE(fs->ReadNodeBytes(L"\\dir\\child.bin", &child_bytes));
  EXPECT_FALSE(fs->ReadNodeBytes(L"\\dir_renamed\\child.bin", &moved_bytes));

  // Closing the original detached child handle clears its
  // HasOpenOrPendingCreate and removes it from ReplacedFcbList, allowing the
  // parent directory rename to proceed.
  child_h->reset();

  const auto allowed =
      fstest::core::SetRenameInfo(dir_h.get(), L"dir_renamed", nullptr, false);
  EXPECT_EQ(allowed.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(allowed.status);
  EXPECT_EQ(dir_move_calls->load(std::memory_order_acquire), 1u);
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\dir_renamed\\child.bin", &moved_bytes));
  EXPECT_EQ(moved_bytes, std::vector<uint8_t>(kSectionPageSize, 0x11u));

  dir_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

struct OplockHolderCloseGuard {
  AsyncRequestGuard *op_guard = nullptr;
  fstest::core::UniqueHandle *holder = nullptr;
  ~OplockHolderCloseGuard() { Release(); }
  void Release() noexcept {
    if (op_guard != nullptr) {
      op_guard->CancelAndDrain();
      op_guard = nullptr;
    }
    if (holder != nullptr) {
      holder->reset();
      holder = nullptr;
    }
  }
};

// Verifies a rename IRP parked inside FsRtlCheckOplock (RH oplock break) keeps
// its staged DOKAN_PENDING_RENAME intact across DokanOplockComplete when
// resumed, and completes with IoStatus.Information == 0 and the renamed FCB.
TEST(RenameFlagsSuite, OplockParkedRenameResumesWithStagedName) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  auto fs = ControllableFs::Create(L"RenOplockResVol");
  fs->SeedFile(L"\\op_src.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring src_path = mount.Path(L"op_src.bin");
  fstest::core::UniqueHandle h1(::CreateFileW(src_path.c_str(), GENERIC_READ,
                                              kShareAll, nullptr, OPEN_EXISTING,
                                              FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  AsyncRequestGuard op_guard;
  ASSERT_TRUE(StartPendingOplockRequest(
      h1.get(), OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE,
      &op_guard));

  auto h2 = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      src_path.c_str(), DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h2->valid()) << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 0u), WAIT_TIMEOUT);

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_info = std::make_shared<std::atomic<ULONG_PTR>>(0xFFFFu);
  {
    ScopedWorker worker(wait_ms);
    OplockHolderCloseGuard close_guard{&op_guard, &h1};
    ASSERT_TRUE(worker.Start([h2, rename_status, rename_info] {
      const auto res = SendRenameWithSeededIosb(
          h2->get(), fstest::nt::FileInfoClass::FileRenameInformation,
          L"op_dst.bin", 0x4321u);
      rename_info->store(res.information, std::memory_order_release);
      rename_status->store(res.status, std::memory_order_release);
    })) << fstest::core::FormatWin32Error(worker.last_error());

    DWORD break_err = ERROR_SUCCESS;
    ASSERT_TRUE(
        WaitOverlappedError(h1.get(), op_guard.req.get(), wait_ms, &break_err));
    EXPECT_EQ(break_err, static_cast<DWORD>(ERROR_SUCCESS));
    EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0);

    // Closing the RH oplock holder releases the break and resumes the rename.
    close_guard.Release();
    ASSERT_TRUE(worker.Join(wait_ms))
        << fstest::core::FormatWin32Error(worker.last_error());
  }

  EXPECT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS);
  EXPECT_EQ(rename_info->load(std::memory_order_acquire), 0u);
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 1);
  ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(h2->get(), L"\\op_dst.bin"));
  h2->reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies canceling a rename IRP while still parked in FsRtlCheckOplock (never
// sent to user mode) frees its staged context via DokanCompleteFailedOplockIrp
// without latching RenameOutcomeUnknown, so a subsequent open still shares the
// same FCB and DataSectionObject.
void RunOplockParkedRenameCancelPreservesFcbIdentity(DWORD rename_open_flags) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  auto fs = ControllableFs::Create(L"RenOplockCanVol");
  fs->SeedFile(L"\\op_can.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring src_path = mount.Path(L"op_can.bin");
  fstest::core::UniqueHandle h1(::CreateFileW(src_path.c_str(), GENERIC_READ,
                                              kShareAll, nullptr, OPEN_EXISTING,
                                              FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  AsyncRequestGuard op_guard;
  ASSERT_TRUE(StartPendingOplockRequest(
      h1.get(), OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE,
      &op_guard));

  auto h2 = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(src_path.c_str(), GENERIC_READ | DELETE, kShareAll, nullptr,
                    OPEN_EXISTING, rename_open_flags, nullptr));
  ASSERT_TRUE(h2->valid()) << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 0u), WAIT_TIMEOUT);

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    ScopedWorker worker(wait_ms);
    OplockHolderCloseGuard close_guard{&op_guard, &h1};
    ASSERT_TRUE(worker.Start([h2, rename_status] {
      const auto res = fstest::core::SetRenameInfo(h2->get(), L"op_never.bin",
                                                   nullptr, false);
      rename_status->store(res.status, std::memory_order_release);
    })) << fstest::core::FormatWin32Error(worker.last_error());

    DWORD break_err = ERROR_SUCCESS;
    ASSERT_TRUE(
        WaitOverlappedError(h1.get(), op_guard.req.get(), wait_ms, &break_err));
    EXPECT_EQ(break_err, static_cast<DWORD>(ERROR_SUCCESS));
    EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0);

    std::string cancel_err;
    const bool canceled = CancelRenameWorkerUntilDone(
        h2->get(), worker.native_handle(), wait_ms, &cancel_err);
    ASSERT_TRUE(cancel_err.empty()) << cancel_err;
    ASSERT_TRUE(canceled)
        << "Timed out canceling oplock-parked FileRenameInformation IRP";

    close_guard.Release();
    if (worker.joinable()) {
      ASSERT_TRUE(worker.Join(wait_ms))
          << fstest::core::FormatWin32Error(worker.last_error());
    }
  }

  const NTSTATUS observed = rename_status->load(std::memory_order_acquire);
  ASSERT_EQ(observed, STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(observed);
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0);

  // Confirm h2 and a fresh open h3 still share the same FCB
  // (RenameOutcomeUnknown == FALSE).
  fstest::core::UniqueHandle h3(
      ::CreateFileW(src_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h3.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(
      ExpectHandlesShareDataSection(h2->get(), h3.get(), 0x11u, 0x77u));

  h3.reset();
  h2->reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

TEST(RenameFlagsSuite, OplockParkedRenameCancelPreservesFcbIdentity) {
  RunOplockParkedRenameCancelPreservesFcbIdentity(FILE_FLAG_OVERLAPPED);
}

// Same check on a synchronous (FO_SYNCHRONOUS_IO) handle, where
// NtSetInformationFile holds a critical region across IoCallDriver even on
// pre-26100 Windows builds whose fltMgr.sys waits with Irp = NULL.
TEST(RenameFlagsSuite, OplockParkedSyncHandleRenameCancelPreservesFcbIdentity) {
  RunOplockParkedRenameCancelPreservesFcbIdentity(FILE_ATTRIBUTE_NORMAL);
}

bool ArmSubtreeFileNameWatch(HANDLE watch_h, AsyncRequest *req) {
  req->Reset();
  std::memset(req->buf.ptr, 0, req->size());
  if (::ReadDirectoryChangesW(watch_h, req->buf.ptr, req->size(),
                              /*bWatchSubtree=*/TRUE,
                              FILE_NOTIFY_CHANGE_FILE_NAME, nullptr, &req->ov,
                              nullptr) == FALSE) {
    return false;
  }
  req->pending = true;
  return true;
}

void CollectSubtreeNotifyRecords(HANDLE watch_h, AsyncRequest *req,
                                 size_t expected_count, DWORD timeout_ms,
                                 std::vector<NotifyRecord> *out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (out->size() < expected_count) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD wait_ms = static_cast<DWORD>(deadline - now);
    if (::WaitForSingleObject(req->event.get(), wait_ms) != WAIT_OBJECT_0) {
      break;
    }
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(
        WaitOverlappedError(watch_h, req, /*timeout_ms=*/0u, &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(err);
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(req->bytes(), bytes, out, &parse_err,
                                      EmptyNotifyBehavior::kReject))
        << parse_err;
    if (out->size() < expected_count) {
      ASSERT_TRUE(ArmSubtreeFileNameWatch(watch_h, req))
          << fstest::core::FormatWin32Error(::GetLastError());
    }
  }
}

void RunSameDirParentCaseNotifyCase(bool case_sensitive) {
  SCOPED_TRACE(case_sensitive ? "case_sensitive" : "case_insensitive");
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenParentCaseVol");
  fs->SeedDirectory(L"\\watch_root");
  fs->SeedDirectory(L"\\watch_root\\CaseParent");
  fs->SeedFile(L"\\watch_root\\CaseParent\\before.txt", {'r'});

  MountConfig cfg;
  if (case_sensitive) {
    cfg.extra_options = DOKAN_OPTION_CASE_SENSITIVE;
  }
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Watch the ancestor \watch_root (not \watch_root\CaseParent) so no live
  // directory FCB pins the source parent's casing when SL_OPEN_TARGET_DIRECTORY
  // opens \watch_root\caseparent.
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      mount.Path(L"watch_root").c_str(), FILE_LIST_DIRECTORY, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  std::vector<NotifyRecord> records;
  {
    AsyncRequestGuard watch_guard{
        watch_h.get(), std::make_unique<AsyncRequest>(kRenameNotifyBufSize)};
    ASSERT_TRUE(watch_guard.req->valid());
    ASSERT_TRUE(ArmSubtreeFileNameWatch(watch_h.get(), watch_guard.req.get()))
        << fstest::core::FormatWin32Error(::GetLastError());

    fstest::core::UniqueHandle src_h(
        ::CreateFileW(mount.Path(L"watch_root\\CaseParent\\before.txt").c_str(),
                      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(src_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(
        src_h.get(), L"\\watch_root\\CaseParent\\before.txt"));

    const std::wstring nt_dst = L"\\??\\" +
                                std::wstring(1, mount.mount_point()[0]) +
                                L":\\watch_root\\caseparent\\after.txt";
    const auto res =
        fstest::core::SetRenameInfo(src_h.get(), nt_dst, nullptr, false);
    ASSERT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
    ASSERT_NO_FATAL_FAILURE(ExpectHandleFileName(
        src_h.get(), L"\\watch_root\\caseparent\\after.txt"));
    src_h.reset();

    ASSERT_NO_FATAL_FAILURE(CollectSubtreeNotifyRecords(
        watch_h.get(), watch_guard.req.get(), /*expected_count=*/2u, timeout_ms,
        &records));
  }
  watch_h.reset();

  ASSERT_EQ(records.size(), 2u);
  const DWORD expected_first =
      case_sensitive ? FILE_ACTION_REMOVED : FILE_ACTION_RENAMED_OLD_NAME;
  const DWORD expected_second =
      case_sensitive ? FILE_ACTION_ADDED : FILE_ACTION_RENAMED_NEW_NAME;
  EXPECT_EQ(records[0].action, expected_first);
  EXPECT_EQ(records[0].name, L"CaseParent\\before.txt");
  EXPECT_EQ(records[1].action, expected_second);
  EXPECT_EQ(records[1].name, L"caseparent\\after.txt");

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies IsInSameDirectory follows the mount's case-sensitivity policy when
// no live handle keeps the source-cased parent FCB pinned: case-insensitive
// mounts emit RENAMED_OLD_NAME/RENAMED_NEW_NAME for differing parent casing,
// while DOKAN_OPTION_CASE_SENSITIVE mounts emit REMOVED/ADDED.
TEST(RenameFlagsSuite, SameDirRenameDifferentParentCaseEmitsRenamedPair) {
  ASSERT_NO_FATAL_FAILURE(
      RunSameDirParentCaseNotifyCase(/*case_sensitive=*/false));
  ASSERT_NO_FATAL_FAILURE(
      RunSameDirParentCaseNotifyCase(/*case_sensitive=*/true));
}

// Verifies DokanPrepareRenameDispatch validates FileRenameInformationEx flags
// before rejecting a directory (or volume root) with an open descendant, while
// valid directory renames still fail with STATUS_ACCESS_DENIED until the
// descendant closes and never invoke MoveFile while rejected.
TEST(RenameFlagsSuite, DirectoryWithOpenDescendantValidatesFlagsFirst) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenameOrderVol");
  fs->SeedDirectory(L"\\parent_dir");
  fs->SeedFile(L"\\parent_dir\\child.txt", {'o', 'k'});

  auto move_calls = std::make_shared<std::atomic<int>>(0);
  const DWORD self_pid = ::GetCurrentProcessId();
  fs->SetHook(FsOp::kMoveFile, [move_calls, self_pid](const OpContext &ctx,
                                                      NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      move_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    fstest::core::UniqueHandle child_h(
        ::CreateFileW(mount.Path(L"parent_dir\\child.txt").c_str(),
                      FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(child_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    fstest::core::UniqueHandle dir_h(::CreateFileW(
        mount.Path(L"parent_dir").c_str(),
        DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(dir_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    for (const ULONG bad_flags : {0x00000200UL, 0x00000400UL, 0x80000000UL}) {
      SCOPED_TRACE(testing::Message()
                   << "bad_flags=0x" << std::hex << bad_flags);
      const auto res = fstest::core::SetRenameInfoEx(
          dir_h.get(), L"renamed_dir", nullptr, bad_flags);
      EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED)
          << fstest::core::FormatNtStatus(res.status);
    }

    const auto ex_valid =
        fstest::core::SetRenameInfoEx(dir_h.get(), L"renamed_dir", nullptr, 0u);
    EXPECT_EQ(ex_valid.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(ex_valid.status);
    const auto legacy_valid = fstest::core::SetRenameInfo(
        dir_h.get(), L"renamed_dir", nullptr, false);
    EXPECT_EQ(legacy_valid.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(legacy_valid.status);

    // Volume root also validates undefined flags before returning
    // STATUS_ACCESS_DENIED.
    const std::wstring nt_root =
        L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":\\";
    auto root_h =
        OpenNtObject(nt_root, DELETE | SYNCHRONIZE, kShareAll,
                     FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(root_h.ok()) << fstest::core::FormatNtStatus(root_h.status);
    const auto root_bad = fstest::core::SetRenameInfoEx(
        root_h.value->get(), L"not_root", nullptr, 0x00000200UL);
    EXPECT_EQ(root_bad.status, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(root_bad.status);
    const auto root_valid = fstest::core::SetRenameInfo(
        root_h.value->get(), L"not_root", nullptr, false);
    EXPECT_EQ(root_valid.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(root_valid.status);
    root_h.value->reset();

    EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0);

    // Closing the descendant lets the valid directory rename proceed.
    child_h.reset();
    const auto after_close = fstest::core::SetRenameInfo(
        dir_h.get(), L"renamed_dir", nullptr, false);
    EXPECT_EQ(after_close.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(after_close.status);
    EXPECT_EQ(move_calls->load(std::memory_order_acquire), 1);
  }

  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr ULONG kPosixReplaceFlags = fstest::nt::kFileRenameReplaceIfExists |
                                     fstest::nt::kFileRenamePosixSemantics;

bool LoadSystemVersionDll(std::vector<uint8_t> *out, std::string *error) {
  std::array<wchar_t, MAX_PATH> sys_dir{};
  const UINT len =
      ::GetSystemDirectoryW(sys_dir.data(), static_cast<UINT>(sys_dir.size()));
  if (len == 0 || len >= sys_dir.size()) {
    *error = "GetSystemDirectoryW failed";
    return false;
  }
  const std::wstring path =
      std::wstring(sys_dir.data(), len) + L"\\version.dll";
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    *error = "CreateFileW(version.dll) failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  auto bytes = fstest::core::ReadAllBytes(h.get());
  if (!bytes.ok() || bytes.value->empty()) {
    *error = "ReadAllBytes(version.dll) failed";
    return false;
  }
  out->resize(bytes.value->size());
  std::memcpy(out->data(), bytes.value->data(), bytes.value->size());
  return true;
}

bool ArmDirWatch(HANDLE watch_h, AsyncRequest *req, DWORD filter) {
  req->Reset();
  std::memset(req->buf.ptr, 0, req->size());
  if (::ReadDirectoryChangesW(watch_h, req->buf.ptr, req->size(),
                              /*bWatchSubtree=*/FALSE, filter, nullptr,
                              &req->ov, nullptr) == FALSE) {
    return false;
  }
  req->pending = true;
  return true;
}

// Verifies POSIX replacement detaches the target FCB, reports
// DeletePending=TRUE on FileStandardInformation and FileAllInformation, blocks
// re-rename and disposition updates in the kernel without invoking user-mode
// callbacks, suppresses stale change notifications on the displaced handle, and
// delivers Cleanup with DeletePending=FALSE even for FILE_DELETE_ON_CLOSE
// handles.
TEST(RenameFlagsSuite,
     PosixReplaceDisplacesTargetAndSuppressesCleanupDeleteAndNotify) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenPosixDispVol");
  fs->SeedDirectory(L"\\w");
  fs->SeedFile(L"\\w\\src.bin", std::vector<uint8_t>(16u, 0x22u));
  fs->SeedFile(L"\\w\\dst.bin", std::vector<uint8_t>(8u, 0x11u));

  auto move_calls = std::make_shared<std::atomic<int>>(0);
  auto disp_calls = std::make_shared<std::atomic<int>>(0);
  auto dst_cleanups = std::make_shared<std::atomic<int>>(0);
  auto dst_delete_cleanups = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });
  fs->SetHook(FsOp::kSetDisposition,
              [disp_calls](const OpContext &, NTSTATUS *) {
                disp_calls->fetch_add(1, std::memory_order_acq_rel);
                return false;
              });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakePosixRenameConfig(), &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring src_path = mount.Path(L"w\\src.bin");
  const std::wstring dst_path = mount.Path(L"w\\dst.bin");
  const std::wstring nt_dst = fstest::core::VerbatimToNtPath(dst_path);

  auto dst_open = fstest::core::NtOpenFilePath(
      nt_dst,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
          FILE_WRITE_ATTRIBUTES | DELETE | SYNCHRONIZE,
      kShareAll,
      fstest::nt::kFileSynchronousIoNonalert | fstest::nt::kFileDeleteOnClose);
  ASSERT_EQ(dst_open.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(dst_open.status);
  fstest::core::UniqueHandle dst_h = std::move(*dst_open.value);

  {
    fstest::core::UniqueHandle src_h(
        ::CreateFileW(src_path.c_str(), DELETE | SYNCHRONIZE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(src_h.valid());
    const auto ren = fstest::core::SetRenameInfoEx(src_h.get(), nt_dst, nullptr,
                                                   kPosixReplaceFlags);
    ASSERT_EQ(ren.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ren.status);
  }
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 1);

  const auto std_info = fstest::core::QueryStandardInfo(dst_h.get());
  ASSERT_EQ(std_info.status, STATUS_SUCCESS);
  EXPECT_EQ(std_info.value->delete_pending, TRUE);
  EXPECT_EQ(std_info.value->number_of_links, 0u);

  std::vector<uint64_t> all_buf(128, 0u);
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS all_st = fstest::core::Ntdll().NtQueryInformationFile(
      dst_h.get(), &iosb, all_buf.data(),
      static_cast<ULONG>(all_buf.size() * sizeof(uint64_t)),
      fstest::nt::FileInfoClass::FileAllInformation);
  ASSERT_EQ(all_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(all_st);
  const auto *all =
      reinterpret_cast<const fstest::nt::FileAllInfo *>(all_buf.data());
  EXPECT_EQ(all->standard_information.delete_pending, TRUE);
  EXPECT_EQ(all->standard_information.number_of_links, 0u);

  // Re-rename and disposition changes are rejected in the kernel.
  EXPECT_EQ(fstest::core::SetRenameInfoEx(dst_h.get(), L"again.bin", nullptr,
                                          kPosixReplaceFlags)
                .status,
            STATUS_ACCESS_DENIED);
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 1);
  EXPECT_EQ(fstest::core::SetDisposition(dst_h.get(), false).status,
            STATUS_FILE_DELETED);
  EXPECT_EQ(fstest::core::SetDisposition(dst_h.get(), true).status,
            STATUS_FILE_DELETED);
  if (fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1709) {
    EXPECT_EQ(fstest::core::SetDispositionEx(
                  dst_h.get(), fstest::nt::kFileDispositionOnClose)
                  .status,
              STATUS_FILE_DELETED);
  }
  EXPECT_EQ(disp_calls->load(std::memory_order_acquire), 0);

  // Empty-name relative reopen fails closed instead of opening the replacement.
  EXPECT_EQ(fstest::core::OpenRelative(dst_h.get(), L"", FILE_READ_ATTRIBUTES,
                                       kShareAll, fstest::nt::kFileOpen, 0)
                .status,
            STATUS_DELETE_PENDING);

  // Arm a directory watcher after replacement; extending write, SetBasicInfo,
  // and closing dst_h must emit zero events for dst.bin (fenced by sentinel).
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      mount.Path(L"w").c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_h.valid());
  constexpr DWORD kFilter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
      FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
  AsyncRequestGuard watch_guard{
      watch_h.get(), std::make_unique<AsyncRequest>(kRenameNotifyBufSize)};
  ASSERT_TRUE(watch_guard.req->valid());
  ASSERT_TRUE(ArmDirWatch(watch_h.get(), watch_guard.req.get(), kFilter));

  const std::vector<uint8_t> grown(4096u, 0x55u);
  DWORD written = 0;
  ASSERT_NE(::WriteFile(dst_h.get(), grown.data(),
                        static_cast<DWORD>(grown.size()), &written, nullptr),
            FALSE);
  fstest::nt::FileBasicInfo basic{};
  basic.file_attributes = FILE_ATTRIBUTE_HIDDEN;
  EXPECT_EQ(fstest::core::SetBasicInfo(dst_h.get(), basic).status,
            STATUS_SUCCESS);

  const DWORD self_pid = ::GetCurrentProcessId();
  fs->SetHook(FsOp::kCleanup, [dst_cleanups, dst_delete_cleanups, self_pid](
                                  const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\W\\DST.BIN") {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
        dst_cleanups->fetch_add(1, std::memory_order_acq_rel);
      }
      if (ctx.file_info != nullptr && ctx.file_info->DeletePending != FALSE) {
        dst_delete_cleanups->fetch_add(1, std::memory_order_acq_rel);
      }
    }
    return false;
  });
  dst_h.reset();
  EXPECT_EQ(dst_cleanups->load(std::memory_order_acquire), 1);
  EXPECT_EQ(dst_delete_cleanups->load(std::memory_order_acquire), 0);

  ASSERT_TRUE(
      fstest::core::WriteFileContents(mount.Path(L"w\\sentinel.bin"), "s")
          .ok());
  std::vector<NotifyRecord> records;
  bool saw_sentinel = false;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!saw_sentinel) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD rem = static_cast<DWORD>(deadline - now);
    if (::WaitForSingleObject(watch_guard.req->event.get(), rem) !=
        WAIT_OBJECT_0) {
      break;
    }
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(watch_h.get(), watch_guard.req.get(), 0u,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS));
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(watch_guard.req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    for (const auto &rec : records) {
      if (rec.name == L"sentinel.bin") {
        saw_sentinel = true;
      }
    }
    if (!saw_sentinel) {
      ASSERT_TRUE(ArmDirWatch(watch_h.get(), watch_guard.req.get(), kFilter));
    }
  }
  EXPECT_TRUE(saw_sentinel);
  for (const auto &rec : records) {
    EXPECT_NE(rec.name, L"dst.bin") << "stale action=" << rec.action;
  }
  watch_guard.CancelAndDrain();
  watch_h.reset();

  std::vector<uint8_t> repl;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\w\\dst.bin", &repl));
  EXPECT_EQ(repl, std::vector<uint8_t>(16u, 0x22u));

  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies a user-mode MoveFile returning STATUS_NOT_SUPPORTED leaves both
// source and target FCBs attached and sharing their DataSectionObject.
TEST(RenameFlagsSuite, PosixReplaceMoveFileNotSupportedLeavesFcbsIntact) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenPosixUnsupVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));
  fs->SeedFile(L"\\dst.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile,
              [move_calls](const OpContext &, NTSTATUS *status_out) {
                move_calls->fetch_add(1, std::memory_order_acq_rel);
                *status_out = STATUS_NOT_SUPPORTED;
                return true;
              });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakePosixRenameConfig(), &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring src_path = mount.Path(L"src.bin");
  const std::wstring dst_path = mount.Path(L"dst.bin");
  fstest::core::UniqueHandle src_h(::CreateFileW(
      src_path.c_str(), GENERIC_READ | DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle dst_h(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ | SYNCHRONIZE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(src_h.valid() && dst_h.valid());

  const auto ren = fstest::core::SetRenameInfoEx(
      src_h.get(), fstest::core::VerbatimToNtPath(dst_path), nullptr,
      kPosixReplaceFlags);
  EXPECT_EQ(ren.status, STATUS_NOT_SUPPORTED)
      << fstest::core::FormatNtStatus(ren.status);
  // Windows retries failing rename IRPs when FILE_RENAME_REPLACE_IF_EXISTS is
  // set (observed 2 calls on Windows 11 26300; see
  // RawWirePreservesExFlagsAndZeroesLegacyUpperBytes).
  EXPECT_GE(move_calls->load(std::memory_order_acquire), 1);

  const auto std_dst = fstest::core::QueryStandardInfo(dst_h.get());
  ASSERT_EQ(std_dst.status, STATUS_SUCCESS);
  EXPECT_EQ(std_dst.value->delete_pending, FALSE);
  EXPECT_EQ(std_dst.value->number_of_links, 1u);

  fstest::core::UniqueHandle src2(
      ::CreateFileW(src_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle dst2(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(src2.valid() && dst2.valid());
  ASSERT_NO_FATAL_FAILURE(
      ExpectHandlesShareDataSection(src_h.get(), src2.get(), 0x11u, 0x33u));
  ASSERT_NO_FATAL_FAILURE(
      ExpectHandlesShareDataSection(dst_h.get(), dst2.get(), 0x22u, 0x44u));

  src2.reset();
  dst2.reset();
  src_h.reset();
  dst_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies kernel pre-dispatch checks reject invalid POSIX node replacements
// (type mismatch, missing FILE_SHARE_DELETE, legacy DELETE_PENDING, transferred
// FILE_DELETE_ON_CLOSE, and active SEC_IMAGE) without invoking MoveFile.
TEST(RenameFlagsSuite, PosixReplacePreDispatchRejectionsSkipMoveFile) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::vector<uint8_t> dll_bytes;
  std::string error;
  ASSERT_TRUE(LoadSystemVersionDll(&dll_bytes, &error)) << error;

  auto fs = ControllableFs::Create(L"RenPosixPreVol");
  fs->SeedFile(L"\\src.bin", {'s'});
  fs->SeedFile(L"\\src_dp.bin", {'p'});
  fs->SeedDirectory(L"\\sdir");
  fs->SeedDirectory(L"\\tdir");
  fs->SeedFile(L"\\tfile.bin", {'t'});
  fs->SeedFile(L"\\tdp.bin", {'d'});
  fs->SeedFile(L"\\tdoc.bin", {'c'});
  fs->SeedFile(L"\\timg.dll", dll_bytes);

  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, MakePosixRenameConfig(), &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  fstest::core::UniqueHandle src_h(::CreateFileW(
      mount.Path(L"src.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle sdir_h(::CreateFileW(
      mount.Path(L"sdir").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(src_h.valid() && sdir_h.valid());

  // File -> open directory (noD) -> STATUS_FILE_IS_A_DIRECTORY.
  {
    fstest::core::UniqueHandle td(::CreateFileW(
        mount.Path(L"tdir").c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(td.valid());
    EXPECT_EQ(
        fstest::core::SetRenameInfoEx(
            src_h.get(), fstest::core::VerbatimToNtPath(mount.Path(L"tdir")),
            nullptr, kPosixReplaceFlags)
            .status,
        STATUS_FILE_IS_A_DIRECTORY);
  }

  // Directory -> open file (noD) -> STATUS_NOT_A_DIRECTORY; file -> open file
  // (noD, simple and qualified) -> STATUS_SHARING_VIOLATION.
  {
    fstest::core::UniqueHandle tf(
        ::CreateFileW(mount.Path(L"tfile.bin").c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(tf.valid());
    const std::wstring nt_tf =
        fstest::core::VerbatimToNtPath(mount.Path(L"tfile.bin"));
    EXPECT_EQ(fstest::core::SetRenameInfoEx(sdir_h.get(), nt_tf, nullptr,
                                            kPosixReplaceFlags)
                  .status,
              STATUS_NOT_A_DIRECTORY);
    EXPECT_EQ(fstest::core::SetRenameInfoEx(src_h.get(), nt_tf, nullptr,
                                            kPosixReplaceFlags)
                  .status,
              STATUS_SHARING_VIOLATION);
    EXPECT_EQ(fstest::core::SetRenameInfoEx(src_h.get(), L"tfile.bin", nullptr,
                                            kPosixReplaceFlags)
                  .status,
              STATUS_SHARING_VIOLATION);
  }

  // Delete-pending + noD -> STATUS_SHARING_VIOLATION; delete-pending + RWD ->
  // STATUS_DELETE_PENDING.
  {
    const std::wstring nt_dp =
        fstest::core::VerbatimToNtPath(mount.Path(L"tdp.bin"));
    fstest::core::UniqueHandle tdp(
        ::CreateFileW(mount.Path(L"tdp.bin").c_str(), DELETE | GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(tdp.valid());
    ASSERT_EQ(fstest::core::SetDisposition(tdp.get(), true).status,
              STATUS_SUCCESS);
    EXPECT_EQ(fstest::core::SetRenameInfoEx(src_h.get(), nt_dp, nullptr,
                                            kPosixReplaceFlags)
                  .status,
              STATUS_SHARING_VIOLATION);
  }
  {
    const std::wstring nt_doc =
        fstest::core::VerbatimToNtPath(mount.Path(L"tdoc.bin"));
    auto h1 =
        fstest::core::NtOpenFilePath(nt_doc, DELETE | SYNCHRONIZE, kShareAll,
                                     fstest::nt::kFileSynchronousIoNonalert |
                                         fstest::nt::kFileDeleteOnClose);
    ASSERT_EQ(h1.status, STATUS_SUCCESS);
    auto h2 = fstest::core::NtOpenFilePath(
        nt_doc, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
        fstest::nt::kFileSynchronousIoNonalert);
    ASSERT_EQ(h2.status, STATUS_SUCCESS);
    h1.value->reset();
    EXPECT_EQ(fstest::core::SetRenameInfoEx(src_h.get(), nt_doc, nullptr,
                                            kPosixReplaceFlags)
                  .status,
              STATUS_DELETE_PENDING);
  }

  // Active SEC_IMAGE section -> STATUS_ACCESS_DENIED.
  {
    fstest::core::UniqueHandle ti(::CreateFileW(
        mount.Path(L"timg.dll").c_str(), GENERIC_READ | GENERIC_EXECUTE,
        kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(ti.valid());
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        ti.get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile view(
        ::MapViewOfFile(sec.get(), FILE_MAP_READ, 0, 0, 0));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(fstest::core::SetRenameInfoEx(
                  src_h.get(),
                  fstest::core::VerbatimToNtPath(mount.Path(L"timg.dll")),
                  nullptr, kPosixReplaceFlags)
                  .status,
              STATUS_ACCESS_DENIED);
  }

  // Legacy DELETE_PENDING source -> STATUS_ACCESS_DENIED before target type,
  // FILE_SHARE_DELETE, or RH oplock break (matching live NTFS).
  {
    fstest::core::UniqueHandle src_dp(::CreateFileW(
        mount.Path(L"src_dp.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(src_dp.valid());
    ASSERT_EQ(fstest::core::SetDisposition(src_dp.get(), true).status,
              STATUS_SUCCESS);

    fstest::core::UniqueHandle td(::CreateFileW(
        mount.Path(L"tdir").c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(td.valid());
    EXPECT_EQ(
        fstest::core::SetRenameInfoEx(
            src_dp.get(), fstest::core::VerbatimToNtPath(mount.Path(L"tdir")),
            nullptr, kPosixReplaceFlags)
            .status,
        STATUS_ACCESS_DENIED);

    fstest::core::UniqueHandle tf(
        ::CreateFileW(mount.Path(L"tfile.bin").c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(tf.valid());
    AsyncRequestGuard op_guard;
    constexpr DWORD kRh = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE;
    ASSERT_TRUE(StartPendingOplockRequest(tf.get(), kRh, &op_guard));
    EXPECT_EQ(fstest::core::SetRenameInfoEx(
                  src_dp.get(),
                  fstest::core::VerbatimToNtPath(mount.Path(L"tfile.bin")),
                  nullptr, kPosixReplaceFlags)
                  .status,
              STATUS_ACCESS_DENIED);
    EXPECT_EQ(fstest::core::SetRenameInfoEx(src_dp.get(), L"tfile.bin", nullptr,
                                            kPosixReplaceFlags)
                  .status,
              STATUS_ACCESS_DENIED);
    EXPECT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 0u),
              WAIT_TIMEOUT);
    op_guard.CancelAndDrain();
  }

  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0);
  sdir_h.reset();
  src_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

enum class PosixRhBreakAction : uint8_t { kCancel, kAckToNone, kClose };

void AckOplockToNone(HANDLE holder, DWORD wait_ms) {
  REQUEST_OPLOCK_INPUT_BUFFER ack{};
  ack.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  ack.StructureLength = sizeof(ack);
  ack.RequestedOplockLevel = 0;
  ack.Flags = REQUEST_OPLOCK_INPUT_FLAG_ACK;
  REQUEST_OPLOCK_OUTPUT_BUFFER ack_out{};
  const FsctlOutcome ack_res = SendFsctlBounded(
      holder, FSCTL_REQUEST_OPLOCK, &ack, static_cast<ULONG>(sizeof(ack)),
      &ack_out, static_cast<ULONG>(sizeof(ack_out)), wait_ms);
  ASSERT_TRUE(ack_res.succeeded_strict())
      << fstest::core::FormatNtStatus(ack_res.status);
}

void RunPosixReplaceRhBreakCase(
    const std::wstring &src_path, const std::wstring &rename_dest,
    const std::wstring &holder_path, DWORD wait_ms,
    const std::atomic<int> &move_calls, PosixRhBreakAction action,
    const std::function<void(HANDLE, HANDLE)> &after_cancel = {}) {
  constexpr DWORD kRh = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE;
  fstest::core::UniqueHandle holder(::CreateFileW(
      holder_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid());
  AsyncRequestGuard op_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kRh, &op_guard));

  auto src_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(src_path.c_str(), GENERIC_READ | DELETE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(src_h->valid());
  auto ren_st = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  ScopedWorker worker(wait_ms);
  OplockHolderCloseGuard close_guard{&op_guard, &holder};
  ASSERT_TRUE(worker.Start([src_h, rename_dest, ren_st] {
    const auto res = fstest::core::SetRenameInfoEx(src_h->get(), rename_dest,
                                                   nullptr, kPosixReplaceFlags);
    ren_st->store(res.status, std::memory_order_release);
  }));

  DWORD brk_err = ERROR_SUCCESS;
  DWORD brk_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), op_guard.req.get(), wait_ms,
                                  &brk_err, &brk_bytes));
  ASSERT_EQ(brk_err, static_cast<DWORD>(ERROR_SUCCESS));
  ASSERT_GE(brk_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER out{};
  std::memcpy(&out, op_guard.req->buf.ptr, sizeof(out));
  EXPECT_EQ(out.OriginalOplockLevel, kRh);
  EXPECT_EQ(out.NewOplockLevel, static_cast<DWORD>(OPLOCK_LEVEL_CACHE_READ));
  EXPECT_NE(out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);
  EXPECT_EQ(move_calls.load(std::memory_order_acquire), 0);

  if (action == PosixRhBreakAction::kCancel) {
    std::string cancel_err;
    ASSERT_TRUE(CancelRenameWorkerUntilDone(
        src_h->get(), worker.native_handle(), wait_ms, &cancel_err))
        << cancel_err;
    ASSERT_TRUE(cancel_err.empty()) << cancel_err;
    if (worker.joinable()) {
      ASSERT_TRUE(worker.Join(wait_ms));
    }
    EXPECT_EQ(ren_st->load(std::memory_order_acquire), STATUS_CANCELLED);
    // ACK the RH -> R break to None while keeping holder open so opening a
    // second handle for write cannot block on the unacknowledged break.
    ASSERT_NO_FATAL_FAILURE(AckOplockToNone(holder.get(), wait_ms));
    EXPECT_EQ(move_calls.load(std::memory_order_acquire), 0);
    if (after_cancel) {
      ASSERT_NO_FATAL_FAILURE(after_cancel(src_h->get(), holder.get()));
    }
    close_guard.Release();
  } else if (action == PosixRhBreakAction::kAckToNone) {
    ASSERT_NO_FATAL_FAILURE(AckOplockToNone(holder.get(), wait_ms));
    ASSERT_TRUE(worker.Join(wait_ms));
    EXPECT_EQ(ren_st->load(std::memory_order_acquire),
              STATUS_SHARING_VIOLATION);
    EXPECT_EQ(move_calls.load(std::memory_order_acquire), 0);
    close_guard.Release();
  } else {
    close_guard.Release();
    ASSERT_TRUE(worker.Join(wait_ms));
    EXPECT_EQ(ren_st->load(std::memory_order_acquire), STATUS_SUCCESS);
    EXPECT_EQ(move_calls.load(std::memory_order_acquire), 1);
  }
}

// Verifies POSIX replace breaks a target RH oplock to R before checking
// FILE_SHARE_DELETE (ACK without closing -> STATUS_SHARING_VIOLATION, close ->
// STATUS_SUCCESS, cancel while parked preserves both FCBs), and does not break
// a target RW oplock (no H).
TEST(RenameFlagsSuite, PosixReplaceBreaksTargetHandleOplockBeforeShareCheck) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  auto fs = ControllableFs::Create(L"RenPosixOpVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));
  fs->SeedFile(L"\\tgt.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));
  fs->SeedFile(L"\\src_rw.bin", std::vector<uint8_t>(16u, 0x33u));
  fs->SeedFile(L"\\tgt_rw.bin", std::vector<uint8_t>(16u, 0x44u));
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      mount.Mount(fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring src_path = mount.Path(L"src.bin");
  const std::wstring tgt_path = mount.Path(L"tgt.bin");
  const std::wstring nt_tgt = fstest::core::VerbatimToNtPath(tgt_path);
  constexpr DWORD kRw = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;

  const auto verify_sections = [&](HANDLE src_h, HANDLE holder) {
    // Neither source nor target was marked RenameOutcomeUnknown.
    fstest::core::UniqueHandle tgt2(
        ::CreateFileW(tgt_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(tgt2.valid());
    ASSERT_NO_FATAL_FAILURE(
        ExpectHandlesShareDataSection(holder, tgt2.get(), 0x22u, 0x23u));
    fstest::core::UniqueHandle src2(
        ::CreateFileW(src_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(src2.valid());
    ASSERT_NO_FATAL_FAILURE(
        ExpectHandlesShareDataSection(src_h, src2.get(), 0x11u, 0x12u));
  };
  ASSERT_NO_FATAL_FAILURE(RunPosixReplaceRhBreakCase(
      src_path, nt_tgt, tgt_path, wait_ms, *move_calls,
      PosixRhBreakAction::kCancel, verify_sections));
  ASSERT_NO_FATAL_FAILURE(
      RunPosixReplaceRhBreakCase(src_path, nt_tgt, tgt_path, wait_ms,
                                 *move_calls, PosixRhBreakAction::kAckToNone));
  ASSERT_NO_FATAL_FAILURE(
      RunPosixReplaceRhBreakCase(src_path, nt_tgt, tgt_path, wait_ms,
                                 *move_calls, PosixRhBreakAction::kClose));

  // RW (no H) on a target with FILE_SHARE_DELETE is not broken by POSIX rename.
  {
    const std::wstring tgt_rw = mount.Path(L"tgt_rw.bin");
    fstest::core::UniqueHandle holder(
        ::CreateFileW(tgt_rw.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid());
    AsyncRequestGuard op_guard;
    ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kRw, &op_guard));
    fstest::core::UniqueHandle src_rw(::CreateFileW(
        mount.Path(L"src_rw.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(src_rw.valid());
    const auto ren = fstest::core::SetRenameInfoEx(
        src_rw.get(), fstest::core::VerbatimToNtPath(tgt_rw), nullptr,
        kPosixReplaceFlags);
    EXPECT_EQ(ren.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ren.status);
    EXPECT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 0u),
              WAIT_TIMEOUT);
    op_guard.CancelAndDrain();
  }

  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies simple POSIX replace over an open target with more than 16 open
// alternate streams (spilling DokanCheckPosixRenameTargetOnce's inline FCB
// array to the heap), breaking an RH oplock on the last stream across cancel,
// ACK-to-none, and close while keeping a data section open on the first stream.
TEST(RenameFlagsSuite, PosixReplaceBreaksHandleOplockWithManyAlternateStreams) {
  constexpr size_t kStreamCount = 20;
  const auto stream_rel = [](size_t idx) {
    return std::wstring(idx < 10u ? L"tgt.bin:s0" : L"tgt.bin:s") +
           std::to_wstring(idx);
  };

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  auto fs = ControllableFs::Create(L"RenPosixAdsOpVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(16u, 0x11u));
  fs->SeedFile(L"\\tgt.bin", std::vector<uint8_t>(16u, 0x22u));
  for (size_t i = 0; i < kStreamCount; ++i) {
    const size_t len = (i == 0u) ? kSectionPageSize : 16u;
    fs->SeedFile(L"\\" + stream_rel(i),
                 std::vector<uint8_t>(len, static_cast<uint8_t>(0x30u + i)));
  }
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(
      fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms, DOKAN_OPTION_ALT_STREAM),
      &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring src_path = mount.Path(L"src.bin");
  const std::wstring tgt_path = mount.Path(L"tgt.bin");
  const std::wstring last_ads_path = mount.Path(stream_rel(kStreamCount - 1u));

  fstest::core::UniqueHandle base_h(
      ::CreateFileW(tgt_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(base_h.valid());

  std::vector<fstest::core::UniqueHandle> ads_handles;
  ads_handles.reserve(kStreamCount - 1u);
  for (size_t i = 0; i + 1u < kStreamCount; ++i) {
    const std::wstring path = mount.Path(stream_rel(i));
    fstest::core::UniqueHandle h(
        ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << "stream index=" << i;
    ads_handles.push_back(std::move(h));
  }
  fstest::core::UniqueHandle first_ads_section(::CreateFileMappingW(
      ads_handles[0].get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
  ASSERT_TRUE(first_ads_section.valid());

  // Use a simple (leaf-only) rename so DokanCheckPosixTargetAdsSections also
  // runs the simple-rename data-section flush path on the section-backed
  // stream.
  const std::wstring simple_dest = L"tgt.bin";
  ASSERT_NO_FATAL_FAILURE(
      RunPosixReplaceRhBreakCase(src_path, simple_dest, last_ads_path, wait_ms,
                                 *move_calls, PosixRhBreakAction::kCancel));
  ASSERT_NO_FATAL_FAILURE(
      RunPosixReplaceRhBreakCase(src_path, simple_dest, last_ads_path, wait_ms,
                                 *move_calls, PosixRhBreakAction::kAckToNone));
  ASSERT_NO_FATAL_FAILURE(
      RunPosixReplaceRhBreakCase(src_path, simple_dest, last_ads_path, wait_ms,
                                 *move_calls, PosixRhBreakAction::kClose));

  first_ads_section.reset();
  ads_handles.clear();
  base_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

void RunAbortedPosixReplaceDetachesTargetCase(bool use_timeout,
                                              bool race_open_after_abort) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(use_timeout ? L"RenPosixToVol"
                                               : L"RenPosixCanVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));
  fs->SeedFile(L"\\dst.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      mount.Mount(fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dst_path = mount.Path(L"dst.bin");
  const std::wstring nt_dst = fstest::core::VerbatimToNtPath(dst_path);
  fstest::core::UniqueHandle dst_h(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(dst_h.valid());
  fstest::core::UniqueHandle dst_sec(::CreateFileMappingW(
      dst_h.get(), nullptr, PAGE_READONLY, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(dst_sec.valid());
  fstest::core::UniqueViewOfFile dst_view(
      ::MapViewOfFile(dst_sec.get(), FILE_MAP_READ, 0, 0, kSectionPageSize));
  ASSERT_TRUE(dst_view.valid());
  ASSERT_TRUE(AllViewBytesEqual(dst_view.get(), kSectionPageSize, 0x11u));

  const DWORD open_flags =
      use_timeout ? FILE_ATTRIBUTE_NORMAL : FILE_FLAG_OVERLAPPED;
  const DWORD open_access =
      use_timeout ? (DELETE | SYNCHRONIZE) : static_cast<DWORD>(DELETE);
  auto src_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(mount.Path(L"src.bin").c_str(), open_access, kShareAll,
                    nullptr, OPEN_EXISTING, open_flags, nullptr));
  ASSERT_TRUE(src_h->valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto reset_ok = std::make_shared<std::atomic<bool>>(false);
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kMoveFile, [gate, reset_ok, move_calls, self_pid,
                                use_timeout](const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\SRC.BIN") {
      const int call_idx =
          move_calls->fetch_add(1, std::memory_order_acq_rel) + 1;
      if (call_idx == 1) {
        if (use_timeout && GetDokanApi().ResetTimeout(/*timeout=*/1u,
                                                      ctx.file_info) != FALSE) {
          reset_ok->store(true, std::memory_order_release);
        }
        gate->Enter();
      }
    }
    // Commit \src.bin -> \dst.bin late after the kernel aborts the IRP.
    return false;
  });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto raced_h = std::make_shared<fstest::core::UniqueHandle>();
  auto raced_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto open_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(open_done->valid());
  {
    ScopedWorker worker(wait_ms);
    ScopedWorker open_worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(worker.Start([src_h, nt_dst, rename_status] {
      const auto res = fstest::core::SetRenameInfoEx(
          src_h->get(), nt_dst, nullptr, kPosixReplaceFlags);
      rename_status->store(res.status, std::memory_order_release);
    }));

    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
    if (use_timeout) {
      EXPECT_TRUE(reset_ok->load(std::memory_order_acquire));
      ASSERT_TRUE(worker.Join(wait_ms))
          << "move_calls=" << move_calls->load(std::memory_order_acquire);
    } else {
      std::string cancel_err;
      ASSERT_TRUE(CancelRenameWorkerUntilDone(
          src_h->get(), worker.native_handle(), wait_ms, &cancel_err))
          << cancel_err;
      ASSERT_TRUE(cancel_err.empty()) << cancel_err;
    }

    if (race_open_after_abort) {
      // An open started between abort and the late MoveFile reply must stay
      // fenced behind the orphaned rename until reconciliation completes.
      ASSERT_TRUE(open_worker.Start([dst_path, raced_h, raced_err, open_done] {
        ::SetLastError(ERROR_SUCCESS);
        raced_h->reset(::CreateFileW(
            dst_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!raced_h->valid()) {
          raced_err->store(::GetLastError(), std::memory_order_release);
        }
        ::SetEvent(open_done->get());
      }));
      EXPECT_EQ(::WaitForSingleObject(open_done->get(), 150u), WAIT_TIMEOUT);
    }

    gate->ReleaseAll();
    if (worker.joinable()) {
      ASSERT_TRUE(worker.Join(wait_ms));
    }
    if (race_open_after_abort) {
      ASSERT_TRUE(open_worker.Join(wait_ms));
    }
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();

  const NTSTATUS expected =
      use_timeout ? STATUS_INSUFFICIENT_RESOURCES : STATUS_CANCELLED;
  ASSERT_EQ(rename_status->load(std::memory_order_acquire), expected)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 1);

  // Reopening \dst.bin (or draining the fenced opener) after the late commit
  // must allocate a fresh FCB instead of aliasing dst_h's DataSectionObject.
  fstest::core::UniqueHandle new_h;
  if (race_open_after_abort) {
    new_h = std::move(*raced_h);
    ASSERT_TRUE(new_h.valid()) << fstest::core::FormatWin32Error(
        raced_err->load(std::memory_order_acquire));
  } else {
    new_h.reset(::CreateFileW(dst_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              kShareAll, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(new_h.valid());
  }
  fstest::core::UniqueHandle new_sec(::CreateFileMappingW(
      new_h.get(), nullptr, PAGE_READWRITE, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(new_sec.valid());
  fstest::core::UniqueViewOfFile new_view(::MapViewOfFile(
      new_sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kSectionPageSize));
  ASSERT_TRUE(new_view.valid());
  EXPECT_TRUE(AllViewBytesEqual(new_view.get(), kSectionPageSize, 0x22u));
  EXPECT_TRUE(AllViewBytesEqual(dst_view.get(), kSectionPageSize, 0x11u));
  std::memset(new_view.get(), 0x33u, kSectionPageSize);
  EXPECT_TRUE(AllViewBytesEqual(dst_view.get(), kSectionPageSize, 0x11u));

  // Closing the detached old target FCB must not evict new_h's FCB.
  dst_view.reset();
  dst_sec.reset();
  dst_h.reset();
  fstest::core::UniqueHandle reopen(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(reopen.valid());
  ASSERT_NO_FATAL_FAILURE(
      ExpectHandlesShareDataSection(reopen.get(), new_h.get(), 0x33u, 0x44u));

  reopen.reset();
  new_view.reset();
  new_sec.reset();
  new_h.reset();
  src_h->reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies canceling or timing out an in-flight POSIX node-replacing rename
// keeps the destination fenced as an orphan until the late STATUS_SUCCESS reply
// latches RenameOutcomeUnknown on the destination FCB (including for an opener
// started between cancel and late commit) and preserves cancel/timeout status.
TEST(RenameFlagsSuite, CanceledPosixReplaceDetachesTargetFcbBeforeLateCommit) {
  ASSERT_NO_FATAL_FAILURE(RunAbortedPosixReplaceDetachesTargetCase(
      /*use_timeout=*/false, /*race_open_after_abort=*/false));
  ASSERT_NO_FATAL_FAILURE(RunAbortedPosixReplaceDetachesTargetCase(
      /*use_timeout=*/false, /*race_open_after_abort=*/true));
}

TEST(RenameFlagsSuite, TimedOutPosixReplaceDetachesTargetFcbBeforeLateCommit) {
  ASSERT_NO_FATAL_FAILURE(RunAbortedPosixReplaceDetachesTargetCase(
      /*use_timeout=*/true, /*race_open_after_abort=*/false));
  ASSERT_NO_FATAL_FAILURE(RunAbortedPosixReplaceDetachesTargetCase(
      /*use_timeout=*/true, /*race_open_after_abort=*/true));
}

void RunCanceledPosixReplaceUncommittedReplyCase(NTSTATUS reply_status,
                                                 const wchar_t *vol_label) {
  SCOPED_TRACE(fstest::core::FormatNtStatus(reply_status));
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(vol_label);
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));
  fs->SeedFile(L"\\dst.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      mount.Mount(fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dst_path = mount.Path(L"dst.bin");
  const std::wstring nt_dst = fstest::core::VerbatimToNtPath(dst_path);
  fstest::core::UniqueHandle dst_h(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  auto src_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(mount.Path(L"src.bin").c_str(), DELETE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(dst_h.valid() && src_h->valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(FsOp::kMoveFile, [gate, self_pid, reply_status](
                                   const OpContext &ctx, NTSTATUS *status_out) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\SRC.BIN") {
      gate->Enter();
      *status_out = reply_status;
      return true;
    }
    return false;
  });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    ScopedWorker worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(worker.Start([src_h, nt_dst, rename_status] {
      const auto res = fstest::core::SetRenameInfoEx(
          src_h->get(), nt_dst, nullptr, kPosixReplaceFlags);
      rename_status->store(res.status, std::memory_order_release);
    }));
    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
    std::string cancel_err;
    ASSERT_TRUE(CancelRenameWorkerUntilDone(
        src_h->get(), worker.native_handle(), wait_ms, &cancel_err))
        << cancel_err;
    ASSERT_TRUE(cancel_err.empty()) << cancel_err;
    gate->ReleaseAll();
    if (worker.joinable()) {
      ASSERT_TRUE(worker.Join(wait_ms));
    }
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();
  ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_CANCELLED);

  // Opening dst2 waits behind the orphan fence until the non-STATUS_SUCCESS
  // reply reconciles and drops the orphan without touching dst_h's FCB.
  fstest::core::UniqueHandle dst2(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(dst2.valid());
  const auto std_info = fstest::core::QueryStandardInfo(dst_h.get());
  ASSERT_TRUE(std_info.ok()) << fstest::core::FormatNtStatus(std_info.status);
  EXPECT_EQ(std_info.value->delete_pending, FALSE);
  ASSERT_NO_FATAL_FAILURE(
      ExpectHandlesShareDataSection(dst_h.get(), dst2.get(), 0x11u, 0x33u));

  dst2.reset();
  dst_h.reset();
  src_h->reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies canceling a POSIX node-replacing rename whose late MoveFile reply is
// not STATUS_SUCCESS (both STATUS_ACCESS_DENIED and non-zero NT_SUCCESS
// STATUS_REPARSE, which dokan/setfile.c and DokanConsumePendingRenameContext do
// not commit) leaves the destination FCB intact instead of splitting its
// DataSectionObject via RenameOutcomeUnknown.
TEST(RenameFlagsSuite,
     CanceledPosixReplaceDeniedByMoveFileLeavesTargetFcbIntact) {
  ASSERT_NO_FATAL_FAILURE(RunCanceledPosixReplaceUncommittedReplyCase(
      STATUS_ACCESS_DENIED, L"RenPosixDenyVol"));
  ASSERT_NO_FATAL_FAILURE(RunCanceledPosixReplaceUncommittedReplyCase(
      STATUS_REPARSE, L"RenPosixRepVol"));
}

// Verifies an empty-name reopen and a relative :stream open started on the old
// target handle while a POSIX node-replacing rename is in flight stay fenced
// behind MoveFile and then fail with STATUS_DELETE_PENDING instead of binding
// to the replacement object.
TEST(RenameFlagsSuite,
     PosixReplaceRejectsFencedRelativeCreateOnDisplacedTarget) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(L"RenPosixRelVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(16u, 0x22u));
  fs->SeedFile(L"\\dst.bin", std::vector<uint8_t>(16u, 0x11u));
  fs->SeedFile(L"\\dst.bin:ads", std::vector<uint8_t>(16u, 0x33u));

  MountConfig cfg =
      MakePosixLongRenameIrpTimeoutConfig(wait_ms, DOKAN_OPTION_ALT_STREAM);
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dst_path = mount.Path(L"dst.bin");
  const std::wstring nt_dst = fstest::core::VerbatimToNtPath(dst_path);
  auto dst_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      dst_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  auto src_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      mount.Path(L"src.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(dst_h->valid() && src_h->valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(
      FsOp::kMoveFile, [gate, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\SRC.BIN") {
          gate->Enter();
        }
        return false;
      });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto reopen_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto ads_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto reopen_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto ads_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(reopen_done->valid() && ads_done->valid());
  {
    ScopedWorker rename_worker(wait_ms);
    ScopedWorker reopen_worker(wait_ms);
    ScopedWorker ads_worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(rename_worker.Start([src_h, nt_dst, rename_status] {
      const auto res = fstest::core::SetRenameInfoEx(
          src_h->get(), nt_dst, nullptr, kPosixReplaceFlags);
      rename_status->store(res.status, std::memory_order_release);
    }));
    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));

    ASSERT_TRUE(reopen_worker.Start([dst_h, reopen_status, reopen_done] {
      const auto res = fstest::core::OpenRelative(
          dst_h->get(), L"", FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
          fstest::nt::kFileOpen, fstest::nt::kFileSynchronousIoNonalert);
      reopen_status->store(res.status, std::memory_order_release);
      ::SetEvent(reopen_done->get());
    }));
    ASSERT_TRUE(ads_worker.Start([dst_h, ads_status, ads_done] {
      const auto res = fstest::core::OpenRelative(
          dst_h->get(), L":ads", FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
          fstest::nt::kFileOpen, fstest::nt::kFileSynchronousIoNonalert);
      ads_status->store(res.status, std::memory_order_release);
      ::SetEvent(ads_done->get());
    }));
    EXPECT_EQ(::WaitForSingleObject(reopen_done->get(), 150u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(ads_done->get(), 0u), WAIT_TIMEOUT);

    gate->ReleaseAll();
    ASSERT_TRUE(rename_worker.Join(wait_ms));
    ASSERT_TRUE(reopen_worker.Join(wait_ms));
    ASSERT_TRUE(ads_worker.Join(wait_ms));
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();

  ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  EXPECT_EQ(reopen_status->load(std::memory_order_acquire),
            STATUS_DELETE_PENDING)
      << fstest::core::FormatNtStatus(
             reopen_status->load(std::memory_order_acquire));
  EXPECT_EQ(ads_status->load(std::memory_order_acquire), STATUS_DELETE_PENDING)
      << fstest::core::FormatNtStatus(
             ads_status->load(std::memory_order_acquire));

  dst_h->reset();
  src_h->reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies an in-flight POSIX node-replacing rename onto an absent destination
// fences concurrent IRP_MJ_CREATE requests so the opener lands on the renamed
// source FCB instead of being falsely marked PosixUnlinked.
TEST(RenameFlagsSuite, PosixReplaceSerializesConcurrentCreateOnAbsentTarget) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(L"RenPosixFenceVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      mount.Mount(fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dst_path = mount.Path(L"dst.bin");
  const std::wstring nt_dst = fstest::core::VerbatimToNtPath(dst_path);
  auto src_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      mount.Path(L"src.bin").c_str(), GENERIC_READ | DELETE | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(src_h->valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(
      FsOp::kMoveFile, [gate, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\SRC.BIN") {
          gate->Enter();
        }
        return false;
      });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto opened_h = std::make_shared<fstest::core::UniqueHandle>();
  auto open_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto open_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(open_done->valid());
  {
    ScopedWorker rename_worker(wait_ms);
    ScopedWorker open_worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(rename_worker.Start([src_h, nt_dst, rename_status] {
      const auto res = fstest::core::SetRenameInfoEx(
          src_h->get(), nt_dst, nullptr, kPosixReplaceFlags);
      rename_status->store(res.status, std::memory_order_release);
    }));
    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));

    ASSERT_TRUE(open_worker.Start([dst_path, opened_h, open_err, open_done] {
      ::SetLastError(ERROR_SUCCESS);
      opened_h->reset(::CreateFileW(
          dst_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, kShareAll,
          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!opened_h->valid()) {
        open_err->store(::GetLastError(), std::memory_order_release);
      }
      ::SetEvent(open_done->get());
    }));
    EXPECT_EQ(::WaitForSingleObject(open_done->get(), 150u), WAIT_TIMEOUT);

    gate->ReleaseAll();
    ASSERT_TRUE(rename_worker.Join(wait_ms));
    ASSERT_TRUE(open_worker.Join(wait_ms));
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();

  ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  ASSERT_TRUE(opened_h->valid()) << fstest::core::FormatWin32Error(
      open_err->load(std::memory_order_acquire));

  const auto std_info = fstest::core::QueryStandardInfo(opened_h->get());
  ASSERT_TRUE(std_info.ok()) << fstest::core::FormatNtStatus(std_info.status);
  EXPECT_EQ(std_info.value->delete_pending, FALSE);
  EXPECT_EQ(std_info.value->number_of_links, 1u);
  ASSERT_NO_FATAL_FAILURE(ExpectHandlesShareDataSection(
      src_h->get(), opened_h->get(), 0x22u, 0x33u));
  EXPECT_EQ(fstest::core::SetRenameInfoEx(opened_h->get(), L"dst_moved.bin",
                                          nullptr, 0u)
                .status,
            STATUS_SUCCESS);

  opened_h->reset();
  src_h->reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies a POSIX node-replacing rename drains an already-admitted
// IRP_MJ_CREATE on the destination before dispatching MoveFile so the pending
// create opens the old node on the displaced FCB rather than aliasing the
// replacement.
TEST(RenameFlagsSuite, PosixReplaceWaitsForInFlightTargetCreate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(L"RenPosixDrainVol");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));
  fs->SeedFile(L"\\dst.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      mount.Mount(fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dst_path = mount.Path(L"dst.bin");
  const std::wstring nt_dst = fstest::core::VerbatimToNtPath(dst_path);
  auto src_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      mount.Path(L"src.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(src_h->valid());

  auto create_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(create_gate->valid());
  fs->TrackGate(create_gate);
  auto gated_once = std::make_shared<std::atomic<bool>>(false);
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kCreate, [create_gate, gated_once, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\DST.BIN" &&
        !gated_once->exchange(true, std::memory_order_acq_rel)) {
      create_gate->Enter();
    }
    return false;
  });
  fs->SetHook(FsOp::kMoveFile, [move_calls](const OpContext &, NTSTATUS *) {
    move_calls->fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  auto created_h = std::make_shared<fstest::core::UniqueHandle>();
  auto create_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(rename_done->valid());
  {
    ScopedWorker create_worker(wait_ms);
    ScopedWorker rename_worker(wait_ms);
    GateReleaseGuard gate_guard(create_gate);
    ASSERT_TRUE(create_worker.Start([dst_path, created_h, create_err] {
      ::SetLastError(ERROR_SUCCESS);
      created_h->reset(::CreateFileW(
          dst_path.c_str(), GENERIC_READ | SYNCHRONIZE, kShareAll, nullptr,
          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!created_h->valid()) {
        create_err->store(::GetLastError(), std::memory_order_release);
      }
    }));
    ASSERT_TRUE(create_gate->WaitForEntries(1, wait_ms));

    ASSERT_TRUE(
        rename_worker.Start([src_h, nt_dst, rename_status, rename_done] {
          const auto res = fstest::core::SetRenameInfoEx(
              src_h->get(), nt_dst, nullptr, kPosixReplaceFlags);
          rename_status->store(res.status, std::memory_order_release);
          ::SetEvent(rename_done->get());
        }));
    EXPECT_EQ(::WaitForSingleObject(rename_done->get(), 150u), WAIT_TIMEOUT);
    EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0);

    create_gate->ReleaseAll();
    ASSERT_TRUE(create_worker.Join(wait_ms));
    ASSERT_TRUE(rename_worker.Join(wait_ms));
    ASSERT_TRUE(create_gate->WaitForDrain(wait_ms));
    EXPECT_EQ(create_gate->SafetyTimeoutCount(), 0);
  }
  fs->ClearHooks();

  ASSERT_TRUE(created_h->valid()) << fstest::core::FormatWin32Error(
      create_err->load(std::memory_order_acquire));
  ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 1);

  const auto old_bytes = fstest::core::ReadAllBytes(created_h->get());
  ASSERT_TRUE(old_bytes.ok());
  ASSERT_EQ(old_bytes.value->size(), kSectionPageSize);
  EXPECT_TRUE(
      AllViewBytesEqual(old_bytes.value->data(), kSectionPageSize, 0x11u));
  const auto old_std = fstest::core::QueryStandardInfo(created_h->get());
  ASSERT_TRUE(old_std.ok()) << fstest::core::FormatNtStatus(old_std.status);
  EXPECT_EQ(old_std.value->delete_pending, TRUE);
  EXPECT_EQ(old_std.value->number_of_links, 0u);

  fstest::core::UniqueHandle fresh_h(
      ::CreateFileW(dst_path.c_str(), GENERIC_READ | SYNCHRONIZE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(fresh_h.valid());
  const auto new_bytes = fstest::core::ReadAllBytes(fresh_h.get());
  ASSERT_TRUE(new_bytes.ok());
  ASSERT_EQ(new_bytes.value->size(), kSectionPageSize);
  EXPECT_TRUE(
      AllViewBytesEqual(new_bytes.value->data(), kSectionPageSize, 0x22u));
  const auto new_std = fstest::core::QueryStandardInfo(fresh_h.get());
  ASSERT_TRUE(new_std.ok()) << fstest::core::FormatNtStatus(new_std.status);
  EXPECT_EQ(new_std.value->delete_pending, FALSE);
  EXPECT_EQ(new_std.value->number_of_links, 1u);

  fresh_h.reset();
  created_h->reset();
  src_h->reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies that when a source FCB is POSIX-displaced while its own rename
// (\s.bin -> \x.bin) is in flight, completing the in-flight rename keeps the
// displaced source detached and marks the destination unknown so reopening
// \x.bin never aliases either the displaced source or old destination FCB.
TEST(RenameFlagsSuite, PosixReplaceOfSourceDuringInFlightRenameSkipsReinsert) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(L"RenPosixOooVol");
  fs->SeedFile(L"\\s.bin", std::vector<uint8_t>(kSectionPageSize, 0x11u));
  fs->SeedFile(L"\\x.bin", std::vector<uint8_t>(kSectionPageSize, 0x22u));
  fs->SeedFile(L"\\y.bin", std::vector<uint8_t>(kSectionPageSize, 0x33u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      mount.Mount(fs, MakePosixLongRenameIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring s_path = mount.Path(L"s.bin");
  const std::wstring x_path = mount.Path(L"x.bin");
  const std::wstring nt_s = fstest::core::VerbatimToNtPath(s_path);
  const std::wstring nt_x = fstest::core::VerbatimToNtPath(x_path);

  auto s_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      s_path.c_str(), GENERIC_READ | DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle x_h(
      ::CreateFileW(x_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(s_h->valid() && x_h.valid());
  fstest::core::UniqueHandle s_sec(::CreateFileMappingW(
      s_h->get(), nullptr, PAGE_READONLY, 0, kSectionPageSize, nullptr));
  fstest::core::UniqueHandle x_sec(::CreateFileMappingW(
      x_h.get(), nullptr, PAGE_READONLY, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(s_sec.valid() && x_sec.valid());
  fstest::core::UniqueViewOfFile s_view(
      ::MapViewOfFile(s_sec.get(), FILE_MAP_READ, 0, 0, kSectionPageSize));
  fstest::core::UniqueViewOfFile x_view(
      ::MapViewOfFile(x_sec.get(), FILE_MAP_READ, 0, 0, kSectionPageSize));
  ASSERT_TRUE(s_view.valid() && x_view.valid());
  ASSERT_TRUE(AllViewBytesEqual(s_view.get(), kSectionPageSize, 0x11u));
  ASSERT_TRUE(AllViewBytesEqual(x_view.get(), kSectionPageSize, 0x22u));

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(
      FsOp::kMoveFile, [gate, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\S.BIN") {
          gate->Enter();
        }
        return false;
      });

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    ScopedWorker worker(wait_ms);
    GateReleaseGuard gate_guard(gate);
    ASSERT_TRUE(worker.Start([s_h, nt_x, rename_status] {
      const auto res = fstest::core::SetRenameInfoEx(s_h->get(), nt_x, nullptr,
                                                     kPosixReplaceFlags);
      rename_status->store(res.status, std::memory_order_release);
    }));
    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));

    fstest::core::UniqueHandle y_h(::CreateFileW(
        mount.Path(L"y.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(y_h.valid());
    const auto displace = fstest::core::SetRenameInfoEx(
        y_h.get(), nt_s, nullptr, kPosixReplaceFlags);
    ASSERT_EQ(displace.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(displace.status);

    gate->ReleaseAll();
    ASSERT_TRUE(worker.Join(wait_ms));
    ASSERT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  }
  ASSERT_TRUE(WaitForMoveCallbackIdle(fs, wait_ms));
  fs->ClearHooks();
  ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));

  const auto s_std = fstest::core::QueryStandardInfo(s_h->get());
  ASSERT_TRUE(s_std.ok()) << fstest::core::FormatNtStatus(s_std.status);
  EXPECT_EQ(s_std.value->delete_pending, TRUE);

  fstest::core::UniqueHandle new_s(
      ::CreateFileW(s_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(new_s.valid());
  fstest::core::UniqueHandle new_s_sec(::CreateFileMappingW(
      new_s.get(), nullptr, PAGE_READONLY, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(new_s_sec.valid());
  fstest::core::UniqueViewOfFile new_s_view(
      ::MapViewOfFile(new_s_sec.get(), FILE_MAP_READ, 0, 0, kSectionPageSize));
  ASSERT_TRUE(new_s_view.valid());
  EXPECT_TRUE(AllViewBytesEqual(new_s_view.get(), kSectionPageSize, 0x33u));

  fstest::core::UniqueHandle new_x(
      ::CreateFileW(x_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(new_x.valid());
  const auto new_x_std = fstest::core::QueryStandardInfo(new_x.get());
  ASSERT_TRUE(new_x_std.ok()) << fstest::core::FormatNtStatus(new_x_std.status);
  EXPECT_EQ(new_x_std.value->delete_pending, FALSE);
  fstest::core::UniqueHandle new_x_sec(::CreateFileMappingW(
      new_x.get(), nullptr, PAGE_READWRITE, 0, kSectionPageSize, nullptr));
  ASSERT_TRUE(new_x_sec.valid());
  fstest::core::UniqueViewOfFile new_x_view(::MapViewOfFile(
      new_x_sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kSectionPageSize));
  ASSERT_TRUE(new_x_view.valid());
  EXPECT_TRUE(AllViewBytesEqual(new_x_view.get(), kSectionPageSize, 0x11u));
  std::memset(new_x_view.get(), 0x44u, kSectionPageSize);
  EXPECT_TRUE(AllViewBytesEqual(s_view.get(), kSectionPageSize, 0x11u));
  EXPECT_TRUE(AllViewBytesEqual(x_view.get(), kSectionPageSize, 0x22u));

  new_x_view.reset();
  new_x_sec.reset();
  new_x.reset();
  new_s_view.reset();
  new_s_sec.reset();
  new_s.reset();
  x_view.reset();
  x_sec.reset();
  x_h.reset();
  s_view.reset();
  s_sec.reset();
  s_h->reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

// Verifies POSIX-replacing an open empty directory clears armed
// directory-change waiters on both the directory and its ::$INDEX_ALLOCATION
// alias with STATUS_NOTIFY_CLEANUP, and rejects subsequent watches and relative
// opens.
TEST(RenameFlagsSuite, PosixReplaceDirectoryCleansUpArmedNotifyWaiter) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenPosixDirVol");
  fs->SeedDirectory(L"\\sd");
  fs->SeedDirectory(L"\\ed");
  fs->SeedDirectory(L"\\ed::$INDEX_ALLOCATION");

  MountConfig cfg = MakePosixRenameConfig(DOKAN_OPTION_ALT_STREAM);
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring ed_path = mount.Path(L"ed");
  const std::wstring idx_path = mount.Path(L"ed::$INDEX_ALLOCATION");
  constexpr DWORD kWatchFlags =
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED;
  fstest::core::UniqueHandle ed_h(
      ::CreateFileW(ed_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                    kShareAll, nullptr, OPEN_EXISTING, kWatchFlags, nullptr));
  fstest::core::UniqueHandle idx_h(::CreateFileW(
      idx_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, kShareAll,
      nullptr, OPEN_EXISTING, kWatchFlags, nullptr));
  ASSERT_TRUE(ed_h.valid() && idx_h.valid());
  AsyncRequestGuard watch_guard{
      ed_h.get(), std::make_unique<AsyncRequest>(kRenameNotifyBufSize)};
  AsyncRequestGuard idx_watch_guard{
      idx_h.get(), std::make_unique<AsyncRequest>(kRenameNotifyBufSize)};
  ASSERT_TRUE(watch_guard.req->valid() && idx_watch_guard.req->valid());
  ASSERT_TRUE(ArmDirWatch(ed_h.get(), watch_guard.req.get(),
                          FILE_NOTIFY_CHANGE_FILE_NAME));
  ASSERT_TRUE(ArmDirWatch(idx_h.get(), idx_watch_guard.req.get(),
                          FILE_NOTIFY_CHANGE_FILE_NAME));

  {
    fstest::core::UniqueHandle sd_h(::CreateFileW(
        mount.Path(L"sd").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(sd_h.valid());
    const auto ren = fstest::core::SetRenameInfoEx(
        sd_h.get(), fstest::core::VerbatimToNtPath(ed_path), nullptr,
        kPosixReplaceFlags);
    ASSERT_EQ(ren.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ren.status);
  }

  auto expect_notify_cleanup = [&](HANDLE h, AsyncRequest *req,
                                   const char *label) {
    SCOPED_TRACE(label);
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0xFFFFu;
    ASSERT_TRUE(WaitOverlappedError(h, req, timeout_ms, &err, &bytes));
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS));
    EXPECT_EQ(bytes, 0u);
    const auto internal_st = static_cast<NTSTATUS>(req->ov.Internal);
    EXPECT_EQ(internal_st, STATUS_NOTIFY_CLEANUP)
        << fstest::core::FormatNtStatus(internal_st);
  };
  ASSERT_NO_FATAL_FAILURE(
      expect_notify_cleanup(ed_h.get(), watch_guard.req.get(), "base_dir"));
  ASSERT_NO_FATAL_FAILURE(expect_notify_cleanup(
      idx_h.get(), idx_watch_guard.req.get(), "index_allocation"));

  ASSERT_TRUE(
      fstest::core::WriteFileContents(mount.Path(L"ed\\newchild.txt"), "x")
          .ok());
  EXPECT_EQ(fstest::core::OpenRelative(ed_h.get(), L"newchild.txt",
                                       FILE_READ_ATTRIBUTES, kShareAll,
                                       fstest::nt::kFileOpen, 0)
                .status,
            STATUS_DELETE_PENDING);

  // Re-arming a watch on the displaced directory or its index alias fails with
  // STATUS_DELETE_PENDING (mapped to ERROR_ACCESS_DENIED).
  auto expect_rearm_denied = [&](HANDLE h, AsyncRequest *req,
                                 const char *label) {
    SCOPED_TRACE(label);
    ::SetLastError(ERROR_SUCCESS);
    if (!ArmDirWatch(h, req, FILE_NOTIFY_CHANGE_FILE_NAME)) {
      EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ACCESS_DENIED));
      return;
    }
    DWORD rearm_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(h, req, timeout_ms, &rearm_err));
    EXPECT_EQ(rearm_err, static_cast<DWORD>(ERROR_ACCESS_DENIED));
  };
  ASSERT_NO_FATAL_FAILURE(
      expect_rearm_denied(ed_h.get(), watch_guard.req.get(), "base_dir"));
  ASSERT_NO_FATAL_FAILURE(expect_rearm_denied(
      idx_h.get(), idx_watch_guard.req.get(), "index_allocation"));

  idx_watch_guard.CancelAndDrain();
  watch_guard.CancelAndDrain();
  idx_h.reset();
  ed_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunSdkPosixOptionGateCase(bool enable_posix) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs =
      ControllableFs::Create(enable_posix ? L"SdkPosixOn" : L"SdkPosixOff");
  fs->SeedFile(L"\\src.bin", std::vector<uint8_t>{'a', 'b'});
  fs->SeedFile(L"\\disp.bin", std::vector<uint8_t>{'c'});

  struct Observed {
    std::mutex mu;
    std::vector<ULONG> move_flags;
    std::atomic<int> disp_calls{0};
  };
  auto observed = std::make_shared<Observed>();
  fs->SetHook(FsOp::kMoveFile, [observed](const OpContext &ctx, NTSTATUS *) {
    std::lock_guard<std::mutex> lock(observed->mu);
    observed->move_flags.push_back(ctx.rename_flags);
    return false;
  });
  fs->SetHook(FsOp::kSetDisposition, [observed](const OpContext &, NTSTATUS *) {
    observed->disp_calls.fetch_add(1, std::memory_order_acq_rel);
    return false;
  });

  MountConfig cfg;
  if (enable_posix) {
    cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME;
  }
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    fstest::core::UniqueHandle src_h(
        ::CreateFileW(mount.Path(L"src.bin").c_str(),
                      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(src_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const ULONG kPosix = fstest::nt::kFileRenamePosixSemantics;
    const ULONG kPosixReplace = fstest::nt::kFileRenameReplaceIfExists | kPosix;
    if (!enable_posix) {
      for (const ULONG flags : {kPosix, kPosixReplace}) {
        SCOPED_TRACE(flags);
        const auto res = fstest::core::SetRenameInfoEx(
            src_h.get(), L"posix_dst.bin", nullptr, flags);
        EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED)
            << fstest::core::FormatNtStatus(res.status);
      }
      {
        std::lock_guard<std::mutex> lock(observed->mu);
        EXPECT_TRUE(observed->move_flags.empty());
      }
      const auto plain =
          fstest::core::SetRenameInfoEx(src_h.get(), L"plain_dst.bin", nullptr,
                                        fstest::nt::kFileRenameReplaceIfExists);
      EXPECT_EQ(plain.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(plain.status);
      std::lock_guard<std::mutex> lock(observed->mu);
      ASSERT_EQ(observed->move_flags.size(), 1u);
      EXPECT_EQ(observed->move_flags[0],
                fstest::nt::kFileRenameReplaceIfExists);
    } else {
      const auto r1 = fstest::core::SetRenameInfoEx(
          src_h.get(), L"posix_dst.bin", nullptr, kPosix);
      EXPECT_EQ(r1.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(r1.status);
      const auto r2 = fstest::core::SetRenameInfoEx(
          src_h.get(), L"posix_dst2.bin", nullptr, kPosixReplace);
      EXPECT_EQ(r2.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(r2.status);
      std::lock_guard<std::mutex> lock(observed->mu);
      ASSERT_EQ(observed->move_flags.size(), 2u);
      EXPECT_EQ(observed->move_flags[0], kPosix);
      EXPECT_EQ(observed->move_flags[1], kPosixReplace);
    }
  }

  if (fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1709) {
    fstest::core::UniqueHandle disp_h(::CreateFileW(
        mount.Path(L"disp.bin").c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(disp_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    const auto disp_res = fstest::core::SetDispositionEx(
        disp_h.get(), fstest::nt::kFileDispositionDelete |
                          fstest::nt::kFileDispositionPosixSemantics);
    EXPECT_EQ(disp_res.status, STATUS_NOT_SUPPORTED)
        << fstest::core::FormatNtStatus(disp_res.status);
    EXPECT_EQ(observed->disp_calls.load(std::memory_order_acquire), 0);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(RenameFlagsSuite,
     SdkOptionGatesPosixRenameAndKeepsPosixDispositionRejected) {
  {
    SCOPED_TRACE("without_DOKAN_OPTION_POSIX_UNLINK_RENAME");
    ASSERT_NO_FATAL_FAILURE(RunSdkPosixOptionGateCase(/*enable_posix=*/false));
  }
  {
    SCOPED_TRACE("with_DOKAN_OPTION_POSIX_UNLINK_RENAME");
    ASSERT_NO_FATAL_FAILURE(RunSdkPosixOptionGateCase(/*enable_posix=*/true));
  }
}

}  // namespace
}  // namespace dokan_driver_test
