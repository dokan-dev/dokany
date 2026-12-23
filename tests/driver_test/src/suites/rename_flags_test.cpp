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

#include "harness/controllable_fs.h"
#include "harness/dokan_headers.h"
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/os_info.h"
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
constexpr ULONG kFileFsAttributeInfoClass =
    static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);

struct CapturedWireRename {
  ULONG info_class = 0;
  ULONG flags = 0;
  ULONG buffer_length = 0;
  ULONG file_name_length = 0;
  BOOLEAN replace_if_exists = FALSE;
  bool payload_truncated = false;
};

struct RawRenamePumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  fstest::core::UniqueHandle dispatch_ready;
  DWORD self_pid = 0;
  DWORD timeout_ms = 15000;
  std::atomic<bool> stop{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<NTSTATUS> trailing_status{STATUS_SUCCESS};
  std::atomic<bool> trailing_timed_out{false};
  std::atomic<size_t> unexpected_rename_events{0};
  std::mutex mu;
  std::vector<CapturedWireRename> captures;
  std::vector<std::string> unhandled_trace;
};

struct RawReplyBuffer {
  std::vector<uint64_t> words;
  ULONG byte_size = 0;

  EVENT_INFORMATION *Reset(ULONG serial_number, ULONG64 context,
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
    reply->StructSize = byte_size;
    reply->SerialNumber = serial_number;
    reply->Context = context;
    reply->BufferLength = payload_bytes;
    return reply;
  }

  uint8_t *payload() noexcept {
    return reinterpret_cast<uint8_t *>(words.data()) +
           offsetof(EVENT_INFORMATION, Buffer);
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
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ev->Context);
    reply->Status = STATUS_INFO_LENGTH_MISMATCH;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, ev->Context, payload_bytes);
  std::memcpy(reply_buf->payload(), payload, payload_bytes);
  reply->Status = STATUS_SUCCESS;
}

// On observed builds (Windows 10 build 19045 and Windows 11 build 26200),
// Windows issues pre-rename query IRPs and aborts NtSetInformationFile before
// IRP_MJ_SET_INFORMATION if these queries fail with STATUS_NOT_IMPLEMENTED.
void HandleRawQueryInformation(RawRenamePumpState *st, const EVENT_CONTEXT *ev,
                               RawReplyBuffer *reply_buf) {
  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const bool is_dir = (ev->Context == kRootRenameTargetContext);
  const ULONG attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
  if (info_class == kFileBasicInfoClass) {
    fstest::nt::FileBasicInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  if (info_class == kFileStandardInfoClass) {
    fstest::nt::FileStandardInfo info{};
    info.number_of_links = 1;
    info.directory = is_dir ? TRUE : FALSE;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  if (info_class == kFileAttributeTagInfoClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  RecordUnhandledEvent(st, ev, info_class);
  reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
      STATUS_NOT_IMPLEMENTED;
}

void HandleRawQueryVolumeInformation(RawRenamePumpState *st,
                                     const EVENT_CONTEXT *ev,
                                     RawReplyBuffer *reply_buf) {
  const ULONG fs_class = ev->Operation.Volume.FsInformationClass;
  if (fs_class != kFileFsAttributeInfoClass) {
    RecordUnhandledEvent(st, ev, fs_class);
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_NOT_IMPLEMENTED;
    return;
  }
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kFsNameBytes =
      static_cast<ULONG>((std::size(kFsName) - 1u) * sizeof(wchar_t));
  constexpr size_t kNameOffset =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  constexpr ULONG kRequired = static_cast<ULONG>(kNameOffset + kFsNameBytes);
  if (ev->Operation.Volume.BufferLength < kRequired) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_BUFFER_TOO_SMALL;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, ev->Context, kRequired);
  fstest::nt::FileFsAttributeInfo header{};
  header.file_system_attributes =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
  header.maximum_component_name_length = 255;
  header.file_system_name_length = kFsNameBytes;
  uint8_t *out = reply_buf->payload();
  std::memcpy(out, &header, kNameOffset);
  std::memcpy(out + kNameOffset, kFsName, kFsNameBytes);
  reply->Status = STATUS_SUCCESS;
}

void HandleRawRename(RawRenamePumpState *st, const uint8_t *buf,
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
    } else {
      entry.payload_truncated = true;
    }
  } else {
    entry.payload_truncated = true;
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->captures.push_back(entry);
  }
  if (name_bytes == 0u) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_INVALID_PARAMETER;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, ev->Context, name_bytes);
  std::memcpy(reply_buf->payload(), buf + offset + kMinRenameBytes, name_bytes);
  reply->Status = STATUS_SUCCESS;
}

bool IsSelfRenameEvent(const EVENT_CONTEXT *ev, DWORD self_pid) noexcept {
  if (ev->MajorFunction != kIrpMjSetInformation || ev->ProcessId != self_pid) {
    return false;
  }
  const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
  return info_class == kFileRenameInfoClass ||
         info_class == kFileRenameInfoExClass;
}

