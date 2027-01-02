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
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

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
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::CreateWin32File;
using fstest::core::EqualsIgnoreCase;
using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::QueryFixedFileInfo;
using fstest::core::QueryStandardInfo;
using fstest::core::QueryWin32Attributes;
using fstest::core::ReadFileContents;
using fstest::core::SetAllocationSizeNt;
using fstest::core::SetDisposition;
using fstest::core::SetDispositionEx;
using fstest::core::SetEndOfFileNt;
using fstest::core::SetFixedFileInfo;
using fstest::core::UniqueHandle;
using fstest::core::UniqueViewOfFile;
using fstest::core::WriteFileContents;
using fstest::nt::FileInfoClass;

constexpr uint8_t kSentinelByte = 0xA5u;
constexpr LONGLONG kSeededFileSize = 8192;

constexpr size_t kFileAllHeaderBytes =
    offsetof(fstest::nt::FileAllInfo, name_information) +
    offsetof(fstest::nt::FileNameInfo, file_name);
constexpr size_t kFileAllAllocSizeOffset =
    offsetof(fstest::nt::FileAllInfo, standard_information) +
    offsetof(fstest::nt::FileStandardInfo, allocation_size);
constexpr size_t kFileAllEndOfFileOffset =
    offsetof(fstest::nt::FileAllInfo, standard_information) +
    offsetof(fstest::nt::FileStandardInfo, end_of_file);
static_assert(kFileAllHeaderBytes == 100u);
static_assert(sizeof(fstest::nt::FileAllInfo) == 104u);
static_assert(sizeof(fstest::nt::FileBasicInfo) == 40u);
static_assert(sizeof(fstest::nt::FileStandardInfo) == 24u);
static_assert(sizeof(fstest::nt::FileInternalInfo) == 8u);
static_assert(sizeof(fstest::nt::FileEaInfo) == 4u);
static_assert(sizeof(fstest::nt::FileNetworkOpenInfo) == 56u);
static_assert(sizeof(fstest::nt::FileAttributeTagInfo) == 8u);
static_assert(sizeof(fstest::nt::FileStandardLinkInfo) == 12u);
static_assert(sizeof(fstest::nt::FileIdInfo) == 24u);
static_assert(sizeof(fstest::nt::FileStatInfo) == 72u);
static_assert(sizeof(fstest::nt::FileStatLxInfo) == 96u);
static_assert(offsetof(fstest::nt::FileStatInfo, allocation_size) == 40u);
static_assert(offsetof(fstest::nt::FileStatInfo, end_of_file) == 48u);
static_assert(offsetof(fstest::nt::FileStatLxInfo, allocation_size) == 40u);
static_assert(offsetof(fstest::nt::FileStatLxInfo, end_of_file) == 48u);
constexpr size_t kFileStreamHeaderBytes =
    offsetof(fstest::nt::FileStreamInfo, stream_name);
static_assert(kFileStreamHeaderBytes == 24u);
static_assert(sizeof(fstest::nt::FileStreamInfo) == 32u);

// WDK <ntifs.h> FilePipeInformation (23), FileNetworkPhysicalNameInformation
// (49), and FileRemoteProtocolInformation (55).
constexpr auto kFilePipeInfoClass = static_cast<FileInfoClass>(23UL);
constexpr auto kFileNetworkPhysicalNameInfoClass =
    static_cast<FileInfoClass>(49UL);
constexpr auto kFileRemoteProtocolInfoClass = static_cast<FileInfoClass>(55UL);

struct FileNetworkPhysicalNameInfo {
  ULONG file_name_length;
  WCHAR file_name[1];
};
constexpr size_t kNetPhysNameHeaderBytes =
    offsetof(FileNetworkPhysicalNameInfo, file_name);
static_assert(kNetPhysNameHeaderBytes == 4u);

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjRead = 0x03;
constexpr UCHAR kIrpMjWrite = 0x04;
constexpr UCHAR kIrpMjQueryInformation = 0x05;
constexpr UCHAR kIrpMjSetInformation = 0x06;
constexpr UCHAR kIrpMjQueryVolumeInformation = 0x0A;
constexpr UCHAR kIrpMjCleanup = 0x12;

constexpr ULONG64 kRootContext = 1;
constexpr ULONG64 kTargetContext = 2;
constexpr ULONG64 kSentinelContext = 3;
constexpr ULONG64 kOtherContext = 4;
constexpr ULONG64 kTargetBgContext = 5;
constexpr ULONG64 kDirContext = 6;
constexpr ULONG64 kDirSentinelContext = 7;
constexpr ULONG64 kDirBgContext = 8;

constexpr ULONG kFileBasicInfoClass =
    static_cast<ULONG>(FileInfoClass::FileBasicInformation);
constexpr ULONG kFileStandardInfoClass =
    static_cast<ULONG>(FileInfoClass::FileStandardInformation);
constexpr ULONG kFileAllInfoClass =
    static_cast<ULONG>(FileInfoClass::FileAllInformation);
constexpr ULONG kFileNetworkOpenInfoClass =
    static_cast<ULONG>(FileInfoClass::FileNetworkOpenInformation);
constexpr ULONG kFileAttributeTagInfoClass =
    static_cast<ULONG>(FileInfoClass::FileAttributeTagInformation);
constexpr ULONG kFileDispositionInfoClass =
    static_cast<ULONG>(FileInfoClass::FileDispositionInformation);
constexpr ULONG kFileDispositionInfoExClass =
    static_cast<ULONG>(FileInfoClass::FileDispositionInformationEx);
constexpr ULONG kFileAllocationInfoClass =
    static_cast<ULONG>(FileInfoClass::FileAllocationInformation);
constexpr ULONG kFileEndOfFileInfoClass =
    static_cast<ULONG>(FileInfoClass::FileEndOfFileInformation);
constexpr ULONG kFileFsAttributeInfoClass =
    static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);

struct AlignedByteBuffer {
  std::vector<uint64_t> words;
  size_t byte_len = 0;

  explicit AlignedByteBuffer(size_t bytes, uint8_t fill = kSentinelByte)
      : words((bytes + sizeof(uint64_t) - 1u) / sizeof(uint64_t) + 1u, 0u),
        byte_len(bytes) {
    if (byte_len > 0u) {
      std::memset(data(), fill, byte_len);
    }
  }

  uint8_t *data() noexcept { return reinterpret_cast<uint8_t *>(words.data()); }
  const uint8_t *data() const noexcept {
    return reinterpret_cast<const uint8_t *>(words.data());
  }
};

bool AllBytesEqual(const uint8_t *buf, size_t start, size_t end,
                   uint8_t expected) noexcept {
  for (size_t i = start; i < end; ++i) {
    if (buf[i] != expected) {
      return false;
    }
  }
  return true;
}

std::wstring ExtractWideString(const uint8_t *src, size_t byte_count) {
  std::wstring out(byte_count / sizeof(wchar_t), L'\0');
  if (byte_count > 0u) {
    std::memcpy(out.data(), src, out.size() * sizeof(wchar_t));
  }
  return out;
}

struct IoManagerFileFields {
  ACCESS_MASK access_flags = 0;
  ULONG mode = 0;
  ULONG alignment_requirement = 0;
};

void QueryIoManagerFields(HANDLE handle, IoManagerFileFields *out) {
  const auto access = QueryFixedFileInfo<fstest::nt::FileAccessInfo>(
      handle, FileInfoClass::FileAccessInformation);
  ASSERT_TRUE(access.ok()) << FormatNtStatus(access.status);
  const auto mode = QueryFixedFileInfo<fstest::nt::FileModeInfo>(
      handle, FileInfoClass::FileModeInformation);
  ASSERT_TRUE(mode.ok()) << FormatNtStatus(mode.status);
  const auto align = QueryFixedFileInfo<fstest::nt::FileAlignmentInfo>(
      handle, FileInfoClass::FileAlignmentInformation);
  ASSERT_TRUE(align.ok()) << FormatNtStatus(align.status);
  out->access_flags = access.value->access_flags;
  out->mode = mode.value->mode;
  out->alignment_requirement = align.value->alignment_requirement;
}

NTSTATUS SetFilePositionNt(HANDLE handle, LONGLONG offset) {
  fstest::nt::FilePositionInfo pos{};
  pos.current_byte_offset.QuadPart = offset;
  return SetFixedFileInfo(handle, FileInfoClass::FilePositionInformation, pos)
      .status;
}

void ExpectFilePositionEq(HANDLE handle, LONGLONG expected) {
  const auto res = QueryFixedFileInfo<fstest::nt::FilePositionInfo>(
      handle, FileInfoClass::FilePositionInformation);
  ASSERT_TRUE(res.ok()) << FormatNtStatus(res.status);
  EXPECT_EQ(res.value->current_byte_offset.QuadPart, expected);
}

std::wstring MakeUniqueUncShare(const wchar_t *tag) {
  static std::atomic<uint64_t> counter{0};
  const uint64_t seq = counter.fetch_add(1u, std::memory_order_relaxed) + 1u;
  return std::wstring(L"\\dkfi") + tag +
         std::to_wstring(::GetCurrentProcessId()) + L"_" +
         std::to_wstring(seq) + L"\\share";
}

bool MountLocal(ScopedMount *mount, const std::shared_ptr<ControllableFs> &fs,
                ULONG64 extra_options, DWORD timeout_ms, std::string *error) {
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = extra_options;
  return mount->Mount(fs, cfg, error) &&
         WaitForDispatchReady(fs, *mount, timeout_ms, error);
}

bool MountNetwork(ScopedMount *mount, const std::shared_ptr<ControllableFs> &fs,
                  const std::wstring &unc_name, DWORD timeout_ms,
                  std::string *error) {
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = unc_name;
  return mount->Mount(fs, cfg, error) &&
         WaitForDispatchReady(fs, *mount, timeout_ms, error);
}

// ---------------------------------------------------------------------------
// Raw FSCTL_EVENT_PROCESS_N_PULL pump for query-completion regression tests
// ---------------------------------------------------------------------------

struct InjectedQueryPlan {
  bool armed = false;
  ULONG info_class = 0;
  ULONG expected_request_len = 0;
  NTSTATUS status = STATUS_SUCCESS;
  ULONG payload_bytes = 0;
  bool spoof_all_info = false;
  bool has_custom_payload = false;
  std::vector<uint8_t> custom_payload;
};

struct DeferredQueryState {
  bool armed = false;
  ULONG info_class = 0;
  ULONG expected_request_len = 0;
  bool captured = false;
  ULONG64 serial = 0;
  ULONG64 context = 0;
  ULONG captured_info_class = 0;
};

struct DeferredWriteState {
  bool armed = false;
  LONGLONG expected_end = 0;
  bool captured = false;
  ULONG64 serial = 0;
  ULONG64 context = 0;
  ULONG length = 0;
  LONGLONG end_offset = 0;
};

enum class DeferredOpKind {
  kNone,
  kSetSize,
  kOverwriteCreate,
  kOpenCreate,
};

struct DeferredOpState {
  DeferredOpKind kind = DeferredOpKind::kNone;
  bool captured = false;
  ULONG64 serial = 0;
  ULONG64 context = 0;
  ULONG create_info = 0;
};

struct InjectedSetFilePlan {
  bool armed = false;
  ULONG64 context = kTargetContext;
  ULONG info_class = 0;
  NTSTATUS status = STATUS_SUCCESS;
  ULONG flags = 0;
  ULONG outcome = 0;
  ULONG notify_filter = 0;
  ULONG reserved0 = 0;
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
};

struct InjectedCreatePlan {
  bool armed = false;
  ULONG disposition = 0;
  NTSTATUS status = STATUS_SUCCESS;
  ULONG create_info = 0;
  ULONG flags = 0;
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
};

struct InjectedCleanupPlan {
  bool armed = false;
  ULONG64 context = 0;
  NTSTATUS status = STATUS_SUCCESS;
  ULONG flags = 0;
  ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
};

struct CleanupObservation {
  ULONG64 context = 0;
  ULONG file_flags = 0;
  ULONG cleanup_flags = 0;
  ULONG reserved0 = 0;
};

struct RawQueryPumpState {
  UniqueHandle disk;
  UniqueHandle reply_disk;
  UniqueHandle pump_ready;
  UniqueHandle dispatch_ready;
  UniqueHandle deferred_query_event;
  UniqueHandle deferred_write_event;
  UniqueHandle deferred_op_event;
  UniqueHandle deferred_cleanup_event;
  UniqueHandle create_reply_done_event;
  ULONG mount_id = 0;
  DWORD self_pid = 0;
  DWORD timeout_ms = 15000;
  std::atomic<bool> stop{false};
  std::atomic<bool> isolate_filter_probes{false};
  std::atomic<bool> record_target_queries{false};
  std::atomic<bool> suppress_target_size_queries{false};
  std::atomic<bool> suppress_size_queries_on_set_eof{false};
  std::atomic<LONGLONG> target_reported_size{kSeededFileSize};
  std::atomic<size_t> paging_writes_seen{0};
  std::atomic<LONGLONG> max_paging_write_end{0};
  std::atomic<size_t> target_set_eof_seen{0};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<size_t> consumed_injections{0};
  std::atomic<size_t> root_disp_replies{0};
  std::atomic<size_t> dir_set_size_seen{0};
  std::atomic<size_t> overwrite_creates_seen{0};
  std::atomic<size_t> setfile_plans_consumed{0};
  std::atomic<size_t> create_plans_consumed{0};
  std::atomic<size_t> cleanup_plans_consumed{0};
  std::mutex mu;
  InjectedQueryPlan plan{};
  InjectedSetFilePlan setfile_plan{};
  InjectedCreatePlan create_plan{};
  InjectedCleanupPlan cleanup_plan{};
  ULONG64 last_planned_create_serial = 0;
  std::vector<EVENT_CONTEXT> orphan_frames;
  std::vector<CleanupObservation> cleanup_obs;
  std::vector<ULONG> target_query_classes;
  DeferredQueryState deferred_query{};
  DeferredWriteState deferred_write{};
  DeferredOpState deferred_op{};
  size_t defer_cleanup_remaining = 0;
  ULONG64 defer_cleanup_context = 0;
  std::vector<ULONG64> deferred_cleanup_serials;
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

  EVENT_INFORMATION *header() noexcept {
    return reinterpret_cast<EVENT_INFORMATION *>(words.data());
  }

  uint8_t *payload() noexcept {
    return reinterpret_cast<uint8_t *>(words.data()) +
           offsetof(EVENT_INFORMATION, Buffer);
  }

  const void *data() const noexcept { return words.data(); }
};

void ArmQueryInjection(RawQueryPumpState *st, ULONG info_class,
                       ULONG expected_request_len, NTSTATUS status,
                       ULONG payload_bytes, bool spoof_all_info = false) {
  std::lock_guard<std::mutex> lock(st->mu);
  st->plan = InjectedQueryPlan{};
  st->plan.armed = true;
  st->plan.info_class = info_class;
  st->plan.expected_request_len = expected_request_len;
  st->plan.status = status;
  st->plan.payload_bytes = payload_bytes;
  st->plan.spoof_all_info = spoof_all_info;
}

void ArmQueryPayloadInjection(RawQueryPumpState *st, ULONG info_class,
                              ULONG expected_request_len, NTSTATUS status,
                              std::vector<uint8_t> payload) {
  std::lock_guard<std::mutex> lock(st->mu);
  st->plan = InjectedQueryPlan{};
  st->plan.armed = true;
  st->plan.info_class = info_class;
  st->plan.expected_request_len = expected_request_len;
  st->plan.status = status;
  st->plan.payload_bytes = static_cast<ULONG>(payload.size());
  st->plan.has_custom_payload = true;
  st->plan.custom_payload = std::move(payload);
}

void DisarmQueryInjection(RawQueryPumpState *st) {
  std::lock_guard<std::mutex> lock(st->mu);
  st->plan = InjectedQueryPlan{};
}

size_t CountRecordedTargetQueries(RawQueryPumpState *st, ULONG info_class) {
  std::lock_guard<std::mutex> lock(st->mu);
  return static_cast<size_t>(std::count(st->target_query_classes.begin(),
                                        st->target_query_classes.end(),
                                        info_class));
}

bool TryConsumeQueryInjection(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                              InjectedQueryPlan *out) {
  if (ev->Context != kTargetContext || ev->ProcessId != st->self_pid) {
    return false;
  }
  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const ULONG req_len = ev->Operation.File.BufferLength;
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->plan.armed || st->plan.info_class != info_class ||
      st->plan.expected_request_len != req_len) {
    return false;
  }
  *out = std::move(st->plan);
  st->plan = InjectedQueryPlan{};
  st->consumed_injections.fetch_add(1u, std::memory_order_acq_rel);
  return true;
}

void ArmDeferredQuery(RawQueryPumpState *st, ULONG info_class,
                      ULONG expected_request_len) {
  std::lock_guard<std::mutex> lock(st->mu);
  ::ResetEvent(st->deferred_query_event.get());
  st->deferred_query = DeferredQueryState{};
  st->deferred_query.armed = true;
  st->deferred_query.info_class = info_class;
  st->deferred_query.expected_request_len = expected_request_len;
}

bool TryCaptureDeferredQuery(RawQueryPumpState *st, const EVENT_CONTEXT *ev) {
  if (ev->Context != kTargetContext || ev->ProcessId != st->self_pid) {
    return false;
  }
  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const ULONG req_len = ev->Operation.File.BufferLength;
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->deferred_query.armed || st->deferred_query.captured ||
      st->deferred_query.info_class != info_class ||
      st->deferred_query.expected_request_len != req_len) {
    return false;
  }
  st->deferred_query.armed = false;
  st->deferred_query.captured = true;
  st->deferred_query.serial = ev->SerialNumber;
  st->deferred_query.context = ev->Context;
  st->deferred_query.captured_info_class = info_class;
  ::SetEvent(st->deferred_query_event.get());
  return true;
}

void BuildSizeQueryReply(ULONG64 serial, ULONG64 context, ULONG info_class,
                         LONGLONG alloc_size, LONGLONG end_of_file,
                         NTSTATUS status, RawReplyBuffer *reply_buf) {
  if (!fstest::nt::NtSuccess(status)) {
    reply_buf->Reset(serial, context)->Status = status;
    return;
  }
  if (info_class == kFileStandardInfoClass) {
    fstest::nt::FileStandardInfo info{};
    info.allocation_size.QuadPart = alloc_size;
    info.end_of_file.QuadPart = end_of_file;
    info.number_of_links = 1;
    info.directory = FALSE;
    EVENT_INFORMATION *reply =
        reply_buf->Reset(serial, context, static_cast<ULONG>(sizeof(info)));
    std::memcpy(reply_buf->payload(), &info, sizeof(info));
    reply->Status = status;
    return;
  }
  if (info_class == kFileNetworkOpenInfoClass) {
    fstest::nt::FileNetworkOpenInfo info{};
    info.allocation_size.QuadPart = alloc_size;
    info.end_of_file.QuadPart = end_of_file;
    info.file_attributes = FILE_ATTRIBUTE_NORMAL;
    EVENT_INFORMATION *reply =
        reply_buf->Reset(serial, context, static_cast<ULONG>(sizeof(info)));
    std::memcpy(reply_buf->payload(), &info, sizeof(info));
    reply->Status = status;
    return;
  }
  fstest::nt::FileAllInfo info{};
  info.basic_information.file_attributes = FILE_ATTRIBUTE_NORMAL;
  info.standard_information.allocation_size.QuadPart = alloc_size;
  info.standard_information.end_of_file.QuadPart = end_of_file;
  info.standard_information.number_of_links = 1;
  info.standard_information.directory = FALSE;
  EVENT_INFORMATION *reply = reply_buf->Reset(
      serial, context, static_cast<ULONG>(kFileAllHeaderBytes));
  std::memcpy(reply_buf->payload(), &info, kFileAllHeaderBytes);
  reply->Status = status;
}

bool CompleteDeferredQuery(RawQueryPumpState *st, LONGLONG alloc_size,
                           LONGLONG end_of_file, NTSTATUS status) {
  DeferredQueryState item{};
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->deferred_query.armed = false;
    if (!st->deferred_query.captured) {
      return false;
    }
    item = st->deferred_query;
    st->deferred_query.captured = false;
  }
  RawReplyBuffer reply_buf;
  BuildSizeQueryReply(item.serial, /*context=*/0u, item.captured_info_class,
                      alloc_size, end_of_file, status, &reply_buf);
  const FsctlOutcome res = SendFsctlBounded(
      st->reply_disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
      reply_buf.byte_size, nullptr, 0, st->timeout_ms);
  return res.ok();
}

void ArmDeferredWrite(RawQueryPumpState *st, LONGLONG expected_end) {
  std::lock_guard<std::mutex> lock(st->mu);
  ::ResetEvent(st->deferred_write_event.get());
  st->deferred_write = DeferredWriteState{};
  st->deferred_write.armed = true;
  st->deferred_write.expected_end = expected_end;
}

bool TryCaptureDeferredWrite(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                             LONGLONG end_offset) {
  if (ev->Context != kTargetContext || ev->ProcessId != st->self_pid ||
      (ev->FileFlags & DOKAN_PAGING_IO) != 0u) {
    return false;
  }
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->deferred_write.armed || st->deferred_write.captured ||
      st->deferred_write.expected_end != end_offset) {
    return false;
  }
  st->deferred_write.armed = false;
  st->deferred_write.captured = true;
  st->deferred_write.serial = ev->SerialNumber;
  st->deferred_write.context = ev->Context;
  st->deferred_write.length = ev->Operation.Write.BufferLength;
  st->deferred_write.end_offset = end_offset;
  ::SetEvent(st->deferred_write_event.get());
  return true;
}

bool CompleteDeferredWrite(RawQueryPumpState *st, NTSTATUS status) {
  DeferredWriteState item{};
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->deferred_write.armed = false;
    if (!st->deferred_write.captured) {
      return false;
    }
    item = st->deferred_write;
    st->deferred_write.captured = false;
  }
  RawReplyBuffer reply_buf;
  EVENT_INFORMATION *reply = reply_buf.Reset(item.serial, /*context=*/0u);
  if (fstest::nt::NtSuccess(status)) {
    reply->BufferLength = 0u;
    reply->Operation.Write.BytesWritten = item.length;
    reply->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
    reply->Operation.Write.EndOffset.QuadPart = item.end_offset;
  }
  reply->Status = status;
  const FsctlOutcome res = SendFsctlBounded(
      st->reply_disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
      reply_buf.byte_size, nullptr, 0, st->timeout_ms);
  return res.ok();
}

void ArmDeferredOp(RawQueryPumpState *st, DeferredOpKind kind) {
  std::lock_guard<std::mutex> lock(st->mu);
  ::ResetEvent(st->deferred_op_event.get());
  st->deferred_op = DeferredOpState{};
  st->deferred_op.kind = kind;
}

bool TryCaptureDeferredOp(RawQueryPumpState *st, DeferredOpKind kind,
                          ULONG64 serial, ULONG64 context, ULONG create_info) {
  std::lock_guard<std::mutex> lock(st->mu);
  if (st->deferred_op.kind != kind || st->deferred_op.captured) {
    return false;
  }
  st->deferred_op.captured = true;
  st->deferred_op.serial = serial;
  st->deferred_op.context = context;
  st->deferred_op.create_info = create_info;
  ::SetEvent(st->deferred_op_event.get());
  return true;
}

bool CompleteDeferredOpWithSizes(RawQueryPumpState *st, NTSTATUS status,
                                 ULONG op_flags, LONGLONG end_of_file,
                                 LONGLONG allocation_size) {
  DeferredOpState item{};
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (!st->deferred_op.captured) {
      st->deferred_op.kind = DeferredOpKind::kNone;
      return false;
    }
    item = st->deferred_op;
    st->deferred_op = DeferredOpState{};
  }
  RawReplyBuffer reply_buf;
  const bool is_create = (item.kind == DeferredOpKind::kOverwriteCreate ||
                          item.kind == DeferredOpKind::kOpenCreate);
  const bool is_success_create = is_create && fstest::nt::NtSuccess(status);
  EVENT_INFORMATION *reply =
      reply_buf.Reset(item.serial, is_success_create ? item.context : 0u);
  reply->Flags = DOKAN_EVENT_INFO_NO_PULL |
                 (is_create ? DOKAN_EVENT_INFO_CREATE_REPLY : 0u);
  if (is_success_create) {
    reply->Operation.Create.Information = item.create_info;
    reply->Operation.Create.Flags = op_flags;
    reply->Operation.Create.EndOfFile.QuadPart = end_of_file;
    reply->Operation.Create.AllocationSize.QuadPart = allocation_size;
  } else if (item.kind == DeferredOpKind::kSetSize) {
    reply->Operation.SetFile.Flags = op_flags;
    reply->Operation.SetFile.EndOfFile.QuadPart = end_of_file;
    reply->Operation.SetFile.AllocationSize.QuadPart = allocation_size;
  }
  reply->Status = status;
  EVENT_CONTEXT orphan_out{};
  const FsctlOutcome res = SendFsctlBounded(
      st->reply_disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
      reply_buf.byte_size, is_success_create ? &orphan_out : nullptr,
      is_success_create ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, st->timeout_ms);
  return res.ok();
}

bool CompleteDeferredOp(RawQueryPumpState *st, NTSTATUS status) {
  return CompleteDeferredOpWithSizes(st, status, 0u, 0, 0);
}

void ArmCreatePlan(RawQueryPumpState *st, InjectedCreatePlan plan) {
  plan.armed = true;
  std::lock_guard<std::mutex> lock(st->mu);
  ::ResetEvent(st->create_reply_done_event.get());
  st->create_plan = plan;
  st->last_planned_create_serial = 0;
  st->orphan_frames.clear();
}

bool TryConsumeCreatePlan(RawQueryPumpState *st, ULONG disp, ULONG64 serial,
                          InjectedCreatePlan *out) {
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->create_plan.armed || st->create_plan.disposition != disp) {
    return false;
  }
  *out = st->create_plan;
  st->create_plan = InjectedCreatePlan{};
  st->last_planned_create_serial = serial;
  st->create_plans_consumed.fetch_add(1u, std::memory_order_acq_rel);
  return true;
}

void ArmCleanupPlan(RawQueryPumpState *st, InjectedCleanupPlan plan) {
  plan.armed = true;
  std::lock_guard<std::mutex> lock(st->mu);
  st->cleanup_plan = plan;
}

bool HandleRawCleanup(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                      RawReplyBuffer *reply_buf) {
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
  reply->Status = STATUS_SUCCESS;
  if (ev->ProcessId != st->self_pid) {
    return true;
  }
  std::lock_guard<std::mutex> lock(st->mu);
  if (ev->Context == kDirContext || ev->Context == kTargetContext) {
    st->cleanup_obs.push_back(CleanupObservation{
        ev->Context, ev->FileFlags, ev->Operation.Cleanup.Flags,
        ev->Operation.Cleanup.Reserved0});
  }
  if (st->defer_cleanup_remaining > 0u &&
      st->defer_cleanup_context == ev->Context) {
    --st->defer_cleanup_remaining;
    st->deferred_cleanup_serials.push_back(ev->SerialNumber);
    ::SetEvent(st->deferred_cleanup_event.get());
    return false;
  }
  if (st->cleanup_plan.armed && st->cleanup_plan.context == ev->Context) {
    reply->Status = st->cleanup_plan.status;
    reply->Operation.Cleanup.Flags = st->cleanup_plan.flags;
    reply->Operation.Cleanup.Outcome = st->cleanup_plan.outcome;
    st->cleanup_plan = InjectedCleanupPlan{};
    st->cleanup_plans_consumed.fetch_add(1u, std::memory_order_acq_rel);
  }
  return true;
}

bool SendDeferredCleanupReply(RawQueryPumpState *st, ULONG64 serial,
                              NTSTATUS status, ULONG flags, ULONG outcome) {
  RawReplyBuffer reply_buf;
  EVENT_INFORMATION *reply = reply_buf.Reset(serial, 0u);
  reply->Flags = DOKAN_EVENT_INFO_NO_PULL;
  reply->Status = status;
  reply->Operation.Cleanup.Flags = flags;
  reply->Operation.Cleanup.Outcome = outcome;
  const FsctlOutcome res = SendFsctlBounded(
      st->reply_disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
      reply_buf.byte_size, nullptr, 0u, st->timeout_ms);
  return res.ok();
}

bool CompleteDeferredCleanup(RawQueryPumpState *st, ULONG64 serial,
                             NTSTATUS status, ULONG outcome) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    const auto it = std::find(st->deferred_cleanup_serials.begin(),
                              st->deferred_cleanup_serials.end(), serial);
    if (it == st->deferred_cleanup_serials.end()) {
      return false;
    }
    st->deferred_cleanup_serials.erase(it);
  }
  return SendDeferredCleanupReply(st, serial, status, 0u, outcome);
}

void DrainDeferredCleanups(RawQueryPumpState *st) {
  std::vector<ULONG64> pending;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->defer_cleanup_remaining = 0u;
    st->defer_cleanup_context = 0u;
    pending.swap(st->deferred_cleanup_serials);
  }
  for (const ULONG64 serial : pending) {
    static_cast<void>(SendDeferredCleanupReply(st, serial, STATUS_SUCCESS, 0u,
                                               DOKAN_CLEANUP_OUTCOME_UNKNOWN));
  }
}

struct DeferredRawReplyGuard {
  RawQueryPumpState *st = nullptr;
  ~DeferredRawReplyGuard() {
    if (st != nullptr) {
      DrainDeferredCleanups(st);
      static_cast<void>(CompleteDeferredOp(st, STATUS_CANCELLED));
      static_cast<void>(CompleteDeferredWrite(st, STATUS_CANCELLED));
      static_cast<void>(CompleteDeferredQuery(st, 0, 0, STATUS_CANCELLED));
    }
  }
};

bool ExtractCreatePath(const EVENT_CONTEXT *ev, ULONG ev_len,
                       std::wstring *name_out) {
  const ULONG hdr_size = ev->HeaderSize;
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > ev_len ||
      (name_len % sizeof(WCHAR)) != 0u) {
    return false;
  }
  if (name_len == 0u) {
    if (name_off != 0u) {
      return false;
    }
    name_out->clear();
    return true;
  }
  if (name_off < hdr_size || name_off > ev_len ||
      name_len > ev_len - name_off) {
    return false;
  }
  const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
  *name_out = ExtractWideString(src, name_len);
  return true;
}

struct ResolvedRawCreate {
  ULONG64 ctx = kOtherContext;
  bool is_dir = false;
  bool is_target = false;
  bool is_dir_sentinel = false;
};

bool ResolveRawCreatePath(std::wstring_view name, bool is_self,
                          bool isolate_probe, ResolvedRawCreate *out) {
  const bool is_fg = is_self && !isolate_probe;
  if (name == L"\\" || name.empty()) {
    *out = ResolvedRawCreate{kRootContext, true, false, false};
    return true;
  }
  if (EqualsIgnoreCase(name, L"\\subdir")) {
    *out = ResolvedRawCreate{is_fg ? kDirContext : kDirBgContext, true, false,
                             false};
    return true;
  }
  if (EqualsIgnoreCase(name, L"\\dir_sentinel")) {
    *out = ResolvedRawCreate{kDirSentinelContext, true, false, true};
    return true;
  }
  if (EqualsIgnoreCase(name, L"\\target.bin")) {
    *out = ResolvedRawCreate{is_fg ? kTargetContext : kTargetBgContext, false,
                             true, false};
    return true;
  }
  if (EqualsIgnoreCase(name, L"\\sentinel.bin")) {
    *out = ResolvedRawCreate{is_self ? kSentinelContext : kOtherContext, false,
                             false, false};
    return true;
  }
  if (EqualsIgnoreCase(name, L"\\fi_probe.bin")) {
    *out = ResolvedRawCreate{kOtherContext, false, false, false};
    return true;
  }
  return false;
}

bool HandleRawTargetCreate(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                           ULONG64 ctx, ULONG disp, bool is_self,
                           bool is_filter_probe, ULONG_PTR *create_info_out,
                           RawReplyBuffer *reply_buf, bool *replied_out) {
  *replied_out = false;
  if (disp == fstest::nt::kFileOverwrite ||
      disp == fstest::nt::kFileOverwriteIf) {
    *create_info_out = fstest::nt::kFileOverwritten;
    if (is_self) {
      st->overwrite_creates_seen.fetch_add(1u, std::memory_order_acq_rel);
      if (TryCaptureDeferredOp(st, DeferredOpKind::kOverwriteCreate,
                               ev->SerialNumber, ctx,
                               static_cast<ULONG>(*create_info_out))) {
        return false;
      }
    }
  } else if (disp == fstest::nt::kFileSupersede) {
    *create_info_out = fstest::nt::kFileSuperseded;
  } else if (disp == fstest::nt::kFileOpen && is_self && !is_filter_probe &&
             TryCaptureDeferredOp(st, DeferredOpKind::kOpenCreate,
                                  ev->SerialNumber, ctx,
                                  static_cast<ULONG>(*create_info_out))) {
    return false;
  }

  InjectedCreatePlan create_plan{};
  if (is_self && !is_filter_probe &&
      TryConsumeCreatePlan(st, disp, ev->SerialNumber, &create_plan)) {
    const ULONG64 reply_ctx =
        fstest::nt::NtSuccess(create_plan.status) ? ctx : 0u;
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, reply_ctx);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = create_plan.status;
    reply->Operation.Create.Flags = create_plan.flags;
    reply->Operation.Create.Information = create_plan.create_info;
    reply->Operation.Create.EndOfFile.QuadPart = create_plan.end_of_file;
    reply->Operation.Create.AllocationSize.QuadPart =
        create_plan.allocation_size;
    *replied_out = true;
  }
  return true;
}

bool HandleRawCreate(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                     ULONG ev_len, RawReplyBuffer *reply_buf) {
  ::SetEvent(st->dispatch_ready.get());
  std::wstring name;
  if (!ExtractCreatePath(ev, ev_len, &name)) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_INVALID_PARAMETER;
    return true;
  }

  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  const ULONG create_opts = ev->Operation.Create.CreateOptions;
  const bool is_filter_probe = (create_opts & kFilterProbeOpts) != 0u;
  const bool is_self = (ev->ProcessId == st->self_pid);
  const bool isolate_probe = is_filter_probe && st->isolate_filter_probes.load(
                                                    std::memory_order_acquire);

  ResolvedRawCreate resolved{};
  if (!ResolveRawCreatePath(name, is_self, isolate_probe, &resolved)) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_OBJECT_NAME_NOT_FOUND;
    return true;
  }

  ULONG_PTR create_info = fstest::nt::kFileOpened;
  const ULONG disp = (create_opts >> 24) & 0xFFu;
  if (resolved.is_dir_sentinel &&
      (disp == fstest::nt::kFileCreate || disp == fstest::nt::kFileOpenIf)) {
    create_info = fstest::nt::kFileCreated;
  } else if (resolved.is_target) {
    bool replied = false;
    if (!HandleRawTargetCreate(st, ev, resolved.ctx, disp, is_self,
                               is_filter_probe, &create_info, reply_buf,
                               &replied)) {
      return false;
    }
    if (replied) {
      return true;
    }
  }

  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, resolved.ctx);
  reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
  reply->Status = STATUS_SUCCESS;
  if (resolved.is_dir) {
    reply->Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
  }
  reply->Operation.Create.Information = static_cast<ULONG>(create_info);
  return true;
}

void FillSpoofedFileAllPayload(uint8_t *dst, ULONG payload_bytes) {
  std::memset(dst, 0xEE, payload_bytes);
  fstest::nt::FileAllInfo spoof{};
  spoof.basic_information.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
  spoof.standard_information.allocation_size.QuadPart = kSeededFileSize;
  spoof.standard_information.end_of_file.QuadPart = kSeededFileSize;
  spoof.standard_information.number_of_links = 1;
  spoof.standard_information.delete_pending = TRUE;
  spoof.standard_information.directory = FALSE;
  spoof.internal_information.index_number.QuadPart = 0x1122334455667788LL;
  spoof.ea_information.ea_size = 42u;
  spoof.access_information.access_flags = 0xDEADBEEFUL;
  spoof.position_information.current_byte_offset.QuadPart = 999999LL;
  spoof.mode_information.mode = 0xCAFEBABEUL;
  spoof.alignment_information.alignment_requirement = 0x0000FFFFUL;
  spoof.name_information.file_name_length = 0x7777UL;
  const size_t copy_len =
      (std::min)(static_cast<size_t>(payload_bytes), kFileAllHeaderBytes);
  std::memcpy(dst, &spoof, copy_len);
}

void FillFixedQueryReply(const EVENT_CONTEXT *ev, const void *payload,
                         ULONG payload_bytes, RawReplyBuffer *reply_buf) {
  if (ev->Operation.File.BufferLength < payload_bytes) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status =
        STATUS_INFO_LENGTH_MISMATCH;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, 0u, payload_bytes);
  std::memcpy(reply_buf->payload(), payload, payload_bytes);
  reply->Status = STATUS_SUCCESS;
}

bool IsSizePublishingInfoClass(ULONG info_class) noexcept {
  return info_class == kFileStandardInfoClass ||
         info_class == kFileNetworkOpenInfoClass ||
         info_class == kFileAllInfoClass;
}

bool HandleRawQueryInformation(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                               RawReplyBuffer *reply_buf) {
  if (ev->Context == kTargetContext && ev->ProcessId == st->self_pid &&
      st->record_target_queries.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(st->mu);
    st->target_query_classes.push_back(ev->Operation.File.FileInformationClass);
  }
  if (TryCaptureDeferredQuery(st, ev)) {
    return false;
  }
  InjectedQueryPlan plan{};
  if (TryConsumeQueryInjection(st, ev, &plan)) {
    EVENT_INFORMATION *reply =
        reply_buf->Reset(ev->SerialNumber, 0u, plan.payload_bytes);
    if (plan.has_custom_payload && !plan.custom_payload.empty()) {
      std::memcpy(reply_buf->payload(), plan.custom_payload.data(),
                  plan.custom_payload.size());
    } else if (plan.spoof_all_info && plan.payload_bytes > 0u) {
      FillSpoofedFileAllPayload(reply_buf->payload(), plan.payload_bytes);
    }
    reply->Status = plan.status;
    return true;
  }

  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const bool is_target =
      (ev->Context == kTargetContext || ev->Context == kTargetBgContext);
  if (is_target && IsSizePublishingInfoClass(info_class) &&
      st->suppress_target_size_queries.load(std::memory_order_acquire)) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return true;
  }

  const bool is_dir =
      (ev->Context == kRootContext || ev->Context == kDirContext ||
       ev->Context == kDirBgContext || ev->Context == kDirSentinelContext);
  const ULONG attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
  if (info_class == kFileBasicInfoClass) {
    fstest::nt::FileBasicInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return true;
  }
  if (info_class == kFileStandardInfoClass) {
    fstest::nt::FileStandardInfo info{};
    info.number_of_links = 1;
    info.directory = static_cast<BOOLEAN>(is_dir);
    if (!is_dir) {
      LONGLONG size = kSeededFileSize;
      if (is_target) {
        size = st->target_reported_size.load(std::memory_order_acquire);
      }
      info.allocation_size.QuadPart = size;
      info.end_of_file.QuadPart = size;
    }
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return true;
  }
  if (info_class == kFileAttributeTagInfoClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return true;
  }
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

void HandleRawQueryVolumeInformation(const EVENT_CONTEXT *ev,
                                     RawReplyBuffer *reply_buf) {
  if (ev->Operation.Volume.FsInformationClass != kFileFsAttributeInfoClass) {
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
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
  header.maximum_component_name_length = 255;
  header.file_system_name_length = kFsNameBytes;
  uint8_t *out = reply_buf->payload();
  std::memcpy(out, &header, kNameOffset);
  std::memcpy(out + kNameOffset, kFsName, kFsNameBytes);
  reply->Status = STATUS_SUCCESS;
}

void HandleRawRead(const RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                   RawReplyBuffer *reply_buf) {
  constexpr ULONG kMaxRawReadBytes = 16384u;
  const LONGLONG offset = ev->Operation.Read.ByteOffset.QuadPart;
  LONGLONG file_size = kSeededFileSize;
  if (ev->Context == kTargetContext || ev->Context == kTargetBgContext) {
    file_size = st->target_reported_size.load(std::memory_order_acquire);
  }
  if (offset < 0 || offset >= file_size) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_END_OF_FILE;
    return;
  }
  const LONGLONG avail = file_size - offset;
  ULONG to_read = (std::min)(ev->Operation.Read.BufferLength, kMaxRawReadBytes);
  if (static_cast<LONGLONG>(to_read) > avail) {
    to_read = static_cast<ULONG>(avail);
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u, to_read);
  reply->Status = STATUS_SUCCESS;
}

bool HandleRawWrite(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                    RawReplyBuffer *reply_buf) {
  // IRP_MJ_WRITE replies carry no inline payload: BufferLength stays 0 and
  // Operation.Write.BytesWritten reports bytes written.
  const ULONG written = ev->Operation.Write.BufferLength;
  const LONGLONG offset = ev->Operation.Write.ByteOffset.QuadPart;
  const LONGLONG end_offset =
      (offset >= 0) ? (offset + static_cast<LONGLONG>(written)) : 0;
  if (TryCaptureDeferredWrite(st, ev, end_offset)) {
    return false;
  }
  const bool is_target =
      (ev->Context == kTargetContext || ev->Context == kTargetBgContext);
  if (is_target && (ev->FileFlags & DOKAN_PAGING_IO) != 0u) {
    st->paging_writes_seen.fetch_add(1u, std::memory_order_acq_rel);
    LONGLONG prev = st->max_paging_write_end.load(std::memory_order_acquire);
    while (end_offset > prev &&
           !st->max_paging_write_end.compare_exchange_weak(
               prev, end_offset, std::memory_order_acq_rel)) {
    }
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
  reply->BufferLength = 0u;
  reply->Operation.Write.BytesWritten = written;
  if (offset >= 0) {
    reply->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
    reply->Operation.Write.EndOffset.QuadPart = end_offset;
  }
  reply->Status = STATUS_SUCCESS;
  return true;
}

void ArmSetFilePlan(RawQueryPumpState *st, InjectedSetFilePlan plan) {
  plan.armed = true;
  std::lock_guard<std::mutex> lock(st->mu);
  st->setfile_plan = plan;
}

bool TryConsumeSetFilePlan(RawQueryPumpState *st, ULONG64 context,
                           ULONG info_class, InjectedSetFilePlan *out) {
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->setfile_plan.armed || st->setfile_plan.context != context ||
      st->setfile_plan.info_class != info_class) {
    return false;
  }
  *out = st->setfile_plan;
  st->setfile_plan = InjectedSetFilePlan{};
  st->setfile_plans_consumed.fetch_add(1u, std::memory_order_acq_rel);
  return true;
}

bool HandleRawSetInformation(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                             RawReplyBuffer *reply_buf) {
  const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
  if (ev->Context == kRootContext && ev->ProcessId == st->self_pid &&
      (info_class == kFileDispositionInfoClass ||
       info_class == kFileDispositionInfoExClass)) {
    // Reply STATUS_SUCCESS with zeroed Operation.SetFile (no DeletePending
    // echo) to verify the kernel checks request delete intent on volume root.
    st->root_disp_replies.fetch_add(1u, std::memory_order_acq_rel);
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Status = STATUS_SUCCESS;
    return true;
  }
  InjectedSetFilePlan set_plan{};
  if (ev->ProcessId == st->self_pid &&
      TryConsumeSetFilePlan(st, ev->Context, info_class, &set_plan)) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Status = set_plan.status;
    reply->Operation.SetFile.Flags = set_plan.flags;
    reply->Operation.SetFile.Outcome = set_plan.outcome;
    reply->Operation.SetFile.NotifyFilter = set_plan.notify_filter;
    reply->Operation.SetFile.Reserved0 = set_plan.reserved0;
    reply->Operation.SetFile.EndOfFile.QuadPart = set_plan.end_of_file;
    reply->Operation.SetFile.AllocationSize.QuadPart = set_plan.allocation_size;
    return true;
  }
  const bool is_set_size = (info_class == kFileEndOfFileInfoClass ||
                            info_class == kFileAllocationInfoClass);
  if ((ev->Context == kDirContext || ev->Context == kRootContext) &&
      ev->ProcessId == st->self_pid && is_set_size) {
    // Deliberately reply STATUS_SUCCESS so a missing kernel directory guard
    // cannot be masked by user-mode returning STATUS_INVALID_PARAMETER.
    st->dir_set_size_seen.fetch_add(1u, std::memory_order_acq_rel);
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
    return true;
  }
  if (ev->Context == kTargetContext && is_set_size) {
    if (ev->ProcessId == st->self_pid &&
        TryCaptureDeferredOp(st, DeferredOpKind::kSetSize, ev->SerialNumber,
                             ev->Context, /*create_info=*/0)) {
      return false;
    }
    if (info_class == kFileEndOfFileInfoClass) {
      st->target_set_eof_seen.fetch_add(1u, std::memory_order_acq_rel);
      if (st->suppress_size_queries_on_set_eof.exchange(
              false, std::memory_order_acq_rel)) {
        st->suppress_target_size_queries.store(true, std::memory_order_release);
      }
    }
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
    return true;
  }
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

bool HandleRawEvent(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                    ULONG ev_len, RawReplyBuffer *reply_buf) {
  if (ev->MajorFunction == kIrpMjCreate) {
    return HandleRawCreate(st, ev, ev_len, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    return HandleRawCleanup(st, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjRead) {
    HandleRawRead(st, ev, reply_buf);
    return true;
  }
  if (ev->MajorFunction == kIrpMjQueryInformation) {
    return HandleRawQueryInformation(st, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjQueryVolumeInformation) {
    HandleRawQueryVolumeInformation(ev, reply_buf);
    return true;
  }
  if (ev->MajorFunction == kIrpMjSetInformation) {
    return HandleRawSetInformation(st, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjWrite) {
    return HandleRawWrite(st, ev, reply_buf);
  }
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

void RecordPumpFailure(RawQueryPumpState *st, const FsctlOutcome &res) {
  if (!st->stop.load(std::memory_order_acquire)) {
    st->last_status.store(res.status, std::memory_order_release);
  }
  if (res.timed_out) {
    st->last_timed_out.store(true, std::memory_order_release);
  }
}

bool RecordRawCreateReplyOutcome(RawQueryPumpState *st, ULONG64 serial,
                                 const FsctlOutcome &send_res,
                                 const EVENT_CONTEXT &orphan_out) {
  std::lock_guard<std::mutex> lock(st->mu);
  if (send_res.information == DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
    if (serial == st->last_planned_create_serial) {
      st->orphan_frames.push_back(orphan_out);
    }
  } else if (send_res.information != 0u) {
    if (!st->stop.load(std::memory_order_acquire)) {
      st->last_status.store(STATUS_INFO_LENGTH_MISMATCH,
                            std::memory_order_release);
    }
    ::SetEvent(st->create_reply_done_event.get());
    return false;
  }
  if (serial == st->last_planned_create_serial) {
    ::SetEvent(st->create_reply_done_event.get());
  }
  return true;
}

bool ProcessPulledBatch(RawQueryPumpState *st, const uint8_t *buf,
                        ULONG_PTR bytes, RawReplyBuffer *reply_buf) {
  size_t off = 0;
  std::vector<uint64_t> aligned;
  while (off < bytes && bytes - off >= sizeof(EVENT_CONTEXT)) {
    ULONG ev_len = 0;
    std::memcpy(&ev_len, buf + off + offsetof(EVENT_CONTEXT, Length),
                sizeof(ev_len));
    if (ev_len < sizeof(EVENT_CONTEXT) || ev_len > bytes - off) {
      break;
    }
    const size_t word_count =
        (static_cast<size_t>(ev_len) + sizeof(uint64_t) - 1u) /
        sizeof(uint64_t);
    aligned.resize(word_count);
    std::memcpy(aligned.data(), buf + off, ev_len);
    off += ev_len;

    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(aligned.data());
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    if (!HandleRawEvent(st, ev, ev_len, reply_buf)) {
      continue;
    }
    EVENT_INFORMATION *hdr = reply_buf->header();
    hdr->Flags |= DOKAN_EVENT_INFO_NO_PULL;
    EVENT_CONTEXT orphan_out{};
    const bool needs_orphan_buf =
        (hdr->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
        fstest::nt::NtSuccess(hdr->Status);
    const FsctlOutcome send_res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply_buf->data(),
        reply_buf->byte_size, needs_orphan_buf ? &orphan_out : nullptr,
        needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, st->timeout_ms);
    if (!send_res.ok()) {
      RecordPumpFailure(st, send_res);
      if (needs_orphan_buf) {
        ::SetEvent(st->create_reply_done_event.get());
      }
      return false;
    }
    if (needs_orphan_buf && !RecordRawCreateReplyOutcome(
                                st, ev->SerialNumber, send_res, orphan_out)) {
      return false;
    }
  }
  return true;
}

void RunRawQueryPump(const std::shared_ptr<RawQueryPumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0u);
  RawReplyBuffer reply_buf;
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, out_buf.data(),
        static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      RecordPumpFailure(st.get(), res);
      return;
    }
    if (!ProcessPulledBatch(st.get(), out_buf.data(), res.information,
                            &reply_buf)) {
      return;
    }
  }
}

void WaitForRawDispatch(const std::shared_ptr<RawQueryPumpState> &st,
                        const std::wstring &nt_prefix, DWORD timeout_ms) {
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  NTSTATUS last_probe_status = STATUS_UNSUCCESSFUL;
  while (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0 &&
         ::GetTickCount64() < deadline) {
    auto probe = OpenNtObject(nt_prefix + L"fi_probe.bin",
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
      << FormatNtStatus(last_probe_status);
}

void WriteBytesAtOffsetNt(HANDLE handle, LONGLONG offset, ULONG length) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtWriteFile, nullptr);
  std::vector<uint8_t> payload(length, 0x5Au);
  LARGE_INTEGER byte_offset{};
  byte_offset.QuadPart = offset;
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS status =
      ntdll.NtWriteFile(handle, nullptr, nullptr, nullptr, &iosb,
                        payload.data(), length, &byte_offset, nullptr);
  ASSERT_EQ(status, STATUS_SUCCESS) << FormatNtStatus(status);
  EXPECT_EQ(iosb.information, static_cast<ULONG_PTR>(length));
}

void ArmSizeNotify(HANDLE root_dir, AsyncRequestGuard *guard) {
  guard->req->Reset();
  DWORD ignored = 0;
  const BOOL ok =
      ::ReadDirectoryChangesW(root_dir, guard->req->bytes(), guard->req->size(),
                              /*bWatchSubtree=*/FALSE, FILE_NOTIFY_CHANGE_SIZE,
                              &ignored, &guard->req->ov, nullptr);
  ASSERT_TRUE(ok) << FormatWin32Error(::GetLastError());
  guard->req->pending = true;
}

void CollectSizeNotifyUntil(HANDLE root_dir, AsyncRequestGuard *guard,
                            std::wstring_view stop_name, DWORD timeout_ms,
                            std::vector<std::wstring> *seen_names) {
  seen_names->clear();
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(root_dir, guard->req.get(), timeout_ms,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS)) << FormatWin32Error(err);
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(guard->req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    bool found = false;
    for (const NotifyRecord &rec : records) {
      seen_names->push_back(rec.name);
      if (EqualsIgnoreCase(rec.name, stop_name)) {
        found = true;
      }
    }
    if (found) {
      return;
    }
    ASSERT_NO_FATAL_FAILURE(ArmSizeNotify(root_dir, guard));
  }
  FAIL() << "Did not observe expected FILE_NOTIFY_CHANGE_SIZE record";
}

void ExerciseShortAndOverflowInjections(RawQueryPumpState *st, HANDLE target) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  struct ShortCase {
    const char *label;
    FileInfoClass info_class;
    ULONG request_len;
    ULONG reply_len;
  };
  constexpr std::array<ShortCase, 6> kShortCases = {{
      {"std_0", FileInfoClass::FileStandardInformation, 24u, 0u},
      {"std_23", FileInfoClass::FileStandardInformation, 24u, 23u},
      {"netopen_0", FileInfoClass::FileNetworkOpenInformation, 56u, 0u},
      {"netopen_55", FileInfoClass::FileNetworkOpenInformation, 56u, 55u},
      {"all_0", FileInfoClass::FileAllInformation, 512u, 0u},
      {"all_99", FileInfoClass::FileAllInformation, 512u, 99u},
  }};

  size_t expected_consumed =
      st->consumed_injections.load(std::memory_order_acquire);
  for (const ShortCase &tc : kShortCases) {
    SCOPED_TRACE(tc.label);
    AlignedByteBuffer buf(tc.request_len, kSentinelByte);
    fstest::nt::IoStatusBlock iosb{};
    ArmQueryInjection(st, static_cast<ULONG>(tc.info_class), tc.request_len,
                      STATUS_SUCCESS, tc.reply_len);
    const NTSTATUS status = ntdll.NtQueryInformationFile(
        target, &iosb, buf.data(), tc.request_len, tc.info_class);
    ++expected_consumed;
    EXPECT_EQ(st->consumed_injections.load(std::memory_order_acquire),
              expected_consumed);
    EXPECT_EQ(status, STATUS_INVALID_PARAMETER) << FormatNtStatus(status);
    EXPECT_TRUE(AllBytesEqual(buf.data(), 0u, tc.request_len, kSentinelByte));
  }

  // Non-success FileAllInformation reply (including NT_WARNING
  // STATUS_BUFFER_OVERFLOW) must return Information == 0 without touching the
  // caller buffer or clobbering Fcb->FileSize.
  AlignedByteBuffer overflow_buf(512u, kSentinelByte);
  fstest::nt::IoStatusBlock overflow_iosb{};
  overflow_iosb.information = 0x1234u;
  ArmQueryInjection(st, kFileAllInfoClass, 512u, STATUS_BUFFER_OVERFLOW,
                    static_cast<ULONG>(kFileAllHeaderBytes));
  const NTSTATUS overflow_status =
      ntdll.NtQueryInformationFile(target, &overflow_iosb, overflow_buf.data(),
                                   512u, FileInfoClass::FileAllInformation);
  ++expected_consumed;
  EXPECT_EQ(st->consumed_injections.load(std::memory_order_acquire),
            expected_consumed);
  EXPECT_EQ(overflow_status, STATUS_BUFFER_OVERFLOW)
      << FormatNtStatus(overflow_status);
  EXPECT_EQ(overflow_iosb.information, 0u);
  EXPECT_TRUE(AllBytesEqual(overflow_buf.data(), 0u, 512u, kSentinelByte));
}

void VerifyTargetFcbFileSizeRemainedSeeded(const std::wstring &root_dos_path,
                                           HANDLE target, HANDLE sentinel,
                                           DWORD timeout_ms) {
  auto root_dir = CreateWin32File(
      root_dos_path, FILE_LIST_DIRECTORY, kShareAll, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(root_dir.ok()) << FormatWin32Error(root_dir.error);

  AsyncRequestGuard notify_guard;
  notify_guard.handle = root_dir.value->get();
  notify_guard.req = std::make_unique<AsyncRequest>(4096u);
  ASSERT_TRUE(notify_guard.req->valid());

  ASSERT_NO_FATAL_FAILURE(ArmSizeNotify(root_dir.value->get(), &notify_guard));
  // 5000 + 16 = 5016 <= 8192: would emit FILE_NOTIFY_CHANGE_SIZE if any short
  // or overflow reply had clobbered Fcb->FileSize to 0 (or 4096).
  ASSERT_NO_FATAL_FAILURE(WriteBytesAtOffsetNt(target, 5000, 16u));
  // 8192 + 16 = 8208 > 8192: fence notification emitted synchronously after
  // target.bin's write completes.
  ASSERT_NO_FATAL_FAILURE(WriteBytesAtOffsetNt(sentinel, kSeededFileSize, 16u));

  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(CollectSizeNotifyUntil(root_dir.value->get(),
                                                 &notify_guard, L"sentinel.bin",
                                                 timeout_ms, &seen));
  for (const std::wstring &name : seen) {
    EXPECT_FALSE(EqualsIgnoreCase(name, L"target.bin"))
        << "target.bin emitted FILE_NOTIFY_CHANGE_SIZE for write ending at "
           "5016";
  }

  // Extending target.bin past 8192 must still emit FILE_NOTIFY_CHANGE_SIZE.
  ASSERT_NO_FATAL_FAILURE(ArmSizeNotify(root_dir.value->get(), &notify_guard));
  ASSERT_NO_FATAL_FAILURE(WriteBytesAtOffsetNt(target, kSeededFileSize, 16u));
  ASSERT_NO_FATAL_FAILURE(CollectSizeNotifyUntil(
      root_dir.value->get(), &notify_guard, L"target.bin", timeout_ms, &seen));
}

void ExerciseSpoofedFileAllReplies(RawQueryPumpState *st, HANDLE target) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  constexpr LONGLONG kExpectedPos = 321;
  ASSERT_EQ(SetFilePositionNt(target, kExpectedPos), STATUS_SUCCESS);
  IoManagerFileFields expected_io{};
  ASSERT_NO_FATAL_FAILURE(QueryIoManagerFields(target, &expected_io));
  ASSERT_NE(expected_io.access_flags, 0u);
  ASSERT_NE(expected_io.mode, 0u);

  constexpr std::wstring_view kExpectedName = L"\\target.bin";
  constexpr size_t kNameBytes = kExpectedName.size() * sizeof(wchar_t);
  constexpr std::array<ULONG, 2> kReplyLengths = {
      static_cast<ULONG>(kFileAllHeaderBytes), 200u};

  size_t expected_consumed =
      st->consumed_injections.load(std::memory_order_acquire);
  for (const ULONG reply_len : kReplyLengths) {
    SCOPED_TRACE(reply_len);
    AlignedByteBuffer buf(512u, kSentinelByte);
    fstest::nt::IoStatusBlock iosb{};
    ArmQueryInjection(st, kFileAllInfoClass, 512u, STATUS_SUCCESS, reply_len,
                      /*spoof_all_info=*/true);
    const NTSTATUS status = ntdll.NtQueryInformationFile(
        target, &iosb, buf.data(), 512u, FileInfoClass::FileAllInformation);
    ++expected_consumed;
    EXPECT_EQ(st->consumed_injections.load(std::memory_order_acquire),
              expected_consumed);
    ASSERT_EQ(status, STATUS_SUCCESS) << FormatNtStatus(status);
    ASSERT_EQ(iosb.information, kFileAllHeaderBytes + kNameBytes);

    fstest::nt::FileAllInfo all{};
    std::memcpy(&all, buf.data(), kFileAllHeaderBytes);
    EXPECT_EQ(all.basic_information.file_attributes,
              static_cast<ULONG>(FILE_ATTRIBUTE_ARCHIVE));
    EXPECT_EQ(all.internal_information.index_number.QuadPart,
              0x1122334455667788LL);
    EXPECT_EQ(all.ea_information.ea_size, 42u);
    EXPECT_EQ(all.standard_information.delete_pending, FALSE);
    EXPECT_EQ(all.access_information.access_flags, expected_io.access_flags);
    EXPECT_EQ(all.mode_information.mode, expected_io.mode);
    EXPECT_EQ(all.alignment_information.alignment_requirement,
              expected_io.alignment_requirement);
    EXPECT_EQ(all.position_information.current_byte_offset.QuadPart,
              kExpectedPos);
    EXPECT_EQ(all.name_information.file_name_length,
              static_cast<ULONG>(kNameBytes));
    EXPECT_EQ(ExtractWideString(buf.data() + kFileAllHeaderBytes, kNameBytes),
              kExpectedName);
    EXPECT_TRUE(AllBytesEqual(buf.data(), kFileAllHeaderBytes + kNameBytes,
                              512u, kSentinelByte));
  }
}

struct FixedQueryClassSpec {
  const char *label;
  FileInfoClass info_class;
  ULONG exact_len;
  uint32_t min_os_build;
};

constexpr std::array<FixedQueryClassSpec, 10> kFixedQueryClasses = {{
    {"FileBasicInformation", FileInfoClass::FileBasicInformation, 40u, 0u},
    {"FileStandardInformation", FileInfoClass::FileStandardInformation, 24u,
     0u},
    {"FileInternalInformation", FileInfoClass::FileInternalInformation, 8u, 0u},
    {"FileEaInformation", FileInfoClass::FileEaInformation, 4u, 0u},
    {"FileNetworkOpenInformation", FileInfoClass::FileNetworkOpenInformation,
     56u, 0u},
    {"FileAttributeTagInformation", FileInfoClass::FileAttributeTagInformation,
     8u, 0u},
    {"FileStandardLinkInformation", FileInfoClass::FileStandardLinkInformation,
     12u, fstest::core::kBuildWin10_1809},
    {"FileIdInformation", FileInfoClass::FileIdInformation, 24u, 0u},
    {"FileStatInformation", FileInfoClass::FileStatInformation, 72u,
     fstest::core::kBuildWin10_1809},
    {"FileStatLxInformation", FileInfoClass::FileStatLxInformation, 96u,
     fstest::core::kBuildWin10_1809},
}};

struct QueryInjectionResult {
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG_PTR information = 0;
  bool consumed = false;
  AlignedByteBuffer buf;

  explicit QueryInjectionResult(ULONG request_len)
      : buf(request_len, kSentinelByte) {}
};

QueryInjectionResult RunInjectedQuery(RawQueryPumpState *st, HANDLE target,
                                      FileInfoClass info_class,
                                      ULONG request_len, NTSTATUS reply_status,
                                      std::vector<uint8_t> payload,
                                      ULONG_PTR initial_iosb_info = 0u) {
  QueryInjectionResult out(request_len);
  const size_t before = st->consumed_injections.load(std::memory_order_acquire);
  ArmQueryPayloadInjection(st, static_cast<ULONG>(info_class), request_len,
                           reply_status, std::move(payload));
  fstest::nt::IoStatusBlock iosb{};
  iosb.information = initial_iosb_info;
  out.status = fstest::core::Ntdll().NtQueryInformationFile(
      target, &iosb, out.buf.data(), request_len, info_class);
  DisarmQueryInjection(st);
  out.information = iosb.information;
  out.consumed =
      (st->consumed_injections.load(std::memory_order_acquire) == before + 1u);
  return out;
}

void ExpectRejectedInjectedQuery(RawQueryPumpState *st, HANDLE target,
                                 FileInfoClass info_class, ULONG request_len,
                                 NTSTATUS reply_status,
                                 std::vector<uint8_t> payload,
                                 NTSTATUS expected_status,
                                 bool expect_iosb_written = false) {
  // IopCompleteRequest updates the caller's IO_STATUS_BLOCK for NT_WARNING
  // (such as STATUS_BUFFER_OVERFLOW and STATUS_NO_MORE_FILES), while leaving it
  // untouched on synchronous NT_ERROR completions.
  const ULONG_PTR init_info = expect_iosb_written ? 0x1234u : 0u;
  const QueryInjectionResult res =
      RunInjectedQuery(st, target, info_class, request_len, reply_status,
                       std::move(payload), init_info);
  EXPECT_TRUE(res.consumed);
  EXPECT_EQ(res.status, expected_status) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(res.buf.data(), 0u, request_len, kSentinelByte));
}

void ExerciseFixedQueryLengthValidation(RawQueryPumpState *st, HANDLE target,
                                        uint32_t os_build) {
  constexpr ULONG kSlack = 32u;
  for (const FixedQueryClassSpec &spec : kFixedQueryClasses) {
    SCOPED_TRACE(spec.label);
    if (os_build < spec.min_os_build) {
      ::testing::Test::RecordProperty(spec.label, "skipped_pre_win10_1809");
      continue;
    }

    // User-mode NtQueryInformationFile enforces IopQueryOperationLength before
    // the FSD; the dispatch-side check guards direct kernel-mode/filter IRPs.
    const ULONG short_req = spec.exact_len - 1u;
    const QueryInjectionResult short_res =
        RunInjectedQuery(st, target, spec.info_class, short_req, STATUS_SUCCESS,
                         std::vector<uint8_t>(spec.exact_len, 0u));
    EXPECT_FALSE(short_res.consumed);
    EXPECT_EQ(short_res.status, STATUS_INFO_LENGTH_MISMATCH)
        << FormatNtStatus(short_res.status);
    EXPECT_TRUE(
        AllBytesEqual(short_res.buf.data(), 0u, short_req, kSentinelByte));

    const ULONG req_len = spec.exact_len + kSlack;
    const std::array<std::pair<ULONG, NTSTATUS>, 5> kBadReplyLens = {{
        {0u, STATUS_INVALID_PARAMETER},
        {spec.exact_len - 1u, STATUS_INVALID_PARAMETER},
        {spec.exact_len + 1u, STATUS_INVALID_PARAMETER},
        {req_len, STATUS_INVALID_PARAMETER},
        {req_len + 1u, STATUS_INSUFFICIENT_RESOURCES},
    }};
    for (const auto &[reply_len, expected] : kBadReplyLens) {
      SCOPED_TRACE(reply_len);
      ExpectRejectedInjectedQuery(
          st, target, spec.info_class, req_len, STATUS_SUCCESS,
          std::vector<uint8_t>(reply_len, 0x22u), expected);
    }
  }

  // Exact-sized caller buffer with a 1-byte-past-caller reply returns
  // STATUS_INSUFFICIENT_RESOURCES.
  ExpectRejectedInjectedQuery(st, target, FileInfoClass::FileEaInformation, 4u,
                              STATUS_SUCCESS, std::vector<uint8_t>(5u, 0x22u),
                              STATUS_INSUFFICIENT_RESOURCES);
}

void WriteSizePair(std::vector<uint8_t> *payload, size_t alloc_off,
                   size_t eof_off, LONGLONG alloc_size, LONGLONG eof) {
  std::memcpy(payload->data() + alloc_off, &alloc_size, sizeof(alloc_size));
  std::memcpy(payload->data() + eof_off, &eof, sizeof(eof));
}

void ExerciseQueryStatusBeforeSpanAndNonZeroSuccess(RawQueryPumpState *st,
                                                    HANDLE target) {
  struct NonOutputTarget {
    const char *label;
    FileInfoClass info_class;
    ULONG req_len;
  };
  constexpr std::array<NonOutputTarget, 3> kTargets = {{
      {"basic", FileInfoClass::FileBasicInformation, 64u},
      {"standard", FileInfoClass::FileStandardInformation, 64u},
      {"all", FileInfoClass::FileAllInformation, 256u},
  }};
  constexpr std::array<std::pair<NTSTATUS, bool>, 4> kNonOutputStatuses = {{
      {STATUS_BUFFER_OVERFLOW, true},
      {STATUS_NO_MORE_FILES, true},
      {STATUS_ACCESS_DENIED, false},
      {STATUS_OBJECT_NAME_NOT_FOUND, false},
  }};
  for (const NonOutputTarget &t : kTargets) {
    SCOPED_TRACE(t.label);
    for (const auto &[status, is_warning] : kNonOutputStatuses) {
      SCOPED_TRACE(FormatNtStatus(status));
      for (const ULONG reply_len : {ULONG{16u}, t.req_len + 64u}) {
        SCOPED_TRACE(reply_len);
        ExpectRejectedInjectedQuery(st, target, t.info_class, t.req_len, status,
                                    std::vector<uint8_t>(reply_len, 0x5Au),
                                    status, is_warning);
      }
    }
  }

  // Non-zero NT_SUCCESS (including informational 0x40000000) is rewritten to
  // STATUS_INVALID_PARAMETER before checking BufferLength against the caller
  // buffer and without updating cached FCB sizes.
  struct NonZeroSuccessTarget {
    const char *label;
    FileInfoClass info_class;
    ULONG req_len;
    ULONG valid_len;
    bool has_sizes;
    size_t alloc_off;
    size_t eof_off;
  };
  constexpr std::array<NonZeroSuccessTarget, 4> kSuccessTargets = {{
      {"basic", FileInfoClass::FileBasicInformation, 72u, 40u, false, 0u, 0u},
      {"standard", FileInfoClass::FileStandardInformation, 56u, 24u, true,
       offsetof(fstest::nt::FileStandardInfo, allocation_size),
       offsetof(fstest::nt::FileStandardInfo, end_of_file)},
      {"netopen", FileInfoClass::FileNetworkOpenInformation, 88u, 56u, true,
       offsetof(fstest::nt::FileNetworkOpenInfo, allocation_size),
       offsetof(fstest::nt::FileNetworkOpenInfo, end_of_file)},
      {"all", FileInfoClass::FileAllInformation, 256u,
       static_cast<ULONG>(kFileAllHeaderBytes), true, kFileAllAllocSizeOffset,
       kFileAllEndOfFileOffset},
  }};
  constexpr std::array<NTSTATUS, 2> kNonZeroSuccess = {
      static_cast<NTSTATUS>(0x00000001L), STATUS_OBJECT_NAME_EXISTS};
  for (const NonZeroSuccessTarget &t : kSuccessTargets) {
    SCOPED_TRACE(t.label);
    for (const NTSTATUS status : kNonZeroSuccess) {
      SCOPED_TRACE(FormatNtStatus(status));
      std::vector<uint8_t> valid_payload(t.valid_len, 0u);
      if (t.has_sizes) {
        WriteSizePair(&valid_payload, t.alloc_off, t.eof_off, 1024, 1024);
      }
      ExpectRejectedInjectedQuery(st, target, t.info_class, t.req_len, status,
                                  std::move(valid_payload),
                                  STATUS_INVALID_PARAMETER);
      ExpectRejectedInjectedQuery(st, target, t.info_class, t.req_len, status,
                                  std::vector<uint8_t>(t.req_len + 32u, 0x11u),
                                  STATUS_INVALID_PARAMETER);
    }
  }
}

void ExerciseNegativeQuerySizeRejections(RawQueryPumpState *st, HANDLE target,
                                         uint32_t os_build) {
  struct SizeClassSpec {
    const char *label;
    FileInfoClass info_class;
    ULONG req_len;
    ULONG reply_len;
    size_t alloc_off;
    size_t eof_off;
    uint32_t min_os_build;
  };
  constexpr std::array<SizeClassSpec, 5> kSizeClasses = {{
      {"FileAllInformation", FileInfoClass::FileAllInformation, 256u,
       static_cast<ULONG>(kFileAllHeaderBytes), kFileAllAllocSizeOffset,
       kFileAllEndOfFileOffset, 0u},
      {"FileStandardInformation", FileInfoClass::FileStandardInformation, 56u,
       24u, offsetof(fstest::nt::FileStandardInfo, allocation_size),
       offsetof(fstest::nt::FileStandardInfo, end_of_file), 0u},
      {"FileNetworkOpenInformation", FileInfoClass::FileNetworkOpenInformation,
       88u, 56u, offsetof(fstest::nt::FileNetworkOpenInfo, allocation_size),
       offsetof(fstest::nt::FileNetworkOpenInfo, end_of_file), 0u},
      {"FileStatInformation", FileInfoClass::FileStatInformation, 104u, 72u,
       offsetof(fstest::nt::FileStatInfo, allocation_size),
       offsetof(fstest::nt::FileStatInfo, end_of_file),
       fstest::core::kBuildWin10_1809},
      {"FileStatLxInformation", FileInfoClass::FileStatLxInformation, 128u, 96u,
       offsetof(fstest::nt::FileStatLxInfo, allocation_size),
       offsetof(fstest::nt::FileStatLxInfo, end_of_file),
       fstest::core::kBuildWin10_1809},
  }};
  constexpr std::array<std::pair<LONGLONG, LONGLONG>, 5> kBadSizes = {{
      {-1, 0},
      {INT64_MIN, 0},
      {4096, -1},
      {4096, INT64_MIN},
      {-1, -1},
  }};
  for (const SizeClassSpec &spec : kSizeClasses) {
    if (os_build < spec.min_os_build) {
      continue;
    }
    SCOPED_TRACE(spec.label);
    for (const auto &[alloc_size, eof] : kBadSizes) {
      SCOPED_TRACE(alloc_size);
      SCOPED_TRACE(eof);
      std::vector<uint8_t> payload(spec.reply_len, 0u);
      WriteSizePair(&payload, spec.alloc_off, spec.eof_off, alloc_size, eof);
      ExpectRejectedInjectedQuery(st, target, spec.info_class, spec.req_len,
                                  STATUS_SUCCESS, std::move(payload),
                                  STATUS_INVALID_PARAMETER);
    }
  }
}

std::vector<uint8_t> BuildValidFixedPayload(FileInfoClass info_class,
                                            ULONG exact_len,
                                            std::vector<uint8_t> *expected) {
  std::vector<uint8_t> payload(exact_len, 0u);
  switch (info_class) {
    case FileInfoClass::FileBasicInformation: {
      fstest::nt::FileBasicInfo info{};
      info.creation_time.QuadPart = 0x01D9111122223333LL;
      info.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    case FileInfoClass::FileStandardInformation: {
      fstest::nt::FileStandardInfo info{};
      info.allocation_size.QuadPart = 0;
      info.end_of_file.QuadPart = 4096;
      info.number_of_links = 1u;
      info.delete_pending = TRUE;
      info.directory = FALSE;
      std::memcpy(payload.data(), &info, sizeof(info));
      *expected = payload;
      // The driver overwrites DeletePending from FCB state.
      (*expected)[offsetof(fstest::nt::FileStandardInfo, delete_pending)] =
          FALSE;
      return payload;
    }
    case FileInfoClass::FileInternalInformation: {
      // Opaque 64-bit file IDs with the sign bit set must remain accepted.
      const LONGLONG high_bit_id = -1;
      std::memcpy(payload.data(), &high_bit_id, sizeof(high_bit_id));
      break;
    }
    case FileInfoClass::FileEaInformation: {
      const ULONG ea_size = 0x1234u;
      std::memcpy(payload.data(), &ea_size, sizeof(ea_size));
      break;
    }
    case FileInfoClass::FileNetworkOpenInformation: {
      fstest::nt::FileNetworkOpenInfo info{};
      info.creation_time.QuadPart = 0x01D9111122223333LL;
      info.allocation_size.QuadPart = 0;
      info.end_of_file.QuadPart = 4096;
      info.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    case FileInfoClass::FileAttributeTagInformation: {
      fstest::nt::FileAttributeTagInfo info{};
      info.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
      info.reparse_tag = 0u;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    case FileInfoClass::FileStandardLinkInformation: {
      fstest::nt::FileStandardLinkInfo info{};
      info.number_of_accessible_links = 1u;
      info.total_number_of_links = 1u;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    case FileInfoClass::FileIdInformation: {
      fstest::nt::FileIdInfo info{};
      info.volume_serial_number = 0x0102030405060708ULL;
      info.file_id.identifier[0] = 0x42u;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    case FileInfoClass::FileStatInformation: {
      fstest::nt::FileStatInfo info{};
      info.file_id.QuadPart = -1;
      info.allocation_size.QuadPart = INT64_MAX;
      info.end_of_file.QuadPart = INT64_MAX;
      info.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
      info.number_of_links = 1u;
      info.effective_access = FILE_READ_ATTRIBUTES;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    case FileInfoClass::FileStatLxInformation: {
      fstest::nt::FileStatLxInfo info{};
      info.file_id.QuadPart = -1;
      info.allocation_size.QuadPart = INT64_MAX;
      info.end_of_file.QuadPart = INT64_MAX;
      info.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
      info.number_of_links = 1u;
      info.effective_access = FILE_READ_ATTRIBUTES;
      // Populate non-zero LX fields through the final 4 bytes [92, 96) so the
      // caller-side memcmp verifies the full 96-byte copy rather than zeroing.
      info.lx_flags = 0x0Fu;
      info.lx_uid = 1000u;
      info.lx_gid = 1000u;
      info.lx_mode = 0100644u;
      info.lx_device_id_major = 3u;
      info.lx_device_id_minor = 7u;
      std::memcpy(payload.data(), &info, sizeof(info));
      break;
    }
    default:
      break;
  }
  *expected = payload;
  return payload;
}

void ExerciseValidFixedAndSparseQueryReplies(RawQueryPumpState *st,
                                             HANDLE target, uint32_t os_build) {
  constexpr ULONG kSlack = 32u;
  for (const FixedQueryClassSpec &spec : kFixedQueryClasses) {
    if (os_build < spec.min_os_build) {
      continue;
    }
    SCOPED_TRACE(spec.label);
    std::vector<uint8_t> expected;
    std::vector<uint8_t> payload =
        BuildValidFixedPayload(spec.info_class, spec.exact_len, &expected);
    const ULONG req_len = spec.exact_len + kSlack;
    const QueryInjectionResult res =
        RunInjectedQuery(st, target, spec.info_class, req_len, STATUS_SUCCESS,
                         std::move(payload));
    EXPECT_TRUE(res.consumed);
    ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
    ASSERT_EQ(res.information, static_cast<ULONG_PTR>(spec.exact_len));
    EXPECT_EQ(std::memcmp(res.buf.data(), expected.data(), spec.exact_len), 0);
    EXPECT_TRUE(
        AllBytesEqual(res.buf.data(), spec.exact_len, req_len, kSentinelByte));
  }

  // Sparse/placeholder FileAllInformation (AllocationSize == 0 < EndOfFile)
  // remains accepted.
  std::vector<uint8_t> all_payload(kFileAllHeaderBytes, 0u);
  WriteSizePair(&all_payload, kFileAllAllocSizeOffset, kFileAllEndOfFileOffset,
                0, 4096);
  const QueryInjectionResult all_res =
      RunInjectedQuery(st, target, FileInfoClass::FileAllInformation, 256u,
                       STATUS_SUCCESS, std::move(all_payload));
  EXPECT_TRUE(all_res.consumed);
  ASSERT_EQ(all_res.status, STATUS_SUCCESS) << FormatNtStatus(all_res.status);
  ASSERT_GE(all_res.information, static_cast<ULONG_PTR>(kFileAllHeaderBytes));
  fstest::nt::FileAllInfo all{};
  std::memcpy(&all, all_res.buf.data(), kFileAllHeaderBytes);
  EXPECT_EQ(all.standard_information.allocation_size.QuadPart, 0);
  EXPECT_EQ(all.standard_information.end_of_file.QuadPart, 4096);
}

void WriteStreamEntry(std::vector<uint8_t> *buf, size_t offset,
                      ULONG next_offset, std::wstring_view name,
                      LONGLONG stream_size, LONGLONG alloc_size) {
  const ULONG name_bytes = static_cast<ULONG>(name.size() * sizeof(wchar_t));
  const size_t needed = offset + kFileStreamHeaderBytes + name_bytes;
  if (buf->size() < needed) {
    buf->resize(needed, 0u);
  }
  uint8_t *dst = buf->data() + offset;
  std::memcpy(dst + offsetof(fstest::nt::FileStreamInfo, next_entry_offset),
              &next_offset, sizeof(next_offset));
  std::memcpy(dst + offsetof(fstest::nt::FileStreamInfo, stream_name_length),
              &name_bytes, sizeof(name_bytes));
  std::memcpy(dst + offsetof(fstest::nt::FileStreamInfo, stream_size),
              &stream_size, sizeof(stream_size));
  std::memcpy(
      dst + offsetof(fstest::nt::FileStreamInfo, stream_allocation_size),
      &alloc_size, sizeof(alloc_size));
  if (name_bytes > 0u) {
    std::memcpy(dst + kFileStreamHeaderBytes, name.data(), name_bytes);
  }
}

std::vector<uint8_t> MakeTwoStreamChain(std::wstring_view first_name,
                                        std::wstring_view second_name,
                                        LONGLONG first_size = 123,
                                        LONGLONG first_alloc = 4096,
                                        LONGLONG second_size = 0,
                                        LONGLONG second_alloc = 0) {
  const size_t first_raw =
      kFileStreamHeaderBytes + first_name.size() * sizeof(wchar_t);
  const ULONG stride = static_cast<ULONG>((first_raw + 7u) & ~size_t{7u});
  std::vector<uint8_t> buf;
  WriteStreamEntry(&buf, 0u, stride, first_name, first_size, first_alloc);
  WriteStreamEntry(&buf, stride, 0u, second_name, second_size, second_alloc);
  return buf;
}

void ExpectValidStreamReply(RawQueryPumpState *st, HANDLE target,
                            ULONG request_len, NTSTATUS reply_status,
                            const std::vector<uint8_t> &payload) {
  const QueryInjectionResult res = RunInjectedQuery(
      st, target, FileInfoClass::FileStreamInformation, request_len,
      reply_status, payload, /*initial_iosb_info=*/0x1234u);
  EXPECT_TRUE(res.consumed);
  ASSERT_EQ(res.status, reply_status) << FormatNtStatus(res.status);
  ASSERT_EQ(res.information, static_cast<ULONG_PTR>(payload.size()));
  if (!payload.empty()) {
    EXPECT_EQ(std::memcmp(res.buf.data(), payload.data(), payload.size()), 0);
  }
  EXPECT_TRUE(AllBytesEqual(res.buf.data(), payload.size(), request_len,
                            kSentinelByte));
}

void ExerciseInvalidStreamChains(RawQueryPumpState *st, HANDLE target) {
  constexpr auto kStreamClass = FileInfoClass::FileStreamInformation;
  constexpr ULONG kReqLen = 256u;
  const auto expect_bad = [&](const char *label, NTSTATUS reply_status,
                              std::vector<uint8_t> payload) {
    SCOPED_TRACE(label);
    ExpectRejectedInjectedQuery(st, target, kStreamClass, kReqLen, reply_status,
                                std::move(payload), STATUS_INVALID_PARAMETER);
  };

  for (const ULONG short_len : {ULONG{1u}, ULONG{23u}, ULONG{24u}}) {
    SCOPED_TRACE(short_len);
    expect_bad("sub_header", STATUS_SUCCESS,
               std::vector<uint8_t>(short_len, 0u));
  }

  // Unaligned NextEntryOffset (2-byte and 4-byte aligned, not 8-byte aligned).
  for (const ULONG stride : {ULONG{38u}, ULONG{44u}}) {
    SCOPED_TRACE(stride);
    std::vector<uint8_t> unaligned;
    WriteStreamEntry(&unaligned, 0u, stride, L"::$DATA", 1, 4096);
    WriteStreamEntry(&unaligned, stride, 0u, L":ads:$DATA", 2, 4096);
    expect_bad("unaligned_next", STATUS_SUCCESS, std::move(unaligned));
  }

  // NextEntryOffset overlapping entry 0's StreamName (24 + 10 = 34 > 32). Use
  // a 3-entry chain so entry 1's NextEntryOffset (48 = 0x00000030) places the
  // valid UTF-16LE code unit L'0' (0x30, 0x00) at bytes [32, 34) instead of
  // U+0000, isolating the overlap check from the embedded-NUL check.
  {
    std::vector<uint8_t> overlap;
    WriteStreamEntry(&overlap, 0u, 32u, L":a:$D", 1, 4096);
    WriteStreamEntry(&overlap, 32u, 48u, L":ads:$DATA", 2, 4096);
    WriteStreamEntry(&overlap, 80u, 0u, L":b:$DATA", 3, 4096);
    ASSERT_EQ(overlap.size(), 120u);
    expect_bad("overlapping_next", STATUS_SUCCESS, std::move(overlap));
  }

  // NextEntryOffset < header (16), dangling tail (80 in 84), past end (88),
  // and 8-byte-aligned 32-bit wrap at entry 0 (0xFFFFFFF8) and entry 1
  // (0xFFFFFFD8, wrapping 40 + next back to 0).
  const std::vector<uint8_t> valid_two =
      MakeTwoStreamChain(L"::$DATA", L":ads:$DATA");
  ASSERT_EQ(valid_two.size(), 84u);
  for (const ULONG bad_next :
       {ULONG{16u}, ULONG{80u}, ULONG{88u}, ULONG{0xFFFFFFF8u}}) {
    SCOPED_TRACE(bad_next);
    std::vector<uint8_t> bad = valid_two;
    std::memcpy(bad.data(), &bad_next, sizeof(bad_next));
    expect_bad("bad_next_offset", STATUS_SUCCESS, std::move(bad));
  }
  {
    std::vector<uint8_t> wrap_second = valid_two;
    const ULONG wrap_next = 0xFFFFFFD8u;  // 40u + 0xFFFFFFD8u == 0u (mod 2^32).
    std::memcpy(wrap_second.data() + 40u, &wrap_next, sizeof(wrap_next));
    expect_bad("bad_next_offset_entry_1_wrap", STATUS_SUCCESS,
               std::move(wrap_second));
  }

  // Invalid StreamNameLength: zero, odd, past remaining (on both STATUS_SUCCESS
  // and STATUS_BUFFER_OVERFLOW, since stream entries are never truncated), and
  // near-UINT32_MAX.
  std::vector<uint8_t> single;
  WriteStreamEntry(&single, 0u, 0u, L"::$DATA", 17, 4096);
  ASSERT_EQ(single.size(), 38u);
  constexpr size_t kNameLenOff =
      offsetof(fstest::nt::FileStreamInfo, stream_name_length);
  for (const ULONG bad_len :
       {ULONG{0u}, ULONG{1u}, ULONG{13u}, ULONG{16u}, ULONG{0xFFFFFFFEu}}) {
    SCOPED_TRACE(bad_len);
    std::vector<uint8_t> bad = single;
    std::memcpy(bad.data() + kNameLenOff, &bad_len, sizeof(bad_len));
    expect_bad("bad_name_len_success", STATUS_SUCCESS, bad);
    expect_bad("bad_name_len_overflow", STATUS_BUFFER_OVERFLOW, std::move(bad));
  }
  {
    std::vector<uint8_t> bad_second = valid_two;
    const ULONG too_long = 22u;  // ":ads:$DATA" is 20 bytes at offset 40.
    std::memcpy(bad_second.data() + 40u + kNameLenOff, &too_long,
                sizeof(too_long));
    expect_bad("second_entry_name_oob", STATUS_SUCCESS, std::move(bad_second));
  }

  // Negative StreamSize / StreamAllocationSize on entry 0 and entry 1.
  for (const LONGLONG neg : {LONGLONG{-1}, LONGLONG{INT64_MIN}}) {
    SCOPED_TRACE(neg);
    expect_bad("neg_size_0", STATUS_SUCCESS,
               MakeTwoStreamChain(L"::$DATA", L":ads:$DATA", neg, 4096, 0, 0));
    expect_bad("neg_alloc_0", STATUS_SUCCESS,
               MakeTwoStreamChain(L"::$DATA", L":ads:$DATA", 0, neg, 0, 0));
    expect_bad("neg_size_1", STATUS_SUCCESS,
               MakeTwoStreamChain(L"::$DATA", L":ads:$DATA", 0, 0, neg, 4096));
    expect_bad("neg_alloc_1_overflow", STATUS_BUFFER_OVERFLOW,
               MakeTwoStreamChain(L"::$DATA", L":ads:$DATA", 0, 0, 0, neg));
  }

  // Forbidden UTF-16LE code units in StreamName (U+0000, '\', '/').
  const std::array<std::wstring_view, 3> kBadNames = {{
      std::wstring_view(L":a\0s:$DATA", 10u),
      std::wstring_view(L":a\\s:$DATA", 10u),
      std::wstring_view(L":a/s:$DATA", 10u),
  }};
  for (size_t i = 0; i < kBadNames.size(); ++i) {
    SCOPED_TRACE(i);
    expect_bad("bad_char_entry_0", STATUS_SUCCESS,
               MakeTwoStreamChain(kBadNames[i], L":ads:$DATA"));
    expect_bad("bad_char_entry_1", STATUS_BUFFER_OVERFLOW,
               MakeTwoStreamChain(L"::$DATA", kBadNames[i]));
  }
}

// ---------------------------------------------------------------------------
// Helpers for disposition and position tests
// ---------------------------------------------------------------------------

struct DispositionHookState {
  DWORD self_pid = 0;
  std::atomic<int> calls{0};
  std::atomic<bool> override_active{false};
  std::atomic<NTSTATUS> override_status{STATUS_SUCCESS};
};

void ExpectDeletePending(HANDLE handle, bool expected) {
  const auto std_info = QueryStandardInfo(handle);
  ASSERT_TRUE(std_info.ok()) << FormatNtStatus(std_info.status);
  EXPECT_EQ(std_info.value->delete_pending != FALSE, expected);
}

void ExpectPathExists(std::wstring_view path, bool expected) {
  const auto attrs = QueryWin32Attributes(path);
  if (expected) {
    EXPECT_TRUE(attrs.ok()) << FormatWin32Error(attrs.error);
  } else {
    EXPECT_FALSE(attrs.ok());
    EXPECT_EQ(attrs.error, static_cast<DWORD>(ERROR_FILE_NOT_FOUND))
        << FormatWin32Error(attrs.error);
  }
}

void ExpectRootCleanupNotDeletePending(const ControllableFs &fs) {
  const auto records = fs.SnapshotCleanupRecords();
  size_t root_records = 0;
  for (const CleanupRecord &rec : records) {
    if (rec.node_id == ControllableFs::kRootNodeId) {
      ++root_records;
      EXPECT_FALSE(rec.delete_pending);
    }
  }
  EXPECT_GE(root_records, 1u);
}

void ExerciseInvalidDispositionExFlags(const ScopedMount &mount,
                                       DispositionHookState *hook) {
  constexpr std::array<ULONG, 3> kInvalidFlags = {
      0x00000020UL,
      0x80000000UL,
      fstest::nt::kFileDispositionDelete | 0x00000020UL,
  };
  const std::wstring path = mount.Path(L"inv_flags.bin");
  mount.fs()->SeedFile(L"\\inv_flags.bin", {1u, 2u, 3u});
  auto h = CreateWin32File(path, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  for (const ULONG flags : kInvalidFlags) {
    SCOPED_TRACE(flags);
    const int before = hook->calls.load(std::memory_order_acquire);
    const auto res = SetDispositionEx(h.value->get(), flags);
    EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED) << FormatNtStatus(res.status);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before);
    ExpectDeletePending(h.value->get(), false);
  }

  ASSERT_EQ(SetDispositionEx(h.value->get(), fstest::nt::kFileDispositionDelete)
                .status,
            STATUS_SUCCESS);
  ExpectDeletePending(h.value->get(), true);

  for (const ULONG flags : kInvalidFlags) {
    SCOPED_TRACE(flags);
    const int before = hook->calls.load(std::memory_order_acquire);
    const auto res = SetDispositionEx(h.value->get(), flags);
    EXPECT_EQ(res.status, STATUS_NOT_SUPPORTED) << FormatNtStatus(res.status);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before);
    ExpectDeletePending(h.value->get(), true);
  }
}

void ExerciseOnCloseWithoutDeleteOnClose(const ScopedMount &mount,
                                         DispositionHookState *hook) {
  constexpr ULONG kDel = fstest::nt::kFileDispositionDelete;
  constexpr ULONG kOnClose = fstest::nt::kFileDispositionOnClose;

  mount.fs()->SeedFile(L"\\no_doc.bin", {1u});
  const std::wstring path = mount.Path(L"no_doc.bin");
  {
    auto h = CreateWin32File(path, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    const int before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDispositionEx(h.value->get(), kDel | kOnClose).status,
              STATUS_NOT_SUPPORTED);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before);
    ExpectDeletePending(h.value->get(), false);

    EXPECT_EQ(SetDispositionEx(h.value->get(), kOnClose).status,
              STATUS_SUCCESS);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before);
    ExpectDeletePending(h.value->get(), false);
  }
  ExpectPathExists(path, true);
}

void ExerciseOnCloseWithDeleteOnClose(const ScopedMount &mount,
                                      DispositionHookState *hook) {
  constexpr ULONG kDel = fstest::nt::kFileDispositionDelete;
  constexpr ULONG kOnClose = fstest::nt::kFileDispositionOnClose;
  constexpr DWORD kAccess = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr DWORD kDocFlags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE;

  // DELETE | ON_CLOSE on a delete-on-close handle succeeds locally without
  // marking the FCB delete-pending and still deletes on close.
  mount.fs()->SeedFile(L"\\doc_keep.bin", {1u});
  const std::wstring keep_path = mount.Path(L"doc_keep.bin");
  {
    auto h = CreateWin32File(keep_path, kAccess, kShareAll, OPEN_EXISTING,
                             kDocFlags);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    const int before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDispositionEx(h.value->get(), kDel | kOnClose).status,
              STATUS_SUCCESS);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before);
    ExpectDeletePending(h.value->get(), false);
  }
  ExpectPathExists(keep_path, false);

  // DO_NOT_DELETE | ON_CLOSE forwards once, clears DOKAN_DELETE_ON_CLOSE,
  // makes a repeat clear a local no-op, and causes DELETE | ON_CLOSE to fail.
  mount.fs()->SeedFile(L"\\doc_clear.bin", {1u});
  const std::wstring clear_path = mount.Path(L"doc_clear.bin");
  {
    auto h = CreateWin32File(clear_path, kAccess, kShareAll, OPEN_EXISTING,
                             kDocFlags);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    const int before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDispositionEx(h.value->get(), kOnClose).status,
              STATUS_SUCCESS);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
    ExpectDeletePending(h.value->get(), false);

    EXPECT_EQ(SetDispositionEx(h.value->get(), kOnClose).status,
              STATUS_SUCCESS);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);

    EXPECT_EQ(SetDispositionEx(h.value->get(), kDel | kOnClose).status,
              STATUS_NOT_SUPPORTED);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
  }
  ExpectPathExists(clear_path, true);

  // A failed user-mode clear must retain DOKAN_DELETE_ON_CLOSE.
  mount.fs()->SeedFile(L"\\doc_fail.bin", {1u});
  const std::wstring fail_path = mount.Path(L"doc_fail.bin");
  {
    auto h = CreateWin32File(fail_path, kAccess, kShareAll, OPEN_EXISTING,
                             kDocFlags);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    hook->override_status.store(STATUS_NOT_SUPPORTED,
                                std::memory_order_release);
    hook->override_active.store(true, std::memory_order_release);
    const int before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDispositionEx(h.value->get(), kOnClose).status,
              STATUS_NOT_SUPPORTED);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
    hook->override_active.store(false, std::memory_order_release);
  }
  ExpectPathExists(fail_path, false);
}

void ExerciseOnCloseIndependentOfFcbDeletePending(const ScopedMount &mount,
                                                  DispositionHookState *hook) {
  constexpr ULONG kDel = fstest::nt::kFileDispositionDelete;
  constexpr ULONG kClr = fstest::nt::kFileDispositionDoNotDelete;
  constexpr ULONG kOnClose = fstest::nt::kFileDispositionOnClose;
  constexpr DWORD kAccess = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr DWORD kDocFlags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE;

  // Clearing ON_CLOSE leaves active FCB delete-pending intact.
  mount.fs()->SeedFile(L"\\doc_dp_stay.bin", {1u});
  const std::wstring stay_path = mount.Path(L"doc_dp_stay.bin");
  {
    auto h = CreateWin32File(stay_path, kAccess, kShareAll, OPEN_EXISTING,
                             kDocFlags);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    ASSERT_EQ(SetDispositionEx(h.value->get(), kDel).status, STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), true);
    const int before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDispositionEx(h.value->get(), kOnClose).status,
              STATUS_SUCCESS);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
    ExpectDeletePending(h.value->get(), true);
  }
  ExpectPathExists(stay_path, false);

  // Clearing both ON_CLOSE and FCB delete-pending preserves the file.
  mount.fs()->SeedFile(L"\\doc_dp_both.bin", {1u});
  const std::wstring both_path = mount.Path(L"doc_dp_both.bin");
  {
    auto h = CreateWin32File(both_path, kAccess, kShareAll, OPEN_EXISTING,
                             kDocFlags);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    ASSERT_EQ(SetDispositionEx(h.value->get(), kDel).status, STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), true);
    ASSERT_EQ(SetDispositionEx(h.value->get(), kOnClose).status,
              STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), true);
    ASSERT_EQ(SetDispositionEx(h.value->get(), kClr).status, STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), false);
  }
  ExpectPathExists(both_path, true);
}

void VerifyNegativePositionRejected(std::wstring_view path, DWORD extra_flags) {
  auto h = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | extra_flags);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
  ASSERT_EQ(SetFilePositionNt(h.value->get(), 123), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 123));

  for (const LONGLONG bad : {LONGLONG{-1}, LONGLONG{INT64_MIN}}) {
    SCOPED_TRACE(bad);
    const NTSTATUS status = SetFilePositionNt(h.value->get(), bad);
    EXPECT_EQ(status, STATUS_INVALID_PARAMETER) << FormatNtStatus(status);
    ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 123));
  }
}

void VerifyNoBufferingPositionAlignment(std::wstring_view path,
                                        DWORD extra_flags) {
  auto h = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                           OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | extra_flags);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  ASSERT_EQ(SetFilePositionNt(h.value->get(), 512), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 512));

  constexpr std::array<LONGLONG, 4> kBadOffsets = {1, 511, 513, -512};
  for (const LONGLONG bad : kBadOffsets) {
    SCOPED_TRACE(bad);
    const NTSTATUS status = SetFilePositionNt(h.value->get(), bad);
    EXPECT_EQ(status, STATUS_INVALID_PARAMETER) << FormatNtStatus(status);
    ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 512));
  }

  EXPECT_EQ(SetFilePositionNt(h.value->get(), 0), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 0));
  EXPECT_EQ(SetFilePositionNt(h.value->get(), 4096), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 4096));
}

struct PositionedIoRequest {
  bool is_write = false;
  bool is_overlapped = false;
  void *buf = nullptr;
  DWORD len = 0;
  LONGLONG offset = 0;
};

DWORD RunOverlappedPositionedIo(HANDLE h, const PositionedIoRequest &req,
                                DWORD timeout_ms, DWORD *transferred_out) {
  const auto uoff = static_cast<uint64_t>(req.offset);
  AsyncRequestGuard guard;
  guard.handle = h;
  guard.req = std::make_unique<AsyncRequest>(req.len, uoff);
  if (!guard.req->valid()) {
    const DWORD alloc_err = ::GetLastError();
    return (alloc_err != ERROR_SUCCESS) ? alloc_err : ERROR_OUTOFMEMORY;
  }
  if (req.is_write) {
    std::memcpy(guard.req->bytes(), req.buf, req.len);
  } else {
    std::memset(guard.req->bytes(), 0, req.len);
  }

  ::SetLastError(ERROR_SUCCESS);
  BOOL ok = FALSE;
  if (req.is_write) {
    ok = ::WriteFile(h, guard.req->bytes(), req.len, nullptr, &guard.req->ov);
  } else {
    ok = ::ReadFile(h, guard.req->bytes(), req.len, nullptr, &guard.req->ov);
  }

  DWORD done_err = ERROR_SUCCESS;
  if (ok != FALSE) {
    ::SetLastError(ERROR_SUCCESS);
    if (::GetOverlappedResult(h, &guard.req->ov, transferred_out,
                              /*bWait=*/FALSE) == FALSE) {
      return ::GetLastError();
    }
  } else {
    const DWORD start_err = ::GetLastError();
    if (start_err != ERROR_IO_PENDING) {
      return start_err;
    }
    guard.req->pending = true;
    const auto waited = WaitOverlappedError(h, guard.req.get(), timeout_ms,
                                            &done_err, transferred_out);
    if (!waited) {
      ADD_FAILURE() << waited.message();
      return WAIT_TIMEOUT;
    }
  }

  if (done_err == ERROR_SUCCESS && !req.is_write && *transferred_out > 0u) {
    std::memcpy(req.buf, guard.req->bytes(),
                (std::min)(*transferred_out, req.len));
  }
  return done_err;
}

DWORD RunPositionedWin32Io(HANDLE h, const PositionedIoRequest &req,
                           DWORD timeout_ms, DWORD *transferred_out) {
  *transferred_out = 0;
  if (req.is_overlapped) {
    return RunOverlappedPositionedIo(h, req, timeout_ms, transferred_out);
  }
  OVERLAPPED ov{};
  const auto uoff = static_cast<ULONGLONG>(req.offset);
  ov.Offset = static_cast<DWORD>(uoff & 0xFFFFFFFFu);
  ov.OffsetHigh = static_cast<DWORD>((uoff >> 32u) & 0xFFFFFFFFu);
  ::SetLastError(ERROR_SUCCESS);
  BOOL ok = FALSE;
  if (req.is_write) {
    ok = ::WriteFile(h, req.buf, req.len, transferred_out, &ov);
  } else {
    ok = ::ReadFile(h, req.buf, req.len, transferred_out, &ov);
  }
  return (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
}

void VerifyVolumeSizeGeometry(std::wstring_view path, ULONG expected_sector,
                              ULONG expected_alloc) {
  auto h = CreateWin32File(path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  const ULONG expected_spau = expected_alloc / expected_sector;
  fstest::nt::IoStatusBlock iosb{};
  alignas(fstest::nt::kInfoBufferAlignment)
      fstest::nt::FileFsSizeInfo size_info{};
  NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
      h.value->get(), &iosb, &size_info, static_cast<ULONG>(sizeof(size_info)),
      fstest::nt::FsInfoClass::FileFsSizeInformation);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);
  EXPECT_EQ(size_info.bytes_per_sector, expected_sector);
  EXPECT_EQ(size_info.sectors_per_allocation_unit, expected_spau);

  iosb = {};
  alignas(fstest::nt::kInfoBufferAlignment)
      fstest::nt::FileFsFullSizeInfo full_info{};
  st = ntdll.NtQueryVolumeInformationFile(
      h.value->get(), &iosb, &full_info, static_cast<ULONG>(sizeof(full_info)),
      fstest::nt::FsInfoClass::FileFsFullSizeInformation);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);
  EXPECT_EQ(full_info.bytes_per_sector, expected_sector);
  EXPECT_EQ(full_info.sectors_per_allocation_unit, expected_spau);
}

void VerifyNoBufferingSectorAlignment(std::wstring_view path, DWORD extra_flags,
                                      ULONG sector_size, uint8_t fill_byte,
                                      DWORD timeout_ms) {
  ASSERT_GT(sector_size, 512u);
  const bool is_overlapped = (extra_flags & FILE_FLAG_OVERLAPPED) != 0u;
  const LONGLONG sector = static_cast<LONGLONG>(sector_size);
  auto h = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                           OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | extra_flags);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  ASSERT_EQ(SetFilePositionNt(h.value->get(), sector), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), sector));

  const std::array<LONGLONG, 5> bad_offsets = {1, 512, sector - 1, sector + 1,
                                               -sector};
  for (const LONGLONG bad : bad_offsets) {
    SCOPED_TRACE(bad);
    const NTSTATUS status = SetFilePositionNt(h.value->get(), bad);
    EXPECT_EQ(status, STATUS_INVALID_PARAMETER) << FormatNtStatus(status);
    ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), sector));
  }
  EXPECT_EQ(SetFilePositionNt(h.value->get(), 0), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), 0));
  EXPECT_EQ(SetFilePositionNt(h.value->get(), sector * 2), STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(h.value->get(), sector * 2));

  VirtualBuffer write_buf(sector_size);
  VirtualBuffer read_buf(sector_size);
  ASSERT_NE(write_buf.ptr, nullptr);
  ASSERT_NE(read_buf.ptr, nullptr);
  std::memset(write_buf.ptr, fill_byte, sector_size);
  std::memset(read_buf.ptr, 0x00, sector_size);

  DWORD transferred = 0;
  // Unaligned 512-byte lengths and offsets must fail against the larger sector.
  ASSERT_EQ(RunPositionedWin32Io(h.value->get(),
                                 {false, is_overlapped, read_buf.ptr, 512u, 0},
                                 timeout_ms, &transferred),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ASSERT_EQ(RunPositionedWin32Io(h.value->get(),
                                 {true, is_overlapped, write_buf.ptr, 512u, 0},
                                 timeout_ms, &transferred),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ASSERT_EQ(RunPositionedWin32Io(
                h.value->get(),
                {false, is_overlapped, read_buf.ptr, sector_size, 512},
                timeout_ms, &transferred),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  ASSERT_EQ(RunPositionedWin32Io(
                h.value->get(),
                {true, is_overlapped, write_buf.ptr, sector_size, 512},
                timeout_ms, &transferred),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));

  // Sector-aligned write and read at offset == sector_size succeed.
  ASSERT_EQ(RunPositionedWin32Io(
                h.value->get(),
                {true, is_overlapped, write_buf.ptr, sector_size, sector},
                timeout_ms, &transferred),
            static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_EQ(transferred, sector_size);
  ASSERT_EQ(RunPositionedWin32Io(
                h.value->get(),
                {false, is_overlapped, read_buf.ptr, sector_size, sector},
                timeout_ms, &transferred),
            static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_EQ(transferred, sector_size);
  EXPECT_EQ(std::memcmp(read_buf.ptr, write_buf.ptr, sector_size), 0);
}

template <typename Body>
void RunWithRawQuerySession(Body &&body, ULONG64 event_flags = 0) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  const std::wstring disk_nt_path =
      KernelDeviceToNtPath(session.info().device_name);
  auto opened_disk =
      OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok()) << FormatNtStatus(opened_disk.status);
  auto opened_reply_disk =
      OpenNtObject(disk_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_reply_disk.ok())
      << FormatNtStatus(opened_reply_disk.status);

  auto st = std::make_shared<RawQueryPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->reply_disk = std::move(*opened_reply_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->dispatch_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->deferred_query_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->deferred_write_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->deferred_op_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->deferred_cleanup_event.reset(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->create_reply_done_event.reset(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->mount_id = session.info().mount_id;
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(
      st->pump_ready.valid() && st->dispatch_ready.valid() &&
      st->deferred_query_event.valid() && st->deferred_write_event.valid() &&
      st->deferred_op_event.valid() && st->deferred_cleanup_event.valid() &&
      st->create_reply_done_event.valid());

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawQueryPump(st); }))
      << FormatWin32Error(pump.last_error());

  const std::wstring root_dos = std::wstring(1, slot.drive_letter()) + L":\\";
  const std::wstring nt_prefix = fstest::core::VerbatimToNtPath(root_dos);
  ASSERT_NO_FATAL_FAILURE(WaitForRawDispatch(st, nt_prefix, timeout_ms));

  ASSERT_NO_FATAL_FAILURE(body(st.get(), root_dos, nt_prefix, timeout_ms));

  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms)) << FormatWin32Error(pump.last_error());
  EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << FormatNtStatus(st->last_status.load(std::memory_order_acquire));
  ASSERT_TRUE(release_guard.released);
  slot_guard.Disarm();
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST(FileInfoSuite,
     FileAllInformationPreservesIoManagerFieldsAndOverflowsCleanly) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  auto fs = ControllableFs::Create(L"FileAllInfo");
  constexpr std::wstring_view kExpectedName = L"\\allinfo_target_file.bin";
  constexpr size_t kNameBytes = kExpectedName.size() * sizeof(wchar_t);
  fs->SeedFile(kExpectedName, std::vector<uint8_t>(256u, 0x42u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  auto h =
      CreateWin32File(mount.Path(L"allinfo_target_file.bin"),
                      GENERIC_READ | GENERIC_WRITE, kShareAll, OPEN_EXISTING,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN |
                          FILE_FLAG_WRITE_THROUGH);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  constexpr LONGLONG kExpectedPos = 123;
  ASSERT_EQ(SetFilePositionNt(h.value->get(), kExpectedPos), STATUS_SUCCESS);
  IoManagerFileFields expected_io{};
  ASSERT_NO_FATAL_FAILURE(QueryIoManagerFields(h.value->get(), &expected_io));
  ASSERT_NE(expected_io.access_flags, 0u);
  ASSERT_NE(expected_io.mode, 0u);

  // Full buffer query.
  AlignedByteBuffer full_buf(512u, kSentinelByte);
  fstest::nt::IoStatusBlock full_iosb{};
  const NTSTATUS full_status =
      ntdll.NtQueryInformationFile(h.value->get(), &full_iosb, full_buf.data(),
                                   512u, FileInfoClass::FileAllInformation);
  ASSERT_EQ(full_status, STATUS_SUCCESS) << FormatNtStatus(full_status);
  ASSERT_EQ(full_iosb.information, kFileAllHeaderBytes + kNameBytes);

  fstest::nt::FileAllInfo full{};
  std::memcpy(&full, full_buf.data(), kFileAllHeaderBytes);
  EXPECT_EQ(full.access_information.access_flags, expected_io.access_flags);
  EXPECT_EQ(full.mode_information.mode, expected_io.mode);
  EXPECT_EQ(full.alignment_information.alignment_requirement,
            expected_io.alignment_requirement);
  EXPECT_EQ(full.position_information.current_byte_offset.QuadPart,
            kExpectedPos);
  EXPECT_EQ(full.standard_information.end_of_file.QuadPart, 256);
  EXPECT_EQ(full.standard_information.delete_pending, FALSE);
  EXPECT_EQ(full.name_information.file_name_length,
            static_cast<ULONG>(kNameBytes));
  EXPECT_EQ(
      ExtractWideString(full_buf.data() + kFileAllHeaderBytes, kNameBytes),
      kExpectedName);
  EXPECT_TRUE(AllBytesEqual(full_buf.data(), kFileAllHeaderBytes + kNameBytes,
                            512u, kSentinelByte));

  // User-mode NtQueryInformationFile enforces IopQueryOperationLength (104)
  // before the FSD; 100-byte dispatch is only reachable from kernel-mode IRPs.
  AlignedByteBuffer short_buf(kFileAllHeaderBytes, kSentinelByte);
  fstest::nt::IoStatusBlock short_iosb{};
  const NTSTATUS short_status = ntdll.NtQueryInformationFile(
      h.value->get(), &short_iosb, short_buf.data(),
      static_cast<ULONG>(kFileAllHeaderBytes),
      FileInfoClass::FileAllInformation);
  EXPECT_EQ(short_status, STATUS_INFO_LENGTH_MISMATCH)
      << FormatNtStatus(short_status);

  // Minimum user-mode buffer (104 bytes = 100-byte header + 2 WCHARs).
  constexpr ULONG kMinUserLen =
      static_cast<ULONG>(sizeof(fstest::nt::FileAllInfo));
  AlignedByteBuffer min_buf(kMinUserLen, kSentinelByte);
  fstest::nt::IoStatusBlock min_iosb{};
  const NTSTATUS min_status = ntdll.NtQueryInformationFile(
      h.value->get(), &min_iosb, min_buf.data(), kMinUserLen,
      FileInfoClass::FileAllInformation);
  ASSERT_EQ(min_status, STATUS_BUFFER_OVERFLOW) << FormatNtStatus(min_status);
  ASSERT_EQ(min_iosb.information, static_cast<ULONG_PTR>(kMinUserLen));

  fstest::nt::FileAllInfo partial{};
  std::memcpy(&partial, min_buf.data(), kFileAllHeaderBytes);
  EXPECT_EQ(partial.access_information.access_flags, expected_io.access_flags);
  EXPECT_EQ(partial.mode_information.mode, expected_io.mode);
  EXPECT_EQ(partial.alignment_information.alignment_requirement,
            expected_io.alignment_requirement);
  EXPECT_EQ(partial.position_information.current_byte_offset.QuadPart,
            kExpectedPos);
  EXPECT_EQ(partial.standard_information.end_of_file.QuadPart, 256);
  EXPECT_EQ(partial.standard_information.delete_pending, FALSE);
  EXPECT_EQ(partial.name_information.file_name_length,
            static_cast<ULONG>(kNameBytes));
  EXPECT_EQ(ExtractWideString(min_buf.data() + kFileAllHeaderBytes,
                              kMinUserLen - kFileAllHeaderBytes),
            kExpectedName.substr(0u, 2u));
}

TEST(FileInfoSuite, ShortQueryRepliesFailClosedWithoutClobberingFcbFileSize) {
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    constexpr ACCESS_MASK kFileAccess =
        FILE_READ_ATTRIBUTES | FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE;
    constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                                fstest::nt::kFileSynchronousIoNonalert |
                                fstest::nt::kFileSequentialOnly;
    auto target = OpenNtObject(nt_prefix + L"target.bin", kFileAccess,
                               kShareAll, kFileOpts);
    ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kFileAccess,
                                 kShareAll, kFileOpts);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);

    // Seed Fcb->FileSize and AllocationSize to 8192 on both files.
    const auto target_std = QueryStandardInfo(target.value->get());
    ASSERT_TRUE(target_std.ok()) << FormatNtStatus(target_std.status);
    ASSERT_EQ(target_std.value->end_of_file.QuadPart, kSeededFileSize);
    const auto sentinel_std = QueryStandardInfo(sentinel.value->get());
    ASSERT_TRUE(sentinel_std.ok()) << FormatNtStatus(sentinel_std.status);
    ASSERT_EQ(sentinel_std.value->end_of_file.QuadPart, kSeededFileSize);

    // Suppress unrelated background size queries on target.bin so they cannot
    // mask a clobbered Fcb->FileSize before the write-notification probe runs.
    st->suppress_target_size_queries.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(
        ExerciseShortAndOverflowInjections(st, target.value->get()));
    ASSERT_NO_FATAL_FAILURE(VerifyTargetFcbFileSizeRemainedSeeded(
        root_dos, target.value->get(), sentinel.value->get(), timeout_ms));
    st->suppress_target_size_queries.store(false, std::memory_order_release);

    ASSERT_NO_FATAL_FAILURE(
        ExerciseSpoofedFileAllReplies(st, target.value->get()));
  });
}

TEST(FileInfoSuite,
     QueryInformationAllowlistRejectsUnsupportedClassesBeforeIpc) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryInformationFile, nullptr);
  const uint32_t os_build = fstest::core::GetOsInfo().build;
  RunWithRawQuerySession([os_build](RawQueryPumpState *st, const std::wstring &,
                                    const std::wstring &nt_prefix, DWORD) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    constexpr ACCESS_MASK kFileAccess = FILE_READ_ATTRIBUTES | FILE_READ_EA |
                                        FILE_READ_DATA | FILE_WRITE_DATA |
                                        SYNCHRONIZE;
    constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                                fstest::nt::kFileSynchronousIoNonalert;
    auto target = OpenNtObject(nt_prefix + L"target.bin", kFileAccess,
                               kShareAll, kFileOpts);
    ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);
    st->record_target_queries.store(true, std::memory_order_release);

    struct UnsupportedCase {
      const char *label;
      FileInfoClass info_class;
      ULONG req_len;
      NTSTATUS expected_status;
      uint32_t min_os_build;
    };
    constexpr std::array<UnsupportedCase, 7> kCases = {{
        {"FileAlternateNameInformation",
         FileInfoClass::FileAlternateNameInformation, 512u,
         STATUS_NOT_IMPLEMENTED, 0u},
        {"FileCompressionInformation",
         FileInfoClass::FileCompressionInformation, 64u, STATUS_NOT_IMPLEMENTED,
         0u},
        {"FileHardLinkInformation", FileInfoClass::FileHardLinkInformation,
         512u, STATUS_INVALID_PARAMETER, 0u},
        {"FileRemoteProtocolInformation", kFileRemoteProtocolInfoClass, 512u,
         STATUS_INVALID_PARAMETER, 0u},
        {"FilePipeInformation", kFilePipeInfoClass, 32u,
         STATUS_INVALID_PARAMETER, 0u},
        {"FileCaseSensitiveInformation",
         FileInfoClass::FileCaseSensitiveInformation, 16u,
         STATUS_INVALID_PARAMETER, fstest::core::kBuildWin10_1809},
        {"FileStreamInformation_AltStreamOff",
         FileInfoClass::FileStreamInformation, 512u, STATUS_INVALID_PARAMETER,
         0u},
    }};

    for (const UnsupportedCase &tc : kCases) {
      if (os_build < tc.min_os_build) {
        continue;
      }
      SCOPED_TRACE(tc.label);
      // The completion-side allowlist independently returns the same rejection
      // status, so the IPC counters below prove no forwarding at dispatch; arm
      // STATUS_SUCCESS so a missing guard on both sides also fails the status.
      const QueryInjectionResult res = RunInjectedQuery(
          st, target.value->get(), tc.info_class, tc.req_len, STATUS_SUCCESS,
          std::vector<uint8_t>(tc.req_len, 0u));
      EXPECT_FALSE(res.consumed);
      EXPECT_EQ(
          CountRecordedTargetQueries(st, static_cast<ULONG>(tc.info_class)),
          0u);
      EXPECT_EQ(res.status, tc.expected_status) << FormatNtStatus(res.status);
      EXPECT_TRUE(AllBytesEqual(res.buf.data(), 0u, tc.req_len, kSentinelByte));
    }

    // Confirm a supported query still reaches the pump and is recorded.
    const QueryInjectionResult ok = RunInjectedQuery(
        st, target.value->get(), FileInfoClass::FileBasicInformation, 72u,
        STATUS_SUCCESS, std::vector<uint8_t>(40u, 0u));
    EXPECT_TRUE(ok.consumed);
    EXPECT_EQ(ok.status, STATUS_SUCCESS) << FormatNtStatus(ok.status);
    EXPECT_EQ(ok.information, 40u);
    EXPECT_GE(CountRecordedTargetQueries(st, kFileBasicInfoClass), 1u);
  });
}

TEST(FileInfoSuite,
     QueryInformationEnforcesExactFixedSizesStatusAndNonNegativeSizes) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryInformationFile, nullptr);
  const uint32_t os_build = fstest::core::GetOsInfo().build;
  RunWithRawQuerySession([os_build](RawQueryPumpState *st,
                                    const std::wstring &root_dos,
                                    const std::wstring &nt_prefix,
                                    DWORD timeout_ms) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    constexpr ACCESS_MASK kFileAccess = FILE_READ_ATTRIBUTES | FILE_READ_EA |
                                        FILE_READ_DATA | FILE_WRITE_DATA |
                                        SYNCHRONIZE;
    constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                                fstest::nt::kFileSynchronousIoNonalert;
    auto target = OpenNtObject(nt_prefix + L"target.bin", kFileAccess,
                               kShareAll, kFileOpts);
    ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kFileAccess,
                                 kShareAll, kFileOpts);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);

    const auto target_std = QueryStandardInfo(target.value->get());
    ASSERT_TRUE(target_std.ok()) << FormatNtStatus(target_std.status);
    ASSERT_EQ(target_std.value->end_of_file.QuadPart, kSeededFileSize);
    const auto sentinel_std = QueryStandardInfo(sentinel.value->get());
    ASSERT_TRUE(sentinel_std.ok()) << FormatNtStatus(sentinel_std.status);
    ASSERT_EQ(sentinel_std.value->end_of_file.QuadPart, kSeededFileSize);

    st->suppress_target_size_queries.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(
        ExerciseFixedQueryLengthValidation(st, target.value->get(), os_build));
    ASSERT_NO_FATAL_FAILURE(ExerciseQueryStatusBeforeSpanAndNonZeroSuccess(
        st, target.value->get()));
    ASSERT_NO_FATAL_FAILURE(
        ExerciseNegativeQuerySizeRejections(st, target.value->get(), os_build));
    ASSERT_NO_FATAL_FAILURE(VerifyTargetFcbFileSizeRemainedSeeded(
        root_dos, target.value->get(), sentinel.value->get(), timeout_ms));
    st->suppress_target_size_queries.store(false, std::memory_order_release);

    ASSERT_NO_FATAL_FAILURE(ExerciseValidFixedAndSparseQueryReplies(
        st, target.value->get(), os_build));
  });
}

TEST(FileInfoSuite, FileStreamInformationValidatesReplyChainsAndStatuses) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryInformationFile, nullptr);
  RunWithRawQuerySession(
      [](RawQueryPumpState *st, const std::wstring &,
         const std::wstring &nt_prefix, DWORD) {
        st->isolate_filter_probes.store(true, std::memory_order_release);
        constexpr ACCESS_MASK kFileAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
        constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                                    fstest::nt::kFileSynchronousIoNonalert;
        auto target = OpenNtObject(nt_prefix + L"target.bin", kFileAccess,
                                   kShareAll, kFileOpts);
        ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);
        const HANDLE h = target.value->get();
        constexpr auto kStreamClass = FileInfoClass::FileStreamInformation;

        // Empty replies are valid on STATUS_SUCCESS (no streams) and
        // STATUS_BUFFER_OVERFLOW (first entry does not fit).
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 256u, STATUS_SUCCESS, {}));
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 32u, STATUS_BUFFER_OVERFLOW, {}));
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 256u, STATUS_BUFFER_OVERFLOW, {}));

        // Valid single-entry (including sparse and INT64_MAX) and multi-entry
        // chains on both STATUS_SUCCESS and STATUS_BUFFER_OVERFLOW.
        std::vector<uint8_t> single;
        WriteStreamEntry(&single, 0u, 0u, L"::$DATA", 10, 0);
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 256u, STATUS_SUCCESS, single));
        ASSERT_NO_FATAL_FAILURE(ExpectValidStreamReply(
            st, h, 256u, STATUS_BUFFER_OVERFLOW, single));

        std::vector<uint8_t> max_sizes;
        WriteStreamEntry(&max_sizes, 0u, 0u, L"::$DATA", INT64_MAX, INT64_MAX);
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 256u, STATUS_SUCCESS, max_sizes));

        const std::vector<uint8_t> two =
            MakeTwoStreamChain(L"::$DATA", L":ads:$DATA");
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 256u, STATUS_SUCCESS, two));
        ASSERT_NO_FATAL_FAILURE(
            ExpectValidStreamReply(st, h, 256u, STATUS_BUFFER_OVERFLOW, two));

        ASSERT_NO_FATAL_FAILURE(ExerciseInvalidStreamChains(st, h));

        // Output-bearing replies larger than the caller buffer fail with
        // STATUS_INSUFFICIENT_RESOURCES.
        ExpectRejectedInjectedQuery(st, h, kStreamClass, 64u, STATUS_SUCCESS,
                                    two, STATUS_INSUFFICIENT_RESOURCES);
        ExpectRejectedInjectedQuery(st, h, kStreamClass, 64u,
                                    STATUS_BUFFER_OVERFLOW, two,
                                    STATUS_INSUFFICIENT_RESOURCES);

        // Non-overflow NT_WARNING and NT_ERROR preserve their status with
        // Information == 0, even with non-zero or oversized BufferLength.
        for (const ULONG reply_len : {ULONG{38u}, ULONG{128u}}) {
          SCOPED_TRACE(reply_len);
          ExpectRejectedInjectedQuery(
              st, h, kStreamClass, 64u, STATUS_NO_MORE_FILES,
              std::vector<uint8_t>(reply_len, 0x5Au), STATUS_NO_MORE_FILES,
              /*expect_iosb_written=*/true);
          ExpectRejectedInjectedQuery(
              st, h, kStreamClass, 64u, STATUS_ACCESS_DENIED,
              std::vector<uint8_t>(reply_len, 0x5Au), STATUS_ACCESS_DENIED,
              /*expect_iosb_written=*/false);
        }

        // Non-zero NT_SUCCESS is rejected before checking buffer span.
        for (const NTSTATUS status :
             {static_cast<NTSTATUS>(0x00000001L), STATUS_OBJECT_NAME_EXISTS}) {
          SCOPED_TRACE(FormatNtStatus(status));
          ExpectRejectedInjectedQuery(st, h, kStreamClass, 64u, status, {},
                                      STATUS_INVALID_PARAMETER);
          ExpectRejectedInjectedQuery(st, h, kStreamClass, 64u, status, single,
                                      STATUS_INVALID_PARAMETER);
          ExpectRejectedInjectedQuery(st, h, kStreamClass, 64u, status,
                                      std::vector<uint8_t>(128u, 0x11u),
                                      STATUS_INVALID_PARAMETER);
        }
      },
      DOKAN_EVENT_ALTERNATIVE_STREAM_ON);
}

TEST(FileInfoSuite, RawRootDeleteWithZeroEchoIsRejected) {
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &,
                            const std::wstring &nt_prefix, DWORD) {
    constexpr ACCESS_MASK kRootAccess =
        DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    constexpr ULONG kRootOpts =
        fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
    auto root = OpenNtObject(nt_prefix, kRootAccess, kShareAll, kRootOpts);
    ASSERT_TRUE(root.ok()) << FormatNtStatus(root.status);

    const auto legacy = SetDisposition(root.value->get(), true);
    EXPECT_EQ(legacy.status, STATUS_CANNOT_DELETE)
        << FormatNtStatus(legacy.status);
    EXPECT_EQ(st->root_disp_replies.load(std::memory_order_acquire), 1u);
    ExpectDeletePending(root.value->get(), false);

    if (fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1709) {
      const auto ex = SetDispositionEx(root.value->get(),
                                       fstest::nt::kFileDispositionDelete);
      EXPECT_EQ(ex.status, STATUS_CANNOT_DELETE) << FormatNtStatus(ex.status);
      EXPECT_EQ(st->root_disp_replies.load(std::memory_order_acquire), 2u);
      ExpectDeletePending(root.value->get(), false);
    }

    auto reopen = OpenNtObject(nt_prefix, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               kShareAll, kRootOpts);
    EXPECT_TRUE(reopen.ok()) << FormatNtStatus(reopen.status);
  });
}

void ExerciseRawSetFileSizeReplyValidation(RawQueryPumpState *st, HANDLE h) {
  struct SizeReplyCase {
    const char *name;
    ULONG flags;
    ULONG outcome;
    ULONG notify_filter;
    ULONG reserved0;
    LONGLONG eof;
    LONGLONG alloc;
    NTSTATUS expected;
  };
  constexpr SizeReplyCase kCases[] = {
      {"zero_fields", 0u, 0u, 0u, 0u, 0, 0, STATUS_SUCCESS},
      {"has_sizes_valid", DOKAN_SETFILE_REPLY_HAS_SIZES, 0u, 0u, 0u, 8192, 8192,
       STATUS_SUCCESS},
      {"has_sizes_zero", DOKAN_SETFILE_REPLY_HAS_SIZES, 0u, 0u, 0u, 0, 0,
       STATUS_SUCCESS},
      {"has_sizes_neg_eof", DOKAN_SETFILE_REPLY_HAS_SIZES, 0u, 0u, 0u, -1, 8192,
       STATUS_INVALID_PARAMETER},
      {"has_sizes_neg_alloc", DOKAN_SETFILE_REPLY_HAS_SIZES, 0u, 0u, 0u, 8192,
       -1, STATUS_INVALID_PARAMETER},
      {"no_flag_nonzero_eof", 0u, 0u, 0u, 0u, 8192, 0,
       STATUS_INVALID_PARAMETER},
      {"no_flag_nonzero_alloc", 0u, 0u, 0u, 0u, 0, 8192,
       STATUS_INVALID_PARAMETER},
      {"reserved_flag_bit1", 2u, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER},
      {"reserved_flag_bit2", 4u, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER},
      {"outcome_nonzero", 0u, 1u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER},
      {"notify_filter_nonzero", 0u, 0u, 1u, 0u, 0, 0, STATUS_INVALID_PARAMETER},
      {"reserved0_nonzero", 0u, 0u, 0u, 1u, 0, 0, STATUS_INVALID_PARAMETER},
  };
  for (const bool is_alloc : {false, true}) {
    const ULONG cls =
        is_alloc ? kFileAllocationInfoClass : kFileEndOfFileInfoClass;
    for (const auto &tc : kCases) {
      SCOPED_TRACE(std::string(is_alloc ? "alloc:" : "eof:") + tc.name);
      const size_t before =
          st->setfile_plans_consumed.load(std::memory_order_acquire);
      InjectedSetFilePlan plan{};
      plan.info_class = cls;
      plan.flags = tc.flags;
      plan.outcome = tc.outcome;
      plan.notify_filter = tc.notify_filter;
      plan.reserved0 = tc.reserved0;
      plan.end_of_file = tc.eof;
      plan.allocation_size = tc.alloc;
      ArmSetFilePlan(st, plan);
      const auto res = is_alloc ? SetAllocationSizeNt(h, kSeededFileSize)
                                : SetEndOfFileNt(h, kSeededFileSize);
      EXPECT_EQ(res.status, tc.expected) << FormatNtStatus(res.status);
      EXPECT_EQ(st->setfile_plans_consumed.load(std::memory_order_acquire),
                before + 1u);
    }
  }
}

TEST(FileInfoSuite, RawDispositionUsesRequestIntentAndValidatesSetFileReply) {
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &,
                            const std::wstring &nt_prefix, DWORD) {
    constexpr ACCESS_MASK kAccess =
        DELETE | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    constexpr ULONG kOpts = fstest::nt::kFileNonDirectoryFile |
                            fstest::nt::kFileSynchronousIoNonalert;
    const std::wstring path = nt_prefix + L"target.bin";
    auto h = OpenNtObject(path, kAccess, kShareAll, kOpts);
    ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
    ExpectDeletePending(h.value->get(), false);

    // Zeroed Operation.SetFile (no DeletePending echo) sets DeletePending from
    // the validated request intent.
    InjectedSetFilePlan ok_disp{};
    ok_disp.info_class = kFileDispositionInfoClass;
    ArmSetFilePlan(st, ok_disp);
    ASSERT_EQ(SetDisposition(h.value->get(), true).status, STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), true);
    EXPECT_EQ(
        OpenNtObject(path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, kOpts)
            .status,
        STATUS_DELETE_PENDING);

    // Non-zero Operation.SetFile fields (including HAS_SIZES and error-status
    // non-zero Flags) are rejected on disposition and preserve DeletePending.
    struct BadDispCase {
      const char *name;
      NTSTATUS status;
      ULONG flags;
      ULONG outcome;
      ULONG notify_filter;
      ULONG reserved0;
      LONGLONG eof;
      LONGLONG alloc;
    };
    constexpr BadDispCase kBadDisp[] = {
        {"flags_has_sizes", STATUS_SUCCESS, DOKAN_SETFILE_REPLY_HAS_SIZES, 0u,
         0u, 0u, 0, 0},
        {"flags_bit1", STATUS_SUCCESS, 2u, 0u, 0u, 0u, 0, 0},
        {"flags_bit2", STATUS_SUCCESS, 4u, 0u, 0u, 0u, 0, 0},
        {"outcome", STATUS_SUCCESS, 0u, 1u, 0u, 0u, 0, 0},
        {"notify_filter", STATUS_SUCCESS, 0u, 0u, 1u, 0u, 0, 0},
        {"reserved0", STATUS_SUCCESS, 0u, 0u, 0u, 1u, 0, 0},
        {"eof_nonzero", STATUS_SUCCESS, 0u, 0u, 0u, 0u, 1, 0},
        {"alloc_nonzero", STATUS_SUCCESS, 0u, 0u, 0u, 0u, 0, 1},
        {"error_with_flags", STATUS_ACCESS_DENIED, 1u, 0u, 0u, 0u, 0, 0},
    };
    for (const auto &tc : kBadDisp) {
      SCOPED_TRACE(tc.name);
      const size_t before =
          st->setfile_plans_consumed.load(std::memory_order_acquire);
      InjectedSetFilePlan bad{};
      bad.info_class = kFileDispositionInfoClass;
      bad.status = tc.status;
      bad.flags = tc.flags;
      bad.outcome = tc.outcome;
      bad.notify_filter = tc.notify_filter;
      bad.reserved0 = tc.reserved0;
      bad.end_of_file = tc.eof;
      bad.allocation_size = tc.alloc;
      ArmSetFilePlan(st, bad);
      const auto res = SetDisposition(h.value->get(), false);
      EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
          << FormatNtStatus(res.status);
      EXPECT_EQ(st->setfile_plans_consumed.load(std::memory_order_acquire),
                before + 1u);
      ExpectDeletePending(h.value->get(), true);
    }

    // Clearing disposition with zeroed Operation.SetFile clears DeletePending.
    ArmSetFilePlan(st, ok_disp);
    ASSERT_EQ(SetDisposition(h.value->get(), false).status, STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), false);
    {
      auto reopen = OpenNtObject(path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 kShareAll, kOpts);
      EXPECT_TRUE(reopen.ok()) << FormatNtStatus(reopen.status);
    }

    // Rejecting non-zero Flags on a set-delete request leaves DeletePending
    // false.
    InjectedSetFilePlan bad_set = ok_disp;
    bad_set.flags = DOKAN_SETFILE_REPLY_HAS_SIZES;
    ArmSetFilePlan(st, bad_set);
    EXPECT_EQ(SetDisposition(h.value->get(), true).status,
              STATUS_INVALID_PARAMETER);
    ExpectDeletePending(h.value->get(), false);

    if (fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1709) {
      InjectedSetFilePlan ok_ex{};
      ok_ex.info_class = kFileDispositionInfoExClass;
      ArmSetFilePlan(st, ok_ex);
      ASSERT_EQ(
          SetDispositionEx(h.value->get(), fstest::nt::kFileDispositionDelete)
              .status,
          STATUS_SUCCESS);
      ExpectDeletePending(h.value->get(), true);

      InjectedSetFilePlan bad_ex = ok_ex;
      bad_ex.flags = DOKAN_SETFILE_REPLY_HAS_SIZES;
      ArmSetFilePlan(st, bad_ex);
      EXPECT_EQ(SetDispositionEx(h.value->get(),
                                 fstest::nt::kFileDispositionDoNotDelete)
                    .status,
                STATUS_INVALID_PARAMETER);
      ExpectDeletePending(h.value->get(), true);

      ArmSetFilePlan(st, ok_ex);
      ASSERT_EQ(SetDispositionEx(h.value->get(),
                                 fstest::nt::kFileDispositionDoNotDelete)
                    .status,
                STATUS_SUCCESS);
      ExpectDeletePending(h.value->get(), false);
    }

    ASSERT_NO_FATAL_FAILURE(
        ExerciseRawSetFileSizeReplyValidation(st, h.value->get()));
  });
}

TEST(FileInfoSuite, NetworkPhysicalNameReportsLengthOnSuccessAndOverflow) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  constexpr std::wstring_view kExpectedName =
      L"\\dir\\physical_name_target.txt";
  constexpr size_t kNameBytes = kExpectedName.size() * sizeof(wchar_t);
  auto fs = ControllableFs::Create(L"NetPhysName");
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(kExpectedName, {0x11u, 0x22u});

  const std::wstring unc_name = MakeUniqueUncShare(L"np");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountNetwork(&mount, fs, unc_name, timeout_ms, &error)) << error;

  const std::wstring unc_root = L"\\" + unc_name;
  auto h = CreateWin32File(unc_root + std::wstring(kExpectedName),
                           FILE_READ_ATTRIBUTES, kShareAll, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  // IopQueryOperationLength rejects user-mode lengths < 8 before the FSD.
  constexpr std::array<ULONG, 4> kTooShortLens = {0u, 3u, 4u, 6u};
  for (const ULONG len : kTooShortLens) {
    SCOPED_TRACE(len);
    AlignedByteBuffer buf(len, kSentinelByte);
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS status =
        ntdll.NtQueryInformationFile(h.value->get(), &iosb, buf.data(), len,
                                     kFileNetworkPhysicalNameInfoClass);
    EXPECT_EQ(status, STATUS_INFO_LENGTH_MISMATCH) << FormatNtStatus(status);
  }

  // Overflow: header FileNameLength is populated, Information == 4, no partial
  // string is copied into buf[4..len).
  const std::array<ULONG, 2> kOverflowLens = {
      8u, static_cast<ULONG>(kNetPhysNameHeaderBytes + kNameBytes - 2u)};
  for (const ULONG len : kOverflowLens) {
    SCOPED_TRACE(len);
    AlignedByteBuffer buf(len, kSentinelByte);
    fstest::nt::IoStatusBlock iosb{};
    iosb.information = 0x1234u;
    const NTSTATUS status =
        ntdll.NtQueryInformationFile(h.value->get(), &iosb, buf.data(), len,
                                     kFileNetworkPhysicalNameInfoClass);
    EXPECT_EQ(status, STATUS_BUFFER_OVERFLOW) << FormatNtStatus(status);
    ASSERT_EQ(iosb.information, kNetPhysNameHeaderBytes);
    ULONG reported_len = 0;
    std::memcpy(&reported_len, buf.data(), sizeof(reported_len));
    EXPECT_EQ(reported_len, static_cast<ULONG>(kNameBytes));
    EXPECT_TRUE(
        AllBytesEqual(buf.data(), kNetPhysNameHeaderBytes, len, kSentinelByte));
  }

  // Exact and oversized buffers succeed with FileNameLength and full path.
  const std::array<ULONG, 2> kSuccessLens = {
      static_cast<ULONG>(kNetPhysNameHeaderBytes + kNameBytes), 512u};
  for (const ULONG len : kSuccessLens) {
    SCOPED_TRACE(len);
    AlignedByteBuffer buf(len, kSentinelByte);
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS status =
        ntdll.NtQueryInformationFile(h.value->get(), &iosb, buf.data(), len,
                                     kFileNetworkPhysicalNameInfoClass);
    ASSERT_EQ(status, STATUS_SUCCESS) << FormatNtStatus(status);
    ASSERT_EQ(iosb.information, kNetPhysNameHeaderBytes + kNameBytes);
    ULONG reported_len = 0;
    std::memcpy(&reported_len, buf.data(), sizeof(reported_len));
    EXPECT_EQ(reported_len, static_cast<ULONG>(kNameBytes));
    EXPECT_EQ(
        ExtractWideString(buf.data() + kNetPhysNameHeaderBytes, kNameBytes),
        kExpectedName);
    EXPECT_TRUE(AllBytesEqual(buf.data(), kNetPhysNameHeaderBytes + kNameBytes,
                              len, kSentinelByte));
  }

  // Root "\" fits inside the 8-byte minimum buffer (4 + 2 = 6 bytes).
  auto root = CreateWin32File(unc_root + L"\\", FILE_READ_ATTRIBUTES, kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_TRUE(root.ok()) << FormatWin32Error(root.error);
  AlignedByteBuffer root_buf(8u, kSentinelByte);
  fstest::nt::IoStatusBlock root_iosb{};
  const NTSTATUS root_status = ntdll.NtQueryInformationFile(
      root.value->get(), &root_iosb, root_buf.data(), 8u,
      kFileNetworkPhysicalNameInfoClass);
  ASSERT_EQ(root_status, STATUS_SUCCESS) << FormatNtStatus(root_status);
  ASSERT_EQ(root_iosb.information, 6u);
  ULONG root_len = 0;
  std::memcpy(&root_len, root_buf.data(), sizeof(root_len));
  EXPECT_EQ(root_len, 2u);
  EXPECT_EQ(ExtractWideString(root_buf.data() + kNetPhysNameHeaderBytes, 2u),
            L"\\");
  EXPECT_TRUE(AllBytesEqual(root_buf.data(), 6u, 8u, kSentinelByte));
}

TEST(FileInfoSuite, PermissiveBackendCannotMarkVolumeRootDeletePending) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RootDeleteGuard");
  fs->SeedFile(L"\\keep.txt", {'h', 'e', 'l', 'l', 'o'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      MountLocal(&mount, fs, DOKAN_OPTION_ALT_STREAM, timeout_ms, &error))
      << error;

  ScopedClearHooks clear_hooks(fs);
  auto hook_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  auto root_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(
      FsOp::kSetDisposition,
      [hook_status, root_calls](const OpContext &ctx, NTSTATUS *status_out) {
        if (!ControllableFs::IsVolumeRootPath(ctx.normalized_path)) {
          return false;
        }
        root_calls->fetch_add(1, std::memory_order_acq_rel);
        *status_out = hook_status->load(std::memory_order_acquire);
        return true;
      });

  constexpr DWORD kRootAccess = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  {
    auto root = CreateWin32File(mount.Path(L""), kRootAccess, kShareAll,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_TRUE(root.ok()) << FormatWin32Error(root.error);

    EXPECT_EQ(SetDisposition(root.value->get(), true).status,
              STATUS_CANNOT_DELETE);
    EXPECT_EQ(root_calls->load(std::memory_order_acquire), 1);
    ExpectDeletePending(root.value->get(), false);

    if (fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1709) {
      EXPECT_EQ(SetDispositionEx(root.value->get(),
                                 fstest::nt::kFileDispositionDelete)
                    .status,
                STATUS_CANNOT_DELETE);
      EXPECT_EQ(root_calls->load(std::memory_order_acquire), 2);
      ExpectDeletePending(root.value->get(), false);
    }

    // Root remains openable and child files remain readable and creatable.
    auto reopen =
        CreateWin32File(mount.Path(L""), FILE_READ_ATTRIBUTES, kShareAll,
                        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    EXPECT_TRUE(reopen.ok()) << FormatWin32Error(reopen.error);
    const auto read_res = ReadFileContents(mount.Path(L"keep.txt"));
    ASSERT_TRUE(read_res.ok()) << FormatWin32Error(read_res.error);
    EXPECT_EQ(*read_res.value, "hello");
    const auto write_res =
        WriteFileContents(mount.Path(L"created_after.txt"), "ok");
    EXPECT_TRUE(write_res.ok()) << FormatWin32Error(write_res.error);

    reopen.value.reset();
    fs->ClearCleanupRecords();
  }
  ExpectRootCleanupNotDeletePending(*fs);

  // Default directory index stream aliases of the volume root are also guarded.
  constexpr std::array<const wchar_t *, 2> kRootAliases = {
      L"::$INDEX_ALLOCATION", L":$I30:$INDEX_ALLOCATION"};
  for (const wchar_t *alias : kRootAliases) {
    SCOPED_TRACE(fstest::core::WideToUtf8(alias));
    const std::wstring nt_alias =
        fstest::core::VerbatimToNtPath(mount.Path(alias));
    auto alias_h =
        OpenNtObject(nt_alias, kRootAccess, kShareAll,
                     FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(alias_h.ok()) << FormatNtStatus(alias_h.status);
    const int before = root_calls->load(std::memory_order_acquire);
    EXPECT_EQ(SetDisposition(alias_h.value->get(), true).status,
              STATUS_CANNOT_DELETE);
    EXPECT_EQ(root_calls->load(std::memory_order_acquire), before + 1);
    ExpectDeletePending(alias_h.value->get(), false);
    fs->ClearCleanupRecords();
    alias_h.value->reset();
    ExpectRootCleanupNotDeletePending(*fs);
  }

  // Non-zero NT_SUCCESS callback results must still preserve
  // STATUS_CANNOT_DELETE precedence on the volume root.
  constexpr NTSTATUS kStatusObjectNameExists =
      static_cast<NTSTATUS>(0x40000000L);
  static_assert(fstest::nt::NtSuccess(kStatusObjectNameExists));
  hook_status->store(kStatusObjectNameExists, std::memory_order_release);
  {
    auto root = CreateWin32File(mount.Path(L""), kRootAccess, kShareAll,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_TRUE(root.ok()) << FormatWin32Error(root.error);
    EXPECT_EQ(SetDisposition(root.value->get(), true).status,
              STATUS_CANNOT_DELETE);
    ExpectDeletePending(root.value->get(), false);
  }

  // Backend error statuses (such as STATUS_DIRECTORY_NOT_EMPTY) propagate
  // verbatim instead of being masked at dispatch by STATUS_CANNOT_DELETE.
  hook_status->store(STATUS_DIRECTORY_NOT_EMPTY, std::memory_order_release);
  auto root = CreateWin32File(mount.Path(L""), kRootAccess, kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_TRUE(root.ok()) << FormatWin32Error(root.error);
  EXPECT_EQ(SetDisposition(root.value->get(), true).status,
            STATUS_DIRECTORY_NOT_EMPTY);
  ExpectDeletePending(root.value->get(), false);
}

TEST(FileInfoSuite, DispositionExOnCloseAndInvalidFlagsContract) {
  const uint32_t build = fstest::core::GetOsInfo().build;
  if (build < fstest::core::kBuildWin10_1709) {
    GTEST_SKIP() << "FileDispositionInformationEx requires Windows 10 1709+";
  }

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DispExContract");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  ScopedClearHooks clear_hooks(fs);
  auto hook = std::make_shared<DispositionHookState>();
  hook->self_pid = ::GetCurrentProcessId();
  fs->SetHook(FsOp::kSetDisposition, [hook](const OpContext &ctx,
                                            NTSTATUS *status_out) {
    if (ctx.file_info == nullptr ||
        ctx.file_info->ProcessId != hook->self_pid) {
      return false;
    }
    hook->calls.fetch_add(1, std::memory_order_acq_rel);
    if (hook->override_active.load(std::memory_order_acquire)) {
      *status_out = hook->override_status.load(std::memory_order_acquire);
      return true;
    }
    return false;
  });

  ASSERT_NO_FATAL_FAILURE(ExerciseInvalidDispositionExFlags(mount, hook.get()));
  if (build >= fstest::core::kBuildWin10_1809) {
    ASSERT_NO_FATAL_FAILURE(
        ExerciseOnCloseWithoutDeleteOnClose(mount, hook.get()));
    ASSERT_NO_FATAL_FAILURE(
        ExerciseOnCloseWithDeleteOnClose(mount, hook.get()));
    ASSERT_NO_FATAL_FAILURE(
        ExerciseOnCloseIndependentOfFcbDeletePending(mount, hook.get()));
  }
}

TEST(FileInfoSuite, OnCloseClearRacingWithHandleCleanupReturnsFileClosed) {
  if (fstest::core::GetOsInfo().build < fstest::core::kBuildWin10_1809) {
    GTEST_SKIP() << "FILE_DISPOSITION_ON_CLOSE requires Windows 10 1809+";
  }
  ASSERT_GE(ComputePullThreadCount(), 2);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"OnCloseRace");
  fs->SeedFile(L"\\doc_race.bin", {1u, 2u, 3u});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);

  struct RaceState {
    DWORD self_pid = 0;
    UniqueHandle cleanup_event;
    std::atomic<bool> parked{false};
    std::atomic<bool> cleanup_delete_pending{false};
    std::atomic<NTSTATUS> clear_status{STATUS_UNSUCCESSFUL};
  };
  auto state = std::make_shared<RaceState>();
  state->self_pid = ::GetCurrentProcessId();
  state->cleanup_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(state->cleanup_event.valid());

  // Declare after `state` (and keep the file handle out of `RaceState`) because
  // ControllableFs::ClearHooks destroys hook closures under exclusive
  // hook_lock_; closing a Dokan file handle there would deadlock against
  // HandleCleanup -> RunHook acquiring hook_lock_ shared.
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kSetDisposition,
              [state, gate](const OpContext &ctx, NTSTATUS *status_out) {
                if (ctx.file_info == nullptr ||
                    ctx.file_info->ProcessId != state->self_pid ||
                    ctx.normalized_path != L"\\DOC_RACE.BIN") {
                  return false;
                }
                bool expected = false;
                if (state->parked.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel)) {
                  static_cast<void>(gate->Enter());
                }
                *status_out = STATUS_SUCCESS;
                return true;
              });
  fs->SetHook(FsOp::kCleanup, [state](const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr ||
        ctx.file_info->ProcessId != state->self_pid ||
        ctx.normalized_path != L"\\DOC_RACE.BIN") {
      return false;
    }
    if (ctx.file_info->DeletePending != FALSE) {
      state->cleanup_delete_pending.store(true, std::memory_order_release);
    }
    ::SetEvent(state->cleanup_event.get());
    return false;
  });

  const std::wstring path = mount.Path(L"doc_race.bin");
  auto opened = CreateWin32File(
      path, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(opened.ok()) << FormatWin32Error(opened.error);
  auto owned_handle = std::make_shared<UniqueHandle>(std::move(*opened.value));
  const HANDLE raw_handle = owned_handle->get();

  ScopedWorker clear_worker(timeout_ms);
  ScopedWorker close_worker(timeout_ms);
  GateReleaseGuard gate_guard(gate);

  ASSERT_TRUE(clear_worker.Start([state, raw_handle] {
    const auto res =
        SetDispositionEx(raw_handle, fstest::nt::kFileDispositionOnClose);
    state->clear_status.store(res.status, std::memory_order_release);
  })) << FormatWin32Error(clear_worker.last_error());

  // Once parked inside SetFileDisposition, NtSetInformationFile already holds
  // an object reference on the FILE_OBJECT; closing the handle triggers
  // IRP_MJ_CLEANUP on the same FILE_OBJECT on another pull thread.
  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
  ASSERT_TRUE(close_worker.Start([owned_handle] { owned_handle->reset(); }))
      << FormatWin32Error(close_worker.last_error());
  ASSERT_TRUE(close_worker.Join(timeout_ms))
      << FormatWin32Error(close_worker.last_error());
  ASSERT_EQ(::WaitForSingleObject(state->cleanup_event.get(), timeout_ms),
            WAIT_OBJECT_0);

  gate->ReleaseAll();
  ASSERT_TRUE(clear_worker.Join(timeout_ms))
      << FormatWin32Error(clear_worker.last_error());
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  EXPECT_TRUE(state->cleanup_delete_pending.load(std::memory_order_acquire));
  const NTSTATUS clear_status =
      state->clear_status.load(std::memory_order_acquire);
  EXPECT_EQ(clear_status, STATUS_FILE_CLOSED) << FormatNtStatus(clear_status);
  ExpectPathExists(path, false);
}

TEST(FileInfoSuite, SetPositionRejectsNegativeAndUnalignedNoBufferingOffsets) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  {
    auto fs = ControllableFs::Create(L"PosLocal");
    fs->SeedFile(L"\\pos.bin", std::vector<uint8_t>(4096u, 0u));
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
        << error;

    const std::wstring local_path = mount.Path(L"pos.bin");
    for (const DWORD extra : {DWORD{FILE_FLAG_OVERLAPPED}, DWORD{0}}) {
      SCOPED_TRACE(extra != 0u ? "local_overlapped" : "local_sync");
      EXPECT_NO_FATAL_FAILURE(
          VerifyNegativePositionRejected(local_path, extra));
      EXPECT_NO_FATAL_FAILURE(
          VerifyNoBufferingPositionAlignment(local_path, extra));
    }
  }

  {
    auto fs = ControllableFs::Create(L"PosUnc");
    fs->SeedFile(L"\\nobuf.bin", std::vector<uint8_t>(4096u, 0u));
    const std::wstring unc_name = MakeUniqueUncShare(L"pos");
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(MountNetwork(&mount, fs, unc_name, timeout_ms, &error))
        << error;

    const std::wstring unc_path = L"\\" + unc_name + L"\\nobuf.bin";
    {
      // Overlapped handles bypass the I/O manager's FO_SYNCHRONOUS_IO
      // FilePositionInformation fast path and dispatch IRP_MJ_SET_INFORMATION
      // to DokanSetPositionInformation.
      SCOPED_TRACE("unc_overlapped");
      EXPECT_NO_FATAL_FAILURE(
          VerifyNegativePositionRejected(unc_path, FILE_FLAG_OVERLAPPED));
      EXPECT_NO_FATAL_FAILURE(
          VerifyNoBufferingPositionAlignment(unc_path, FILE_FLAG_OVERLAPPED));
    }
    {
      // DokanMountVolume propagates DEVICE_OBJECT::SectorSize onto the
      // FILE_DEVICE_NETWORK_FILE_SYSTEM volume device, so the I/O manager's
      // synchronous (FO_SYNCHRONOUS_IO) FilePositionInformation fast path also
      // rejects unaligned positive offsets on FILE_FLAG_NO_BUFFERING handles.
      SCOPED_TRACE("unc_sync");
      EXPECT_NO_FATAL_FAILURE(VerifyNegativePositionRejected(unc_path, 0));
      EXPECT_NO_FATAL_FAILURE(VerifyNoBufferingPositionAlignment(unc_path, 0));
    }
  }
}

TEST(FileInfoSuite, PerMountGeometryEnforcesNoBufferingAlignmentAndDefaults) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  struct DiskGeomCase {
    const char *label;
    ULONG in_sector;
    ULONG in_alloc;
    ULONG want_sector;
    ULONG want_alloc;
  };
  const std::array<DiskGeomCase, 3> disk_cases = {{
      {"disk_4096_default_alloc", 4096u, 0u, 4096u, 4096u},
      {"disk_default_sector_4096_alloc", 0u, 4096u, 512u, 4096u},
      {"disk_32768_32mib", 32768u, 32u * 1024u * 1024u, 32768u,
       32u * 1024u * 1024u},
  }};
  for (const DiskGeomCase &tc : disk_cases) {
    SCOPED_TRACE(tc.label);
    auto fs = ControllableFs::Create(L"GeomDisk");
    const size_t seed_bytes =
        (std::max)(size_t{16384u}, static_cast<size_t>(tc.want_sector) * 2u);
    fs->SeedFile(L"\\geom.bin", std::vector<uint8_t>(seed_bytes, 0u));
    MountConfig cfg;
    cfg.kind = MountKind::kDriveLetter;
    cfg.sector_size = tc.in_sector;
    cfg.allocation_unit_size = tc.in_alloc;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(L"geom.bin");
    ASSERT_NO_FATAL_FAILURE(
        VerifyVolumeSizeGeometry(path, tc.want_sector, tc.want_alloc));
    for (const DWORD extra : {DWORD{FILE_FLAG_OVERLAPPED}, DWORD{0}}) {
      SCOPED_TRACE(extra != 0u ? "overlapped" : "sync");
      if (tc.want_sector == 512u) {
        EXPECT_NO_FATAL_FAILURE(
            VerifyNoBufferingPositionAlignment(path, extra));
      } else {
        const uint8_t fill = (extra != 0u) ? 0x5Au : 0xA5u;
        EXPECT_NO_FATAL_FAILURE(VerifyNoBufferingSectorAlignment(
            path, extra, tc.want_sector, fill, timeout_ms));
      }
    }
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }

  {
    SCOPED_TRACE("network_4096_8192");
    auto fs = ControllableFs::Create(L"GeomNet");
    fs->SeedFile(L"\\geom4k.bin", std::vector<uint8_t>(16384u, 0u));
    const std::wstring unc_name = MakeUniqueUncShare(L"geom4k");
    MountConfig cfg;
    cfg.kind = MountKind::kDriveLetter;
    cfg.extra_options = DOKAN_OPTION_NETWORK;
    cfg.unc_name = unc_name;
    cfg.sector_size = 4096u;
    cfg.allocation_unit_size = 8192u;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring drive_path = mount.Path(L"geom4k.bin");
    const std::wstring unc_path = L"\\" + unc_name + L"\\geom4k.bin";
    ASSERT_NO_FATAL_FAILURE(VerifyVolumeSizeGeometry(drive_path, 4096u, 8192u));
    ASSERT_NO_FATAL_FAILURE(VerifyVolumeSizeGeometry(unc_path, 4096u, 8192u));
    for (const DWORD extra : {DWORD{FILE_FLAG_OVERLAPPED}, DWORD{0}}) {
      SCOPED_TRACE(extra != 0u ? "overlapped" : "sync");
      const uint8_t drive_fill = (extra != 0u) ? 0x3Cu : 0xC3u;
      const uint8_t unc_fill = (extra != 0u) ? 0x69u : 0x96u;
      EXPECT_NO_FATAL_FAILURE(VerifyNoBufferingSectorAlignment(
          drive_path, extra, 4096u, drive_fill, timeout_ms));
      EXPECT_NO_FATAL_FAILURE(VerifyNoBufferingSectorAlignment(
          unc_path, extra, 4096u, unc_fill, timeout_ms));
    }
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

TEST(FileInfoSuite, CreateFileSystemRejectsInvalidGeometryWithoutMutating) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  struct BadGeomCase {
    const char *label;
    ULONG sector;
    ULONG alloc;
  };
  const std::array<BadGeomCase, 12> cases = {{
      {"sector_256", 256u, 0u},
      {"sector_511", 511u, 0u},
      {"sector_1000", 1000u, 0u},
      {"sector_1000_alloc_4096", 1000u, 4096u},
      {"sector_65536", 65536u, 0u},
      {"sector_65536_alloc_65536", 65536u, 65536u},
      {"sector_max", 0xFFFFFFFFu, 0u},
      {"alloc_256", 0u, 256u},
      {"alloc_3000", 512u, 3000u},
      {"alloc_64mib", 0u, 64u * 1024u * 1024u},
      {"alloc_lt_sector_4096_512", 4096u, 512u},
      {"alloc_lt_sector_32768_16384", 32768u, 16384u},
  }};

  struct PinnedState {
    std::shared_ptr<ControllableFs> fs;
    DOKAN_OPERATIONS ops{};
    DOKAN_OPTIONS opts{};
    std::wstring mp;
  };
  const auto &api = GetDokanApi();
  bool any_unexpected_mount = false;
  for (const BadGeomCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    auto state = std::make_unique<PinnedState>();
    state->fs = ControllableFs::Create(L"BadGeom");
    state->ops = state->fs->BuildOperations();
    state->mp = slot.mount_point();
    state->opts.StructSize = sizeof(state->opts);
    state->opts.Version = DOKAN_VERSION;
    state->opts.Options = DOKAN_OPTION_CURRENT_SESSION;
    state->opts.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
    state->opts.MountPoint = state->mp.c_str();
    state->opts.SectorSize = tc.sector;
    state->opts.AllocationUnitSize = tc.alloc;

    DOKAN_HANDLE handle = nullptr;
    ::SetLastError(ERROR_SUCCESS);
    const int rc = api.CreateFileSystem(&state->opts, &state->ops, &handle);
    const DWORD last_error = ::GetLastError();
    if (rc == DOKAN_SUCCESS && handle != nullptr) {
      any_unexpected_mount = true;
      static_cast<void>(api.RemoveMountPoint(state->mp.c_str()));
      if (api.WaitForFileSystemClosed(handle, timeout_ms) == WAIT_OBJECT_0) {
        api.CloseHandle(handle);
      } else {
        MarkMountAbandoned();
        static_cast<void>(state.release());
      }
      ADD_FAILURE() << "DokanCreateFileSystem unexpectedly succeeded";
      continue;
    }
    EXPECT_EQ(rc, DOKAN_INVALID_PARAMETER_ERROR);
    EXPECT_EQ(handle, nullptr);
    EXPECT_EQ(last_error, static_cast<DWORD>(ERROR_INVALID_PARAMETER));
    EXPECT_EQ(state->opts.SectorSize, tc.sector);
    EXPECT_EQ(state->opts.AllocationUnitSize, tc.alloc);
    EXPECT_EQ(state->opts.Options, DOKAN_OPTION_CURRENT_SESSION);
  }
  // Valid default-using geometry must also remain unmutated when a later
  // DokanCreateFileSystem validation step fails (invalid drive letter "1:").
  {
    auto state = std::make_unique<PinnedState>();
    state->fs = ControllableFs::Create(L"LateFailGeom");
    state->ops = state->fs->BuildOperations();
    state->mp = L"1:";
    state->opts.StructSize = sizeof(state->opts);
    state->opts.Version = DOKAN_VERSION;
    // Omit DOKAN_OPTION_CURRENT_SESSION so "1:" passes early
    // ValidateCreateFileSystemMountOptions and fails after
    // CheckAllocationUnitSectorSize runs.
    state->opts.Options = 0ULL;
    state->opts.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
    state->opts.MountPoint = state->mp.c_str();
    state->opts.SectorSize = 4096u;
    state->opts.AllocationUnitSize = 0u;
    DOKAN_HANDLE handle = nullptr;
    ::SetLastError(ERROR_SUCCESS);
    const int rc = api.CreateFileSystem(&state->opts, &state->ops, &handle);
    const DWORD last_error = ::GetLastError();
    EXPECT_EQ(rc, DOKAN_MOUNT_POINT_ERROR);
    EXPECT_EQ(handle, nullptr);
    EXPECT_EQ(last_error, static_cast<DWORD>(ERROR_INVALID_PARAMETER));
    EXPECT_EQ(state->opts.SectorSize, 4096u);
    EXPECT_EQ(state->opts.AllocationUnitSize, 0u);
  }

  if (!any_unexpected_mount) {
    slot_guard.Disarm();
  }
}

// ---------------------------------------------------------------------------
// Truncation, oplock-retry, SizeEpoch, and OverwriteEventLock helpers & tests
// ---------------------------------------------------------------------------

fstest::core::NtResult<void> SetFileSizeNt(HANDLE h, int64_t size,
                                           bool use_allocation) {
  if (use_allocation) {
    return SetAllocationSizeNt(h, size);
  }
  return SetEndOfFileNt(h, size);
}

void VerifyMappingExtendedTruncateAndPurge(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    std::wstring_view leaf_name, bool use_allocation) {
  constexpr DWORD kExtendedSize = 16384u;
  constexpr size_t kShrinkSize = 8192u;
  constexpr uint8_t kPrefixByte = 0x41u;
  constexpr uint8_t kTailByte = 0x44u;
  constexpr uint8_t kEndByte = 0x5Au;

  const std::wstring node_path = std::wstring(L"\\") + std::wstring(leaf_name);
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  fs->SeedFile(node_path, std::vector<uint8_t>(10u, 0x30u));

  const std::wstring path = mount.Path(leaf_name);
  auto opened = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(opened.ok()) << FormatWin32Error(opened.error);
  const HANDLE h = opened.value->get();

  UniqueHandle sec(::CreateFileMappingW(h, nullptr, PAGE_READWRITE, 0,
                                        kExtendedSize, nullptr));
  ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
  UniqueViewOfFile view(
      ::MapViewOfFile(sec.get(), FILE_MAP_ALL_ACCESS, 0, 0, kExtendedSize));
  ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());

  auto *mapped = static_cast<uint8_t *>(view.get());
  std::memset(mapped, kPrefixByte, kShrinkSize);
  std::memset(mapped + kShrinkSize, kTailByte, kExtendedSize - kShrinkSize);

  const DWORD self_pid = ::GetCurrentProcessId();
  auto set_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  const FsOp tracked_op =
      use_allocation ? FsOp::kSetAllocationSize : FsOp::kSetEndOfFile;
  fs->SetHook(tracked_op, [set_calls, norm_key, self_pid](const OpContext &ctx,
                                                          NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == norm_key) {
      set_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  // Deliberately issue no size query after CreateFileMappingW extended the
  // file.
  const auto shrink_while_mapped =
      SetFileSizeNt(h, static_cast<int64_t>(kShrinkSize), use_allocation);
  EXPECT_EQ(shrink_while_mapped.status, STATUS_USER_MAPPED_FILE)
      << FormatNtStatus(shrink_while_mapped.status);
  EXPECT_EQ(set_calls->load(std::memory_order_acquire), 0);

  // Unmap and close the section while keeping the file handle open; shrinking
  // must flush the dirty prefix and purge the dirty tail from
  // DataSectionObject.
  view.reset();
  sec.reset();

  const auto shrink_after_unmap =
      SetFileSizeNt(h, static_cast<int64_t>(kShrinkSize), use_allocation);
  ASSERT_EQ(shrink_after_unmap.status, STATUS_SUCCESS)
      << FormatNtStatus(shrink_after_unmap.status);
  EXPECT_EQ(set_calls->load(std::memory_order_acquire), 1);

  // Re-extend via a single trailing byte write (avoiding SetEndOfFile's purge).
  LARGE_INTEGER end_pos{};
  end_pos.QuadPart = static_cast<LONGLONG>(kExtendedSize - 1u);
  ASSERT_NE(::SetFilePointerEx(h, end_pos, nullptr, FILE_BEGIN), FALSE)
      << FormatWin32Error(::GetLastError());
  DWORD written = 0;
  ASSERT_NE(::WriteFile(h, &kEndByte, 1u, &written, nullptr), FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, 1u);

  LARGE_INTEGER zero{};
  ASSERT_NE(::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN), FALSE)
      << FormatWin32Error(::GetLastError());
  std::vector<uint8_t> read_back(kExtendedSize, 0xEEu);
  DWORD bytes_read = 0;
  ASSERT_NE(
      ::ReadFile(h, read_back.data(), kExtendedSize, &bytes_read, nullptr),
      FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_EQ(bytes_read, kExtendedSize);
  EXPECT_TRUE(AllBytesEqual(read_back.data(), 0u, kShrinkSize, kPrefixByte));
  EXPECT_TRUE(
      AllBytesEqual(read_back.data(), kShrinkSize, kExtendedSize - 1u, 0u));
  EXPECT_EQ(read_back[kExtendedSize - 1u], kEndByte);

  UniqueHandle remap(::CreateFileMappingW(h, nullptr, PAGE_READONLY, 0,
                                          kExtendedSize, nullptr));
  ASSERT_TRUE(remap.valid()) << FormatWin32Error(::GetLastError());
  UniqueViewOfFile review(
      ::MapViewOfFile(remap.get(), FILE_MAP_READ, 0, 0, kExtendedSize));
  ASSERT_TRUE(review.valid()) << FormatWin32Error(::GetLastError());
  const auto *remapped = static_cast<const uint8_t *>(review.get());
  EXPECT_TRUE(AllBytesEqual(remapped, 0u, kShrinkSize, kPrefixByte));
  EXPECT_TRUE(AllBytesEqual(remapped, kShrinkSize, kExtendedSize - 1u, 0u));
  EXPECT_EQ(remapped[kExtendedSize - 1u], kEndByte);
}

void VerifyExtendWhileMappedSucceeds(const std::shared_ptr<ControllableFs> &fs,
                                     const ScopedMount &mount,
                                     std::wstring_view leaf_name,
                                     bool use_allocation) {
  constexpr DWORD kInitialSize = 8192u;
  constexpr int64_t kExtendedSize = 16384;
  const std::wstring node_path = std::wstring(L"\\") + std::wstring(leaf_name);
  fs->SeedFile(node_path, std::vector<uint8_t>(kInitialSize, 0x6Du));

  auto opened =
      CreateWin32File(mount.Path(leaf_name), GENERIC_READ | GENERIC_WRITE,
                      kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(opened.ok()) << FormatWin32Error(opened.error);
  const HANDLE h = opened.value->get();

  UniqueHandle sec(::CreateFileMappingW(h, nullptr, PAGE_READWRITE, 0,
                                        kInitialSize, nullptr));
  ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
  UniqueViewOfFile view(
      ::MapViewOfFile(sec.get(), FILE_MAP_ALL_ACCESS, 0, 0, kInitialSize));
  ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());

  constexpr int64_t kMidSize = 12288;
  // Equal-size request at the mapped segment boundary must succeed, matching
  // NTFS.
  const auto same = SetFileSizeNt(h, kInitialSize, use_allocation);
  EXPECT_EQ(same.status, STATUS_SUCCESS) << FormatNtStatus(same.status);
  const auto ext = SetFileSizeNt(h, kExtendedSize, use_allocation);
  EXPECT_EQ(ext.status, STATUS_SUCCESS) << FormatNtStatus(ext.status);
  // Matching NTFS while [0, 8192) remains mapped: trimming unused preallocation
  // (16384 -> 12288 -> 8192, still >= EOF 8192) succeeds, whereas shrinking
  // extended EOF (16384 -> 12288) fails with STATUS_USER_MAPPED_FILE.
  const auto mid = SetFileSizeNt(h, kMidSize, use_allocation);
  if (use_allocation) {
    EXPECT_EQ(mid.status, STATUS_SUCCESS) << FormatNtStatus(mid.status);
    const auto back = SetFileSizeNt(h, kInitialSize, /*use_allocation=*/true);
    EXPECT_EQ(back.status, STATUS_SUCCESS) << FormatNtStatus(back.status);
  } else {
    EXPECT_EQ(mid.status, STATUS_USER_MAPPED_FILE)
        << FormatNtStatus(mid.status);
  }
  EXPECT_TRUE(AllBytesEqual(static_cast<const uint8_t *>(view.get()), 0u,
                            kInitialSize, 0x6Du));
}

void VerifySubPageMappedSetSize(const std::shared_ptr<ControllableFs> &fs,
                                const ScopedMount &mount,
                                std::wstring_view leaf_name,
                                bool use_allocation) {
  constexpr DWORD kInitialSize = 10u;
  const std::wstring node_path = std::wstring(L"\\") + std::wstring(leaf_name);
  fs->SeedFile(node_path, std::vector<uint8_t>(kInitialSize, 0x42u));

  auto opened =
      CreateWin32File(mount.Path(leaf_name), GENERIC_READ | GENERIC_WRITE,
                      kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(opened.ok()) << FormatWin32Error(opened.error);
  const HANDLE h = opened.value->get();

  UniqueHandle sec(::CreateFileMappingW(h, nullptr, PAGE_READWRITE, 0,
                                        kInitialSize, nullptr));
  ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
  UniqueViewOfFile view(
      ::MapViewOfFile(sec.get(), FILE_MAP_ALL_ACCESS, 0, 0, kInitialSize));
  ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());

  const auto same = SetFileSizeNt(h, 10, use_allocation);
  EXPECT_EQ(same.status, STATUS_SUCCESS) << FormatNtStatus(same.status);
  const auto shrink = SetFileSizeNt(h, 5, use_allocation);
  EXPECT_EQ(shrink.status, STATUS_USER_MAPPED_FILE)
      << FormatNtStatus(shrink.status);
  const auto grow = SetFileSizeNt(h, 100, use_allocation);
  EXPECT_EQ(grow.status, STATUS_SUCCESS) << FormatNtStatus(grow.status);
  EXPECT_TRUE(AllBytesEqual(static_cast<const uint8_t *>(view.get()), 0u,
                            kInitialSize, 0x42u));
}

TEST(FileInfoSuite,
     TruncateMappingExtendedFileRejectsWhileMappedAndPurgesAfterUnmap) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"MapExtTrunc");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  {
    SCOPED_TRACE("eof_shrink_and_purge");
    ASSERT_NO_FATAL_FAILURE(VerifyMappingExtendedTruncateAndPurge(
        fs, mount, L"map_ext_eof.bin", /*use_allocation=*/false));
  }
  {
    SCOPED_TRACE("alloc_shrink_and_purge");
    ASSERT_NO_FATAL_FAILURE(VerifyMappingExtendedTruncateAndPurge(
        fs, mount, L"map_ext_alloc.bin", /*use_allocation=*/true));
  }
  {
    SCOPED_TRACE("eof_extend_while_mapped");
    ASSERT_NO_FATAL_FAILURE(VerifyExtendWhileMappedSucceeds(
        fs, mount, L"map_grow_eof.bin", /*use_allocation=*/false));
  }
  {
    SCOPED_TRACE("alloc_extend_while_mapped");
    ASSERT_NO_FATAL_FAILURE(VerifyExtendWhileMappedSucceeds(
        fs, mount, L"map_grow_alloc.bin", /*use_allocation=*/true));
  }
  {
    SCOPED_TRACE("eof_subpage_while_mapped");
    ASSERT_NO_FATAL_FAILURE(VerifySubPageMappedSetSize(
        fs, mount, L"map_sub_eof.bin", /*use_allocation=*/false));
  }
  {
    SCOPED_TRACE("alloc_subpage_while_mapped");
    ASSERT_NO_FATAL_FAILURE(VerifySubPageMappedSetSize(
        fs, mount, L"map_sub_alloc.bin", /*use_allocation=*/true));
  }
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

FsctlOutcome AckOplockBreakToNone(HANDLE handle, DWORD timeout_ms) {
  REQUEST_OPLOCK_INPUT_BUFFER ack_in{};
  ack_in.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  ack_in.StructureLength = static_cast<WORD>(sizeof(ack_in));
  ack_in.RequestedOplockLevel = 0;
  ack_in.Flags = REQUEST_OPLOCK_INPUT_FLAG_ACK;
  REQUEST_OPLOCK_OUTPUT_BUFFER ack_out{};
  return SendFsctlBounded(handle, FSCTL_REQUEST_OPLOCK, &ack_in,
                          static_cast<ULONG>(sizeof(ack_in)), &ack_out,
                          static_cast<ULONG>(sizeof(ack_out)), timeout_ms);
}

struct OplockAckGuard {
  HANDLE handle = INVALID_HANDLE_VALUE;
  DWORD timeout_ms = 0;
  bool acked = false;

  ~OplockAckGuard() {
    if (!acked && handle != INVALID_HANDLE_VALUE) {
      static_cast<void>(AckOplockBreakToNone(handle, timeout_ms));
    }
  }
};

void RunOplockBreakSetSizeCase(const std::shared_ptr<ControllableFs> &fs,
                               const ScopedMount &mount,
                               std::wstring_view leaf_name, bool use_allocation,
                               bool map_during_break, DWORD timeout_ms,
                               DWORD neg_ms) {
  constexpr DWORD kInitialSize = 8192u;
  constexpr int64_t kShrinkSize = 4096;
  constexpr DWORD kOplockRwh = OPLOCK_LEVEL_CACHE_READ |
                               OPLOCK_LEVEL_CACHE_WRITE |
                               OPLOCK_LEVEL_CACHE_HANDLE;

  const std::wstring node_path = std::wstring(L"\\") + std::wstring(leaf_name);
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  fs->SeedFile(node_path, std::vector<uint8_t>(kInitialSize, 0x55u));

  const DWORD self_pid = ::GetCurrentProcessId();
  auto set_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  const FsOp tracked_op =
      use_allocation ? FsOp::kSetAllocationSize : FsOp::kSetEndOfFile;
  fs->SetHook(tracked_op, [set_calls, norm_key, self_pid](const OpContext &ctx,
                                                          NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == norm_key) {
      set_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  const std::wstring path = mount.Path(leaf_name);
  auto h1_res = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(h1_res.ok()) << FormatWin32Error(h1_res.error);
  UniqueHandle h1 = std::move(*h1_res.value);

  AsyncRequestGuard oplock_guard;
  ASSERT_TRUE(StartPendingOplockRequest(h1.get(), kOplockRwh, &oplock_guard));

  // Open a peer handle with FILE_COMPLETE_IF_OPLOCKED so the RWH oplock break
  // starts (ACK required) while h2 returns immediately; h2's subsequent
  // set-size IRP then pends inside FsRtlCheckOplock until h1 acknowledges.
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
  auto h2_res = OpenNtObject(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll,
      fstest::nt::kFileNonDirectoryFile |
          fstest::nt::kFileSynchronousIoNonalert |
          fstest::nt::kFileCompleteIfOplocked);
  ASSERT_TRUE(h2_res.ok()) << FormatNtStatus(h2_res.status);
  auto h2 = std::make_shared<UniqueHandle>(std::move(*h2_res.value));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(h1.get(), oplock_guard.req.get(), timeout_ms,
                                  &break_err, &break_bytes));
  ASSERT_EQ(break_err, static_cast<DWORD>(ERROR_SUCCESS))
      << FormatWin32Error(break_err);
  ASSERT_GE(break_bytes,
            static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)));
  REQUEST_OPLOCK_OUTPUT_BUFFER break_out{};
  std::memcpy(&break_out, oplock_guard.req->buf.ptr, sizeof(break_out));
  ASSERT_NE(break_out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);

  auto started = std::make_shared<UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(started->valid());
  auto trunc_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);

  ScopedWorker trunc_worker(timeout_ms);
  OplockAckGuard ack_guard{h1.get(), timeout_ms, false};
  ASSERT_TRUE(trunc_worker.Start([h2, started, trunc_status, use_allocation] {
    ::SetEvent(started->get());
    const auto res = SetFileSizeNt(h2->get(), kShrinkSize, use_allocation);
    trunc_status->store(res.status, std::memory_order_release);
  })) << FormatWin32Error(trunc_worker.last_error());

  ASSERT_EQ(::WaitForSingleObject(started->get(), timeout_ms), WAIT_OBJECT_0);
  EXPECT_EQ(::WaitForSingleObject(trunc_worker.native_handle(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(set_calls->load(std::memory_order_acquire), 0);

  UniqueHandle sec;
  UniqueViewOfFile view;
  if (map_during_break) {
    sec.reset(::CreateFileMappingW(h1.get(), nullptr, PAGE_READWRITE, 0,
                                   kInitialSize, nullptr));
    ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
    view.reset(::MapViewOfFile(sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                               kInitialSize));
    ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());
    EXPECT_EQ(::WaitForSingleObject(trunc_worker.native_handle(), 0),
              WAIT_TIMEOUT);
  }

  // Acknowledge while DokanOplockRequest holds MainResource RO; the retry
  // routine must queue onto PendingRetryIrp rather than upgrading to RW inline.
  const FsctlOutcome ack = AckOplockBreakToNone(h1.get(), timeout_ms);
  ack_guard.acked = true;
  ASSERT_TRUE(ack.succeeded_strict())
      << "timed_out=" << ack.timed_out << " " << FormatNtStatus(ack.status);
  ASSERT_TRUE(trunc_worker.Join(timeout_ms))
      << FormatWin32Error(trunc_worker.last_error());

  const NTSTATUS observed = trunc_status->load(std::memory_order_acquire);
  const auto info = QueryStandardInfo(h2->get());
  ASSERT_TRUE(info.ok()) << FormatNtStatus(info.status);
  if (map_during_break) {
    EXPECT_EQ(observed, STATUS_USER_MAPPED_FILE) << FormatNtStatus(observed);
    EXPECT_EQ(set_calls->load(std::memory_order_acquire), 0);
    EXPECT_EQ(info.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(kInitialSize));
  } else {
    EXPECT_EQ(observed, STATUS_SUCCESS) << FormatNtStatus(observed);
    EXPECT_EQ(set_calls->load(std::memory_order_acquire), 1);
    EXPECT_EQ(info.value->end_of_file.QuadPart, kShrinkSize);
  }

  view.reset();
  sec.reset();
  // Confirm OverwriteDoneEvent is signaled (no leaked PendingOverwriteCount).
  UniqueHandle post_sec(
      ::CreateFileMappingW(h2->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
  EXPECT_TRUE(post_sec.valid()) << FormatWin32Error(::GetLastError());
}

TEST(FileInfoSuite, TruncateBlockedOnOplockBreakRetriesAndSeesNewMapping) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"OplockTrunc");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  {
    SCOPED_TRACE("eof_mapped_during_break");
    ASSERT_NO_FATAL_FAILURE(RunOplockBreakSetSizeCase(
        fs, mount, L"oplock_eof_map.bin", /*use_allocation=*/false,
        /*map_during_break=*/true, timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("alloc_mapped_during_break");
    ASSERT_NO_FATAL_FAILURE(RunOplockBreakSetSizeCase(
        fs, mount, L"oplock_alloc_map.bin", /*use_allocation=*/true,
        /*map_during_break=*/true, timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("eof_unmapped_retry_succeeds");
    ASSERT_NO_FATAL_FAILURE(RunOplockBreakSetSizeCase(
        fs, mount, L"oplock_eof_ok.bin", /*use_allocation=*/false,
        /*map_during_break=*/false, timeout_ms, neg_ms));
  }
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void ExpectCachedTargetFileSize(const std::wstring &root_dos, HANDLE target,
                                HANDLE sentinel, LONGLONG *sentinel_eof,
                                LONGLONG in_place_offset, LONGLONG expected_eof,
                                DWORD timeout_ms) {
  constexpr ULONG kProbeLen = 16u;
  auto root_dir =
      CreateWin32File(root_dos, FILE_LIST_DIRECTORY, kShareAll, OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(root_dir.ok()) << FormatWin32Error(root_dir.error);

  AsyncRequestGuard notify_guard;
  notify_guard.handle = root_dir.value->get();
  notify_guard.req = std::make_unique<AsyncRequest>(4096u);
  ASSERT_TRUE(notify_guard.req->valid());

  std::vector<std::wstring> seen;
  if (in_place_offset >= 0) {
    ASSERT_NO_FATAL_FAILURE(
        ArmSizeNotify(root_dir.value->get(), &notify_guard));
    ASSERT_NO_FATAL_FAILURE(
        WriteBytesAtOffsetNt(target, in_place_offset, kProbeLen));
    ASSERT_NO_FATAL_FAILURE(
        WriteBytesAtOffsetNt(sentinel, *sentinel_eof, kProbeLen));
    *sentinel_eof += static_cast<LONGLONG>(kProbeLen);
    ASSERT_NO_FATAL_FAILURE(
        CollectSizeNotifyUntil(root_dir.value->get(), &notify_guard,
                               L"sentinel.bin", timeout_ms, &seen));
    for (const std::wstring &name : seen) {
      EXPECT_FALSE(EqualsIgnoreCase(name, L"target.bin"))
          << "Spurious FILE_NOTIFY_CHANGE_SIZE for in-place write at "
          << in_place_offset << " (expected cached EOF=" << expected_eof << ")";
    }
  }

  ASSERT_NO_FATAL_FAILURE(ArmSizeNotify(root_dir.value->get(), &notify_guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteBytesAtOffsetNt(target, expected_eof, kProbeLen));
  ASSERT_NO_FATAL_FAILURE(
      WriteBytesAtOffsetNt(sentinel, *sentinel_eof, kProbeLen));
  *sentinel_eof += static_cast<LONGLONG>(kProbeLen);
  ASSERT_NO_FATAL_FAILURE(CollectSizeNotifyUntil(root_dir.value->get(),
                                                 &notify_guard, L"sentinel.bin",
                                                 timeout_ms, &seen));
  bool saw_target = false;
  for (const std::wstring &name : seen) {
    if (EqualsIgnoreCase(name, L"target.bin")) {
      saw_target = true;
    }
  }
  EXPECT_TRUE(saw_target)
      << "Expected FILE_NOTIFY_CHANGE_SIZE when extending past "
      << expected_eof;
}

struct DeferredQueryOutcome {
  std::atomic<NTSTATUS> status{STATUS_PENDING};
  std::atomic<LONGLONG> end_of_file{-1};
};

void StartDeferredSizeQuery(RawQueryPumpState *st,
                            const std::shared_ptr<UniqueHandle> &query_handle,
                            FileInfoClass info_class, ULONG req_len,
                            const std::shared_ptr<DeferredQueryOutcome> &out,
                            ScopedWorker *worker, DWORD timeout_ms) {
  ArmDeferredQuery(st, static_cast<ULONG>(info_class), req_len);
  ASSERT_TRUE(worker->Start([query_handle, info_class, req_len, out] {
    AlignedByteBuffer buf(req_len, 0u);
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS status = fstest::core::Ntdll().NtQueryInformationFile(
        query_handle->get(), &iosb, buf.data(), req_len, info_class);
    if (fstest::nt::NtSuccess(status)) {
      LONGLONG eof = -1;
      if (info_class == FileInfoClass::FileStandardInformation) {
        fstest::nt::FileStandardInfo info{};
        std::memcpy(&info, buf.data(), sizeof(info));
        eof = info.end_of_file.QuadPart;
      } else if (info_class == FileInfoClass::FileNetworkOpenInformation) {
        fstest::nt::FileNetworkOpenInfo info{};
        std::memcpy(&info, buf.data(), sizeof(info));
        eof = info.end_of_file.QuadPart;
      } else {
        fstest::nt::FileAllInfo info{};
        std::memcpy(&info, buf.data(), kFileAllHeaderBytes);
        eof = info.standard_information.end_of_file.QuadPart;
      }
      out->end_of_file.store(eof, std::memory_order_release);
    }
    out->status.store(status, std::memory_order_release);
  })) << FormatWin32Error(worker->last_error());
  ASSERT_EQ(::WaitForSingleObject(st->deferred_query_event.get(), timeout_ms),
            WAIT_OBJECT_0);
}

void ExerciseDelayedQueryBehindOverlappingWrites(
    RawQueryPumpState *st, const std::wstring &root_dos,
    const std::shared_ptr<UniqueHandle> &target_w1, HANDLE target_w2,
    const std::shared_ptr<UniqueHandle> &target_q, HANDLE sentinel,
    LONGLONG *sentinel_eof, DWORD timeout_ms) {
  struct ClassCase {
    const char *label;
    FileInfoClass info_class;
    ULONG req_len;
    LONGLONG first_end;
    LONGLONG second_end;
  };
  constexpr std::array<ClassCase, 3> kCases = {{
      {"standard", FileInfoClass::FileStandardInformation, 24u, 12288, 16384},
      {"network_open", FileInfoClass::FileNetworkOpenInformation, 56u, 20480,
       24576},
      {"all", FileInfoClass::FileAllInformation, 512u, 28672, 32768},
  }};

  for (const ClassCase &tc : kCases) {
    SCOPED_TRACE(tc.label);
    auto q_out = std::make_shared<DeferredQueryOutcome>();
    auto w1_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
    ScopedWorker q_worker(timeout_ms);
    ScopedWorker w1_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};

    ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
        st, target_q, tc.info_class, tc.req_len, q_out, &q_worker, timeout_ms));

    // Park the shorter extending write in PendingIrp, complete the longer
    // extending write first, then complete the shorter write so both overlap.
    ArmDeferredWrite(st, tc.first_end);
    const LONGLONG w1_off = tc.first_end - 16;
    ASSERT_TRUE(w1_worker.Start([target_w1, w1_off, w1_status] {
      std::array<uint8_t, 16> data{};
      data.fill(0x22u);
      LARGE_INTEGER off{};
      off.QuadPart = w1_off;
      fstest::nt::IoStatusBlock iosb{};
      const NTSTATUS s = fstest::core::Ntdll().NtWriteFile(
          target_w1->get(), nullptr, nullptr, nullptr, &iosb, data.data(),
          static_cast<ULONG>(data.size()), &off, nullptr);
      w1_status->store(s, std::memory_order_release);
    })) << FormatWin32Error(w1_worker.last_error());
    ASSERT_EQ(::WaitForSingleObject(st->deferred_write_event.get(), timeout_ms),
              WAIT_OBJECT_0);

    ASSERT_NO_FATAL_FAILURE(
        WriteBytesAtOffsetNt(target_w2, tc.second_end - 16, 16u));
    ASSERT_TRUE(CompleteDeferredWrite(st, STATUS_SUCCESS));
    ASSERT_TRUE(w1_worker.Join(timeout_ms))
        << FormatWin32Error(w1_worker.last_error());
    ASSERT_EQ(w1_status->load(std::memory_order_acquire), STATUS_SUCCESS);

    // Reply to the pre-write query with stale kSeededFileSize (8192).
    ASSERT_TRUE(CompleteDeferredQuery(st, kSeededFileSize, kSeededFileSize,
                                      STATUS_SUCCESS));
    ASSERT_TRUE(q_worker.Join(timeout_ms))
        << FormatWin32Error(q_worker.last_error());
    EXPECT_EQ(q_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
    EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire),
              kSeededFileSize);

    ASSERT_NO_FATAL_FAILURE(
        ExpectCachedTargetFileSize(root_dos, target_w2, sentinel, sentinel_eof,
                                   /*in_place_offset=*/tc.first_end,
                                   /*expected_eof=*/tc.second_end, timeout_ms));
  }
}

void ExerciseDelayedQueryBehindPagingWrite(
    RawQueryPumpState *st, const std::wstring &root_dos, HANDLE target,
    const std::shared_ptr<UniqueHandle> &target_q, HANDLE sentinel,
    LONGLONG *sentinel_eof, DWORD timeout_ms) {
  constexpr DWORD kMapSize = 16384u;
  constexpr size_t kLastPage = 12288u;
  constexpr size_t kPageBytes = 4096u;

  st->target_reported_size.store(kMapSize, std::memory_order_release);
  st->suppress_target_size_queries.store(false, std::memory_order_release);
  UniqueHandle sec(::CreateFileMappingW(target, nullptr, PAGE_READWRITE, 0,
                                        kMapSize, nullptr));
  ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
  UniqueViewOfFile view(
      ::MapViewOfFile(sec.get(), FILE_MAP_ALL_ACCESS, 0, 0, kMapSize));
  ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());

  // Fault the last page in cleanly (read-only) so the modified-page writer
  // cannot flush it before the deferred query is parked.
  auto *bytes = static_cast<uint8_t *>(view.get());
  const volatile uint8_t touched = bytes[kLastPage];
  static_cast<void>(touched);

  // Fresh query (no concurrent size mutation) resets cached FileSize to 8192.
  st->target_reported_size.store(kSeededFileSize, std::memory_order_release);
  const auto reset_q = QueryStandardInfo(target);
  ASSERT_TRUE(reset_q.ok()) << FormatNtStatus(reset_q.status);
  ASSERT_EQ(reset_q.value->end_of_file.QuadPart, kSeededFileSize);
  st->suppress_target_size_queries.store(true, std::memory_order_release);
  st->target_reported_size.store(kMapSize, std::memory_order_release);

  auto q_out = std::make_shared<DeferredQueryOutcome>();
  ScopedWorker q_worker(timeout_ms);
  DeferredRawReplyGuard reply_guard{st};
  ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
      st, target_q, FileInfoClass::FileStandardInformation, 24u, q_out,
      &q_worker, timeout_ms));

  const size_t before_paging =
      st->paging_writes_seen.load(std::memory_order_acquire);
  st->max_paging_write_end.store(0, std::memory_order_release);
  std::memset(bytes + kLastPage, 0x78, kPageBytes);
  ASSERT_NE(::FlushViewOfFile(bytes + kLastPage, kPageBytes), FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_GT(st->paging_writes_seen.load(std::memory_order_acquire),
            before_paging);
  ASSERT_GE(st->max_paging_write_end.load(std::memory_order_acquire),
            static_cast<LONGLONG>(kMapSize));

  view.reset();
  sec.reset();

  // Paging data writes never extend logical EOF, so DokanCompleteWrite neither
  // advances cached FileSize from 8192 to 16384 nor bumps SizeEpoch. Completing
  // the in-flight query with 10240 (strictly between 8192 and 16384) must
  // therefore still publish 10240.
  constexpr LONGLONG kQueriedEof = 10240;
  ASSERT_TRUE(
      CompleteDeferredQuery(st, kQueriedEof, kQueriedEof, STATUS_SUCCESS));
  ASSERT_TRUE(q_worker.Join(timeout_ms))
      << FormatWin32Error(q_worker.last_error());
  EXPECT_EQ(q_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
  EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire), kQueriedEof);

  ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
      root_dos, target, sentinel, sentinel_eof, /*in_place_offset=*/9000,
      /*expected_eof=*/kQueriedEof, timeout_ms));

  // By contrast, section growth via CreateFileMappingW (NtCreateSection ->
  // FsRtlSetFileSize -> DokanApplyCompletedSetFileSize) still updates cached
  // FileSize and bumps SizeEpoch, blocking a stale delayed query.
  constexpr DWORD kGrowSize = 20480u;
  ASSERT_EQ(SetEndOfFileNt(target, kSeededFileSize).status, STATUS_SUCCESS);
  st->target_reported_size.store(kSeededFileSize, std::memory_order_release);
  st->suppress_target_size_queries.store(false, std::memory_order_release);
  const auto reset_grow = QueryStandardInfo(target);
  st->suppress_target_size_queries.store(true, std::memory_order_release);
  ASSERT_TRUE(reset_grow.ok()) << FormatNtStatus(reset_grow.status);
  ASSERT_EQ(reset_grow.value->end_of_file.QuadPart, kSeededFileSize);

  auto q_grow_out = std::make_shared<DeferredQueryOutcome>();
  ScopedWorker q_grow_worker(timeout_ms);
  DeferredRawReplyGuard grow_reply_guard{st};
  ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
      st, target_q, FileInfoClass::FileStandardInformation, 24u, q_grow_out,
      &q_grow_worker, timeout_ms));

  const size_t set_eof_before =
      st->target_set_eof_seen.load(std::memory_order_acquire);
  st->suppress_size_queries_on_set_eof.store(true, std::memory_order_release);
  // Allow NtCreateSection's FsRtlGetFileSize (returns 8192/8192, matching
  // cached sizes so it does not bump SizeEpoch); HandleRawSetInformation
  // re-suppresses size queries as soon as FileEndOfFileInformation arrives.
  st->suppress_target_size_queries.store(false, std::memory_order_release);
  UniqueHandle grow_sec(::CreateFileMappingW(target, nullptr, PAGE_READWRITE, 0,
                                             kGrowSize, nullptr));
  st->suppress_size_queries_on_set_eof.store(false, std::memory_order_release);
  st->suppress_target_size_queries.store(true, std::memory_order_release);
  ASSERT_TRUE(grow_sec.valid()) << FormatWin32Error(::GetLastError());
  ASSERT_GT(st->target_set_eof_seen.load(std::memory_order_acquire),
            set_eof_before);
  grow_sec.reset();

  ASSERT_TRUE(CompleteDeferredQuery(st, kSeededFileSize, kSeededFileSize,
                                    STATUS_SUCCESS));
  ASSERT_TRUE(q_grow_worker.Join(timeout_ms))
      << FormatWin32Error(q_grow_worker.last_error());
  EXPECT_EQ(q_grow_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
  EXPECT_EQ(q_grow_out->end_of_file.load(std::memory_order_acquire),
            kSeededFileSize);

  ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
      root_dos, target, sentinel, sentinel_eof, /*in_place_offset=*/16000,
      /*expected_eof=*/kGrowSize, timeout_ms));
}

void ExerciseDelayedQueryBehindQueryPublishedWrite(
    RawQueryPumpState *st, const std::wstring &root_dos,
    const std::shared_ptr<UniqueHandle> &target_w1, HANDLE target_w2,
    const std::shared_ptr<UniqueHandle> &target_q, HANDLE sentinel,
    LONGLONG *sentinel_eof, DWORD timeout_ms) {
  SCOPED_TRACE("q1_write_q2_write_reply_q1_reply");
  constexpr LONGLONG kExtended = 16384;
  ASSERT_EQ(SetEndOfFileNt(target_w2, kSeededFileSize).status, STATUS_SUCCESS);

  auto q1_out = std::make_shared<DeferredQueryOutcome>();
  auto w1_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  ScopedWorker q1_worker(timeout_ms);
  ScopedWorker w1_worker(timeout_ms);
  DeferredRawReplyGuard reply_guard{st};

  // Park Q1 at epoch E (cached FileSize == 8192).
  ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
      st, target_q, FileInfoClass::FileStandardInformation, 24u, q1_out,
      &q1_worker, timeout_ms));

  // Park extending write W1 (ending at 16384) to simulate user mode applying
  // the write before its completion reply reaches the kernel.
  ArmDeferredWrite(st, kExtended);
  ASSERT_TRUE(w1_worker.Start([target_w1, w1_status] {
    std::array<uint8_t, 16> data{};
    data.fill(0x55u);
    LARGE_INTEGER off{};
    off.QuadPart = kExtended - 16;
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS s = fstest::core::Ntdll().NtWriteFile(
        target_w1->get(), nullptr, nullptr, nullptr, &iosb, data.data(),
        static_cast<ULONG>(data.size()), &off, nullptr);
    w1_status->store(s, std::memory_order_release);
  })) << FormatWin32Error(w1_worker.last_error());
  ASSERT_EQ(::WaitForSingleObject(st->deferred_write_event.get(), timeout_ms),
            WAIT_OBJECT_0);

  // Q2 observes 16384 and completes before W1's reply; publishing a changed
  // size must bump SizeEpoch because W1's completion will now take the
  // covered-write fast path without bumping SizeEpoch itself.
  st->target_reported_size.store(kExtended, std::memory_order_release);
  st->suppress_target_size_queries.store(false, std::memory_order_release);
  const auto q2 = QueryStandardInfo(target_w2);
  st->suppress_target_size_queries.store(true, std::memory_order_release);
  ASSERT_TRUE(q2.ok()) << FormatNtStatus(q2.status);
  ASSERT_EQ(q2.value->end_of_file.QuadPart, kExtended);

  ASSERT_TRUE(CompleteDeferredWrite(st, STATUS_SUCCESS));
  ASSERT_TRUE(w1_worker.Join(timeout_ms))
      << FormatWin32Error(w1_worker.last_error());
  ASSERT_EQ(w1_status->load(std::memory_order_acquire), STATUS_SUCCESS);

  // Late Q1 reply returning 8192 succeeds to its caller without rolling back
  // cached FileSize from 16384.
  ASSERT_TRUE(CompleteDeferredQuery(st, kSeededFileSize, kSeededFileSize,
                                    STATUS_SUCCESS));
  ASSERT_TRUE(q1_worker.Join(timeout_ms))
      << FormatWin32Error(q1_worker.last_error());
  EXPECT_EQ(q1_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
  EXPECT_EQ(q1_out->end_of_file.load(std::memory_order_acquire),
            kSeededFileSize);

  ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
      root_dos, target_w2, sentinel, sentinel_eof, /*in_place_offset=*/12000,
      /*expected_eof=*/kExtended, timeout_ms));
}

// Issues a genuine IRP_MJ_CREATE with FILE_OVERWRITE via NtCreateFile (Win32
// CreateFileW(TRUNCATE_EXISTING) emits FILE_OPEN + SetAllocationSize(0) on
// Windows 11, which would bypass DokanCompleteCreate's overwrite path).
fstest::core::NtResult<UniqueHandle> OpenOverwriteTargetNt(
    std::wstring_view target_nt_path) {
  return fstest::core::NtCreateFilePath(
      target_nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      kShareAll, fstest::nt::kFileOverwrite,
      fstest::nt::kFileNonDirectoryFile |
          fstest::nt::kFileSynchronousIoNonalert);
}

void ExerciseDelayedQueryBehindShrinkAndOverwrite(
    RawQueryPumpState *st, const std::wstring &root_dos,
    const std::wstring &nt_prefix, HANDLE target,
    const std::shared_ptr<UniqueHandle> &target_q, HANDLE sentinel,
    LONGLONG *sentinel_eof, DWORD timeout_ms) {
  constexpr LONGLONG kStaleLarge = 32768;
  // Distinct from DeferredQueryOutcome::end_of_file's -1 initial sentinel.
  constexpr LONGLONG kNegativeSize = -42;

  // 1. SetEndOfFile(4096) updates FileSize and blocks a delayed 32768 query.
  {
    SCOPED_TRACE("behind_set_eof");
    auto q_out = std::make_shared<DeferredQueryOutcome>();
    ScopedWorker q_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};
    ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
        st, target_q, FileInfoClass::FileStandardInformation, 24u, q_out,
        &q_worker, timeout_ms));
    ASSERT_EQ(SetEndOfFileNt(target, 4096).status, STATUS_SUCCESS);
    ASSERT_TRUE(
        CompleteDeferredQuery(st, kStaleLarge, kStaleLarge, STATUS_SUCCESS));
    ASSERT_TRUE(q_worker.Join(timeout_ms));
    EXPECT_EQ(q_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
    EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire), kStaleLarge);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target, sentinel, sentinel_eof, /*in_place_offset=*/2000,
        /*expected_eof=*/4096, timeout_ms));
  }

  // 2. SetAllocationSize(2048) clamps FileSize and blocks a delayed 32768
  // query.
  {
    SCOPED_TRACE("behind_set_alloc_clamp");
    auto q_out = std::make_shared<DeferredQueryOutcome>();
    ScopedWorker q_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};
    ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
        st, target_q, FileInfoClass::FileStandardInformation, 24u, q_out,
        &q_worker, timeout_ms));
    ASSERT_EQ(SetAllocationSizeNt(target, 2048).status, STATUS_SUCCESS);
    ASSERT_TRUE(
        CompleteDeferredQuery(st, kStaleLarge, kStaleLarge, STATUS_SUCCESS));
    ASSERT_TRUE(q_worker.Join(timeout_ms));
    EXPECT_EQ(q_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
    EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire), kStaleLarge);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target, sentinel, sentinel_eof, /*in_place_offset=*/1000,
        /*expected_eof=*/2048, timeout_ms));
  }

  // 3. FILE_OVERWRITE create resets FileSize to 0 and blocks a delayed 32768
  // query.
  {
    SCOPED_TRACE("behind_overwrite_create");
    auto q_out = std::make_shared<DeferredQueryOutcome>();
    ScopedWorker q_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};
    ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
        st, target_q, FileInfoClass::FileStandardInformation, 24u, q_out,
        &q_worker, timeout_ms));
    const size_t ow_before =
        st->overwrite_creates_seen.load(std::memory_order_acquire);
    auto ow = OpenOverwriteTargetNt(nt_prefix + L"target.bin");
    ASSERT_TRUE(ow.ok()) << FormatNtStatus(ow.status);
    EXPECT_EQ(ow.information, fstest::nt::kFileOverwritten);
    EXPECT_EQ(st->overwrite_creates_seen.load(std::memory_order_acquire),
              ow_before + 1u);
    ow.value->reset();
    ASSERT_TRUE(
        CompleteDeferredQuery(st, kStaleLarge, kStaleLarge, STATUS_SUCCESS));
    ASSERT_TRUE(q_worker.Join(timeout_ms));
    EXPECT_EQ(q_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
    EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire), kStaleLarge);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target, sentinel, sentinel_eof, /*in_place_offset=*/-1,
        /*expected_eof=*/0, timeout_ms));
  }

  // 4. Fresh query replying negative sizes is rejected with
  // STATUS_INVALID_PARAMETER and must not alter cached FileSize.
  {
    SCOPED_TRACE("negative_query_reply_rejected");
    ASSERT_NO_FATAL_FAILURE(WriteBytesAtOffsetNt(target, 4080, 16u));
    auto q_out = std::make_shared<DeferredQueryOutcome>();
    ScopedWorker q_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};
    ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
        st, target_q, FileInfoClass::FileStandardInformation, 24u, q_out,
        &q_worker, timeout_ms));
    ASSERT_TRUE(CompleteDeferredQuery(st, kNegativeSize, kNegativeSize,
                                      STATUS_SUCCESS));
    ASSERT_TRUE(q_worker.Join(timeout_ms));
    EXPECT_EQ(q_out->status.load(std::memory_order_acquire),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire), -1);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target, sentinel, sentinel_eof, /*in_place_offset=*/100,
        /*expected_eof=*/4096, timeout_ms));
  }
}

void ExerciseDeferredResizeAndOverwriteReconciliation(
    RawQueryPumpState *st, const std::wstring &root_dos,
    const std::wstring &nt_prefix,
    const std::shared_ptr<UniqueHandle> &target_w1, HANDLE target_w2,
    const std::shared_ptr<UniqueHandle> &target_q, HANDLE sentinel,
    LONGLONG *sentinel_eof, DWORD timeout_ms) {
  struct ResizeCase {
    const char *label;
    bool use_allocation;
    LONGLONG write_end;
    LONGLONG in_place_offset;
    bool park_shrunk_query;
  };
  constexpr std::array<ResizeCase, 5> kCases = {{
      {"eof_shrink_behind_extending_write", false, 12288, 10000, false},
      {"eof_shrink_behind_sub_eof_write", false, 6000, 5000, false},
      {"alloc_shrink_behind_extending_write", true, 12288, 10000, false},
      {"alloc_shrink_behind_sub_eof_write", true, 6000, 5000, false},
      {"alloc_shrink_behind_sub_eof_write_with_parked_query", true, 6000, 5000,
       true},
  }};
  for (const ResizeCase &tc : kCases) {
    SCOPED_TRACE(tc.label);
    ASSERT_EQ(SetEndOfFileNt(target_w2, kSeededFileSize).status,
              STATUS_SUCCESS);
    auto set_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
    auto q_out = std::make_shared<DeferredQueryOutcome>();
    ScopedWorker set_worker(timeout_ms);
    ScopedWorker q_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};

    ArmDeferredOp(st, DeferredOpKind::kSetSize);
    const bool use_alloc = tc.use_allocation;
    ASSERT_TRUE(set_worker.Start([target_w1, use_alloc, set_status] {
      const auto res = SetFileSizeNt(target_w1->get(), 4096, use_alloc);
      set_status->store(res.status, std::memory_order_release);
    })) << FormatWin32Error(set_worker.last_error());
    ASSERT_EQ(::WaitForSingleObject(st->deferred_op_event.get(), timeout_ms),
              WAIT_OBJECT_0);

    if (tc.park_shrunk_query) {
      // Snapshot SizeEpoch before the sub-EOF write completes, simulating a
      // query that observed the user-mode shrink to 4096 before the write to
      // 6000 ran and whose reply arrives between the write and resize replies.
      ASSERT_NO_FATAL_FAILURE(StartDeferredSizeQuery(
          st, target_q, FileInfoClass::FileStandardInformation, 24u, q_out,
          &q_worker, timeout_ms));
    }

    // Complete a write through a second handle while the resize reply is
    // delayed; the late resize reply must preserve write_end (including when
    // write_end is below the prior cached EOF of 8192).
    ASSERT_NO_FATAL_FAILURE(
        WriteBytesAtOffsetNt(target_w2, tc.write_end - 16, 16u));
    if (tc.park_shrunk_query) {
      ASSERT_TRUE(CompleteDeferredQuery(st, 4096, 4096, STATUS_SUCCESS));
      ASSERT_TRUE(q_worker.Join(timeout_ms))
          << FormatWin32Error(q_worker.last_error());
      EXPECT_EQ(q_out->status.load(std::memory_order_acquire), STATUS_SUCCESS);
      EXPECT_EQ(q_out->end_of_file.load(std::memory_order_acquire), 4096);
    }
    ASSERT_TRUE(CompleteDeferredOp(st, STATUS_SUCCESS));
    ASSERT_TRUE(set_worker.Join(timeout_ms))
        << FormatWin32Error(set_worker.last_error());
    ASSERT_EQ(set_status->load(std::memory_order_acquire), STATUS_SUCCESS);

    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target_w2, sentinel, sentinel_eof, tc.in_place_offset,
        tc.write_end, timeout_ms));
  }

  // A resize completing after a write must cap a still-pending FILE_OVERWRITE
  // create's concurrent-write high-water mark so the late overwrite completion
  // cannot resurrect the superseded 16384 EOF.
  {
    SCOPED_TRACE("pending_overwrite_capped_by_later_set_eof");
    ASSERT_EQ(SetEndOfFileNt(target_w2, kSeededFileSize).status,
              STATUS_SUCCESS);
    auto ow_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
    auto ow_info = std::make_shared<std::atomic<ULONG_PTR>>(0u);
    const std::wstring target_nt_path = nt_prefix + L"target.bin";
    const size_t ow_before =
        st->overwrite_creates_seen.load(std::memory_order_acquire);
    ScopedWorker ow_worker(timeout_ms);
    DeferredRawReplyGuard reply_guard{st};

    ArmDeferredOp(st, DeferredOpKind::kOverwriteCreate);
    ASSERT_TRUE(ow_worker.Start([target_nt_path, ow_status, ow_info] {
      auto ow = OpenOverwriteTargetNt(target_nt_path);
      ow_info->store(ow.information, std::memory_order_release);
      ow_status->store(ow.status, std::memory_order_release);
    })) << FormatWin32Error(ow_worker.last_error());
    const std::array<HANDLE, 2> waits = {
        {st->deferred_op_event.get(), ow_worker.native_handle()}};
    const DWORD wait_rc =
        ::WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(),
                                 /*bWaitAll=*/FALSE, timeout_ms);
    ASSERT_EQ(wait_rc, WAIT_OBJECT_0)
        << "ow_status="
        << FormatNtStatus(ow_status->load(std::memory_order_acquire))
        << " ow_info=" << ow_info->load(std::memory_order_acquire)
        << " overwrite_creates=" << ow_before << "->"
        << st->overwrite_creates_seen.load(std::memory_order_acquire);

    ASSERT_NO_FATAL_FAILURE(WriteBytesAtOffsetNt(target_w2, 16384 - 16, 16u));
    ASSERT_EQ(SetEndOfFileNt(target_w2, 4096).status, STATUS_SUCCESS);

    ASSERT_TRUE(CompleteDeferredOp(st, STATUS_SUCCESS));
    ASSERT_TRUE(ow_worker.Join(timeout_ms))
        << FormatWin32Error(ow_worker.last_error());
    ASSERT_EQ(ow_status->load(std::memory_order_acquire), STATUS_SUCCESS)
        << FormatNtStatus(ow_status->load(std::memory_order_acquire));
    EXPECT_EQ(ow_info->load(std::memory_order_acquire),
              fstest::nt::kFileOverwritten);
    EXPECT_EQ(st->overwrite_creates_seen.load(std::memory_order_acquire),
              ow_before + 1u);

    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target_w2, sentinel, sentinel_eof, /*in_place_offset=*/2000,
        /*expected_eof=*/4096, timeout_ms));
  }
}

TEST(FileInfoSuite, DelayedQueryInformationDoesNotRollBackFcbFileSize) {
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    constexpr ACCESS_MASK kFileAccess =
        FILE_READ_ATTRIBUTES | FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE;
    constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                                fstest::nt::kFileSynchronousIoNonalert;
    auto w1_res = OpenNtObject(nt_prefix + L"target.bin", kFileAccess,
                               kShareAll, kFileOpts);
    ASSERT_TRUE(w1_res.ok()) << FormatNtStatus(w1_res.status);
    auto w2_res = OpenNtObject(nt_prefix + L"target.bin", kFileAccess,
                               kShareAll, kFileOpts);
    ASSERT_TRUE(w2_res.ok()) << FormatNtStatus(w2_res.status);
    auto q_res = OpenNtObject(nt_prefix + L"target.bin", kFileAccess, kShareAll,
                              kFileOpts);
    ASSERT_TRUE(q_res.ok()) << FormatNtStatus(q_res.status);
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kFileAccess,
                                 kShareAll, kFileOpts);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);

    auto target_w1 = std::make_shared<UniqueHandle>(std::move(*w1_res.value));
    auto target_q = std::make_shared<UniqueHandle>(std::move(*q_res.value));
    const HANDLE target_w2 = w2_res.value->get();

    ASSERT_TRUE(QueryStandardInfo(target_w2).ok());
    ASSERT_TRUE(QueryStandardInfo(sentinel.value->get()).ok());
    LONGLONG sentinel_eof = kSeededFileSize;

    st->suppress_target_size_queries.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(ExerciseDelayedQueryBehindOverlappingWrites(
        st, root_dos, target_w1, target_w2, target_q, sentinel.value->get(),
        &sentinel_eof, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExerciseDelayedQueryBehindQueryPublishedWrite(
        st, root_dos, target_w1, target_w2, target_q, sentinel.value->get(),
        &sentinel_eof, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExerciseDelayedQueryBehindPagingWrite(
        st, root_dos, target_w2, target_q, sentinel.value->get(), &sentinel_eof,
        timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExerciseDelayedQueryBehindShrinkAndOverwrite(
        st, root_dos, nt_prefix, target_w2, target_q, sentinel.value->get(),
        &sentinel_eof, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExerciseDeferredResizeAndOverwriteReconciliation(
        st, root_dos, nt_prefix, target_w1, target_w2, target_q,
        sentinel.value->get(), &sentinel_eof, timeout_ms));
    st->suppress_target_size_queries.store(false, std::memory_order_release);
  });
}

enum class TruncateAction {
  kCompleteOk,
  kCompleteFail,
  kTimeout,
  kCancelHandle,
  kCancelThread,
};

bool IssueCancelStep(HANDLE file_handle, HANDLE worker_thread,
                     std::string *error_out) {
  if (file_handle != nullptr) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelIoEx(file_handle, nullptr) == FALSE) {
      const DWORD err = ::GetLastError();
      if (err != ERROR_NOT_FOUND) {
        *error_out = "CancelIoEx failed: " + FormatWin32Error(err);
        return false;
      }
    }
  }
  ::SetLastError(ERROR_SUCCESS);
  if (::CancelSynchronousIo(worker_thread) == FALSE) {
    const DWORD err = ::GetLastError();
    if (err != ERROR_NOT_FOUND) {
      *error_out = "CancelSynchronousIo failed: " + FormatWin32Error(err);
      return false;
    }
  }
  return true;
}

bool CancelWorkerUntilDone(HANDLE file_handle, HANDLE worker_thread,
                           DWORD wait_ms, std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  while (::GetTickCount64() < deadline) {
    if (!IssueCancelStep(file_handle, worker_thread, error_out)) {
      return false;
    }
    const DWORD rc = ::WaitForSingleObject(worker_thread, 10u);
    if (rc == WAIT_OBJECT_0) {
      return true;
    }
    if (rc != WAIT_TIMEOUT) {
      *error_out =
          "WaitForSingleObject failed: " + FormatWin32Error(::GetLastError());
      return false;
    }
  }
  return false;
}

bool CancelBothWorkersUntilDone(HANDLE file_handle, HANDLE thread0,
                                HANDLE thread1, DWORD wait_ms,
                                std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  const std::array<HANDLE, 2> handles = {thread0, thread1};
  while (::GetTickCount64() < deadline) {
    if (!IssueCancelStep(file_handle, thread0, error_out) ||
        !IssueCancelStep(/*file_handle=*/nullptr, thread1, error_out)) {
      return false;
    }
    const DWORD rc =
        ::WaitForMultipleObjects(static_cast<DWORD>(handles.size()),
                                 handles.data(), /*bWaitAll=*/TRUE, 10u);
    if (rc == WAIT_OBJECT_0) {
      return true;
    }
    if (rc != WAIT_TIMEOUT) {
      *error_out = "WaitForMultipleObjects failed: " +
                   FormatWin32Error(::GetLastError());
      return false;
    }
  }
  return false;
}

bool WaitForOpIdle(const std::shared_ptr<ControllableFs> &fs, FsOp op,
                   DWORD wait_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  while (fs->ActiveCallbacks(op) > 0) {
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    WaitBoundedMs(10u);
  }
  return true;
}

struct DualTruncateHookState {
  DWORD self_pid = 0;
  std::wstring norm_key;
  std::array<int64_t, 2> sizes = {8192, 4096};
  std::array<TruncateAction, 2> actions = {TruncateAction::kCompleteOk,
                                           TruncateAction::kCompleteOk};
  std::array<std::shared_ptr<CallbackGate>, 2> gates{};
  std::array<std::atomic<bool>, 2> reset_ok = {{false, false}};
  std::array<std::atomic<NTSTATUS>, 2> statuses = {
      {STATUS_PENDING, STATUS_PENDING}};
};

struct DualTruncateOutcome {
  NTSTATUS first_status = STATUS_PENDING;
  NTSTATUS second_status = STATUS_PENDING;
  DWORD map_wait_both_pending = WAIT_FAILED;
  DWORD sibling_wait_after_first = WAIT_FAILED;
  DWORD map_wait_after_first = WAIT_FAILED;
  bool map_ok = false;
  DWORD map_err = ERROR_SUCCESS;
  bool after_map_ok = false;
  DWORD after_map_err = ERROR_SUCCESS;
};

bool ResolveSingleTruncate(HANDLE shared_handle, size_t idx,
                           const std::shared_ptr<DualTruncateHookState> &state,
                           ScopedWorker *worker, DWORD wait_ms,
                           DWORD cancel_wait_ms, int *released_gates,
                           std::string *error_out) {
  const TruncateAction action = state->actions[idx];
  if (action == TruncateAction::kCompleteOk ||
      action == TruncateAction::kCompleteFail) {
    state->gates[idx]->ReleaseAll();
    ++(*released_gates);
    if (!worker->Join(wait_ms)) {
      *error_out = "Join failed: " + FormatWin32Error(worker->last_error());
      return false;
    }
    return true;
  }
  if (action == TruncateAction::kTimeout) {
    if (!state->reset_ok[idx].load(std::memory_order_acquire)) {
      *error_out = "DokanResetTimeout(1) returned FALSE";
      return false;
    }
    if (!worker->Join(wait_ms)) {
      *error_out =
          "Timeout join failed: " + FormatWin32Error(worker->last_error());
      return false;
    }
    return true;
  }
  const HANDLE cancel_handle =
      (action == TruncateAction::kCancelHandle) ? shared_handle : nullptr;
  if (!CancelWorkerUntilDone(cancel_handle, worker->native_handle(),
                             cancel_wait_ms, error_out)) {
    if (error_out->empty()) {
      *error_out = "Timed out canceling parked FileEndOfFileInformation IRP";
    }
    return false;
  }
  if (!worker->Join(wait_ms)) {
    *error_out =
        "Canceled join failed: " + FormatWin32Error(worker->last_error());
    return false;
  }
  return true;
}

bool HandleDualTruncateHook(const std::shared_ptr<DualTruncateHookState> &state,
                            const OpContext &ctx, NTSTATUS *status_out) {
  if (ctx.file_info == nullptr || ctx.file_info->ProcessId != state->self_pid ||
      ctx.normalized_path != state->norm_key) {
    return false;
  }
  size_t slot = 2u;
  if (ctx.offset == state->sizes[0]) {
    slot = 0u;
  } else if (ctx.offset == state->sizes[1]) {
    slot = 1u;
  } else {
    return false;
  }
  if (state->actions[slot] == TruncateAction::kTimeout &&
      GetDokanApi().ResetTimeout(1u, ctx.file_info) != FALSE) {
    state->reset_ok[slot].store(true, std::memory_order_release);
  }
  static_cast<void>(state->gates[slot]->Enter());
  if (state->actions[slot] != TruncateAction::kCompleteOk) {
    *status_out = STATUS_ACCESS_DENIED;
    return true;
  }
  return false;
}

bool ResolveDualTruncates(HANDLE shared_handle, size_t first_idx,
                          TruncateAction first_action,
                          TruncateAction second_action,
                          const std::shared_ptr<DualTruncateHookState> &state,
                          std::array<ScopedWorker, 2> *workers,
                          HANDLE map_worker_handle, DWORD wait_ms,
                          DWORD cancel_wait_ms, DWORD neg_ms,
                          int *released_gates, DualTruncateOutcome *outcome,
                          std::string *error_out) {
  const size_t second_idx = 1u - first_idx;
  const bool cancel_both = (first_action == TruncateAction::kCancelHandle &&
                            second_action == TruncateAction::kCancelHandle);
  if (cancel_both) {
    if (!CancelBothWorkersUntilDone(
            shared_handle, (*workers)[0].native_handle(),
            (*workers)[1].native_handle(), cancel_wait_ms, error_out)) {
      if (error_out->empty()) {
        *error_out = "Timed out canceling both SetEndOfFile IRPs";
      }
      return false;
    }
    if (!(*workers)[0].Join(wait_ms) || !(*workers)[1].Join(wait_ms)) {
      *error_out = "Failed to join canceled SetEndOfFile workers";
      return false;
    }
    return true;
  }

  if (!ResolveSingleTruncate(shared_handle, first_idx, state,
                             &(*workers)[first_idx], wait_ms, cancel_wait_ms,
                             released_gates, error_out)) {
    return false;
  }
  // Record whether the sibling IRP and section creation stay blocked while the
  // second same-handle reservation remains pending.
  outcome->sibling_wait_after_first =
      ::WaitForSingleObject((*workers)[second_idx].native_handle(), 0);
  outcome->map_wait_after_first =
      ::WaitForSingleObject(map_worker_handle, neg_ms);
  return ResolveSingleTruncate(shared_handle, second_idx, state,
                               &(*workers)[second_idx], wait_ms, cancel_wait_ms,
                               released_gates, error_out);
}

void RunDualSameHandleSetEofCase(const std::shared_ptr<ControllableFs> &fs,
                                 const ScopedMount &mount,
                                 std::wstring_view leaf_name, size_t first_idx,
                                 TruncateAction first_action,
                                 TruncateAction second_action, DWORD wait_ms,
                                 DWORD cancel_wait_ms, DWORD neg_ms,
                                 DualTruncateOutcome *outcome) {
  *outcome = DualTruncateOutcome{};
  const size_t second_idx = 1u - first_idx;
  const std::wstring node_path = std::wstring(L"\\") + std::wstring(leaf_name);
  fs->SeedFile(node_path, std::vector<uint8_t>(16384u, 0x33u));

  const std::wstring path = mount.Path(leaf_name);
  // FILE_FLAG_OVERLAPPED omits FO_SYNCHRONOUS_IO so two threads can issue
  // concurrent NtSetInformationFile(FileEndOfFileInformation) IRPs on the exact
  // same FILE_OBJECT / DokanCCB.
  auto h_res = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                               OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(h_res.ok()) << FormatWin32Error(h_res.error);
  auto shared_h = std::make_shared<UniqueHandle>(std::move(*h_res.value));

  auto map_h_res =
      CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(map_h_res.ok()) << FormatWin32Error(map_h_res.error);
  auto map_h = std::make_shared<UniqueHandle>(std::move(*map_h_res.value));

  auto state = std::make_shared<DualTruncateHookState>();
  state->self_pid = ::GetCurrentProcessId();
  state->norm_key = ControllableFs::NormalizeKey(node_path);
  state->actions[first_idx] = first_action;
  state->actions[second_idx] = second_action;
  const DWORD gate_timeout = ClampGateSafetyTimeoutMs(wait_ms);
  state->gates[0] = CallbackGate::Create(gate_timeout);
  state->gates[1] = CallbackGate::Create(gate_timeout);
  ASSERT_TRUE(state->gates[0]->valid() && state->gates[1]->valid());
  fs->TrackGate(state->gates[0]);
  fs->TrackGate(state->gates[1]);

  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kSetEndOfFile,
              [state](const OpContext &ctx, NTSTATUS *status_out) {
                return HandleDualTruncateHook(state, ctx, status_out);
              });

  auto map_entered = std::make_shared<UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(map_entered->valid());
  auto map_ok = std::make_shared<std::atomic<bool>>(false);
  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);

  std::array<ScopedWorker, 2> workers = {
      {ScopedWorker(wait_ms), ScopedWorker(wait_ms)}};
  ScopedWorker map_worker(wait_ms);
  GateReleaseGuard guard0(state->gates[0]);
  GateReleaseGuard guard1(state->gates[1]);

  for (size_t i = 0; i < 2u; ++i) {
    ASSERT_TRUE(workers[i].Start([shared_h, state, i] {
      const auto res = SetEndOfFileNt(shared_h->get(), state->sizes[i]);
      state->statuses[i].store(res.status, std::memory_order_release);
    })) << FormatWin32Error(workers[i].last_error());
    ASSERT_TRUE(state->gates[i]->WaitForEntries(1, wait_ms));
  }

  ASSERT_TRUE(map_worker.Start([map_h, map_entered, map_ok, map_err] {
    ::SetEvent(map_entered->get());
    ::SetLastError(ERROR_SUCCESS);
    UniqueHandle sec(::CreateFileMappingW(map_h->get(), nullptr, PAGE_READWRITE,
                                          0, 0, nullptr));
    if (sec.valid()) {
      map_ok->store(true, std::memory_order_release);
    } else {
      map_err->store(::GetLastError(), std::memory_order_release);
    }
  })) << FormatWin32Error(map_worker.last_error());
  ASSERT_EQ(::WaitForSingleObject(map_entered->get(), wait_ms), WAIT_OBJECT_0);
  outcome->map_wait_both_pending =
      ::WaitForSingleObject(map_worker.native_handle(), neg_ms);

  int released_gates = 0;
  std::string step_err;
  if (!ResolveDualTruncates(shared_h->get(), first_idx, first_action,
                            second_action, state, &workers,
                            map_worker.native_handle(), wait_ms, cancel_wait_ms,
                            neg_ms, &released_gates, outcome, &step_err)) {
    state->gates[0]->ReleaseAll();
    state->gates[1]->ReleaseAll();
    FAIL() << step_err;
  }
  outcome->first_status =
      state->statuses[first_idx].load(std::memory_order_acquire);
  outcome->second_status =
      state->statuses[second_idx].load(std::memory_order_acquire);

  // When at least one pull thread is free to service NtCreateSection's
  // FileStandardInformation query, verify map_worker unblocks even while any
  // canceled/timed-out callback remains parked at its gate.
  if (released_gates > 0 || ComputePullThreadCount() >= 3) {
    ASSERT_TRUE(map_worker.Join(wait_ms))
        << FormatWin32Error(map_worker.last_error());
  }

  state->gates[0]->ReleaseAll();
  state->gates[1]->ReleaseAll();
  if (map_worker.joinable()) {
    ASSERT_TRUE(map_worker.Join(wait_ms))
        << FormatWin32Error(map_worker.last_error());
  }
  ASSERT_TRUE(state->gates[0]->WaitForDrain(wait_ms));
  ASSERT_TRUE(state->gates[1]->WaitForDrain(wait_ms));
  EXPECT_EQ(state->gates[0]->SafetyTimeoutCount(), 0);
  EXPECT_EQ(state->gates[1]->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(WaitForOpIdle(fs, FsOp::kSetEndOfFile, wait_ms));
  outcome->map_ok = map_ok->load(std::memory_order_acquire);
  outcome->map_err = map_err->load(std::memory_order_acquire);

  // Probe a subsequent mapping before closing handles so FCB teardown also
  // checks PendingOverwriteCount == 0.
  ::SetLastError(ERROR_SUCCESS);
  UniqueHandle after_sec(::CreateFileMappingW(map_h->get(), nullptr,
                                              PAGE_READONLY, 0, 0, nullptr));
  outcome->after_map_ok = after_sec.valid();
  if (!outcome->after_map_ok) {
    outcome->after_map_err = ::GetLastError();
  }
}

MountConfig MakeLongIrpTimeoutConfig(DWORD wait_ms) {
  constexpr DWORD kMaxIrpTimeoutMs = 300000u;
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.timeout_ms =
      (std::min)(ClampGateSafetyTimeoutMs(wait_ms), kMaxIrpTimeoutMs);
  return cfg;
}

TEST(FileInfoSuite, ConcurrentSameHandleSetEndOfFileSerializesSectionCreation) {
  ASSERT_GE(ComputePullThreadCount(), 2);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000u});
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs = ControllableFs::Create(L"DualEofSync");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct Case {
    const char *label;
    const wchar_t *name;
    size_t first_idx;
    TruncateAction first_action;
    TruncateAction second_action;
    NTSTATUS expected_first;
    NTSTATUS expected_second;
  };
  constexpr std::array<Case, 5> kCases = {{
      {"complete_0_then_1", L"dual_ok_01.bin", 0u, TruncateAction::kCompleteOk,
       TruncateAction::kCompleteOk, STATUS_SUCCESS, STATUS_SUCCESS},
      {"complete_1_then_0", L"dual_ok_10.bin", 1u, TruncateAction::kCompleteOk,
       TruncateAction::kCompleteOk, STATUS_SUCCESS, STATUS_SUCCESS},
      {"fail_0_then_complete_1", L"dual_fail_01.bin", 0u,
       TruncateAction::kCompleteFail, TruncateAction::kCompleteOk,
       STATUS_ACCESS_DENIED, STATUS_SUCCESS},
      {"timeout_0_then_complete_1", L"dual_to_01.bin", 0u,
       TruncateAction::kTimeout, TruncateAction::kCompleteOk,
       STATUS_INSUFFICIENT_RESOURCES, STATUS_SUCCESS},
      {"timeout_1_then_complete_0", L"dual_to_10.bin", 1u,
       TruncateAction::kTimeout, TruncateAction::kCompleteOk,
       STATUS_INSUFFICIENT_RESOURCES, STATUS_SUCCESS},
  }};
  for (const Case &tc : kCases) {
    SCOPED_TRACE(tc.label);
    DualTruncateOutcome out;
    ASSERT_NO_FATAL_FAILURE(RunDualSameHandleSetEofCase(
        fs, mount, tc.name, tc.first_idx, tc.first_action, tc.second_action,
        wait_ms, wait_ms, neg_ms, &out));
    EXPECT_EQ(out.map_wait_both_pending, WAIT_TIMEOUT);
    EXPECT_EQ(out.sibling_wait_after_first, WAIT_TIMEOUT);
    EXPECT_EQ(out.map_wait_after_first, WAIT_TIMEOUT);
    EXPECT_EQ(out.first_status, tc.expected_first)
        << FormatNtStatus(out.first_status);
    EXPECT_EQ(out.second_status, tc.expected_second)
        << FormatNtStatus(out.second_status);
    EXPECT_TRUE(out.map_ok) << FormatWin32Error(out.map_err);
    EXPECT_TRUE(out.after_map_ok) << FormatWin32Error(out.after_map_err);
  }
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

TEST(FileInfoSuite, ConcurrentSameHandleSetEndOfFileCancelReleasesReservation) {
  ASSERT_GE(ComputePullThreadCount(), 2);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = timeout_ms;
  const DWORD cancel_wait_ms = (std::min)(wait_ms, DWORD{10000u});
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs = ControllableFs::Create(L"DualEofCancel");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct OrderCase {
    size_t first_idx;
    const char *label;
    const wchar_t *name;
  };
  constexpr std::array<OrderCase, 2> kOrders = {{
      {0u, "complete_0_then_cancel_1", L"dual_cc_01.bin"},
      {1u, "complete_1_then_cancel_0", L"dual_cc_10.bin"},
  }};
  for (const OrderCase &tc : kOrders) {
    SCOPED_TRACE(tc.label);
    DualTruncateOutcome out;
    ASSERT_NO_FATAL_FAILURE(RunDualSameHandleSetEofCase(
        fs, mount, tc.name, tc.first_idx, TruncateAction::kCompleteOk,
        TruncateAction::kCancelHandle, wait_ms, cancel_wait_ms, neg_ms, &out));
    EXPECT_EQ(out.map_wait_both_pending, WAIT_TIMEOUT);
    EXPECT_EQ(out.sibling_wait_after_first, WAIT_TIMEOUT);
    EXPECT_EQ(out.map_wait_after_first, WAIT_TIMEOUT);
    EXPECT_EQ(out.first_status, STATUS_SUCCESS)
        << FormatNtStatus(out.first_status);
    EXPECT_EQ(out.second_status, STATUS_CANCELLED)
        << FormatNtStatus(out.second_status);
    EXPECT_TRUE(out.map_ok) << FormatWin32Error(out.map_err);
    EXPECT_TRUE(out.after_map_ok) << FormatWin32Error(out.after_map_err);
    // Stop after the first non-fatal EXPECT failure (e.g. a blocked cancel
    // returning once the gate safety timeout releases the callback) so
    // remaining cases do not repeat the wait; a cancel_wait_ms timeout inside
    // the helper exits earlier via ASSERT_NO_FATAL_FAILURE and leaves unmount
    // to ~ScopedMount.
    if (::testing::Test::HasFailure()) {
      break;
    }
  }
  if (!::testing::Test::HasFailure()) {
    SCOPED_TRACE("cancel_both");
    DualTruncateOutcome out;
    ASSERT_NO_FATAL_FAILURE(RunDualSameHandleSetEofCase(
        fs, mount, L"dual_cc_both.bin", 0u, TruncateAction::kCancelHandle,
        TruncateAction::kCancelHandle, wait_ms, cancel_wait_ms, neg_ms, &out));
    EXPECT_EQ(out.map_wait_both_pending, WAIT_TIMEOUT);
    EXPECT_EQ(out.first_status, STATUS_CANCELLED)
        << FormatNtStatus(out.first_status);
    EXPECT_EQ(out.second_status, STATUS_CANCELLED)
        << FormatNtStatus(out.second_status);
    EXPECT_TRUE(out.map_ok) << FormatWin32Error(out.map_err);
    EXPECT_TRUE(out.after_map_ok) << FormatWin32Error(out.after_map_err);
  }
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

TEST(FileInfoSuite,
     ConcurrentSameHandleSetEndOfFileSelectiveCancelReleasesReservation) {
  ASSERT_GE(ComputePullThreadCount(), 2);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = timeout_ms;
  const DWORD cancel_wait_ms = (std::min)(wait_ms, DWORD{10000u});
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs = ControllableFs::Create(L"DualEofSelCan");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  struct OrderCase {
    size_t first_idx;
    const char *label;
    const wchar_t *name;
  };
  constexpr std::array<OrderCase, 2> kOrders = {{
      {0u, "cancel_0_then_complete_1", L"dual_sc_01.bin"},
      {1u, "cancel_1_then_complete_0", L"dual_sc_10.bin"},
  }};
  for (const OrderCase &tc : kOrders) {
    SCOPED_TRACE(tc.label);
    DualTruncateOutcome out;
    ASSERT_NO_FATAL_FAILURE(RunDualSameHandleSetEofCase(
        fs, mount, tc.name, tc.first_idx, TruncateAction::kCancelThread,
        TruncateAction::kCompleteOk, wait_ms, cancel_wait_ms, neg_ms, &out));
    EXPECT_EQ(out.map_wait_both_pending, WAIT_TIMEOUT);
    EXPECT_EQ(out.sibling_wait_after_first, WAIT_TIMEOUT);
    EXPECT_EQ(out.map_wait_after_first, WAIT_TIMEOUT);
    EXPECT_EQ(out.first_status, STATUS_CANCELLED)
        << FormatNtStatus(out.first_status);
    EXPECT_EQ(out.second_status, STATUS_SUCCESS)
        << FormatNtStatus(out.second_status);
    EXPECT_TRUE(out.map_ok) << FormatWin32Error(out.map_err);
    EXPECT_TRUE(out.after_map_ok) << FormatWin32Error(out.after_map_err);
    if (::testing::Test::HasFailure()) {
      break;
    }
  }
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

TEST(FileInfoSuite, SetFileSizeRejectsNegativeEndOfFileAndAllocationSize) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr size_t kInitialSize = 4096u;
  auto fs = ControllableFs::Create(L"NegSetSize");
  fs->SeedFile(L"\\neg.bin", std::vector<uint8_t>(kInitialSize, 0x11u));
  fs->SeedDirectory(L"\\neg_dir");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  const DWORD self_pid = ::GetCurrentProcessId();
  auto eof_calls = std::make_shared<std::atomic<int>>(0);
  auto alloc_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kSetEndOfFile, [eof_calls, self_pid](const OpContext &ctx,
                                                         NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      eof_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });
  fs->SetHook(FsOp::kSetAllocationSize, [alloc_calls, self_pid](
                                            const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      alloc_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  const std::wstring path = mount.Path(L"neg.bin");
  for (const DWORD extra : {DWORD{0}, DWORD{FILE_FLAG_OVERLAPPED}}) {
    SCOPED_TRACE(extra != 0u ? "overlapped" : "sync");
    auto h = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | extra);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    for (const int64_t bad : {int64_t{-1}, int64_t{INT64_MIN}}) {
      SCOPED_TRACE(bad);
      EXPECT_EQ(SetEndOfFileNt(h.value->get(), bad).status,
                STATUS_INVALID_PARAMETER);
      EXPECT_EQ(SetAllocationSizeNt(h.value->get(), bad).status,
                STATUS_INVALID_PARAMETER);
    }
    const auto info = QueryStandardInfo(h.value->get());
    ASSERT_TRUE(info.ok()) << FormatNtStatus(info.status);
    EXPECT_EQ(info.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(kInitialSize));
    EXPECT_EQ(info.value->allocation_size.QuadPart,
              static_cast<LONGLONG>(kInitialSize));
  }

  // Negative sizes must fail with STATUS_INVALID_PARAMETER even while mapped
  // (validated before MmCanFileBeTruncated).
  {
    auto h = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
    UniqueHandle sec(
        ::CreateFileMappingW(h.value->get(), nullptr, PAGE_READWRITE, 0,
                             static_cast<DWORD>(kInitialSize), nullptr));
    ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
    UniqueViewOfFile view(
        ::MapViewOfFile(sec.get(), FILE_MAP_ALL_ACCESS, 0, 0, kInitialSize));
    ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());
    EXPECT_EQ(SetEndOfFileNt(h.value->get(), -1).status,
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(SetAllocationSizeNt(h.value->get(), -1).status,
              STATUS_INVALID_PARAMETER);
  }

  // Directory handles return STATUS_INVALID_PARAMETER without invoking
  // filesystem callbacks (and are verified directly against the raw driver
  // session below to bypass dokan/setfile.c's own IsDirectory check).
  {
    auto dir_h =
        CreateWin32File(mount.Path(L"neg_dir"),
                        FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                        kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_TRUE(dir_h.ok()) << FormatWin32Error(dir_h.error);
    EXPECT_EQ(SetEndOfFileNt(dir_h.value->get(), 64).status,
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(SetAllocationSizeNt(dir_h.value->get(), 64).status,
              STATUS_INVALID_PARAMETER);
  }

  EXPECT_EQ(eof_calls->load(std::memory_order_acquire), 0);
  EXPECT_EQ(alloc_calls->load(std::memory_order_acquire), 0);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // Verify the kernel itself rejects directory FileEndOfFileInformation and
  // FileAllocationInformation before forwarding to user mode (bypassing
  // dokan3.dll; HandleRawSetInformation returns STATUS_SUCCESS if forwarded).
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &,
                            const std::wstring &nt_prefix, DWORD) {
    constexpr ACCESS_MASK kDirAccess =
        FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
    constexpr ULONG kDirOpts =
        fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
    auto dir_h =
        OpenNtObject(nt_prefix + L"subdir", kDirAccess, kShareAll, kDirOpts);
    ASSERT_TRUE(dir_h.ok()) << FormatNtStatus(dir_h.status);
    EXPECT_EQ(SetEndOfFileNt(dir_h.value->get(), 64).status,
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(SetAllocationSizeNt(dir_h.value->get(), 64).status,
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(st->dir_set_size_seen.load(std::memory_order_acquire), 0u);
  });
}

// Verifies overlapped FilePositionInformation succeeds on a write-protected
// mount (updating only FileObject->CurrentByteOffset) while negative offsets
// return STATUS_INVALID_PARAMETER and FileEndOfFileInformation on an
// OPEN_EXISTING writable handle still fails with STATUS_MEDIA_WRITE_PROTECTED.
TEST(FileInfoSuite, WriteProtectedMountAllowsOverlappedFilePositionInfo) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PosWriteProt");
  fs->SeedFile(L"\\ro_pos.bin", std::vector<uint8_t>(8192u, 0x42u));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(
      MountLocal(&mount, fs, DOKAN_OPTION_WRITE_PROTECT, timeout_ms, &error))
      << error;

  const std::wstring path = mount.Path(L"ro_pos.bin");
  {
    auto ro_h = CreateWin32File(path, GENERIC_READ, kShareAll, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
    ASSERT_TRUE(ro_h.ok()) << FormatWin32Error(ro_h.error);
    EXPECT_EQ(SetFilePositionNt(ro_h.value->get(), 4096), STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(ro_h.value->get(), 4096));
    EXPECT_EQ(SetFilePositionNt(ro_h.value->get(), -1),
              STATUS_INVALID_PARAMETER);
    ASSERT_NO_FATAL_FAILURE(ExpectFilePositionEq(ro_h.value->get(), 4096));
  }

  {
    // OPEN_EXISTING with write access is permitted on write-protected mounts;
    // mutating IRP_MJ_SET_INFORMATION classes must still be rejected.
    auto rw_h = CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, kShareAll,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
    ASSERT_TRUE(rw_h.ok()) << FormatWin32Error(rw_h.error);
    const auto eof_res = SetEndOfFileNt(rw_h.value->get(), 1024);
    EXPECT_EQ(eof_res.status, STATUS_MEDIA_WRITE_PROTECTED)
        << FormatNtStatus(eof_res.status);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies non-zero NT_SUCCESS SetFileDisposition replies on non-root files
// normalize to STATUS_INVALID_PARAMETER without altering
// DOKAN_FCB_STATE_DELETE_PENDING or DOKAN_DELETE_ON_CLOSE (only exact
// STATUS_SUCCESS commits a disposition transition).
TEST(FileInfoSuite,
     NonZeroNtSuccessDispositionReplyNormalizedAndPreservesState) {
  constexpr NTSTATUS kStatusObjectNameExists =
      static_cast<NTSTATUS>(0x40000000L);
  static_assert(fstest::nt::NtSuccess(kStatusObjectNameExists));
  constexpr DWORD kAccess = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const uint32_t build = fstest::core::GetOsInfo().build;
  auto fs = ControllableFs::Create(L"DispNonZeroOk");
  fs->SeedFile(L"\\disp_nz.bin", {1u, 2u, 3u});
  fs->SeedFile(L"\\doc_nz.bin", {4u, 5u, 6u});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  ScopedClearHooks clear_hooks(fs);
  auto hook = std::make_shared<DispositionHookState>();
  hook->self_pid = ::GetCurrentProcessId();
  hook->override_status.store(kStatusObjectNameExists,
                              std::memory_order_release);
  fs->SetHook(FsOp::kSetDisposition, [hook](const OpContext &ctx,
                                            NTSTATUS *status_out) {
    if (ctx.file_info == nullptr ||
        ctx.file_info->ProcessId != hook->self_pid) {
      return false;
    }
    hook->calls.fetch_add(1, std::memory_order_acq_rel);
    if (hook->override_active.load(std::memory_order_acquire)) {
      *status_out = hook->override_status.load(std::memory_order_acquire);
      return true;
    }
    return false;
  });

  const std::wstring path = mount.Path(L"disp_nz.bin");
  {
    auto h = CreateWin32File(path, kAccess, kShareAll, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL);
    ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

    // Setting delete-pending with a non-zero NT_SUCCESS reply fails and leaves
    // DeletePending false.
    hook->override_active.store(true, std::memory_order_release);
    int before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDisposition(h.value->get(), true).status,
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
    ExpectDeletePending(h.value->get(), false);

    if (build >= fstest::core::kBuildWin10_1709) {
      before = hook->calls.load(std::memory_order_acquire);
      EXPECT_EQ(
          SetDispositionEx(h.value->get(), fstest::nt::kFileDispositionDelete)
              .status,
          STATUS_INVALID_PARAMETER);
      EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
      ExpectDeletePending(h.value->get(), false);
    }

    // Mark delete-pending normally, then attempt to clear it with a non-zero
    // NT_SUCCESS reply; DOKAN_FCB_STATE_DELETE_PENDING must remain set.
    hook->override_active.store(false, std::memory_order_release);
    ASSERT_EQ(SetDisposition(h.value->get(), true).status, STATUS_SUCCESS);
    ExpectDeletePending(h.value->get(), true);

    hook->override_active.store(true, std::memory_order_release);
    before = hook->calls.load(std::memory_order_acquire);
    EXPECT_EQ(SetDisposition(h.value->get(), false).status,
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
    ExpectDeletePending(h.value->get(), true);
    hook->override_active.store(false, std::memory_order_release);
  }
  ExpectPathExists(path, false);

  if (build >= fstest::core::kBuildWin10_1809) {
    // Clearing FILE_DISPOSITION_ON_CLOSE with a non-zero NT_SUCCESS reply must
    // fail with STATUS_INVALID_PARAMETER and retain DOKAN_DELETE_ON_CLOSE.
    const std::wstring doc_path = mount.Path(L"doc_nz.bin");
    {
      auto h =
          CreateWin32File(doc_path, kAccess, kShareAll, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE);
      ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
      hook->override_active.store(true, std::memory_order_release);
      const int before = hook->calls.load(std::memory_order_acquire);
      EXPECT_EQ(
          SetDispositionEx(h.value->get(), fstest::nt::kFileDispositionOnClose)
              .status,
          STATUS_INVALID_PARAMETER);
      EXPECT_EQ(hook->calls.load(std::memory_order_acquire), before + 1);
      hook->override_active.store(false, std::memory_order_release);
    }
    ExpectPathExists(doc_path, false);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void ExpectCachedTargetAllocSize(HANDLE sync_h, HANDLE async_h,
                                 DWORD expected_alloc, DWORD timeout_ms) {
  // sys/fscontrol.c checks FsRtlCheckLockForOplockRequest(&Fcb->FileLock,
  // &AllocationSize): a lock at expected_alloc sits outside
  // [0, AllocationSize) so a shared Read oplock is granted, while a lock at
  // expected_alloc - 1 declines it with ERROR_OPLOCK_NOT_GRANTED.
  ASSERT_GT(expected_alloc, 0u);
  ASSERT_NE(::LockFile(sync_h, expected_alloc, 0u, 1u, 0u), FALSE)
      << FormatWin32Error(::GetLastError());
  {
    AsyncRequestGuard op_guard;
    DWORD err = ERROR_SUCCESS;
    EXPECT_TRUE(StartPendingOplockRequest(async_h, OPLOCK_LEVEL_CACHE_READ,
                                          &op_guard, &err))
        << "Expected Read oplock granted with lock at " << expected_alloc
        << "; err=" << FormatWin32Error(err);
    if (op_guard.req != nullptr && op_guard.req->pending) {
      EXPECT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 50u),
                WAIT_TIMEOUT);
    }
    op_guard.CancelAndDrain();
  }
  ASSERT_NE(::UnlockFile(sync_h, expected_alloc, 0u, 1u, 0u), FALSE)
      << FormatWin32Error(::GetLastError());

  ASSERT_NE(::LockFile(sync_h, expected_alloc - 1u, 0u, 1u, 0u), FALSE)
      << FormatWin32Error(::GetLastError());
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = OPLOCK_LEVEL_CACHE_READ;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  const IoctlOutcome res =
      SendIoctlBounded(async_h, FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf),
                       &out_buf, sizeof(out_buf), timeout_ms);
  EXPECT_FALSE(res.timed_out);
  EXPECT_FALSE(res.succeeded);
  EXPECT_EQ(res.win32_error, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
      << "Expected Read oplock declined with lock at " << (expected_alloc - 1u)
      << "; err=" << FormatWin32Error(res.win32_error);
  ASSERT_NE(::UnlockFile(sync_h, expected_alloc - 1u, 0u, 1u, 0u), FALSE)
      << FormatWin32Error(::GetLastError());
}

void ExpectRawCreateOrphan(RawQueryPumpState *st, NTSTATUS expected_reason) {
  // Wait for the pump thread to record the inline 0x21 frame after
  // FSCTL_EVENT_PROCESS_N_PULL returns (the IRP completes before that return).
  ASSERT_EQ(
      ::WaitForSingleObject(st->create_reply_done_event.get(), st->timeout_ms),
      WAIT_OBJECT_0);
  std::lock_guard<std::mutex> lock(st->mu);
  ASSERT_EQ(st->orphan_frames.size(), 1u);
  const EVENT_CONTEXT &orphan = st->orphan_frames[0];
  EXPECT_EQ(orphan.Length, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(orphan.HeaderSize, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(orphan.MountId, st->mount_id);
  EXPECT_EQ(orphan.SerialNumber, 0u);
  EXPECT_EQ(orphan.MajorFunction, DOKAN_IRP_ORPHAN_CREATE);
  EXPECT_EQ(orphan.Context, kTargetContext);
  EXPECT_EQ(orphan.Operation.OrphanCreate.OriginalSerialNumber,
            st->last_planned_create_serial);
  EXPECT_EQ(orphan.Operation.OrphanCreate.Reason, expected_reason)
      << FormatNtStatus(orphan.Operation.OrphanCreate.Reason);
  EXPECT_EQ(orphan.Operation.OrphanCreate.Reserved0, 0u);
}

TEST(FileInfoSuite, RawCreateReplyHasSizesUpdatesCachedSizesAndRejectsInvalid) {
  static constexpr ACCESS_MASK kRwAccess =
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  static constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                                     fstest::nt::kFileSynchronousIoNonalert;

  // (1) FILE_OPENED with HAS_SIZES(128, 512) replaces the 4096-byte FCB default
  // without any size query.
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    st->suppress_target_size_queries.store(true, std::memory_order_release);
    const std::wstring target_nt = nt_prefix + L"target.bin";
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kRwAccess,
                                 kShareAll, kSyncFile);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);
    LONGLONG sentinel_eof = kSeededFileSize;

    InjectedCreatePlan plan{};
    plan.disposition = fstest::nt::kFileOpen;
    plan.create_info = static_cast<ULONG>(fstest::nt::kFileOpened);
    plan.flags = DOKAN_CREATE_REPLY_HAS_SIZES;
    plan.end_of_file = 128;
    plan.allocation_size = 512;
    ArmCreatePlan(st, plan);
    auto target = fstest::core::NtCreateFilePath(
        target_nt, kRwAccess, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileOpen, kSyncFile);
    ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);
    EXPECT_EQ(st->create_plans_consumed.load(std::memory_order_acquire), 1u);

    auto async_h =
        OpenNtObject(target_nt, FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                     kShareAll, fstest::nt::kFileNonDirectoryFile);
    ASSERT_TRUE(async_h.ok()) << FormatNtStatus(async_h.status);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 512u, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target.value->get(), sentinel.value->get(), &sentinel_eof,
        /*in_place_offset=*/112, /*expected_eof=*/128, timeout_ms));
  });

  // (2) FILE_CREATED with HAS_SIZES(256, 1024), FILE_OVERWRITTEN with
  // HAS_SIZES(0, 8192), delayed FILE_OPENED preserving a concurrent extending
  // write (QuerySizeEpoch), and invalid HAS_SIZES / clear-flag rejections.
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    st->suppress_target_size_queries.store(true, std::memory_order_release);
    const std::wstring target_nt = nt_prefix + L"target.bin";
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kRwAccess,
                                 kShareAll, kSyncFile);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);
    LONGLONG sentinel_eof = kSeededFileSize;

    InjectedCreatePlan create_plan{};
    create_plan.disposition = fstest::nt::kFileCreate;
    create_plan.create_info = static_cast<ULONG>(fstest::nt::kFileCreated);
    create_plan.flags = DOKAN_CREATE_REPLY_HAS_SIZES;
    create_plan.end_of_file = 256;
    create_plan.allocation_size = 1024;
    ArmCreatePlan(st, create_plan);
    auto target = fstest::core::NtCreateFilePath(
        target_nt, kRwAccess, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileCreate, kSyncFile);
    ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);
    EXPECT_EQ(st->create_plans_consumed.load(std::memory_order_acquire), 1u);

    auto async_h =
        OpenNtObject(target_nt, FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                     kShareAll, fstest::nt::kFileNonDirectoryFile);
    ASSERT_TRUE(async_h.ok()) << FormatNtStatus(async_h.status);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 1024u, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target.value->get(), sentinel.value->get(), &sentinel_eof,
        /*in_place_offset=*/240, /*expected_eof=*/256, timeout_ms));

    InjectedCreatePlan ow_plan{};
    ow_plan.disposition = fstest::nt::kFileOverwrite;
    ow_plan.create_info = static_cast<ULONG>(fstest::nt::kFileOverwritten);
    ow_plan.flags = DOKAN_CREATE_REPLY_HAS_SIZES;
    ow_plan.end_of_file = 0;
    ow_plan.allocation_size = 8192;
    ArmCreatePlan(st, ow_plan);
    auto ow = fstest::core::NtCreateFilePath(
        target_nt, kRwAccess, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileOverwrite, kSyncFile);
    ASSERT_TRUE(ow.ok()) << FormatNtStatus(ow.status);
    ow.value.reset();
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 8192u, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target.value->get(), sentinel.value->get(), &sentinel_eof,
        /*in_place_offset=*/-1, /*expected_eof=*/0, timeout_ms));

    // Deferred FILE_OVERWRITE carrying nonzero HAS_SIZES(512, 8192) with a
    // concurrent write ending at 200 must adopt max(512, 200) = 512 rather than
    // falling back to 0 (which would leave EOF at 200).
    {
      auto ow_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
      auto ow_info = std::make_shared<std::atomic<ULONG_PTR>>(0u);
      ScopedWorker ow_worker(timeout_ms);
      DeferredRawReplyGuard reply_guard{st};
      ArmDeferredOp(st, DeferredOpKind::kOverwriteCreate);
      ASSERT_TRUE(ow_worker.Start([target_nt, ow_status, ow_info] {
        auto res = fstest::core::NtCreateFilePath(
            target_nt, kRwAccess, FILE_ATTRIBUTE_NORMAL, kShareAll,
            fstest::nt::kFileOverwrite, kSyncFile);
        ow_info->store(res.information, std::memory_order_release);
        ow_status->store(res.status, std::memory_order_release);
      })) << FormatWin32Error(ow_worker.last_error());
      const std::array<HANDLE, 2> waits = {
          {st->deferred_op_event.get(), ow_worker.native_handle()}};
      const DWORD wait_rc = ::WaitForMultipleObjects(
          static_cast<DWORD>(waits.size()), waits.data(), /*bWaitAll=*/FALSE,
          timeout_ms);
      ASSERT_EQ(wait_rc, WAIT_OBJECT_0)
          << FormatNtStatus(ow_status->load(std::memory_order_acquire));
      ASSERT_NO_FATAL_FAILURE(
          WriteBytesAtOffsetNt(target.value->get(), 184, 16u));
      ASSERT_TRUE(CompleteDeferredOpWithSizes(
          st, STATUS_SUCCESS, DOKAN_CREATE_REPLY_HAS_SIZES, 512, 8192));
      ASSERT_TRUE(ow_worker.Join(timeout_ms))
          << FormatWin32Error(ow_worker.last_error());
      EXPECT_EQ(ow_status->load(std::memory_order_acquire), STATUS_SUCCESS);
      EXPECT_EQ(ow_info->load(std::memory_order_acquire),
                fstest::nt::kFileOverwritten);
    }
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 8192u, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target.value->get(), sentinel.value->get(), &sentinel_eof,
        /*in_place_offset=*/496, /*expected_eof=*/512, timeout_ms));

    // Delayed FILE_OPENED carrying stale HAS_SIZES(64, 512) must not roll back
    // a concurrent extending write to 2016 (which bumped Fcb->SizeEpoch).
    {
      auto open_status =
          std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
      ScopedWorker open_worker(timeout_ms);
      DeferredRawReplyGuard reply_guard{st};
      ArmDeferredOp(st, DeferredOpKind::kOpenCreate);
      ASSERT_TRUE(open_worker.Start([target_nt, open_status] {
        auto res = fstest::core::NtCreateFilePath(
            target_nt, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
            kShareAll, fstest::nt::kFileOpen, kSyncFile);
        open_status->store(res.status, std::memory_order_release);
      })) << FormatWin32Error(open_worker.last_error());
      ASSERT_EQ(::WaitForSingleObject(st->deferred_op_event.get(), timeout_ms),
                WAIT_OBJECT_0);
      ASSERT_NO_FATAL_FAILURE(
          WriteBytesAtOffsetNt(target.value->get(), 2000, 16u));
      ASSERT_TRUE(CompleteDeferredOpWithSizes(
          st, STATUS_SUCCESS, DOKAN_CREATE_REPLY_HAS_SIZES, 64, 512));
      ASSERT_TRUE(open_worker.Join(timeout_ms))
          << FormatWin32Error(open_worker.last_error());
      EXPECT_EQ(open_status->load(std::memory_order_acquire), STATUS_SUCCESS);
    }
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 8192u, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target.value->get(), sentinel.value->get(), &sentinel_eof,
        /*in_place_offset=*/2000, /*expected_eof=*/2016, timeout_ms));

    struct BadSizeCase {
      const char *label;
      ULONG flags;
      LONGLONG eof;
      LONGLONG alloc;
    };
    constexpr BadSizeCase kBadCases[] = {
        {"neg_eof", DOKAN_CREATE_REPLY_HAS_SIZES, -1, 512},
        {"neg_alloc", DOKAN_CREATE_REPLY_HAS_SIZES, 512, -1},
        {"clear_nonzero_eof", 0u, 512, 0},
        {"clear_nonzero_alloc", 0u, 0, 512},
    };
    for (const BadSizeCase &tc : kBadCases) {
      SCOPED_TRACE(tc.label);
      const size_t before =
          st->create_plans_consumed.load(std::memory_order_acquire);
      InjectedCreatePlan bad{};
      bad.disposition = fstest::nt::kFileOpen;
      bad.create_info = static_cast<ULONG>(fstest::nt::kFileOpened);
      bad.flags = tc.flags;
      bad.end_of_file = tc.eof;
      bad.allocation_size = tc.alloc;
      ArmCreatePlan(st, bad);
      auto res = fstest::core::NtCreateFilePath(
          target_nt, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          kShareAll, fstest::nt::kFileOpen, kSyncFile);
      EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
          << FormatNtStatus(res.status);
      EXPECT_FALSE(res.ok());
      EXPECT_EQ(st->create_plans_consumed.load(std::memory_order_acquire),
                before + 1u);
      ASSERT_NO_FATAL_FAILURE(
          ExpectRawCreateOrphan(st, STATUS_INVALID_PARAMETER));
    }
  });

  // (3) Sparse HAS_SIZES(10000, 4096) clamps cached AllocationSize >= EOF.
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    st->suppress_target_size_queries.store(true, std::memory_order_release);
    const std::wstring target_nt = nt_prefix + L"target.bin";
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kRwAccess,
                                 kShareAll, kSyncFile);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);
    LONGLONG sentinel_eof = kSeededFileSize;

    InjectedCreatePlan plan{};
    plan.disposition = fstest::nt::kFileOpen;
    plan.create_info = static_cast<ULONG>(fstest::nt::kFileOpened);
    plan.flags = DOKAN_CREATE_REPLY_HAS_SIZES;
    plan.end_of_file = 10000;
    plan.allocation_size = 4096;
    ArmCreatePlan(st, plan);
    auto target = fstest::core::NtCreateFilePath(
        target_nt, kRwAccess, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileOpen, kSyncFile);
    ASSERT_TRUE(target.ok()) << FormatNtStatus(target.status);

    auto async_h =
        OpenNtObject(target_nt, FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                     kShareAll, fstest::nt::kFileNonDirectoryFile);
    ASSERT_TRUE(async_h.ok()) << FormatNtStatus(async_h.status);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 10000u, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        root_dos, target.value->get(), sentinel.value->get(), &sentinel_eof,
        /*in_place_offset=*/9984, /*expected_eof=*/10000, timeout_ms));
  });
}

TEST(FileInfoSuite, RawSetFileReplyHasSizesReconcilesRoundedAndSparseSizes) {
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    constexpr ACCESS_MASK kRwAccess =
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                                fstest::nt::kFileSynchronousIoNonalert;
    st->isolate_filter_probes.store(true, std::memory_order_release);
    st->suppress_target_size_queries.store(true, std::memory_order_release);
    const std::wstring target_nt = nt_prefix + L"target.bin";

    auto w1_res = OpenNtObject(target_nt, kRwAccess, kShareAll, kSyncFile);
    ASSERT_TRUE(w1_res.ok()) << FormatNtStatus(w1_res.status);
    auto target_w1 = std::make_shared<UniqueHandle>(std::move(*w1_res.value));
    auto target_w2 = OpenNtObject(target_nt, kRwAccess, kShareAll, kSyncFile);
    ASSERT_TRUE(target_w2.ok()) << FormatNtStatus(target_w2.status);
    auto async_h =
        OpenNtObject(target_nt, FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                     kShareAll, fstest::nt::kFileNonDirectoryFile);
    ASSERT_TRUE(async_h.ok()) << FormatNtStatus(async_h.status);
    auto sentinel = OpenNtObject(nt_prefix + L"sentinel.bin", kRwAccess,
                                 kShareAll, kSyncFile);
    ASSERT_TRUE(sentinel.ok()) << FormatNtStatus(sentinel.status);
    LONGLONG sentinel_eof = kSeededFileSize;

    ASSERT_EQ(SetEndOfFileNt(target_w2.value->get(), 10000).status,
              STATUS_SUCCESS);

    struct SetSizeCase {
      const char *label;
      bool is_alloc;
      LONGLONG req_size;
      LONGLONG reply_eof;
      LONGLONG reply_alloc;
      DWORD expected_alloc;
    };
    constexpr SetSizeCase kCases[] = {
        {"ntfs_rounded_alloc_4097_to_8192", true, 4097, 8192, 8192, 8192u},
        {"fat_like_alloc_4097_eof_4097_alloc_8192", true, 4097, 4097, 8192,
         8192u},
        {"set_eof_5000_alloc_12288", false, 5000, 5000, 12288, 12288u},
        {"sparse_alloc_clamped_to_eof", true, 4096, 10000, 4096, 10000u},
    };
    for (const SetSizeCase &tc : kCases) {
      SCOPED_TRACE(tc.label);
      const size_t before =
          st->setfile_plans_consumed.load(std::memory_order_acquire);
      InjectedSetFilePlan plan{};
      plan.info_class =
          tc.is_alloc ? kFileAllocationInfoClass : kFileEndOfFileInfoClass;
      plan.flags = DOKAN_SETFILE_REPLY_HAS_SIZES;
      plan.end_of_file = tc.reply_eof;
      plan.allocation_size = tc.reply_alloc;
      ArmSetFilePlan(st, plan);
      const auto res =
          SetFileSizeNt(target_w2.value->get(), tc.req_size, tc.is_alloc);
      ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
      EXPECT_EQ(st->setfile_plans_consumed.load(std::memory_order_acquire),
                before + 1u);
      ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
          target_w2.value->get(), async_h.value->get(), tc.expected_alloc,
          timeout_ms));
      ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
          root_dos, target_w2.value->get(), sentinel.value->get(),
          &sentinel_eof, tc.reply_eof - 16, tc.reply_eof, timeout_ms));
    }

    // Concurrent write while FileAllocationInformation(4097) is deferred with
    // HAS_SIZES(8192, 8192) preserves max(reportedEof, concurrentWriteEnd) and
    // clamps AllocationSize >= reconciledEof.
    for (const LONGLONG write_end : {LONGLONG{12000}, LONGLONG{6000}}) {
      SCOPED_TRACE(::testing::Message()
                   << "concurrent_write_end=" << write_end);
      const LONGLONG expected_eof = (std::max)(LONGLONG{8192}, write_end);
      auto set_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
      ScopedWorker set_worker(timeout_ms);
      DeferredRawReplyGuard reply_guard{st};
      ArmDeferredOp(st, DeferredOpKind::kSetSize);
      ASSERT_TRUE(set_worker.Start([target_w1, set_status] {
        const auto res = SetAllocationSizeNt(target_w1->get(), 4097);
        set_status->store(res.status, std::memory_order_release);
      })) << FormatWin32Error(set_worker.last_error());
      ASSERT_EQ(::WaitForSingleObject(st->deferred_op_event.get(), timeout_ms),
                WAIT_OBJECT_0);
      ASSERT_NO_FATAL_FAILURE(
          WriteBytesAtOffsetNt(target_w2.value->get(), write_end - 16, 16u));
      ASSERT_TRUE(CompleteDeferredOpWithSizes(
          st, STATUS_SUCCESS, DOKAN_SETFILE_REPLY_HAS_SIZES, 8192, 8192));
      ASSERT_TRUE(set_worker.Join(timeout_ms))
          << FormatWin32Error(set_worker.last_error());
      ASSERT_EQ(set_status->load(std::memory_order_acquire), STATUS_SUCCESS);
      ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
          target_w2.value->get(), async_h.value->get(),
          static_cast<DWORD>(expected_eof), timeout_ms));
      ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
          root_dos, target_w2.value->get(), sentinel.value->get(),
          &sentinel_eof, expected_eof - 16, expected_eof, timeout_ms));
    }
  });
}

void ArmNameNotify(HANDLE root_dir, AsyncRequestGuard *guard) {
  guard->req->Reset();
  DWORD ignored = 0;
  constexpr DWORD kFilter =
      FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_FILE_NAME;
  const BOOL ok = ::ReadDirectoryChangesW(
      root_dir, guard->req->bytes(), guard->req->size(),
      /*bWatchSubtree=*/FALSE, kFilter, &ignored, &guard->req->ov, nullptr);
  ASSERT_TRUE(ok) << FormatWin32Error(::GetLastError());
  guard->req->pending = true;
}

void TriggerDirSentinelAndCheckRemoved(HANDLE root_dir,
                                       AsyncRequestGuard *guard,
                                       const std::wstring &nt_prefix,
                                       std::wstring_view watch_name,
                                       bool expect_removed, DWORD timeout_ms) {
  constexpr ULONG kDirOpts =
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
  auto barrier = fstest::core::NtCreateFilePath(
      nt_prefix + L"dir_sentinel", FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_DIRECTORY, kShareAll, fstest::nt::kFileOpenIf, kDirOpts);
  ASSERT_TRUE(barrier.ok()) << FormatNtStatus(barrier.status);
  barrier.value.reset();

  bool saw_removed = false;
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(root_dir, guard->req.get(), timeout_ms,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS)) << FormatWin32Error(err);
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(guard->req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    bool saw_barrier = false;
    for (const NotifyRecord &rec : records) {
      if (rec.action == FILE_ACTION_REMOVED &&
          EqualsIgnoreCase(rec.name, watch_name)) {
        saw_removed = true;
      }
      if (rec.action == FILE_ACTION_ADDED &&
          EqualsIgnoreCase(rec.name, L"dir_sentinel")) {
        saw_barrier = true;
      }
    }
    if (saw_barrier) {
      EXPECT_EQ(saw_removed, expect_removed)
          << "Unexpected FILE_ACTION_REMOVED state for "
          << fstest::core::WideToUtf8(watch_name);
      return;
    }
    ASSERT_NO_FATAL_FAILURE(ArmNameNotify(root_dir, guard));
  }
  FAIL() << "Did not observe dir_sentinel FILE_ACTION_ADDED barrier";
}

CleanupObservation CloseWithCleanupPlan(RawQueryPumpState *st, UniqueHandle *h,
                                        ULONG64 context, NTSTATUS status,
                                        ULONG flags, ULONG outcome) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->cleanup_obs.clear();
  }
  const size_t before =
      st->cleanup_plans_consumed.load(std::memory_order_acquire);
  InjectedCleanupPlan plan{};
  plan.context = context;
  plan.status = status;
  plan.flags = flags;
  plan.outcome = outcome;
  ArmCleanupPlan(st, plan);
  const HANDLE raw = h->release();
  EXPECT_NE(::CloseHandle(raw), FALSE) << FormatWin32Error(::GetLastError());
  EXPECT_EQ(st->cleanup_plans_consumed.load(std::memory_order_acquire),
            before + 1u);
  std::lock_guard<std::mutex> lock(st->mu);
  for (const CleanupObservation &obs : st->cleanup_obs) {
    if (obs.context == context) {
      EXPECT_EQ(obs.reserved0, 0u);
      return obs;
    }
  }
  ADD_FAILURE() << "Missing cleanup observation for context " << context;
  return CleanupObservation{};
}

TEST(FileInfoSuite, RawCleanupOutcomeControlsDeletePendingAndRemovalNotify) {
  static constexpr ACCESS_MASK kDirDocAccess =
      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  static constexpr ACCESS_MASK kDirRoAccess =
      FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  static constexpr ULONG kDirOpts =
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
  static constexpr ULONG kDirDocOpts =
      kDirOpts | fstest::nt::kFileDeleteOnClose;

  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &root_dos,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    const std::wstring subdir_nt = nt_prefix + L"subdir";
    auto root_dir =
        CreateWin32File(root_dos, FILE_LIST_DIRECTORY, kShareAll, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
    ASSERT_TRUE(root_dir.ok()) << FormatWin32Error(root_dir.error);
    AsyncRequestGuard notify_guard;
    notify_guard.handle = root_dir.value->get();
    notify_guard.req = std::make_unique<AsyncRequest>(4096u);
    ASSERT_TRUE(notify_guard.req->valid());

    // (1) Sole-handle DOC on \subdir -> DECLINED suppresses FILE_ACTION_REMOVED
    // and leaves \subdir reopenable.
    {
      SCOPED_TRACE("sole_doc_declined");
      auto h = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      const CleanupObservation obs =
          CloseWithCleanupPlan(st, &*h.value, kDirContext, STATUS_SUCCESS, 0u,
                               DOKAN_CLEANUP_OUTCOME_DECLINED);
      EXPECT_EQ(obs.file_flags, DOKAN_DELETE_ON_CLOSE);
      EXPECT_EQ(obs.cleanup_flags, 0u);
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/false, timeout_ms));
      auto reopen = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(reopen.ok()) << FormatNtStatus(reopen.status);
      ExpectDeletePending(reopen.value->get(), false);
    }

    // (2) Sibling-handle GAP-42: H1 (DOC) + H2 (non-DOC); H1 sees
    // HANDLE_DELETE_ON_CLOSE and FileFlags == 0, replies DECLINED -> H2 is not
    // delete-pending, H3 opens cleanly, H2 close emits no FILE_ACTION_REMOVED.
    {
      SCOPED_TRACE("sibling_doc_declined");
      auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
      auto h2 = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);

      const CleanupObservation obs1 =
          CloseWithCleanupPlan(st, &*h1.value, kDirContext, STATUS_SUCCESS, 0u,
                               DOKAN_CLEANUP_OUTCOME_DECLINED);
      EXPECT_EQ(obs1.file_flags, 0u);
      EXPECT_EQ(obs1.cleanup_flags, DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE);
      ExpectDeletePending(h2.value->get(), false);

      auto h3 = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h3.ok()) << FormatNtStatus(h3.status);
      h3.value.reset();

      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      const CleanupObservation obs2 =
          CloseWithCleanupPlan(st, &*h2.value, kDirContext, STATUS_SUCCESS, 0u,
                               DOKAN_CLEANUP_OUTCOME_UNKNOWN);
      EXPECT_EQ(obs2.file_flags, 0u);
      EXPECT_EQ(obs2.cleanup_flags, 0u);
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/false, timeout_ms));
    }

    // (3) Sibling ACCEPTED_PENDING keeps DeletePending == TRUE and blocks new
    // opens; final REMOVED emits FILE_ACTION_REMOVED.
    {
      SCOPED_TRACE("sibling_accepted_then_removed");
      auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
      auto h2 = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);

      const CleanupObservation obs1 =
          CloseWithCleanupPlan(st, &*h1.value, kDirContext, STATUS_SUCCESS, 0u,
                               DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING);
      EXPECT_EQ(obs1.file_flags, 0u);
      EXPECT_EQ(obs1.cleanup_flags, DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE);
      ExpectDeletePending(h2.value->get(), true);
      auto blocked = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      EXPECT_EQ(blocked.status, STATUS_DELETE_PENDING)
          << FormatNtStatus(blocked.status);

      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      const CleanupObservation obs2 =
          CloseWithCleanupPlan(st, &*h2.value, kDirContext, STATUS_SUCCESS, 0u,
                               DOKAN_CLEANUP_OUTCOME_REMOVED);
      EXPECT_EQ(obs2.file_flags, DOKAN_DELETE_ON_CLOSE);
      EXPECT_EQ(obs2.cleanup_flags, 0u);
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/true, timeout_ms));
    }

    // (4) Prior SetDisposition(TRUE) is preserved when a second DOC handle (h2)
    // or a non-DOC handle (h3) replies DECLINED on non-final cleanup.
    {
      SCOPED_TRACE("prior_disposition_preserved");
      auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
      auto h2 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);
      auto h3 = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h3.ok()) << FormatNtStatus(h3.status);

      InjectedSetFilePlan disp_plan{};
      disp_plan.context = kDirContext;
      disp_plan.info_class = kFileDispositionInfoClass;
      ArmSetFilePlan(st, disp_plan);
      ASSERT_EQ(SetDisposition(h1.value->get(), true).status, STATUS_SUCCESS);
      ExpectDeletePending(h1.value->get(), true);

      static_cast<void>(CloseWithCleanupPlan(st, &*h2.value, kDirContext,
                                             STATUS_SUCCESS, 0u,
                                             DOKAN_CLEANUP_OUTCOME_DECLINED));
      ExpectDeletePending(h1.value->get(), true);
      static_cast<void>(CloseWithCleanupPlan(st, &*h3.value, kDirContext,
                                             STATUS_SUCCESS, 0u,
                                             DOKAN_CLEANUP_OUTCOME_DECLINED));
      ExpectDeletePending(h1.value->get(), true);

      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      static_cast<void>(CloseWithCleanupPlan(st, &*h1.value, kDirContext,
                                             STATUS_SUCCESS, 0u,
                                             DOKAN_CLEANUP_OUTCOME_REMOVED));
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/true, timeout_ms));
    }

    // (5) Non-final REMOVED does not latch FinalDeleteCompleted (verified by
    // declining the subsequent final cleanup).
    {
      SCOPED_TRACE("non_final_removed_ignored");
      auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
      auto h2 = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);

      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      static_cast<void>(CloseWithCleanupPlan(st, &*h1.value, kDirContext,
                                             STATUS_SUCCESS, 0u,
                                             DOKAN_CLEANUP_OUTCOME_REMOVED));
      static_cast<void>(CloseWithCleanupPlan(st, &*h2.value, kDirContext,
                                             STATUS_SUCCESS, 0u,
                                             DOKAN_CLEANUP_OUTCOME_DECLINED));
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/false, timeout_ms));
    }

    // (6) Invalid Flags != 0 or Outcome > REMOVED are treated as UNKNOWN
    // (preserving final-delete FILE_ACTION_REMOVED and outward STATUS_SUCCESS).
    struct InvalidCleanupCase {
      const char *label;
      ULONG flags;
      ULONG outcome;
    };
    constexpr InvalidCleanupCase kInvalid[] = {
        {"nonzero_flags_with_declined", 1u, DOKAN_CLEANUP_OUTCOME_DECLINED},
        {"outcome_4", 0u, 4u},
        {"outcome_max", 0u, 0xFFFFFFFFu},
    };
    for (const InvalidCleanupCase &tc : kInvalid) {
      SCOPED_TRACE(tc.label);
      auto h = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      static_cast<void>(CloseWithCleanupPlan(
          st, &*h.value, kDirContext, STATUS_SUCCESS, tc.flags, tc.outcome));
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/true, timeout_ms));
    }

    // (7) Failed cleanup reply status ignores DECLINED (keeps DeletePending)
    // and REMOVED (suppresses FILE_ACTION_REMOVED) while keeping outward
    // IRP_MJ_CLEANUP successful.
    {
      SCOPED_TRACE("failed_status_ignores_outcome");
      auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
      ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
      auto h2 = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
      ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);

      static_cast<void>(CloseWithCleanupPlan(st, &*h1.value, kDirContext,
                                             STATUS_INSUFFICIENT_RESOURCES, 0u,
                                             DOKAN_CLEANUP_OUTCOME_DECLINED));
      ExpectDeletePending(h2.value->get(), true);

      ASSERT_NO_FATAL_FAILURE(
          ArmNameNotify(root_dir.value->get(), &notify_guard));
      static_cast<void>(CloseWithCleanupPlan(st, &*h2.value, kDirContext,
                                             STATUS_INSUFFICIENT_RESOURCES, 0u,
                                             DOKAN_CLEANUP_OUTCOME_REMOVED));
      ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
          root_dir.value->get(), &notify_guard, nt_prefix, L"subdir",
          /*expect_removed=*/false, timeout_ms));
    }
  });

  // (8) On a section-pinned FCB (OpenCount >= 1 after the last handle closes),
  // final DECLINED clears DELETE_PENDING so reopening succeeds, while final
  // ACCEPTED_PENDING suppresses FILE_ACTION_REMOVED and keeps DELETE_PENDING.
  for (const bool accept_pending : {false, true}) {
    SCOPED_TRACE(accept_pending ? "mapped_final_accepted_pending"
                                : "mapped_final_declined");
    RunWithRawQuerySession(
        [accept_pending](RawQueryPumpState *st, const std::wstring &root_dos,
                         const std::wstring &nt_prefix, DWORD timeout_ms) {
          st->isolate_filter_probes.store(true, std::memory_order_release);
          const std::wstring target_nt = nt_prefix + L"target.bin";
          constexpr ACCESS_MASK kDocAccess =
              FILE_READ_DATA | DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
          constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                                      fstest::nt::kFileSynchronousIoNonalert;
          auto root_dir = CreateWin32File(
              root_dos, FILE_LIST_DIRECTORY, kShareAll, OPEN_EXISTING,
              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
          ASSERT_TRUE(root_dir.ok()) << FormatWin32Error(root_dir.error);
          AsyncRequestGuard notify_guard;
          notify_guard.handle = root_dir.value->get();
          notify_guard.req = std::make_unique<AsyncRequest>(4096u);
          ASSERT_TRUE(notify_guard.req->valid());

          auto h = OpenNtObject(target_nt, kDocAccess, kShareAll,
                                kFileOpts | fstest::nt::kFileDeleteOnClose);
          ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
          UniqueHandle sec(::CreateFileMappingW(
              h.value->get(), nullptr, PAGE_READONLY, 0, 4096, nullptr));
          ASSERT_TRUE(sec.valid()) << FormatWin32Error(::GetLastError());
          UniqueViewOfFile view(
              ::MapViewOfFile(sec.get(), FILE_MAP_READ, 0, 0, 4096));
          ASSERT_TRUE(view.valid()) << FormatWin32Error(::GetLastError());

          ASSERT_NO_FATAL_FAILURE(
              ArmNameNotify(root_dir.value->get(), &notify_guard));
          const ULONG outcome = accept_pending
                                    ? DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING
                                    : DOKAN_CLEANUP_OUTCOME_DECLINED;
          const CleanupObservation obs = CloseWithCleanupPlan(
              st, &*h.value, kTargetContext, STATUS_SUCCESS, 0u, outcome);
          EXPECT_EQ(obs.file_flags, DOKAN_DELETE_ON_CLOSE);
          EXPECT_EQ(obs.cleanup_flags, 0u);
          ASSERT_NO_FATAL_FAILURE(TriggerDirSentinelAndCheckRemoved(
              root_dir.value->get(), &notify_guard, nt_prefix, L"target.bin",
              /*expect_removed=*/false, timeout_ms));

          auto reopen =
              OpenNtObject(target_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, kFileOpts);
          if (accept_pending) {
            EXPECT_EQ(reopen.status, STATUS_DELETE_PENDING)
                << FormatNtStatus(reopen.status);
          } else {
            ASSERT_TRUE(reopen.ok()) << FormatNtStatus(reopen.status);
            ExpectDeletePending(reopen.value->get(), false);
          }
          reopen.value.reset();
          view.reset();
          sec.reset();
        });
  }
}

void StartDeferredDirClose(RawQueryPumpState *st, UniqueHandle *h,
                           ScopedWorker *worker,
                           const std::shared_ptr<std::atomic<bool>> &close_ok,
                           DWORD timeout_ms, ULONG64 *serial_out) {
  size_t prev_count = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    prev_count = st->deferred_cleanup_serials.size();
    ::ResetEvent(st->deferred_cleanup_event.get());
    st->defer_cleanup_context = kDirContext;
    st->defer_cleanup_remaining = 1u;
  }
  const HANDLE raw = h->release();
  if (!worker->Start([raw, close_ok] {
        const BOOL ok = ::CloseHandle(raw);
        close_ok->store(ok != FALSE, std::memory_order_release);
      })) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->defer_cleanup_remaining = 0u;
    }
    static_cast<void>(::CloseHandle(raw));
    FAIL() << FormatWin32Error(worker->last_error());
  }
  const std::array<HANDLE, 2> waits = {
      {st->deferred_cleanup_event.get(), worker->native_handle()}};
  const DWORD wait_rc =
      ::WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(),
                               /*bWaitAll=*/FALSE, timeout_ms);
  ASSERT_EQ(wait_rc, WAIT_OBJECT_0);
  std::lock_guard<std::mutex> lock(st->mu);
  ASSERT_EQ(st->deferred_cleanup_serials.size(), prev_count + 1u);
  *serial_out = st->deferred_cleanup_serials.back();
}

void VerifyFinalDirSiblingState(RawQueryPumpState *st,
                                const std::wstring &subdir_nt,
                                UniqueHandle *sibling, bool expect_pending) {
  constexpr ACCESS_MASK kDirRoAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kDirOpts =
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
  ExpectDeletePending(sibling->get(), expect_pending);
  auto reopen = OpenNtObject(subdir_nt, kDirRoAccess, kShareAll, kDirOpts);
  if (expect_pending) {
    EXPECT_EQ(reopen.status, STATUS_DELETE_PENDING)
        << FormatNtStatus(reopen.status);
  } else {
    EXPECT_TRUE(reopen.ok()) << FormatNtStatus(reopen.status);
  }
  reopen.value.reset();
  const ULONG final_outcome = expect_pending ? DOKAN_CLEANUP_OUTCOME_REMOVED
                                             : DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  const CleanupObservation final_obs = CloseWithCleanupPlan(
      st, sibling, kDirContext, STATUS_SUCCESS, 0u, final_outcome);
  EXPECT_EQ(final_obs.file_flags, expect_pending ? DOKAN_DELETE_ON_CLOSE : 0u);
  EXPECT_EQ(final_obs.cleanup_flags, 0u);
}

void RunTwoDocOrderingCase(RawQueryPumpState *st, const std::wstring &subdir_nt,
                           DWORD timeout_ms, bool complete_h1_first,
                           ULONG first_outcome, ULONG second_outcome,
                           bool cancel_before_replies, bool expect_pending) {
  constexpr ACCESS_MASK kDirDocAccess =
      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kDirOpts =
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
  constexpr ULONG kDirDocOpts = kDirOpts | fstest::nt::kFileDeleteOnClose;

  auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
  ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
  auto h2 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
  ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);
  auto h3 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirOpts);
  ASSERT_TRUE(h3.ok()) << FormatNtStatus(h3.status);

  auto ok1 = std::make_shared<std::atomic<bool>>(false);
  auto ok2 = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker w1(timeout_ms);
  ScopedWorker w2(timeout_ms);
  DeferredRawReplyGuard reply_guard{st};
  ULONG64 s1 = 0;
  ULONG64 s2 = 0;
  ASSERT_NO_FATAL_FAILURE(
      StartDeferredDirClose(st, &*h1.value, &w1, ok1, timeout_ms, &s1));
  ASSERT_NO_FATAL_FAILURE(
      StartDeferredDirClose(st, &*h2.value, &w2, ok2, timeout_ms, &s2));

  if (cancel_before_replies) {
    const size_t before =
        st->setfile_plans_consumed.load(std::memory_order_acquire);
    InjectedSetFilePlan disp_plan{};
    disp_plan.context = kDirContext;
    disp_plan.info_class = kFileDispositionInfoClass;
    ArmSetFilePlan(st, disp_plan);
    ASSERT_EQ(SetDisposition(h3.value->get(), false).status, STATUS_SUCCESS);
    EXPECT_EQ(st->setfile_plans_consumed.load(std::memory_order_acquire),
              before + 1u);
    ExpectDeletePending(h3.value->get(), false);
  }

  const ULONG64 first_serial = complete_h1_first ? s1 : s2;
  const ULONG64 second_serial = complete_h1_first ? s2 : s1;
  ScopedWorker &first_worker = complete_h1_first ? w1 : w2;
  ScopedWorker &second_worker = complete_h1_first ? w2 : w1;
  ASSERT_TRUE(
      CompleteDeferredCleanup(st, first_serial, STATUS_SUCCESS, first_outcome));
  ASSERT_TRUE(first_worker.Join(timeout_ms))
      << FormatWin32Error(first_worker.last_error());
  if (!cancel_before_replies) {
    // While the second provisional DOC cleanup is still in flight (or after the
    // first committed ACCEPTED_PENDING), h3 must remain delete-pending.
    ExpectDeletePending(h3.value->get(), true);
  }

  ASSERT_TRUE(CompleteDeferredCleanup(st, second_serial, STATUS_SUCCESS,
                                      second_outcome));
  ASSERT_TRUE(second_worker.Join(timeout_ms))
      << FormatWin32Error(second_worker.last_error());
  EXPECT_TRUE(ok1->load(std::memory_order_acquire));
  EXPECT_TRUE(ok2->load(std::memory_order_acquire));
  ASSERT_NO_FATAL_FAILURE(
      VerifyFinalDirSiblingState(st, subdir_nt, &*h3.value, expect_pending));
}

void RunDocDispositionOrderingCase(RawQueryPumpState *st,
                                   const std::wstring &subdir_nt,
                                   DWORD timeout_ms, bool request_delete,
                                   NTSTATUS disp_status, ULONG h1_outcome,
                                   bool expect_pending) {
  constexpr ACCESS_MASK kDirDocAccess =
      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kDirOpts =
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
  constexpr ULONG kDirDocOpts = kDirOpts | fstest::nt::kFileDeleteOnClose;

  auto h1 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirDocOpts);
  ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
  auto h3 = OpenNtObject(subdir_nt, kDirDocAccess, kShareAll, kDirOpts);
  ASSERT_TRUE(h3.ok()) << FormatNtStatus(h3.status);

  auto ok1 = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker w1(timeout_ms);
  DeferredRawReplyGuard reply_guard{st};
  ULONG64 s1 = 0;
  ASSERT_NO_FATAL_FAILURE(
      StartDeferredDirClose(st, &*h1.value, &w1, ok1, timeout_ms, &s1));

  const size_t before =
      st->setfile_plans_consumed.load(std::memory_order_acquire);
  InjectedSetFilePlan disp_plan{};
  disp_plan.context = kDirContext;
  disp_plan.info_class = kFileDispositionInfoClass;
  disp_plan.status = disp_status;
  ArmSetFilePlan(st, disp_plan);
  ASSERT_EQ(SetDisposition(h3.value->get(), request_delete).status,
            disp_status);
  EXPECT_EQ(st->setfile_plans_consumed.load(std::memory_order_acquire),
            before + 1u);

  ASSERT_TRUE(CompleteDeferredCleanup(st, s1, STATUS_SUCCESS, h1_outcome));
  ASSERT_TRUE(w1.Join(timeout_ms)) << FormatWin32Error(w1.last_error());
  EXPECT_TRUE(ok1->load(std::memory_order_acquire));
  ASSERT_NO_FATAL_FAILURE(
      VerifyFinalDirSiblingState(st, subdir_nt, &*h3.value, expect_pending));
}

TEST(FileInfoSuite, RawCleanupOutcomeConcurrentDocAndDispositionOrdering) {
  RunWithRawQuerySession([](RawQueryPumpState *st, const std::wstring &,
                            const std::wstring &nt_prefix, DWORD timeout_ms) {
    st->isolate_filter_probes.store(true, std::memory_order_release);
    const std::wstring subdir_nt = nt_prefix + L"subdir";

    {
      SCOPED_TRACE("h2_accepted_then_h1_declined");
      ASSERT_NO_FATAL_FAILURE(RunTwoDocOrderingCase(
          st, subdir_nt, timeout_ms, /*complete_h1_first=*/false,
          DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING,
          DOKAN_CLEANUP_OUTCOME_DECLINED, /*cancel_before_replies=*/false,
          /*expect_pending=*/true));
    }
    {
      SCOPED_TRACE("h1_declined_then_h2_accepted");
      ASSERT_NO_FATAL_FAILURE(RunTwoDocOrderingCase(
          st, subdir_nt, timeout_ms, /*complete_h1_first=*/true,
          DOKAN_CLEANUP_OUTCOME_DECLINED,
          DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING,
          /*cancel_before_replies=*/false, /*expect_pending=*/true));
    }
    {
      SCOPED_TRACE("h1_declined_then_h2_declined");
      ASSERT_NO_FATAL_FAILURE(RunTwoDocOrderingCase(
          st, subdir_nt, timeout_ms, /*complete_h1_first=*/true,
          DOKAN_CLEANUP_OUTCOME_DECLINED, DOKAN_CLEANUP_OUTCOME_DECLINED,
          /*cancel_before_replies=*/false, /*expect_pending=*/false));
    }
    {
      SCOPED_TRACE("set_false_ok_then_two_doc_accepted");
      ASSERT_NO_FATAL_FAILURE(RunTwoDocOrderingCase(
          st, subdir_nt, timeout_ms, /*complete_h1_first=*/false,
          DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING,
          DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING,
          /*cancel_before_replies=*/true, /*expect_pending=*/false));
    }
    {
      SCOPED_TRACE("set_true_ok_then_h1_declined");
      ASSERT_NO_FATAL_FAILURE(RunDocDispositionOrderingCase(
          st, subdir_nt, timeout_ms, /*request_delete=*/true, STATUS_SUCCESS,
          DOKAN_CLEANUP_OUTCOME_DECLINED, /*expect_pending=*/true));
    }
    {
      SCOPED_TRACE("set_true_not_empty_then_h1_declined");
      ASSERT_NO_FATAL_FAILURE(RunDocDispositionOrderingCase(
          st, subdir_nt, timeout_ms, /*request_delete=*/true,
          STATUS_DIRECTORY_NOT_EMPTY, DOKAN_CLEANUP_OUTCOME_DECLINED,
          /*expect_pending=*/false));
    }
    {
      SCOPED_TRACE("set_false_ok_then_h1_accepted");
      ASSERT_NO_FATAL_FAILURE(RunDocDispositionOrderingCase(
          st, subdir_nt, timeout_ms, /*request_delete=*/false, STATUS_SUCCESS,
          DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING, /*expect_pending=*/false));
    }
  });
}

// ---------------------------------------------------------------------------
// Metadata StructSize, HAS_EFFECTIVE_ACCESS, and PFillFindStreamData contract
// ---------------------------------------------------------------------------

enum class FileInfoContractMode : int {
  kDefault = 0,
  kClearZero,
  kHasEffectiveAccessZero,
  kHasEffectiveAccessReadOnly,
  kClearNonZeroAccess,
  kUnknownFlagBit1,
  kUnknownFlagBit31WithValid,
};

constexpr ACCESS_MASK kReadOnlyEffectiveAccess =
    FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

struct FileInfoContractState {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<FileInfoContractMode> ea_mode{FileInfoContractMode::kDefault};
  std::atomic<FileInfoContractMode> disp_mode{FileInfoContractMode::kDefault};
  std::atomic<bool> record_basic{false};
  std::atomic<int> bad_init_count{0};
  std::atomic<int> ea_calls{0};
  std::atomic<int> nested_disp_gfi_calls{0};
  std::atomic<int> set_disp_calls{0};
  std::mutex mu;
  ULONG last_nested_struct_size = 0u;
  bool last_nested_body_zero = false;
  std::vector<DOKAN_BASIC_INFORMATION> basic_records;
};

bool IsDokanFileInfoBodyZero(const DOKAN_FILE_INFORMATION &info) noexcept {
  const auto *raw = reinterpret_cast<const uint8_t *>(&info);
  for (size_t i = sizeof(info.StructSize); i < sizeof(info); ++i) {
    if (raw[i] != 0u) {
      return false;
    }
  }
  return true;
}

void ApplyFileInfoContractMode(FileInfoContractMode mode,
                               PDOKAN_FILE_INFORMATION buf) noexcept {
  switch (mode) {
    case FileInfoContractMode::kDefault:
    case FileInfoContractMode::kClearZero:
      buf->Flags = 0u;
      buf->EffectiveAccess = 0u;
      break;
    case FileInfoContractMode::kHasEffectiveAccessZero:
      buf->Flags = DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS;
      buf->EffectiveAccess = 0u;
      break;
    case FileInfoContractMode::kHasEffectiveAccessReadOnly:
      buf->Flags = DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS;
      buf->EffectiveAccess = kReadOnlyEffectiveAccess;
      break;
    case FileInfoContractMode::kClearNonZeroAccess:
      buf->Flags = 0u;
      buf->EffectiveAccess = FILE_READ_DATA;
      break;
    case FileInfoContractMode::kUnknownFlagBit1:
      buf->Flags = 1u << 1;
      buf->EffectiveAccess = 0u;
      break;
    case FileInfoContractMode::kUnknownFlagBit31WithValid:
      buf->Flags = DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS | (1u << 31);
      buf->EffectiveAccess = 0u;
      break;
  }
}

NTSTATUS DOKAN_CALLBACK ContractGetFileInfo(LPCWSTR path,
                                            PDOKAN_FILE_INFORMATION buf,
                                            const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<FileInfoContractState>(
      ControllableFs::UserDataFromInfo(info));
  if (buf == nullptr) {
    st->bad_init_count.fetch_add(1, std::memory_order_release);
    return STATUS_INVALID_PARAMETER;
  }
  const bool body_zero = IsDokanFileInfoBodyZero(*buf);
  if (buf->StructSize != DOKAN_FILE_INFORMATION_V3_0_SIZE || !body_zero) {
    st->bad_init_count.fetch_add(1, std::memory_order_release);
  }
  const ULONG initial_size = buf->StructSize;
  const NTSTATUS rc = st->orig.GetFileInformation(path, buf, info);
  if (rc != STATUS_SUCCESS || info->ProcessId != st->self_pid) {
    return rc;
  }
  const std::wstring key = ControllableFs::NormalizeKey(path);
  if (key == L"\\EA_TARGET.BIN") {
    const FileInfoContractMode mode =
        st->ea_mode.load(std::memory_order_acquire);
    if (mode != FileInfoContractMode::kDefault) {
      ApplyFileInfoContractMode(mode, buf);
      st->ea_calls.fetch_add(1, std::memory_order_release);
    }
  } else if (key == L"\\DISP_TARGET.BIN" &&
             (info->Flags & DOKAN_FILE_INFO_FLAG_NESTED) != 0u) {
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->last_nested_struct_size = initial_size;
      st->last_nested_body_zero = body_zero;
    }
    ApplyFileInfoContractMode(st->disp_mode.load(std::memory_order_acquire),
                              buf);
    st->nested_disp_gfi_calls.fetch_add(1, std::memory_order_release);
  }
  return rc;
}

NTSTATUS DOKAN_CALLBACK
ContractSetBasicInfo(LPCWSTR path, const DOKAN_BASIC_INFORMATION *basic,
                     const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<FileInfoContractState>(
      ControllableFs::UserDataFromInfo(info));
  if (basic == nullptr) {
    st->bad_init_count.fetch_add(1, std::memory_order_release);
    return STATUS_INVALID_PARAMETER;
  }
  if (basic->StructSize != DOKAN_BASIC_INFORMATION_V3_0_SIZE) {
    st->bad_init_count.fetch_add(1, std::memory_order_release);
  } else if (st->record_basic.load(std::memory_order_acquire) &&
             info->ProcessId == st->self_pid &&
             ControllableFs::NormalizeKey(path) == L"\\BASIC_TARGET.BIN") {
    std::lock_guard<std::mutex> lock(st->mu);
    st->basic_records.push_back(*basic);
  }
  return st->orig.SetFileBasicInformation(path, basic, info);
}

NTSTATUS DOKAN_CALLBACK ContractSetDisposition(LPCWSTR path, ULONG flags,
                                               const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<FileInfoContractState>(
      ControllableFs::UserDataFromInfo(info));
  if (info->ProcessId == st->self_pid &&
      ControllableFs::NormalizeKey(path) == L"\\DISP_TARGET.BIN") {
    st->set_disp_calls.fetch_add(1, std::memory_order_release);
  }
  return st->orig.SetFileDisposition(path, flags, info);
}

void VerifyFileStatEffectiveAccess(HANDLE h_ea, FileInfoContractState *st) {
  struct StatCase {
    const char *label;
    FileInfoContractMode mode;
    NTSTATUS expected_status;
    ACCESS_MASK expected_access;
  };
  const StatCase kCases[] = {
      {"clear_defaults_all", FileInfoContractMode::kClearZero, STATUS_SUCCESS,
       FILE_ALL_ACCESS},
      {"flag_preserves_zero", FileInfoContractMode::kHasEffectiveAccessZero,
       STATUS_SUCCESS, 0u},
      {"flag_preserves_ro", FileInfoContractMode::kHasEffectiveAccessReadOnly,
       STATUS_SUCCESS, kReadOnlyEffectiveAccess},
      {"clear_nonzero_rejected", FileInfoContractMode::kClearNonZeroAccess,
       STATUS_INVALID_PARAMETER, 0u},
      {"unknown_bit1_rejected", FileInfoContractMode::kUnknownFlagBit1,
       STATUS_INVALID_PARAMETER, 0u},
      {"unknown_bit31_rejected",
       FileInfoContractMode::kUnknownFlagBit31WithValid,
       STATUS_INVALID_PARAMETER, 0u},
  };
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.label);
    st->ea_mode.store(tc.mode, std::memory_order_release);
    const auto stat_res = QueryFixedFileInfo<fstest::nt::FileStatInfo>(
        h_ea, FileInfoClass::FileStatInformation);
    const auto stat_lx_res = QueryFixedFileInfo<fstest::nt::FileStatLxInfo>(
        h_ea, FileInfoClass::FileStatLxInformation);
    st->ea_mode.store(FileInfoContractMode::kDefault,
                      std::memory_order_release);
    EXPECT_EQ(stat_res.status, tc.expected_status)
        << FormatNtStatus(stat_res.status);
    EXPECT_EQ(stat_lx_res.status, tc.expected_status)
        << FormatNtStatus(stat_lx_res.status);
    if (tc.expected_status == STATUS_SUCCESS && stat_res.ok() &&
        stat_lx_res.ok()) {
      EXPECT_EQ(stat_res.value->effective_access, tc.expected_access);
      EXPECT_EQ(stat_lx_res.value->effective_access, tc.expected_access);
    }
  }
}

void VerifySetBasicInfoLayout(const ScopedMount &mount,
                              FileInfoContractState *st) {
  auto h_basic = CreateWin32File(
      mount.Path(L"basic_target.bin"),
      FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h_basic.ok()) << FormatWin32Error(h_basic.error);

  fstest::nt::FileBasicInfo first{};
  std::memset(&first, 0xCC, sizeof(first));
  first.creation_time.QuadPart = 0x01D9111122223333LL;
  first.last_access_time.QuadPart = 0x01D9444455556666LL;
  first.last_write_time.QuadPart = 0x01D9777788889999LL;
  first.change_time.QuadPart = 0x01D9AAAABBBBCCCCLL;
  first.file_attributes = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN;

  fstest::nt::FileBasicInfo sentinels{};
  sentinels.creation_time.QuadPart = -1;
  sentinels.last_access_time.QuadPart = -2;
  sentinels.last_write_time.QuadPart = 0;
  sentinels.change_time.QuadPart = -1;
  sentinels.file_attributes = 0u;

  st->record_basic.store(true, std::memory_order_release);
  const auto r1 = SetFixedFileInfo(h_basic.value->get(),
                                   FileInfoClass::FileBasicInformation, first);
  const auto r2 = SetFixedFileInfo(
      h_basic.value->get(), FileInfoClass::FileBasicInformation, sentinels);
  st->record_basic.store(false, std::memory_order_release);
  EXPECT_EQ(r1.status, STATUS_SUCCESS) << FormatNtStatus(r1.status);
  EXPECT_EQ(r2.status, STATUS_SUCCESS) << FormatNtStatus(r2.status);

  std::lock_guard<std::mutex> lock(st->mu);
  ASSERT_EQ(st->basic_records.size(), 2u);
  EXPECT_EQ(st->basic_records[0].StructSize, 40u);
  EXPECT_EQ(st->basic_records[0].FileAttributes,
            static_cast<ULONG>(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN));
  EXPECT_EQ(st->basic_records[0].CreationTime.QuadPart, 0x01D9111122223333LL);
  EXPECT_EQ(st->basic_records[0].LastAccessTime.QuadPart, 0x01D9444455556666LL);
  EXPECT_EQ(st->basic_records[0].LastWriteTime.QuadPart, 0x01D9777788889999LL);
  EXPECT_EQ(st->basic_records[0].ChangeTime.QuadPart, 0x01D9AAAABBBBCCCCLL);

  EXPECT_EQ(st->basic_records[1].StructSize, 40u);
  EXPECT_EQ(st->basic_records[1].FileAttributes, 0u);
  EXPECT_EQ(st->basic_records[1].CreationTime.QuadPart, -1);
  EXPECT_EQ(st->basic_records[1].LastAccessTime.QuadPart, -2);
  EXPECT_EQ(st->basic_records[1].LastWriteTime.QuadPart, 0);
  EXPECT_EQ(st->basic_records[1].ChangeTime.QuadPart, -1);
}

TEST(FileInfoSuite, GetFileInformationStructSizeAndEffectiveAccessContract) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"FileInfoAbiVol");
  fs->SeedFile(L"\\ea_target.bin", {'e', 'a'});
  fs->SeedFile(L"\\basic_target.bin", {'b'});
  fs->SeedFile(L"\\disp_target.bin", {'d'});

  auto st = std::make_shared<FileInfoContractState>();
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) {
    st->orig = *ops;
    ops->GetFileInformation = ContractGetFileInfo;
    ops->SetFileBasicInformation = ContractSetBasicInfo;
    ops->SetFileDisposition = ContractSetDisposition;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Open before arming ea_mode so open-time minifilter queries succeed.
  auto h_ea = CreateWin32File(mount.Path(L"ea_target.bin"),
                              FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE,
                              kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h_ea.ok()) << FormatWin32Error(h_ea.error);

  // Flag/EffectiveAccess validation applies on every info class (all OS builds,
  // including Windows Server 2016 before FileStatInformation).
  const std::pair<FileInfoContractMode, NTSTATUS> kBasicCases[] = {
      {FileInfoContractMode::kClearZero, STATUS_SUCCESS},
      {FileInfoContractMode::kHasEffectiveAccessZero, STATUS_SUCCESS},
      {FileInfoContractMode::kHasEffectiveAccessReadOnly, STATUS_SUCCESS},
      {FileInfoContractMode::kClearNonZeroAccess, STATUS_INVALID_PARAMETER},
      {FileInfoContractMode::kUnknownFlagBit1, STATUS_INVALID_PARAMETER},
      {FileInfoContractMode::kUnknownFlagBit31WithValid,
       STATUS_INVALID_PARAMETER},
  };
  for (const auto &[mode, expected] : kBasicCases) {
    SCOPED_TRACE(static_cast<int>(mode));
    const int before = st->ea_calls.load(std::memory_order_acquire);
    st->ea_mode.store(mode, std::memory_order_release);
    const auto res = QueryFixedFileInfo<fstest::nt::FileBasicInfo>(
        h_ea.value->get(), FileInfoClass::FileBasicInformation);
    st->ea_mode.store(FileInfoContractMode::kDefault,
                      std::memory_order_release);
    EXPECT_GT(st->ea_calls.load(std::memory_order_acquire), before);
    EXPECT_EQ(res.status, expected) << FormatNtStatus(res.status);
  }

  if (fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1809) {
    ASSERT_NO_FATAL_FAILURE(
        VerifyFileStatEffectiveAccess(h_ea.value->get(), st.get()));
  } else {
    ::testing::Test::RecordProperty("file_stat_skipped",
                                    "requires_win10_1809_plus");
  }
  h_ea.value->reset();

  ASSERT_NO_FATAL_FAILURE(VerifySetBasicInfoLayout(mount, st.get()));

  // Nested GetFileInformation in dokan/setfile.c receives StructSize == 80 and
  // rejects invalid Flags / unflagged EffectiveAccess before
  // SetFileDisposition.
  auto h_disp =
      CreateWin32File(mount.Path(L"disp_target.bin"),
                      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h_disp.ok()) << FormatWin32Error(h_disp.error);
  for (const FileInfoContractMode bad_mode :
       {FileInfoContractMode::kUnknownFlagBit1,
        FileInfoContractMode::kClearNonZeroAccess}) {
    st->disp_mode.store(bad_mode, std::memory_order_release);
    const auto r = SetDisposition(h_disp.value->get(), true);
    EXPECT_EQ(r.status, STATUS_INVALID_PARAMETER) << FormatNtStatus(r.status);
    EXPECT_EQ(st->set_disp_calls.load(std::memory_order_acquire), 0);
  }
  st->disp_mode.store(FileInfoContractMode::kHasEffectiveAccessZero,
                      std::memory_order_release);
  const auto ok_disp = SetDisposition(h_disp.value->get(), true);
  EXPECT_EQ(ok_disp.status, STATUS_SUCCESS) << FormatNtStatus(ok_disp.status);
  EXPECT_EQ(st->set_disp_calls.load(std::memory_order_acquire), 1);
  EXPECT_GE(st->nested_disp_gfi_calls.load(std::memory_order_acquire), 3);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    EXPECT_EQ(st->last_nested_struct_size, 80u);
    EXPECT_TRUE(st->last_nested_body_zero);
  }
  h_disp.value->reset();

  EXPECT_EQ(st->bad_init_count.load(std::memory_order_acquire), 0);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

enum class StreamFillCase : int {
  kIdle = 0,
  kNullStreamDataIgnoreError,
  kNullFileInfoAndZeroCtx,
  kStructSizeZero,
  kStructSizeZeroReturnOverflow,
  kStructSizeShort,
  kStructSizeMisaligned4,
  kStructSizeMisaligned1,
  kNonZeroTailFirstByte,
  kNonZeroTailLastByte,
  kNonZeroFlags,
  kNonNullReservedPtr,
  kNullStreamName,
  kEmptyStreamName,
  kNameTooLongAndLatch,
  kZeroedExtendedTail,
  kOverflowPropagate,
  kOverflowReturnSuccess,
};

struct StreamFillState {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<StreamFillCase> mode{StreamFillCase::kIdle};
  std::atomic<PFillFindStreamData> saved_fill{nullptr};
  std::atomic<bool> probe_fill_in_gfi{false};
  std::atomic<NTSTATUS> gfi_fill_rc{STATUS_SUCCESS};
  std::atomic<int> bad_file_info_count{0};
  std::mutex mu;
  std::vector<NTSTATUS> fill_rcs;
};

constexpr size_t kStreamExtTailBytes = 16u;
static_assert(offsetof(fstest::nt::FileStreamInfo, stream_name) == 24u);
static_assert(sizeof(fstest::nt::FileStreamInfo) == 32u);

NTSTATUS InvokeExtendedStreamFill(PFillFindStreamData fill,
                                  const DOKAN_STREAM_DATA &entry,
                                  size_t dirty_tail_offset, uint8_t dirty_byte,
                                  const DOKAN_FILE_INFO *info) {
  constexpr size_t kTotal = sizeof(DOKAN_STREAM_DATA) + kStreamExtTailBytes;
  static_assert((kTotal % sizeof(uint64_t)) == 0u);
  std::vector<uint64_t> words(kTotal / sizeof(uint64_t), 0u);
  auto *raw = reinterpret_cast<uint8_t *>(words.data());
  std::memcpy(raw, &entry, sizeof(entry));
  if (dirty_byte != 0u && dirty_tail_offset < kStreamExtTailBytes) {
    raw[sizeof(DOKAN_STREAM_DATA) + dirty_tail_offset] = dirty_byte;
  }
  return fill(reinterpret_cast<const DOKAN_STREAM_DATA *>(raw), info);
}

NTSTATUS RunSingleInvalidStreamCase(StreamFillCase mode,
                                    PFillFindStreamData fill,
                                    const DOKAN_FILE_INFO *info,
                                    std::vector<NTSTATUS> *rcs) {
  int sentinel = 0;
  DOKAN_STREAM_DATA entry{};
  entry.StructSize = static_cast<ULONG>(sizeof(entry));
  entry.StreamSize.QuadPart = 10;
  entry.StreamName = L"::$DATA";
  size_t dirty_off = 0u;
  uint8_t dirty_byte = 0u;

  switch (mode) {
    case StreamFillCase::kStructSizeZero:
    case StreamFillCase::kStructSizeZeroReturnOverflow:
      entry.StructSize = 0u;
      break;
    case StreamFillCase::kStructSizeShort:
      entry.StructSize = DOKAN_STREAM_DATA_V3_0_SIZE - 8u;
      break;
    case StreamFillCase::kStructSizeMisaligned4:
      entry.StructSize = DOKAN_STREAM_DATA_V3_0_SIZE + 4u;
      break;
    case StreamFillCase::kStructSizeMisaligned1:
      entry.StructSize = DOKAN_STREAM_DATA_V3_0_SIZE + 1u;
      break;
    case StreamFillCase::kNonZeroTailFirstByte:
      entry.StructSize =
          static_cast<ULONG>(sizeof(entry) + kStreamExtTailBytes);
      dirty_byte = 0x01u;
      break;
    case StreamFillCase::kNonZeroTailLastByte:
      entry.StructSize =
          static_cast<ULONG>(sizeof(entry) + kStreamExtTailBytes);
      dirty_off = kStreamExtTailBytes - 1u;
      dirty_byte = 0x80u;
      break;
    case StreamFillCase::kNonZeroFlags:
      entry.Flags = 1u;
      break;
    case StreamFillCase::kNonNullReservedPtr:
      entry.ReservedPtr = &sentinel;
      break;
    case StreamFillCase::kNullStreamName:
      entry.StreamName = nullptr;
      break;
    case StreamFillCase::kEmptyStreamName:
      entry.StreamName = L"";
      break;
    default:
      return STATUS_INTERNAL_ERROR;
  }
  const NTSTATUS rc =
      InvokeExtendedStreamFill(fill, entry, dirty_off, dirty_byte, info);
  rcs->push_back(rc);
  if (mode == StreamFillCase::kStructSizeZeroReturnOverflow) {
    return STATUS_BUFFER_OVERFLOW;
  }
  return rc;
}

NTSTATUS RunStreamFillCase(StreamFillCase mode, PFillFindStreamData fill,
                           const DOKAN_FILE_INFO *info,
                           std::vector<NTSTATUS> *rcs) {
  DOKAN_STREAM_DATA def{};
  def.StructSize = static_cast<ULONG>(sizeof(def));
  def.StreamSize.QuadPart = 10;
  def.StreamAllocationSize.QuadPart = DOKAN_ALLOCATION_SIZE_ZERO;
  def.StreamName = L"::$DATA";

  if (mode == StreamFillCase::kNullStreamDataIgnoreError) {
    rcs->push_back(fill(nullptr, info));
    return STATUS_SUCCESS;
  }
  if (mode == StreamFillCase::kNullFileInfoAndZeroCtx) {
    DOKAN_FILE_INFO zero_ctx = *info;
    zero_ctx.DokanContext = 0u;
    rcs->push_back(fill(&def, nullptr));
    rcs->push_back(fill(&def, &zero_ctx));
    const NTSTATUS ok_rc = fill(&def, info);
    rcs->push_back(ok_rc);
    return ok_rc;
  }
  if (mode == StreamFillCase::kNameTooLongAndLatch) {
    const std::wstring long_name(32768u, L'a');
    DOKAN_STREAM_DATA too_long = def;
    too_long.StreamName = long_name.c_str();
    rcs->push_back(fill(&too_long, info));
    rcs->push_back(fill(&def, info));
    return STATUS_SUCCESS;
  }
  if (mode == StreamFillCase::kZeroedExtendedTail) {
    def.StructSize = static_cast<ULONG>(sizeof(def) + kStreamExtTailBytes);
    const NTSTATUS rc1 = InvokeExtendedStreamFill(fill, def, 0u, 0u, info);
    rcs->push_back(rc1);
    DOKAN_STREAM_DATA ext{};
    ext.StructSize = static_cast<ULONG>(sizeof(ext) + kStreamExtTailBytes);
    ext.StreamSize.QuadPart = 20;
    ext.StreamAllocationSize.QuadPart = 0;
    ext.StreamName = L":ext:$DATA";
    const NTSTATUS rc2 = InvokeExtendedStreamFill(fill, ext, 0u, 0u, info);
    rcs->push_back(rc2);
    return rc1 != STATUS_SUCCESS ? rc1 : rc2;
  }
  if (mode == StreamFillCase::kOverflowPropagate ||
      mode == StreamFillCase::kOverflowReturnSuccess) {
    DOKAN_STREAM_DATA second{};
    second.StructSize = static_cast<ULONG>(sizeof(second));
    second.StreamSize.QuadPart = 30;
    second.StreamName = L":second:$DATA";
    const NTSTATUS rc1 = fill(&def, info);
    const NTSTATUS rc2 = fill(&second, info);
    const NTSTATUS rc3 = fill(&def, info);
    rcs->push_back(rc1);
    rcs->push_back(rc2);
    rcs->push_back(rc3);
    if (mode == StreamFillCase::kOverflowReturnSuccess) {
      return STATUS_SUCCESS;
    }
    return rc1 != STATUS_SUCCESS ? rc1 : rc2;
  }
  return RunSingleInvalidStreamCase(mode, fill, info, rcs);
}

NTSTATUS DOKAN_CALLBACK ContractFindStreams(LPCWSTR path,
                                            PFillFindStreamData fill,
                                            const DOKAN_FILE_INFO *info) {
  if (info == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  auto st = std::static_pointer_cast<StreamFillState>(
      ControllableFs::UserDataFromInfo(info));
  if (info->StructSize != sizeof(DOKAN_FILE_INFO) || info->DokanContext == 0u ||
      info->FcbId == 0u || info->Flags != 0u || info->Reserved0 != 0u ||
      info->ReservedPtr != nullptr) {
    st->bad_file_info_count.fetch_add(1, std::memory_order_release);
  }
  st->saved_fill.store(fill, std::memory_order_release);
  if (info->ProcessId != st->self_pid ||
      ControllableFs::NormalizeKey(path) != L"\\STREAMS.BIN") {
    return STATUS_SUCCESS;
  }
  const StreamFillCase mode = st->mode.load(std::memory_order_acquire);
  if (mode == StreamFillCase::kIdle) {
    return STATUS_SUCCESS;
  }
  std::vector<NTSTATUS> rcs;
  const NTSTATUS ret = RunStreamFillCase(mode, fill, info, &rcs);
  std::lock_guard<std::mutex> lock(st->mu);
  st->fill_rcs = std::move(rcs);
  return ret;
}

NTSTATUS DOKAN_CALLBACK StreamProbeGetFileInfo(LPCWSTR path,
                                               PDOKAN_FILE_INFORMATION buf,
                                               const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<StreamFillState>(
      ControllableFs::UserDataFromInfo(info));
  if (st->probe_fill_in_gfi.load(std::memory_order_acquire) &&
      info->ProcessId == st->self_pid &&
      ControllableFs::NormalizeKey(path) == L"\\STREAMS.BIN") {
    const PFillFindStreamData fill =
        st->saved_fill.load(std::memory_order_acquire);
    if (fill != nullptr) {
      DOKAN_STREAM_DATA entry{};
      entry.StructSize = static_cast<ULONG>(sizeof(entry));
      entry.StreamName = L"::$DATA";
      st->gfi_fill_rc.store(fill(&entry, info), std::memory_order_release);
    }
  }
  return st->orig.GetFileInformation(path, buf, info);
}

NTSTATUS QueryStreamsRaw(HANDLE h, StreamFillState *st, StreamFillCase mode,
                         ULONG buf_len, std::vector<uint64_t> *words_out,
                         ULONG_PTR *info_out, std::vector<NTSTATUS> *rcs_out) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->fill_rcs.clear();
  }
  words_out->assign((static_cast<size_t>(buf_len) + 7u) / sizeof(uint64_t), 0u);
  fstest::nt::IoStatusBlock iosb{};
  iosb.information = 0xDEADBEEFu;
  st->mode.store(mode, std::memory_order_release);
  const NTSTATUS status = fstest::core::Ntdll().NtQueryInformationFile(
      h, &iosb, words_out->data(), buf_len,
      FileInfoClass::FileStreamInformation);
  st->mode.store(StreamFillCase::kIdle, std::memory_order_release);
  *info_out = iosb.information;
  std::lock_guard<std::mutex> lock(st->mu);
  *rcs_out = st->fill_rcs;
  return status;
}

TEST(FileInfoSuite, FillFindStreamDataValidationAndOverflowContract) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryInformationFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"StreamFillAbiVol");
  fs->SeedFile(L"\\streams.bin", {'s'});

  auto st = std::make_shared<StreamFillState>();
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_ALT_STREAM;
  cfg.allocation_unit_size = 4096u;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) {
    st->orig = *ops;
    ops->FindStreams = ContractFindStreams;
    ops->GetFileInformation = StreamProbeGetFileInfo;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto h = CreateWin32File(mount.Path(L"streams.bin"),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  std::vector<uint64_t> words;
  ULONG_PTR info_bytes = 0u;
  std::vector<NTSTATUS> rcs;

  const StreamFillCase kInvalidCases[] = {
      StreamFillCase::kNullStreamDataIgnoreError,
      StreamFillCase::kStructSizeZero,
      StreamFillCase::kStructSizeZeroReturnOverflow,
      StreamFillCase::kStructSizeShort,
      StreamFillCase::kStructSizeMisaligned4,
      StreamFillCase::kStructSizeMisaligned1,
      StreamFillCase::kNonZeroTailFirstByte,
      StreamFillCase::kNonZeroTailLastByte,
      StreamFillCase::kNonZeroFlags,
      StreamFillCase::kNonNullReservedPtr,
      StreamFillCase::kNullStreamName,
      StreamFillCase::kEmptyStreamName,
  };
  for (const StreamFillCase mode : kInvalidCases) {
    SCOPED_TRACE(static_cast<int>(mode));
    const NTSTATUS status = QueryStreamsRaw(h.value->get(), st.get(), mode,
                                            512u, &words, &info_bytes, &rcs);
    EXPECT_EQ(status, STATUS_INVALID_PARAMETER) << FormatNtStatus(status);
    ASSERT_EQ(rcs.size(), 1u);
    EXPECT_EQ(rcs[0], STATUS_INVALID_PARAMETER);
  }

  // NULL DokanFileInfo and DokanContext == 0 return STATUS_INVALID_PARAMETER
  // without poisoning the active dispatch's FillStreamContext.
  {
    const NTSTATUS status = QueryStreamsRaw(
        h.value->get(), st.get(), StreamFillCase::kNullFileInfoAndZeroCtx, 512u,
        &words, &info_bytes, &rcs);
    ASSERT_EQ(status, STATUS_SUCCESS) << FormatNtStatus(status);
    ASSERT_EQ(rcs.size(), 3u);
    EXPECT_EQ(rcs[0], STATUS_INVALID_PARAMETER);
    EXPECT_EQ(rcs[1], STATUS_INVALID_PARAMETER);
    EXPECT_EQ(rcs[2], STATUS_SUCCESS);
    ASSERT_LE(static_cast<size_t>(info_bytes), size_t{512});
    const auto parsed = fstest::core::ParseStreamInfoBuffer(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(words.data()),
            static_cast<size_t>(info_bytes)),
        &error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_EQ(parsed.size(), 1u);
    EXPECT_EQ(parsed[0].name, L"::$DATA");
  }

  // Overlong StreamName latches STATUS_NAME_TOO_LONG for subsequent calls and
  // overrides a STATUS_SUCCESS return from FindStreams.
  {
    const NTSTATUS status = QueryStreamsRaw(
        h.value->get(), st.get(), StreamFillCase::kNameTooLongAndLatch, 512u,
        &words, &info_bytes, &rcs);
    EXPECT_EQ(status, STATUS_NAME_TOO_LONG) << FormatNtStatus(status);
    ASSERT_EQ(rcs.size(), 2u);
    EXPECT_EQ(rcs[0], STATUS_NAME_TOO_LONG);
    EXPECT_EQ(rcs[1], STATUS_NAME_TOO_LONG);
  }

  // Zeroed extended 3.x tail is accepted and preserves stream metadata.
  {
    const NTSTATUS status = QueryStreamsRaw(h.value->get(), st.get(),
                                            StreamFillCase::kZeroedExtendedTail,
                                            512u, &words, &info_bytes, &rcs);
    ASSERT_EQ(status, STATUS_SUCCESS) << FormatNtStatus(status);
    ASSERT_EQ(rcs.size(), 2u);
    EXPECT_EQ(rcs[0], STATUS_SUCCESS);
    EXPECT_EQ(rcs[1], STATUS_SUCCESS);
    ASSERT_LE(static_cast<size_t>(info_bytes), size_t{512});
    const auto parsed = fstest::core::ParseStreamInfoBuffer(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(words.data()),
            static_cast<size_t>(info_bytes)),
        &error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_EQ(parsed.size(), 2u);
    EXPECT_EQ(parsed[0].name, L"::$DATA");
    EXPECT_EQ(parsed[0].size, 10);
    EXPECT_EQ(parsed[0].allocation_size, 0);
    EXPECT_EQ(parsed[1].name, L":ext:$DATA");
    EXPECT_EQ(parsed[1].size, 20);
    EXPECT_EQ(parsed[1].allocation_size, 4096);
  }

  // Full stream buffer returns STATUS_BUFFER_OVERFLOW on first entry (32 B <
  // 24 + 14 = 38 B), on 8-byte alignment boundary (38 B < QuadAlign(38) = 40),
  // and on second entry (48 B and 80 B < 40 + 50 = 90 B), both propagated and
  // promoted. At 80 B, the trailing 38 B ::$DATA call would fit (40 + 38 = 78
  // <= 80) without the overflow latch, so rcs[2] and info_bytes == 38 verify
  // that overflow stays latched.
  {
    const NTSTATUS status = QueryStreamsRaw(h.value->get(), st.get(),
                                            StreamFillCase::kOverflowPropagate,
                                            32u, &words, &info_bytes, &rcs);
    EXPECT_EQ(status, STATUS_BUFFER_OVERFLOW) << FormatNtStatus(status);
    EXPECT_EQ(info_bytes, 0u);
    ASSERT_EQ(rcs.size(), 3u);
    EXPECT_EQ(rcs[0], STATUS_BUFFER_OVERFLOW);
    EXPECT_EQ(rcs[1], STATUS_BUFFER_OVERFLOW);
    EXPECT_EQ(rcs[2], STATUS_BUFFER_OVERFLOW);
  }
  for (const auto &[mode, len] :
       std::array<std::pair<StreamFillCase, ULONG>, 5>{
           {{StreamFillCase::kOverflowPropagate, 38u},
            {StreamFillCase::kOverflowPropagate, 48u},
            {StreamFillCase::kOverflowReturnSuccess, 48u},
            {StreamFillCase::kOverflowPropagate, 80u},
            {StreamFillCase::kOverflowReturnSuccess, 80u}}}) {
    SCOPED_TRACE(len);
    SCOPED_TRACE(static_cast<int>(mode));
    const NTSTATUS status = QueryStreamsRaw(h.value->get(), st.get(), mode, len,
                                            &words, &info_bytes, &rcs);
    ASSERT_EQ(status, STATUS_BUFFER_OVERFLOW) << FormatNtStatus(status);
    EXPECT_EQ(info_bytes, 38u);
    ASSERT_EQ(rcs.size(), 3u);
    EXPECT_EQ(rcs[0], STATUS_SUCCESS);
    EXPECT_EQ(rcs[1], STATUS_BUFFER_OVERFLOW);
    EXPECT_EQ(rcs[2], STATUS_BUFFER_OVERFLOW);
    ASSERT_LE(static_cast<size_t>(info_bytes), static_cast<size_t>(len));
    const auto parsed = fstest::core::ParseStreamInfoBuffer(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(words.data()),
            static_cast<size_t>(info_bytes)),
        &error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_EQ(parsed.size(), 1u);
    EXPECT_EQ(parsed[0].name, L"::$DATA");
    EXPECT_EQ(parsed[0].size, 10);
    EXPECT_EQ(parsed[0].allocation_size, 0);
  }

  // Calling PFillFindStreamData with a live non-FindStreams DOKAN_FILE_INFO
  // (FillStreamContext == NULL) returns STATUS_INVALID_PARAMETER.
  ASSERT_NE(st->saved_fill.load(std::memory_order_acquire), nullptr);
  st->probe_fill_in_gfi.store(true, std::memory_order_release);
  const auto gfi = QueryFixedFileInfo<fstest::nt::FileBasicInfo>(
      h.value->get(), FileInfoClass::FileBasicInformation);
  st->probe_fill_in_gfi.store(false, std::memory_order_release);
  EXPECT_EQ(gfi.status, STATUS_SUCCESS) << FormatNtStatus(gfi.status);
  EXPECT_EQ(st->gfi_fill_rc.load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER);

  h.value->reset();
  EXPECT_EQ(st->bad_file_info_count.load(std::memory_order_acquire), 0);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct RecordedCleanupOutcome {
  std::wstring key;
  bool delete_pending = false;
  ULONG flags = 0u;
  ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
};

struct CleanupOutcomeRecorder {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = 0u;
  std::mutex mu;
  std::vector<RecordedCleanupOutcome> entries;

  void Clear() {
    std::lock_guard<std::mutex> lock(mu);
    entries.clear();
  }

  bool FindLast(std::wstring_view key, RecordedCleanupOutcome *out) {
    std::lock_guard<std::mutex> lock(mu);
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
      if (it->key == key) {
        *out = *it;
        return true;
      }
    }
    return false;
  }
};

VOID DOKAN_CALLBACK RecordCleanupOutcome(LPCWSTR path,
                                         DOKAN_MUTATION_RESULT *result,
                                         const DOKAN_FILE_INFO *info) {
  auto rec = std::static_pointer_cast<CleanupOutcomeRecorder>(
      ControllableFs::UserDataFromInfo(info));
  if (rec == nullptr) {
    return;
  }
  rec->orig.Cleanup(path, result, info);
  if (info != nullptr && result != nullptr &&
      info->ProcessId == rec->self_pid && path != nullptr) {
    std::lock_guard<std::mutex> lock(rec->mu);
    rec->entries.push_back(RecordedCleanupOutcome{
        ControllableFs::NormalizeKey(path), info->DeletePending != FALSE,
        info->Flags, result->Outcome});
  }
}

void FenceDirRemovalNotify(HANDLE watch_dir, AsyncRequestGuard *guard,
                           const std::wstring &barrier_dos,
                           std::wstring_view barrier_leaf,
                           std::wstring_view target_leaf, bool expect_removed,
                           DWORD timeout_ms) {
  ASSERT_NE(::CreateDirectoryW(barrier_dos.c_str(), nullptr), FALSE)
      << FormatWin32Error(::GetLastError());

  bool saw_removed = false;
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(watch_dir, guard->req.get(), timeout_ms,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS)) << FormatWin32Error(err);
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(guard->req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    bool saw_barrier = false;
    for (const NotifyRecord &rec : records) {
      if (rec.action == FILE_ACTION_REMOVED &&
          EqualsIgnoreCase(rec.name, target_leaf)) {
        saw_removed = true;
      }
      if (rec.action == FILE_ACTION_ADDED &&
          EqualsIgnoreCase(rec.name, barrier_leaf)) {
        saw_barrier = true;
      }
    }
    if (saw_barrier) {
      EXPECT_EQ(saw_removed, expect_removed)
          << "Unexpected FILE_ACTION_REMOVED state for "
          << fstest::core::WideToUtf8(target_leaf);
      return;
    }
    ASSERT_NO_FATAL_FAILURE(ArmNameNotify(watch_dir, guard));
  }
  FAIL() << "Did not observe FILE_ACTION_ADDED barrier "
         << fstest::core::WideToUtf8(barrier_leaf);
}

// End-to-end dokan3.dll test (#1643): SetAllocationSize(4097) on a backend that
// rounds up to 8192 and reports DOKAN_MUTATION_RESULT_HAS_SIZES preserves
// cached FCB FileSize == 8192 and AllocationSize == 8192 without a size query,
// and invalid DOKAN_MUTATION_RESULT / STATUS_PENDING replies fail with
// STATUS_INVALID_PARAMETER.
TEST(FileInfoSuite, SetAllocationSizeRoundedResultPreservesCachedEof) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create(L"AllocResultVol");
  fs->SeedFile(L"\\target.bin", std::vector<uint8_t>(8192u, 0x41u));
  fs->SeedFile(L"\\sentinel.bin", std::vector<uint8_t>(4096u, 0x53u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountLocal(&mount, fs, /*extra_options=*/0, timeout_ms, &error))
      << error;

  auto target =
      CreateWin32File(mount.Path(L"target.bin"), GENERIC_READ | GENERIC_WRITE,
                      kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(target.ok()) << FormatWin32Error(target.error);
  auto async_h =
      CreateWin32File(mount.Path(L"target.bin"), GENERIC_READ, kShareAll,
                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(async_h.ok()) << FormatWin32Error(async_h.error);
  auto sentinel =
      CreateWin32File(mount.Path(L"sentinel.bin"), GENERIC_READ | GENERIC_WRITE,
                      kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(sentinel.ok()) << FormatWin32Error(sentinel.error);

  // Suppress background GetFileInformation queries (and unrelated opens) on
  // \TARGET.BIN across SetAllocationSize and both cached-size probes so a host
  // minifilter cannot refresh the FCB to 8192 and mask a missing HAS_SIZES.
  // Also omit GROWTH_KNOWN and HAS_SIZES on probe writes so dokan3.sys decides
  // FILE_NOTIFY_CHANGE_SIZE strictly from cached AdvancedFCBHeader.FileSize.
  {
    ScopedClearHooks clear_hooks(fs);
    fs->SetHook(FsOp::kCreate, [self_pid](const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path == L"\\TARGET.BIN" && ctx.file_info != nullptr &&
          ctx.file_info->ProcessId != self_pid) {
        *st = STATUS_ACCESS_DENIED;
        return true;
      }
      return false;
    });
    fs->SetHook(FsOp::kGetFileInfo, [](const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path == L"\\TARGET.BIN") {
        *st = STATUS_NOT_IMPLEMENTED;
        return true;
      }
      return false;
    });

    const auto set_res = SetAllocationSizeNt(target.value->get(), 4097);
    ASSERT_EQ(set_res.status, STATUS_SUCCESS) << FormatNtStatus(set_res.status);

    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetAllocSize(
        target.value->get(), async_h.value->get(), 8192u, timeout_ms));

    fs->SetHook(FsOp::kWrite, [self_pid](const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path == L"\\TARGET.BIN" && ctx.file_info != nullptr &&
          ctx.write_result != nullptr && ctx.file_info->PagingIo == FALSE &&
          ctx.file_info->ProcessId == self_pid) {
        ctx.write_result->BytesWritten = ctx.length;
        *st = STATUS_SUCCESS;
        return true;
      }
      return false;
    });
    LONGLONG sentinel_eof = 4096;
    ASSERT_NO_FATAL_FAILURE(ExpectCachedTargetFileSize(
        mount.Path(L""), target.value->get(), sentinel.value->get(),
        &sentinel_eof, /*in_place_offset=*/8192 - 16, /*expected_eof=*/8192,
        timeout_ms));
  }

  const auto std_info = QueryStandardInfo(target.value->get());
  ASSERT_TRUE(std_info.ok()) << FormatNtStatus(std_info.status);
  EXPECT_EQ(std_info.value->end_of_file.QuadPart, 8192);
  EXPECT_EQ(std_info.value->allocation_size.QuadPart, 8192);

  // Reject invalid DOKAN_MUTATION_RESULT and naked STATUS_PENDING via DLL.
  {
    ScopedClearHooks clear_hooks(fs);
    auto reject_pending = std::make_shared<std::atomic<bool>>(false);
    fs->SetHook(FsOp::kSetAllocationSize,
                [self_pid, reject_pending](const OpContext &ctx, NTSTATUS *st) {
                  if (ctx.normalized_path != L"\\TARGET.BIN" ||
                      ctx.file_info == nullptr ||
                      ctx.mutation_result == nullptr ||
                      ctx.file_info->ProcessId != self_pid) {
                    return false;
                  }
                  if (reject_pending->load(std::memory_order_acquire)) {
                    *st = STATUS_PENDING;
                  } else {
                    ctx.mutation_result->Outcome = 1u;
                    *st = STATUS_SUCCESS;
                  }
                  return true;
                });
    EXPECT_EQ(SetAllocationSizeNt(target.value->get(), 8192).status,
              STATUS_INVALID_PARAMETER);
    reject_pending->store(true, std::memory_order_release);
    EXPECT_EQ(SetAllocationSizeNt(target.value->get(), 8192).status,
              STATUS_INVALID_PARAMETER);
  }

  sentinel.value->reset();
  async_h.value->reset();
  target.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// End-to-end dokan3.dll test (#1642, GAP-42): non-empty directory
// FILE_DELETE_ON_CLOSE reports DOKAN_CLEANUP_OUTCOME_DECLINED, leaves sibling
// handles usable and reopenable, and suppresses FILE_ACTION_REMOVED, while an
// empty directory reports ACCEPTED_PENDING then REMOVED and emits
// FILE_ACTION_REMOVED.
TEST(FileInfoSuite,
     CleanupDeclinedOnNonEmptyDirPreservesSiblingAndSuppressesRemoveNotify) {
  constexpr ULONG kDirOpts =
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileSynchronousIoNonalert;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  auto fs = ControllableFs::Create(L"CleanupOutcomeVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedDirectory(L"\\watch\\dir_sib");
  fs->SeedFile(L"\\watch\\dir_sib\\child.txt", std::vector<uint8_t>{'x'});
  fs->SeedDirectory(L"\\watch\\dir_solo");
  fs->SeedFile(L"\\watch\\dir_solo\\keep.txt", std::vector<uint8_t>{'y'});
  fs->SeedDirectory(L"\\watch\\dir_empty");

  auto recorder = std::make_shared<CleanupOutcomeRecorder>();
  recorder->self_pid = ::GetCurrentProcessId();
  fs->SetUserData(recorder);

  MountConfig cfg;
  cfg.customize_ops = [recorder](DOKAN_OPERATIONS *ops) {
    recorder->orig = *ops;
    ops->Cleanup = RecordCleanupOutcome;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto watch_dir = CreateWin32File(
      mount.Path(L"watch"), FILE_LIST_DIRECTORY, kShareAll, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(watch_dir.ok()) << FormatWin32Error(watch_dir.error);
  AsyncRequestGuard watch_guard;
  watch_guard.handle = watch_dir.value->get();
  watch_guard.req = std::make_unique<AsyncRequest>(4096u);
  ASSERT_TRUE(watch_guard.req->valid());

  const auto open_dir = [](const std::wstring &dos_path, ACCESS_MASK access,
                           ULONG extra_opts) {
    return fstest::core::NtCreateFilePath(
        fstest::core::VerbatimToNtPath(dos_path), access,
        FILE_ATTRIBUTE_DIRECTORY, kShareAll, fstest::nt::kFileOpen,
        kDirOpts | extra_opts);
  };

  // (1) Non-final FILE_DELETE_ON_CLOSE on non-empty directory with sibling.
  {
    const std::wstring dir_dos = mount.Path(L"watch\\dir_sib");
    auto h1 = open_dir(
        dir_dos, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u);
    ASSERT_TRUE(h1.ok()) << FormatNtStatus(h1.status);
    auto h2 = open_dir(dir_dos, DELETE | SYNCHRONIZE, FILE_DELETE_ON_CLOSE);
    ASSERT_TRUE(h2.ok()) << FormatNtStatus(h2.status);

    ASSERT_NO_FATAL_FAILURE(
        ArmNameNotify(watch_dir.value->get(), &watch_guard));
    recorder->Clear();
    h2.value.reset();

    RecordedCleanupOutcome obs;
    ASSERT_TRUE(recorder->FindLast(L"\\WATCH\\DIR_SIB", &obs));
    EXPECT_FALSE(obs.delete_pending);
    EXPECT_NE(obs.flags & DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE, 0u);
    EXPECT_EQ(obs.outcome, DOKAN_CLEANUP_OUTCOME_DECLINED);

    const auto std_info = QueryStandardInfo(h1.value->get());
    ASSERT_TRUE(std_info.ok()) << FormatNtStatus(std_info.status);
    EXPECT_EQ(std_info.value->delete_pending, FALSE);

    auto reopen = open_dir(dir_dos, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u);
    ASSERT_TRUE(reopen.ok()) << FormatNtStatus(reopen.status);
    reopen.value.reset();

    ASSERT_NE(::DeleteFileW(mount.Path(L"watch\\dir_sib\\child.txt").c_str()),
              FALSE)
        << FormatWin32Error(::GetLastError());
    h1.value.reset();

    ASSERT_NO_FATAL_FAILURE(FenceDirRemovalNotify(
        watch_dir.value->get(), &watch_guard, mount.Path(L"watch\\sentinel_1"),
        L"sentinel_1", L"dir_sib", /*expect_removed=*/false, timeout_ms));
    auto still_there =
        open_dir(dir_dos, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u);
    EXPECT_TRUE(still_there.ok()) << FormatNtStatus(still_there.status);
  }

  // (2) Final single-handle FILE_DELETE_ON_CLOSE on non-empty directory.
  {
    const std::wstring dir_dos = mount.Path(L"watch\\dir_solo");
    auto h = open_dir(dir_dos, DELETE | SYNCHRONIZE, FILE_DELETE_ON_CLOSE);
    ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

    ASSERT_NO_FATAL_FAILURE(
        ArmNameNotify(watch_dir.value->get(), &watch_guard));
    recorder->Clear();
    h.value.reset();

    RecordedCleanupOutcome obs;
    ASSERT_TRUE(recorder->FindLast(L"\\WATCH\\DIR_SOLO", &obs));
    EXPECT_TRUE(obs.delete_pending);
    EXPECT_EQ(obs.outcome, DOKAN_CLEANUP_OUTCOME_DECLINED);

    ASSERT_NO_FATAL_FAILURE(FenceDirRemovalNotify(
        watch_dir.value->get(), &watch_guard, mount.Path(L"watch\\sentinel_2"),
        L"sentinel_2", L"dir_solo", /*expect_removed=*/false, timeout_ms));
    auto still_there =
        open_dir(dir_dos, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u);
    EXPECT_TRUE(still_there.ok()) << FormatNtStatus(still_there.status);
  }

  // (3) Positive control: empty directory promotes ACCEPTED_PENDING then
  // REMOVED and emits FILE_ACTION_REMOVED.
  {
    const std::wstring dir_dos = mount.Path(L"watch\\dir_empty");
    auto e1 = open_dir(dir_dos, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u);
    ASSERT_TRUE(e1.ok()) << FormatNtStatus(e1.status);
    auto e2 = open_dir(dir_dos, DELETE | SYNCHRONIZE, FILE_DELETE_ON_CLOSE);
    ASSERT_TRUE(e2.ok()) << FormatNtStatus(e2.status);

    ASSERT_NO_FATAL_FAILURE(
        ArmNameNotify(watch_dir.value->get(), &watch_guard));
    recorder->Clear();
    e2.value.reset();

    RecordedCleanupOutcome obs;
    ASSERT_TRUE(recorder->FindLast(L"\\WATCH\\DIR_EMPTY", &obs));
    EXPECT_FALSE(obs.delete_pending);
    EXPECT_EQ(obs.outcome, DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING);

    const auto std_info = QueryStandardInfo(e1.value->get());
    ASSERT_TRUE(std_info.ok()) << FormatNtStatus(std_info.status);
    EXPECT_NE(std_info.value->delete_pending, FALSE);

    recorder->Clear();
    e1.value.reset();
    ASSERT_TRUE(recorder->FindLast(L"\\WATCH\\DIR_EMPTY", &obs));
    EXPECT_TRUE(obs.delete_pending);
    EXPECT_EQ(obs.outcome, DOKAN_CLEANUP_OUTCOME_REMOVED);

    ASSERT_NO_FATAL_FAILURE(FenceDirRemovalNotify(
        watch_dir.value->get(), &watch_guard, mount.Path(L"watch\\sentinel_3"),
        L"sentinel_3", L"dir_empty", /*expect_removed=*/true, timeout_ms));
  }

  watch_guard.CancelAndDrain();
  watch_dir.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

enum class LiveVolMode : int {
  kValidWithCreation = 0,
  kValidSupportsTwo,
  kValidNoCreation,
  kReserved0,
  kUnknownFlagBit1,
  kUnknownFlagHigh,
  kCreationWithoutFlag,
  kBadStructSize,
  kBadVolBuf,
  kBadVolSize,
  kBadFsBuf,
  kBadFsSize,
  kUnterminatedVol,
  kUnterminatedFs,
  kStatusPending,
  kNonZeroSuccess,
  kDeviceNotReady,
  kDirtyNotImplemented,
};

struct LiveVolState {
  static constexpr ULONG64 kSerial64 = 0x1122334455667788ULL;
  static constexpr ULONG64 kPoisonSerial = 0xAABBCCDDEEFF0011ULL;
  static constexpr LONGLONG kCreationTime = 0x01DB123456789ABCLL;

  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<ULONG64> target_ctx{0u};
  std::atomic<int> mode{static_cast<int>(LiveVolMode::kValidWithCreation)};
  std::atomic<size_t> reserved_index{0u};
  std::atomic<bool> block_non_nested{false};
  std::atomic<bool> fail_nested{false};
  std::atomic<int> targeted_calls{0};
  std::atomic<int> nested_calls{0};
  std::atomic<bool> saw_bad_init{false};
  WCHAR alt_buf[8] = L"ALT";
};

bool IsZeroedVolumeInfoInit(const DOKAN_VOLUME_INFORMATION *vi) noexcept {
  if (vi == nullptr || vi->StructSize != sizeof(DOKAN_VOLUME_INFORMATION) ||
      vi->Flags != 0u || vi->VolumeSerialNumber != 0ULL ||
      vi->VolumeCreationTime.QuadPart != 0 ||
      vi->MaximumComponentLength != 0u || vi->FileSystemFlags != 0u ||
      vi->SupportsObjects != FALSE || vi->VolumeNameBuffer == nullptr ||
      vi->VolumeNameSize != MAX_PATH || vi->FileSystemNameBuffer == nullptr ||
      vi->FileSystemNameSize != MAX_PATH) {
    return false;
  }
  const auto all_zero = [](const void *ptr, size_t len) noexcept {
    const auto *bytes = static_cast<const uint8_t *>(ptr);
    return std::all_of(bytes, bytes + len, [](uint8_t b) { return b == 0u; });
  };
  return all_zero(vi->Reserved0, sizeof(vi->Reserved0)) &&
         all_zero(vi->VolumeNameBuffer,
                  static_cast<size_t>(vi->VolumeNameSize) * sizeof(WCHAR)) &&
         all_zero(vi->FileSystemNameBuffer,
                  static_cast<size_t>(vi->FileSystemNameSize) * sizeof(WCHAR));
}

void FillBaselineLiveVol(DOKAN_VOLUME_INFORMATION *vi, ULONG64 serial) {
  vi->VolumeSerialNumber = serial;
  vi->MaximumComponentLength = 255u;
  vi->FileSystemFlags = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK;
  wcsncpy_s(vi->VolumeNameBuffer, vi->VolumeNameSize, L"VolInfoLabel",
            _TRUNCATE);
  wcsncpy_s(vi->FileSystemNameBuffer, vi->FileSystemNameSize,
            L"DokanCustomFS123", _TRUNCATE);
}

NTSTATUS ApplyLiveVolMode(LiveVolState *st, LiveVolMode mode,
                          DOKAN_VOLUME_INFORMATION *vi) {
  switch (mode) {
    case LiveVolMode::kValidWithCreation:
      FillBaselineLiveVol(vi, LiveVolState::kSerial64);
      vi->Flags = DOKAN_VOLUME_INFO_HAS_CREATION_TIME;
      vi->VolumeCreationTime.QuadPart = LiveVolState::kCreationTime;
      vi->SupportsObjects = TRUE;
      return STATUS_SUCCESS;
    case LiveVolMode::kValidSupportsTwo:
      FillBaselineLiveVol(vi, LiveVolState::kSerial64);
      vi->Flags = DOKAN_VOLUME_INFO_HAS_CREATION_TIME;
      vi->VolumeCreationTime.QuadPart = LiveVolState::kCreationTime;
      vi->SupportsObjects = 2u;
      return STATUS_SUCCESS;
    case LiveVolMode::kValidNoCreation:
      FillBaselineLiveVol(vi, LiveVolState::kSerial64);
      vi->SupportsObjects = FALSE;
      return STATUS_SUCCESS;
    case LiveVolMode::kReserved0:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->Reserved0[st->reserved_index.load(std::memory_order_acquire)] = 1u;
      return STATUS_SUCCESS;
    case LiveVolMode::kUnknownFlagBit1:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->Flags = (1u << 1);
      return STATUS_SUCCESS;
    case LiveVolMode::kUnknownFlagHigh:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->Flags = 0x80000000u;
      return STATUS_SUCCESS;
    case LiveVolMode::kCreationWithoutFlag:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->VolumeCreationTime.QuadPart = LiveVolState::kCreationTime;
      return STATUS_SUCCESS;
    case LiveVolMode::kBadStructSize:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->StructSize = 0u;
      return STATUS_SUCCESS;
    case LiveVolMode::kBadVolBuf:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->VolumeNameBuffer = st->alt_buf;
      return STATUS_SUCCESS;
    case LiveVolMode::kBadVolSize:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->VolumeNameSize = MAX_PATH - 1u;
      return STATUS_SUCCESS;
    case LiveVolMode::kBadFsBuf:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->FileSystemNameBuffer = nullptr;
      return STATUS_SUCCESS;
    case LiveVolMode::kBadFsSize:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->FileSystemNameSize = 0u;
      return STATUS_SUCCESS;
    case LiveVolMode::kUnterminatedVol:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      std::fill_n(vi->VolumeNameBuffer, vi->VolumeNameSize, L'A');
      return STATUS_SUCCESS;
    case LiveVolMode::kUnterminatedFs:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      std::fill_n(vi->FileSystemNameBuffer, vi->FileSystemNameSize, L'B');
      return STATUS_SUCCESS;
    case LiveVolMode::kStatusPending:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      return STATUS_PENDING;
    case LiveVolMode::kNonZeroSuccess:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      return static_cast<NTSTATUS>(0x00000001);
    case LiveVolMode::kDeviceNotReady:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      return STATUS_DEVICE_NOT_READY;
    case LiveVolMode::kDirtyNotImplemented:
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->StructSize = 0u;
      vi->Flags = 0xFFFFFFFFu;
      vi->VolumeCreationTime.QuadPart = LiveVolState::kCreationTime;
      vi->SupportsObjects = TRUE;
      std::memset(vi->Reserved0, 0x5A, sizeof(vi->Reserved0));
      vi->VolumeNameBuffer = st->alt_buf;
      vi->VolumeNameSize = 1u;
      return STATUS_NOT_IMPLEMENTED;
  }
  return STATUS_INVALID_PARAMETER;
}

NTSTATUS DOKAN_CALLBACK LiveContractGetVolumeInfo(DOKAN_VOLUME_INFORMATION *vi,
                                                  const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<LiveVolState>(
      ControllableFs::UserDataFromInfo(info));
  if (st == nullptr) {
    return STATUS_DEVICE_REMOVED;
  }
  if (!IsZeroedVolumeInfoInit(vi)) {
    st->saw_bad_init.store(true, std::memory_order_release);
  }
  if ((info->Flags & DOKAN_FILE_INFO_FLAG_NESTED) != 0u) {
    if (st->block_non_nested.load(std::memory_order_acquire) &&
        info->ProcessId != st->self_pid) {
      return STATUS_UNSUCCESSFUL;
    }
    st->nested_calls.fetch_add(1, std::memory_order_acq_rel);
    if (st->fail_nested.load(std::memory_order_acquire)) {
      FillBaselineLiveVol(vi, LiveVolState::kPoisonSerial);
      vi->Reserved0[6] = 1u;
      return STATUS_SUCCESS;
    }
    FillBaselineLiveVol(vi, LiveVolState::kSerial64);
    return STATUS_SUCCESS;
  }
  if (st->block_non_nested.load(std::memory_order_acquire)) {
    return STATUS_UNSUCCESSFUL;
  }
  // Gate fault-injection modes strictly on the test's own probe handle so
  // background shell/minifilter volume queries cannot race or skew results.
  const ULONG64 target = st->target_ctx.load(std::memory_order_acquire);
  if (target == 0u || info->ProcessId != st->self_pid ||
      info->Context != target) {
    FillBaselineLiveVol(vi, LiveVolState::kSerial64);
    return STATUS_SUCCESS;
  }
  st->targeted_calls.fetch_add(1, std::memory_order_acq_rel);
  const auto mode =
      static_cast<LiveVolMode>(st->mode.load(std::memory_order_acquire));
  return ApplyLiveVolMode(st.get(), mode, vi);
}

NTSTATUS QueryRawFsInfo(HANDLE handle, fstest::nt::FsInfoClass info_class,
                        std::span<uint8_t> buf, ULONG_PTR *info_bytes) {
  std::fill(buf.begin(), buf.end(), uint8_t{0xA5});
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS st = fstest::core::Ntdll().NtQueryVolumeInformationFile(
      handle, &iosb, buf.data(), static_cast<ULONG>(buf.size()), info_class);
  *info_bytes = iosb.information;
  return st;
}

TEST(FileInfoSuite, VolumeInformationContractAnd64BitSerial) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"VolInfoBase");
  fs->SeedFile(L"\\vol_probe.bin", std::vector<uint8_t>{'v'});
  auto st = std::make_shared<LiveVolState>();
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.customize_ops = [](DOKAN_OPERATIONS *ops) {
    ops->GetVolumeInformation = LiveContractGetVolumeInfo;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kPostCreate, [st](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\VOL_PROBE.BIN" && ctx.file_info != nullptr &&
        ctx.file_info->ProcessId == st->self_pid) {
      st->target_ctx.store(ctx.file_info->Context, std::memory_order_release);
    }
    return false;
  });

  auto h = CreateWin32File(mount.Path(L"vol_probe.bin"),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);
  ASSERT_NE(st->target_ctx.load(std::memory_order_acquire), 0u);
  fs->ClearHooks();

  constexpr size_t kVolHdr =
      offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
  constexpr size_t kVolPad =
      offsetof(fstest::nt::FileFsVolumeInfo, supports_objects) + 1u;
  constexpr size_t kAttrHdr =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  alignas(fstest::nt::kInfoBufferAlignment) std::array<uint8_t, 1024> buf{};
  ULONG_PTR written = 0u;

  const auto check_vol = [&](LiveVolMode mode, LONGLONG expect_ctime,
                             BOOLEAN expect_supports, ULONG expect_serial32,
                             std::wstring_view expect_label) {
    st->mode.store(static_cast<int>(mode), std::memory_order_release);
    const NTSTATUS qst = QueryRawFsInfo(
        h.value->get(), fstest::nt::FsInfoClass::FileFsVolumeInformation, buf,
        &written);
    ASSERT_EQ(qst, STATUS_SUCCESS) << FormatNtStatus(qst);
    const size_t label_bytes = expect_label.size() * sizeof(WCHAR);
    ASSERT_EQ(written, kVolHdr + label_bytes);
    fstest::nt::FileFsVolumeInfo vol{};
    std::memcpy(&vol, buf.data(), kVolHdr);
    EXPECT_EQ(vol.volume_serial_number, expect_serial32);
    EXPECT_EQ(vol.volume_creation_time.QuadPart, expect_ctime);
    EXPECT_EQ(vol.supports_objects, expect_supports);
    EXPECT_EQ(vol.volume_label_length, static_cast<ULONG>(label_bytes));
    EXPECT_EQ(buf[kVolPad], 0u);
    EXPECT_EQ(
        std::memcmp(buf.data() + kVolHdr, expect_label.data(), label_bytes), 0);
  };

  // (1) Full 64-bit serial in FileIdInformation, low 32 bits + creation time +
  // normalized SupportsObjects + zeroed pad byte 17 in FileFsVolumeInformation.
  ASSERT_NO_FATAL_FAILURE(check_vol(LiveVolMode::kValidWithCreation,
                                    LiveVolState::kCreationTime, TRUE,
                                    0x55667788u, L"VolInfoLabel"));
  FILE_ID_INFO id_info{};
  ASSERT_NE(::GetFileInformationByHandleEx(h.value->get(), FileIdInfo, &id_info,
                                           sizeof(id_info)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  EXPECT_EQ(id_info.VolumeSerialNumber, LiveVolState::kSerial64);

  ASSERT_NO_FATAL_FAILURE(check_vol(LiveVolMode::kValidSupportsTwo,
                                    LiveVolState::kCreationTime, TRUE,
                                    0x55667788u, L"VolInfoLabel"));
  ASSERT_NO_FATAL_FAILURE(check_vol(LiveVolMode::kValidNoCreation, 0, FALSE,
                                    0x55667788u, L"VolInfoLabel"));

  // (2) FileSystemName longer than 10 WCHARs passes through untouched.
  st->mode.store(static_cast<int>(LiveVolMode::kValidWithCreation),
                 std::memory_order_release);
  ASSERT_EQ(QueryRawFsInfo(h.value->get(),
                           fstest::nt::FsInfoClass::FileFsAttributeInformation,
                           buf, &written),
            STATUS_SUCCESS);
  constexpr std::wstring_view kLongFs = L"DokanCustomFS123";
  ASSERT_EQ(written, kAttrHdr + kLongFs.size() * sizeof(WCHAR));
  fstest::nt::FileFsAttributeInfo attr{};
  std::memcpy(&attr, buf.data(), kAttrHdr);
  EXPECT_EQ(attr.maximum_component_name_length, 255);
  EXPECT_EQ(
      attr.file_system_attributes,
      static_cast<ULONG>(FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK));
  EXPECT_EQ(attr.file_system_name_length,
            static_cast<ULONG>(kLongFs.size() * sizeof(WCHAR)));
  EXPECT_EQ(std::memcmp(buf.data() + kAttrHdr, kLongFs.data(),
                        kLongFs.size() * sizeof(WCHAR)),
            0);

  // (3) Rejections (each Reserved0 byte, unknown Flags, creation time without
  // flag, mutated descriptors, unterminated buffers, non-zero NT_SUCCESS) and
  // propagated failing NTSTATUS on both volume and attribute queries.
  for (size_t i = 0; i < 7u; ++i) {
    SCOPED_TRACE(i);
    st->reserved_index.store(i, std::memory_order_release);
    st->mode.store(static_cast<int>(LiveVolMode::kReserved0),
                   std::memory_order_release);
    EXPECT_EQ(QueryRawFsInfo(h.value->get(),
                             fstest::nt::FsInfoClass::FileFsVolumeInformation,
                             buf, &written),
              STATUS_INVALID_PARAMETER);
  }
  const LiveVolMode kInvalidModes[] = {
      LiveVolMode::kUnknownFlagBit1,
      LiveVolMode::kUnknownFlagHigh,
      LiveVolMode::kCreationWithoutFlag,
      LiveVolMode::kBadStructSize,
      LiveVolMode::kBadVolBuf,
      LiveVolMode::kBadVolSize,
      LiveVolMode::kBadFsBuf,
      LiveVolMode::kBadFsSize,
      LiveVolMode::kUnterminatedVol,
      LiveVolMode::kUnterminatedFs,
      LiveVolMode::kStatusPending,
      LiveVolMode::kNonZeroSuccess,
  };
  for (LiveVolMode mode : kInvalidModes) {
    SCOPED_TRACE(static_cast<int>(mode));
    st->mode.store(static_cast<int>(mode), std::memory_order_release);
    EXPECT_EQ(QueryRawFsInfo(h.value->get(),
                             fstest::nt::FsInfoClass::FileFsVolumeInformation,
                             buf, &written),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(
        QueryRawFsInfo(h.value->get(),
                       fstest::nt::FsInfoClass::FileFsAttributeInformation, buf,
                       &written),
        STATUS_INVALID_PARAMETER);
  }

  st->mode.store(static_cast<int>(LiveVolMode::kDeviceNotReady),
                 std::memory_order_release);
  EXPECT_EQ(QueryRawFsInfo(h.value->get(),
                           fstest::nt::FsInfoClass::FileFsVolumeInformation,
                           buf, &written),
            STATUS_DEVICE_NOT_READY);
  EXPECT_EQ(QueryRawFsInfo(h.value->get(),
                           fstest::nt::FsInfoClass::FileFsAttributeInformation,
                           buf, &written),
            STATUS_DEVICE_NOT_READY);

  // None of the rejected/failed replies poisoned the cached 64-bit serial.
  id_info = {};
  ASSERT_NE(::GetFileInformationByHandleEx(h.value->get(), FileIdInfo, &id_info,
                                           sizeof(id_info)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  EXPECT_EQ(id_info.VolumeSerialNumber, LiveVolState::kSerial64);

  // (4) STATUS_NOT_IMPLEMENTED after dirtying VolumeInfo falls back cleanly.
  ASSERT_NO_FATAL_FAILURE(check_vol(LiveVolMode::kDirtyNotImplemented, 0, FALSE,
                                    0x19831116u, L"DOKAN"));
  ASSERT_EQ(QueryRawFsInfo(h.value->get(),
                           fstest::nt::FsInfoClass::FileFsAttributeInformation,
                           buf, &written),
            STATUS_SUCCESS);
  std::memcpy(&attr, buf.data(), kAttrHdr);
  EXPECT_EQ(attr.maximum_component_name_length, 256);
  ASSERT_EQ(attr.file_system_name_length, 4u * sizeof(WCHAR));
  EXPECT_EQ(std::memcmp(buf.data() + kAttrHdr, L"NTFS", 4u * sizeof(WCHAR)), 0);

  EXPECT_FALSE(st->saw_bad_init.load(std::memory_order_acquire));
  EXPECT_GT(st->targeted_calls.load(std::memory_order_acquire), 0);

  h.value.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(FileInfoSuite, VolumeInformationLazy64BitSerialRejectsInvalidReply) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"VolInfoLazy");
  fs->SeedFile(L"\\lazy_id.bin", std::vector<uint8_t>{'l'});
  auto st = std::make_shared<LiveVolState>();
  // Keep VolumeSerialCached cold against background mount-time volume queries,
  // and latch fail_nested so a same-PID minifilter query before our probe
  // cannot consume the invalid reply.
  st->block_non_nested.store(true, std::memory_order_release);
  st->fail_nested.store(true, std::memory_order_release);
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.customize_ops = [](DOKAN_OPERATIONS *ops) {
    ops->GetVolumeInformation = LiveContractGetVolumeInfo;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto h = CreateWin32File(mount.Path(L"lazy_id.bin"),
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h.ok()) << FormatWin32Error(h.error);

  const int nested_before = st->nested_calls.load(std::memory_order_acquire);
  fstest::nt::IoStatusBlock iosb{};
  FILE_ID_INFO id_info{};
  const NTSTATUS first_st = ntdll.NtQueryInformationFile(
      h.value->get(), &iosb, &id_info, static_cast<ULONG>(sizeof(id_info)),
      fstest::nt::FileInfoClass::FileIdInformation);
  EXPECT_EQ(first_st, STATUS_INVALID_PARAMETER) << FormatNtStatus(first_st);
  const int nested_after_first =
      st->nested_calls.load(std::memory_order_acquire);
  EXPECT_GT(nested_after_first, nested_before);

  st->fail_nested.store(false, std::memory_order_release);
  iosb = {};
  id_info = {};
  const NTSTATUS second_st = ntdll.NtQueryInformationFile(
      h.value->get(), &iosb, &id_info, static_cast<ULONG>(sizeof(id_info)),
      fstest::nt::FileInfoClass::FileIdInformation);
  ASSERT_EQ(second_st, STATUS_SUCCESS) << FormatNtStatus(second_st);
  EXPECT_EQ(id_info.VolumeSerialNumber, LiveVolState::kSerial64);
  EXPECT_GT(st->nested_calls.load(std::memory_order_acquire),
            nested_after_first);
  EXPECT_FALSE(st->saw_bad_init.load(std::memory_order_acquire));

  h.value.reset();
  st->block_non_nested.store(false, std::memory_order_release);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
