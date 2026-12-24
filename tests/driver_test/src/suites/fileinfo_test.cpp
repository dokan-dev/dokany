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
using fstest::core::SetDisposition;
using fstest::core::SetDispositionEx;
using fstest::core::SetFixedFileInfo;
using fstest::core::UniqueHandle;
using fstest::core::WriteFileContents;
using fstest::nt::FileInfoClass;

constexpr uint8_t kSentinelByte = 0xA5u;
constexpr LONGLONG kSeededFileSize = 8192;

constexpr size_t kFileAllHeaderBytes =
    offsetof(fstest::nt::FileAllInfo, name_information) +
    offsetof(fstest::nt::FileNameInfo, file_name);
static_assert(kFileAllHeaderBytes == 100u);
static_assert(sizeof(fstest::nt::FileAllInfo) == 104u);
static_assert(sizeof(fstest::nt::FileStandardInfo) == 24u);
static_assert(sizeof(fstest::nt::FileNetworkOpenInfo) == 56u);

// WDK <ntifs.h> FileNetworkPhysicalNameInformation (49).
constexpr auto kFileNetworkPhysicalNameInfoClass =
    static_cast<FileInfoClass>(49UL);

struct FileNetworkPhysicalNameInfo {
  ULONG file_name_length;
  WCHAR file_name[1];
};
constexpr size_t kNetPhysNameHeaderBytes =
    offsetof(FileNetworkPhysicalNameInfo, file_name);
static_assert(kNetPhysNameHeaderBytes == 4u);

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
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
};

struct RawQueryPumpState {
  UniqueHandle disk;
  UniqueHandle pump_ready;
  UniqueHandle dispatch_ready;
  DWORD self_pid = 0;
  DWORD timeout_ms = 15000;
  std::atomic<bool> stop{false};
  std::atomic<bool> suppress_target_size_queries{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<size_t> consumed_injections{0};
  std::atomic<size_t> root_disp_replies{0};
  std::mutex mu;
  InjectedQueryPlan plan{};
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

void ArmQueryInjection(RawQueryPumpState *st, ULONG info_class,
                       ULONG expected_request_len, NTSTATUS status,
                       ULONG payload_bytes, bool spoof_all_info = false) {
  std::lock_guard<std::mutex> lock(st->mu);
  st->plan.armed = true;
  st->plan.info_class = info_class;
  st->plan.expected_request_len = expected_request_len;
  st->plan.status = status;
  st->plan.payload_bytes = payload_bytes;
  st->plan.spoof_all_info = spoof_all_info;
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
  *out = st->plan;
  st->plan.armed = false;
  st->consumed_injections.fetch_add(1u, std::memory_order_acq_rel);
  return true;
}

bool ExtractCreatePath(const EVENT_CONTEXT *ev, ULONG ev_len,
                       std::wstring *name_out) {
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG rel_offset = ev->Operation.Create.FileNameOffset;
  constexpr size_t kCreateOffset = offsetof(EVENT_CONTEXT, Operation.Create);
  if ((name_len % sizeof(WCHAR)) != 0u || ev_len < kCreateOffset ||
      rel_offset > ev_len - kCreateOffset ||
      name_len > ev_len - kCreateOffset - rel_offset) {
    return false;
  }
  const auto *src =
      reinterpret_cast<const uint8_t *>(&ev->Operation.Create) + rel_offset;
  *name_out = ExtractWideString(src, name_len);
  return true;
}

void HandleRawCreate(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                     ULONG ev_len, RawReplyBuffer *reply_buf) {
  ::SetEvent(st->dispatch_ready.get());
  std::wstring name;
  if (!ExtractCreatePath(ev, ev_len, &name)) {
    reply_buf->Reset(ev->SerialNumber, kOtherContext)->Status =
        STATUS_INVALID_PARAMETER;
    return;
  }
  const bool is_root = (name == L"\\" || name.empty());
  const bool is_target = EqualsIgnoreCase(name, L"\\target.bin");
  const bool is_sentinel = EqualsIgnoreCase(name, L"\\sentinel.bin");
  const bool is_probe = EqualsIgnoreCase(name, L"\\fi_probe.bin");
  if (!is_root && !is_target && !is_sentinel && !is_probe) {
    reply_buf->Reset(ev->SerialNumber, kOtherContext)->Status =
        STATUS_OBJECT_NAME_NOT_FOUND;
    return;
  }

  ULONG64 ctx = kOtherContext;
  if (is_root) {
    ctx = kRootContext;
  } else if (is_target) {
    ctx = (ev->ProcessId == st->self_pid) ? kTargetContext : kTargetBgContext;
  } else if (is_sentinel && ev->ProcessId == st->self_pid) {
    ctx = kSentinelContext;
  }

  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ctx);
  reply->Status = STATUS_SUCCESS;
  if (is_root) {
    reply->Operation.Create.Flags = DOKAN_FILE_DIRECTORY;
  }
  reply->Operation.Create.Information =
      static_cast<ULONG>(fstest::nt::kFileOpened);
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
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_INFO_LENGTH_MISMATCH;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, ev->Context, payload_bytes);
  std::memcpy(reply_buf->payload(), payload, payload_bytes);
  reply->Status = STATUS_SUCCESS;
}

