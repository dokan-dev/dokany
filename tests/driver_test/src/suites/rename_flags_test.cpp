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
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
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
  if (info_class == kFileBasicInfoClass) {
    fstest::nt::FileBasicInfo info{};
    info.file_attributes = FILE_ATTRIBUTE_NORMAL;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  if (info_class == kFileStandardInfoClass) {
    fstest::nt::FileStandardInfo info{};
    info.number_of_links = 1;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  if (info_class == kFileAttributeTagInfoClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = FILE_ATTRIBUTE_NORMAL;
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

bool IsTargetRenameEvent(const EVENT_CONTEXT *ev, DWORD self_pid) noexcept {
  if (ev->MajorFunction != kIrpMjSetInformation || ev->ProcessId != self_pid ||
      ev->Context != kRenameTargetContext) {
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
    const ULONG64 ctx = wants_delete ? kRenameTargetContext : kDefaultContext;
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ctx);
    reply->Status = STATUS_SUCCESS;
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
  if (IsTargetRenameEvent(ev, st->self_pid)) {
    HandleRawRename(st, buf, bytes_received, ev, reply_buf);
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

constexpr std::array<ULONG, 7> kExFlagCases = {
    0x00000000UL,
    fstest::nt::kFileRenameReplaceIfExists,
    fstest::nt::kFileRenameIgnoreReadonlyAttribute,
    fstest::nt::kFileRenameForceResizeSourceSr,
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
  for (const ULONG flags : kExFlagCases) {
    SCOPED_TRACE(testing::Message() << "ex flags=0x" << std::hex << flags);
    const std::wstring target = MakeStepName(++step);
    const auto res =
        fstest::core::SetRenameInfoEx(handle, target, nullptr, flags);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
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

// Verifies on the raw FSCTL_EVENT_PROCESS_N_PULL wire payload that
// PopulateRenameFlags copies all 32 Flags bits for FileRenameInformationEx and
// copies only byte-0 ReplaceIfExists (leaving upper bytes zero even when input
// padding is non-zero) for legacy FileRenameInformation.
// Each rename completes with STATUS_SUCCESS to a fresh target name because on
// observed builds (Windows 10 build 19045 and Windows 11 build 26200), Windows
// retries failing rename IRPs when FILE_RENAME_REPLACE_IF_EXISTS is set.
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
  ASSERT_EQ(captures.size(), kExFlagCases.size() + kLegacyReplaceCases.size())
      << "unhandled=" << FormatUnhandledTrace(st.get());
  for (size_t i = 0; i < kExFlagCases.size(); ++i) {
    EXPECT_FALSE(captures[i].payload_truncated) << "index=" << i;
    EXPECT_EQ(captures[i].info_class, kFileRenameInfoExClass) << "index=" << i;
    EXPECT_EQ(captures[i].flags, kExFlagCases[i]) << "index=" << i;
  }
  for (size_t i = 0; i < kLegacyReplaceCases.size(); ++i) {
    const size_t idx = kExFlagCases.size() + i;
    EXPECT_FALSE(captures[idx].payload_truncated) << "index=" << idx;
    EXPECT_EQ(captures[idx].info_class, kFileRenameInfoClass)
        << "index=" << idx;
    EXPECT_EQ(captures[idx].replace_if_exists,
              static_cast<BOOLEAN>(kLegacyReplaceCases[i]))
        << "index=" << idx;
    EXPECT_EQ(captures[idx].flags, static_cast<ULONG>(kLegacyReplaceCases[i]))
        << "index=" << idx;
  }
}

// Verifies end-to-end delivery through dokan3.sys and dokan3.dll into
// DOKAN_OPERATIONS::MoveFile for both FileRenameInformationEx and legacy
// FileRenameInformation.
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
  std::vector<ULONG> expected(kExFlagCases.begin(), kExFlagCases.end());
  for (const bool replace : kLegacyReplaceCases) {
    expected.push_back(replace ? fstest::nt::kFileRenameReplaceIfExists : 0UL);
  }
  EXPECT_EQ(observed, expected);
}

}  // namespace
}  // namespace dokan_driver_test