void HandleRawEvent(RawRenamePumpState *st, const uint8_t *buf,
                    ULONG_PTR bytes_received, const EVENT_CONTEXT *ev,
                    RawReplyBuffer *reply_buf) {
  if (ev->MajorFunction == kIrpMjCreate) {
    ::SetEvent(st->dispatch_ready.get());
    const bool wants_delete =
        ev->ProcessId == st->self_pid &&
        (ev->Operation.Create.SecurityContext.DesiredAccess & DELETE) != 0u;
    const bool is_dir =
        (ev->Operation.Create.CreateOptions & FILE_DIRECTORY_FILE) != 0u;
    ULONG64 ctx = kDefaultContext;
    if (wants_delete) {
      ctx = is_dir ? kRootRenameTargetContext : kRenameTargetContext;
    }
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ctx);
    reply->Status = STATUS_SUCCESS;
    if (is_dir) {
      reply->Operation.Create.Flags = DOKAN_FILE_DIRECTORY;
    }
    reply->Operation.Create.Information =
        static_cast<ULONG>(fstest::nt::kFileOpened);
    return;
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status = STATUS_SUCCESS;
    return;
  }
  if (ev->MajorFunction == kIrpMjQueryInformation) {
    HandleRawQueryInformation(st, ev, reply_buf);
    return;
  }
  if (ev->MajorFunction == kIrpMjQueryVolumeInformation) {
    HandleRawQueryVolumeInformation(st, ev, reply_buf);
    return;
  }
  if (IsSelfRenameEvent(ev, st->self_pid)) {
    if (ev->Context == kRenameTargetContext) {
      HandleRawRename(st, buf, bytes_received, ev, reply_buf);
      return;
    }
    st->unexpected_rename_events.fetch_add(1u, std::memory_order_acq_rel);
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_UNSUCCESSFUL;
    return;
  }
  const ULONG info_class = (ev->MajorFunction == kIrpMjSetInformation)
                               ? ev->Operation.SetFile.FileInformationClass
                               : 0UL;
  RecordUnhandledEvent(st, ev, info_class);
  reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
      STATUS_NOT_IMPLEMENTED;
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
    if (ev->MajorFunction == kIrpMjClose) {
      continue;
    }
    HandleRawEvent(st.get(), out_buf.data(), res.information, ev, &reply_buf);
    in_ptr = reply_buf.data();
    in_size = reply_buf.byte_size;
  }
  if (in_ptr != nullptr) {
    const FsctlOutcome trailing =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr,
                         in_size, nullptr, 0, st->timeout_ms);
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

constexpr std::array<ULONG, 5> kValidExFlagCases = {
    0x00000000UL,
    fstest::nt::kFileRenameReplaceIfExists,
    fstest::nt::kFileRenameIgnoreReadonlyAttribute,
    fstest::nt::kFileRenameForceResizeSourceSr,
    fstest::nt::kFileRenameReplaceIfExists |
        fstest::nt::kFileRenameIgnoreReadonlyAttribute |
        fstest::nt::kFileRenameForceResizeSourceSr,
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

// Verifies on the raw FSCTL_EVENT_PROCESS_N_PULL wire payload that
// dokan3.sys forwards all defined FileRenameInformationEx flags (including
// bits >= 8), rejects undefined flag bits at dispatch with
// STATUS_NOT_SUPPORTED before reaching user mode, copies only byte-0
// ReplaceIfExists (leaving upper bytes zero even when input padding is
// non-zero) for legacy FileRenameInformation, sizes rename frames in a single
// pass without double-counting SetFile.Length, and rejects volume-root renames
// with STATUS_ACCESS_DENIED before emitting a wire event.
// Each valid rename completes with STATUS_SUCCESS to a fresh target name
// because on observed builds (Windows 10 build 19045 and Windows 11 build
// 26200), Windows retries failing rename IRPs when
// FILE_RENAME_REPLACE_IF_EXISTS is set.
TEST(RenameFlagsSuite, RawWirePreservesExFlagsAndZeroesLegacyUpperBytes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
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

  auto handle =
      OpenNtObject(nt_prefix + MakeStepName(0), DELETE | SYNCHRONIZE, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(handle.ok()) << fstest::core::FormatNtStatus(handle.status);

  ExerciseRenameFlagCases(handle.value->get(), st.get());
  ExerciseRawLargeAndRootRename(handle.value->get(), nt_prefix, st.get());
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

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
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

    // 2. Oversized simple rename whose destination exceeds
    // EVENT_CONTEXT_MAX_SIZE (32600-byte leaf <= 65534 max UNICODE_STRING).
    const std::wstring huge_leaf(16300u, L'z');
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

}  // namespace
}  // namespace dokan_driver_test