bool IsSizePublishingInfoClass(ULONG info_class) noexcept {
  return info_class == kFileStandardInfoClass ||
         info_class == kFileNetworkOpenInfoClass ||
         info_class == kFileAllInfoClass;
}

void HandleRawQueryInformation(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                               RawReplyBuffer *reply_buf) {
  InjectedQueryPlan plan{};
  if (TryConsumeQueryInjection(st, ev, &plan)) {
    EVENT_INFORMATION *reply =
        reply_buf->Reset(ev->SerialNumber, ev->Context, plan.payload_bytes);
    if (plan.spoof_all_info && plan.payload_bytes > 0u) {
      FillSpoofedFileAllPayload(reply_buf->payload(), plan.payload_bytes);
    }
    reply->Status = plan.status;
    return;
  }

  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const bool is_target =
      (ev->Context == kTargetContext || ev->Context == kTargetBgContext);
  if (is_target && IsSizePublishingInfoClass(info_class) &&
      st->suppress_target_size_queries.load(std::memory_order_acquire)) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_NOT_IMPLEMENTED;
    return;
  }

  const bool is_dir = (ev->Context == kRootContext);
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
    info.directory = static_cast<BOOLEAN>(is_dir);
    if (!is_dir) {
      info.allocation_size.QuadPart = kSeededFileSize;
      info.end_of_file.QuadPart = kSeededFileSize;
    }
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  if (info_class == kFileAttributeTagInfoClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    FillFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)), reply_buf);
    return;
  }
  reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
      STATUS_NOT_IMPLEMENTED;
}

void HandleRawQueryVolumeInformation(const EVENT_CONTEXT *ev,
                                     RawReplyBuffer *reply_buf) {
  if (ev->Operation.Volume.FsInformationClass != kFileFsAttributeInfoClass) {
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

void HandleRawEvent(RawQueryPumpState *st, const EVENT_CONTEXT *ev,
                    ULONG ev_len, RawReplyBuffer *reply_buf) {
  if (ev->MajorFunction == kIrpMjCreate) {
    HandleRawCreate(st, ev, ev_len, reply_buf);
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
    HandleRawQueryVolumeInformation(ev, reply_buf);
    return;
  }
  if (ev->MajorFunction == kIrpMjSetInformation &&
      ev->Context == kRootContext && ev->ProcessId == st->self_pid) {
    const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
    if (info_class == kFileDispositionInfoClass ||
        info_class == kFileDispositionInfoExClass) {
      // Reply STATUS_SUCCESS with Operation.Delete.DeletePending left zero to
      // verify the kernel checks request delete intent on the volume root.
      st->root_disp_replies.fetch_add(1u, std::memory_order_acq_rel);
      EVENT_INFORMATION *reply =
          reply_buf->Reset(ev->SerialNumber, ev->Context);
      reply->Operation.Delete.DeletePending = FALSE;
      reply->Status = STATUS_SUCCESS;
      return;
    }
  }
  if (ev->MajorFunction == kIrpMjWrite) {
    // IRP_MJ_WRITE replies carry no inline payload: StructSize stays
    // sizeof(EVENT_INFORMATION) while BufferLength reports bytes written.
    const ULONG written = ev->Operation.Write.BufferLength;
    const LONGLONG offset = ev->Operation.Write.ByteOffset.QuadPart;
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ev->Context);
    reply->BufferLength = written;
    reply->Operation.Write.CurrentByteOffset.QuadPart =
        offset + static_cast<LONGLONG>(written);
    reply->Status = STATUS_SUCCESS;
    return;
  }
  reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
      STATUS_NOT_IMPLEMENTED;
}

void RecordPumpFailure(RawQueryPumpState *st, const FsctlOutcome &res) {
  if (!st->stop.load(std::memory_order_acquire)) {
    st->last_status.store(res.status, std::memory_order_release);
  }
  if (res.timed_out) {
    st->last_timed_out.store(true, std::memory_order_release);
  }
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
    if (ev->MajorFunction == kIrpMjClose) {
      continue;
    }
    HandleRawEvent(st, ev, ev_len, reply_buf);
    const FsctlOutcome send_res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, reply_buf->data(),
        reply_buf->byte_size, nullptr, 0, st->timeout_ms);
    if (!send_res.ok()) {
      RecordPumpFailure(st, send_res);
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

template <typename Body>
void RunWithRawQuerySession(Body &&body) {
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
  ASSERT_TRUE(opened_disk.ok()) << FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<RawQueryPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->dispatch_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid() && st->dispatch_ready.valid());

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

  // Non-zero NT_SUCCESS callback results leave Operation.Delete.DeletePending
  // zero in dokan/setfile.c; the kernel must still reject the root delete.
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
      // On synchronous (FO_SYNCHRONOUS_IO) network/UNC handles targeting
      // Dokan's FILE_DEVICE_NETWORK_FILE_SYSTEM volume device (SectorSize
      // unset), NtSetInformationFile handles FilePositionInformation above
      // dokan3.sys and accepts unaligned positive offsets (observed on Windows
      // 11 build 26300; tracked as fstest GAP-08 on mirror_unc), while still
      // rejecting negative offsets.
      SCOPED_TRACE("unc_sync");
      EXPECT_NO_FATAL_FAILURE(VerifyNegativePositionRejected(unc_path, 0));
    }
  }
}

}  // namespace
}  // namespace dokan_driver_test
