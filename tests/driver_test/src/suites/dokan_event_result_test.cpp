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

#include "harness/dokan_headers.h"
#include "harness/async_io.h"
#include "harness/controllable_fs.h"
#include "harness/event_log_helpers.h"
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
#include "fstest/core/status.h"
#include "dokan/dokani.h"
#include "sys/core/wire_validate.h"
extern "C" {
#include "dokan/dokan_pool.h"
}

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ios>
#include <limits>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

enum class StubStep {
  kPushBatch,
  kPushEvent,
  kIoctl,
  kFreeResult,
  kReleaseOpenInfo,
  kSendRelease,
  kIoCtlFailed,
};

struct DispatchStubState {
  bool fail_default_pool = false;
  bool fail_extra_pool = false;
  bool fail_aligned_alloc = false;
  bool release_open_info_clears_ptr = false;
  bool record_release_step = false;
  bool forward_release_open_info = false;
  bool poison_released_buffers = false;
  bool poison_default_pool_payload = false;
  bool track_batch_refcount = false;
  bool overwrite_output_prefix = false;
  bool has_ioctl_output_frame = false;
  bool ioctl_populate_bytes_on_error = false;
  EVENT_CONTEXT ioctl_output_frame{};
  BOOL send_release_return = TRUE;
  DWORD ioctl_return_error = ERROR_SUCCESS;
  DWORD ioctl_bytes_returned = 0;
  int default_pool_calls = 0;
  int extra_pool_calls = 0;
  int aligned_alloc_calls = 0;
  size_t last_alloc_size = 0;
  int event_completion_calls = 0;
  int release_open_info_calls = 0;
  int spy_get_security_calls = 0;
  SECURITY_INFORMATION last_get_security_info = 0u;
  NTSTATUS spy_get_security_status = STATUS_SUCCESS;
  ULONG spy_get_security_needed = 0u;
  bool spy_get_security_write_needed = false;
  int spy_set_security_calls = 0;
  SECURITY_INFORMATION last_set_security_info = 0u;
  const void *last_set_security_sd = nullptr;
  ULONG last_set_security_len = 0;
  int spy_move_file_calls = 0;
  ULONG last_move_file_flags = 0;
  std::wstring last_move_file_dest;
  int spy_set_disposition_calls = 0;
  ULONG last_set_disposition_flags = 0;
  int free_event_result_calls = 0;
  int ioctl_calls = 0;
  PEVENT_INFORMATION last_freed_result = nullptr;
  ULONG last_freed_size = 0;
  BOOL last_freed_pool_allocated = FALSE;
  HANDLE last_ioctl_device = nullptr;
  DWORD last_ioctl_code = 0;
  PVOID last_ioctl_input = nullptr;
  DWORD last_ioctl_input_length = 0;
  PVOID last_ioctl_output = nullptr;
  DWORD last_ioctl_output_length = 0;
  PDOKAN_IO_BATCH last_ioctl_batch = nullptr;
  PDWORD last_ioctl_bytes_returned_ptr = nullptr;
  bool has_captured_reply = false;
  EVENT_INFORMATION captured_reply{};
  std::vector<PDOKAN_IO_BATCH> pushed_batches;
  std::vector<PDOKAN_IO_BATCH> recycled_batches;
  int batch_refcount_underflows = 0;
  int batch_use_after_recycle = 0;
  std::vector<PDOKAN_IO_EVENT> pushed_events;
  std::vector<PDOKAN_OPEN_INFO> pushed_open_infos;
  std::vector<std::unique_ptr<DOKAN_OPEN_INFO>> owned_open_infos;
  int open_requestor_token_calls = 0;
  PDOKAN_OPEN_INFO last_released_open_info = nullptr;
  std::vector<std::wstring> released_devices;
  std::vector<std::pair<PDOKAN_INSTANCE, DWORD>> failed_instances;
  std::vector<StubStep> steps;
  NTSTATUS completed_status = STATUS_UNSUCCESSFUL;
  ULONG completed_buffer_length = 0;
  ULONG64 completed_context = 0;
  PDOKAN_FILENAME_TABLE table = nullptr;
  PDOKAN_FILENAME_SLOT slot = nullptr;
};

DispatchStubState g_stub{};

class ScopedStubState {
 public:
  ScopedStubState() { g_stub = DispatchStubState{}; }
  ~ScopedStubState() { g_stub = DispatchStubState{}; }
  ScopedStubState(const ScopedStubState &) = delete;
  ScopedStubState &operator=(const ScopedStubState &) = delete;
  ScopedStubState(ScopedStubState &&) = delete;
  ScopedStubState &operator=(ScopedStubState &&) = delete;
};

PEVENT_INFORMATION AllocZeroedAligned(size_t size) {
  auto *ptr = static_cast<PEVENT_INFORMATION>(_aligned_malloc(size, 64));
  if (ptr != nullptr) {
    std::memset(ptr, 0, size);
  }
  return ptr;
}

void FreeResult(PDOKAN_IO_EVENT io_event) {
  if (io_event->EventResult != nullptr) {
    _aligned_free(io_event->EventResult);
    io_event->EventResult = nullptr;
    io_event->EventResultSize = 0;
    io_event->PoolAllocated = FALSE;
  }
}

PEVENT_INFORMATION PopExtraStub(size_t size) {
  ++g_stub.extra_pool_calls;
  if (g_stub.fail_extra_pool) {
    return nullptr;
  }
  return AllocZeroedAligned(size);
}

class ScopedSecurityHarness {
 public:
  explicit ScopedSecurityHarness(LPCWSTR path) {
    DokanFilenameTableInit(&table_, /*CaseSensitive=*/FALSE,
                           /*UseAltStream=*/FALSE, nullptr);
    PDOKAN_FILENAME_SLOT prepared = DokanFilenameTablePrepare(&table_, path);
    slot_ = DokanFilenameTableCommit(&table_, prepared);
    g_stub.table = &table_;
    g_stub.slot = slot_;

    instance_.DokanOperations = &ops_;
    io_event_.DokanInstance = &instance_;
    io_event_.EventContext = &context_;
    context_.MajorFunction = IRP_MJ_QUERY_SECURITY;
    context_.SerialNumber = 42u;
    context_.Context = 0x1234u;
    context_.Operation.Security.SecurityInformation =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
        DACL_SECURITY_INFORMATION;
  }

  ~ScopedSecurityHarness() {
    FreeResult(&io_event_);
    g_stub.table = nullptr;
    g_stub.slot = nullptr;
    DokanFilenameTableDetach(&table_, &slot_);
    DokanFilenameTableDestroy(&table_);
  }

  ScopedSecurityHarness(const ScopedSecurityHarness &) = delete;
  ScopedSecurityHarness &operator=(const ScopedSecurityHarness &) = delete;
  ScopedSecurityHarness(ScopedSecurityHarness &&) = delete;
  ScopedSecurityHarness &operator=(ScopedSecurityHarness &&) = delete;

  DOKAN_OPERATIONS &ops() noexcept { return ops_; }
  DOKAN_IO_EVENT &io_event() noexcept { return io_event_; }
  EVENT_CONTEXT &context() noexcept { return context_; }

 private:
  DOKAN_FILENAME_TABLE table_{};
  PDOKAN_FILENAME_SLOT slot_ = nullptr;
  DOKAN_OPERATIONS ops_{};
  DOKAN_INSTANCE instance_{};
  EVENT_CONTEXT context_{};
  DOKAN_IO_EVENT io_event_{};
};

NTSTATUS DOKAN_CALLBACK SpyGetFileSecurity(LPCWSTR,
                                           SECURITY_INFORMATION sec_info,
                                           PSECURITY_DESCRIPTOR, ULONG,
                                           PULONG length_needed,
                                           const DOKAN_FILE_INFO *) {
  ++g_stub.spy_get_security_calls;
  g_stub.last_get_security_info = sec_info;
  if (g_stub.spy_get_security_write_needed && length_needed != nullptr) {
    *length_needed = g_stub.spy_get_security_needed;
  }
  return g_stub.spy_get_security_status;
}

NTSTATUS DOKAN_CALLBACK SpySetFileSecurity(LPCWSTR,
                                           SECURITY_INFORMATION sec_info,
                                           const VOID *sd, ULONG buffer_length,
                                           const DOKAN_FILE_INFO *) {
  ++g_stub.spy_set_security_calls;
  g_stub.last_set_security_info = sec_info;
  g_stub.last_set_security_sd = sd;
  g_stub.last_set_security_len = buffer_length;
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK SpyMoveFile(LPCWSTR, LPCWSTR new_file_name,
                                    ULONG rename_flags,
                                    const DOKAN_FILE_INFO *) {
  ++g_stub.spy_move_file_calls;
  g_stub.last_move_file_flags = rename_flags;
  g_stub.last_move_file_dest = new_file_name != nullptr ? new_file_name : L"";
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK SpySetFileDisposition(LPCWSTR, ULONG disposition_flags,
                                              const DOKAN_FILE_INFO *) {
  ++g_stub.spy_set_disposition_calls;
  g_stub.last_set_disposition_flags = disposition_flags;
  return STATUS_SUCCESS;
}

class ScopedSetFileHarness {
 public:
  explicit ScopedSetFileHarness(LPCWSTR path) {
    DokanFilenameTableInit(&instance_.FileNameTable, /*CaseSensitive=*/FALSE,
                           /*UseAltStream=*/FALSE, nullptr);
    PDOKAN_FILENAME_SLOT prepared =
        DokanFilenameTablePrepare(&instance_.FileNameTable, path);
    open_info_.NameSlot =
        DokanFilenameTableCommit(&instance_.FileNameTable, prepared);
    open_info_.DokanInstance = &instance_;
    open_info_.EventId = 7u;
    g_stub.table = &instance_.FileNameTable;
    g_stub.slot = open_info_.NameSlot;

    ops_.MoveFile = SpyMoveFile;
    ops_.SetFileDisposition = SpySetFileDisposition;
    instance_.DokanOperations = &ops_;
    io_event_.DokanInstance = &instance_;
    io_event_.DokanOpenInfo = &open_info_;
  }

  ~ScopedSetFileHarness() {
    FreeResult(&io_event_);
    g_stub.table = nullptr;
    g_stub.slot = nullptr;
    DokanFilenameTableDetach(&instance_.FileNameTable, &open_info_.NameSlot);
    DokanFilenameTableDestroy(&instance_.FileNameTable);
  }

  ScopedSetFileHarness(const ScopedSetFileHarness &) = delete;
  ScopedSetFileHarness &operator=(const ScopedSetFileHarness &) = delete;
  ScopedSetFileHarness(ScopedSetFileHarness &&) = delete;
  ScopedSetFileHarness &operator=(ScopedSetFileHarness &&) = delete;

  DOKAN_IO_EVENT &io_event() noexcept { return io_event_; }
  DOKAN_INSTANCE &instance() noexcept { return instance_; }
  DOKAN_OPEN_INFO &open_info() noexcept { return open_info_; }
  DOKAN_OPERATIONS &ops() noexcept { return ops_; }

 private:
  DOKAN_OPERATIONS ops_{};
  DOKAN_INSTANCE instance_{};
  DOKAN_OPEN_INFO open_info_{};
  DOKAN_IO_EVENT io_event_{};
};

}  // namespace

extern "C" {

BOOL DokanIsDebugLogEnabled() { return FALSE; }
VOID DokanLogWriteA(ULONG, LPCSTR) {}
VOID DokanLogWriteW(ULONG, LPCWSTR) {}

PEVENT_INFORMATION AllocAlignedEventResult(size_t Size) {
  ++g_stub.aligned_alloc_calls;
  g_stub.last_alloc_size = Size;
  if (Size == 0 || g_stub.fail_aligned_alloc) {
    return nullptr;
  }
  return static_cast<PEVENT_INFORMATION>(_aligned_malloc(Size, 64));
}

PEVENT_INFORMATION PopEventResult() {
  ++g_stub.default_pool_calls;
  if (g_stub.fail_default_pool) {
    return nullptr;
  }
  PEVENT_INFORMATION ptr = AllocZeroedAligned(DOKAN_EVENT_INFO_DEFAULT_SIZE);
  if (ptr != nullptr && g_stub.poison_default_pool_payload) {
    constexpr size_t kPayloadOff = offsetof(EVENT_INFORMATION, Buffer);
    std::memset(reinterpret_cast<UCHAR *>(ptr) + kPayloadOff, 0xA5,
                DOKAN_EVENT_INFO_DEFAULT_SIZE - kPayloadOff);
  }
  return ptr;
}

PEVENT_INFORMATION Pop16KEventResult() {
  return PopExtraStub(DOKAN_EVENT_INFO_16K_SIZE);
}

PEVENT_INFORMATION Pop32KEventResult() {
  return PopExtraStub(DOKAN_EVENT_INFO_32K_SIZE);
}

PEVENT_INFORMATION Pop64KEventResult() {
  return PopExtraStub(DOKAN_EVENT_INFO_64K_SIZE);
}

PEVENT_INFORMATION Pop128KEventResult() {
  return PopExtraStub(DOKAN_EVENT_INFO_128K_SIZE);
}

PDOKAN_SHARED_FILENAME DokanAcquireEventFileNameOrFail(PDOKAN_IO_EVENT) {
  if (g_stub.table == nullptr || g_stub.slot == nullptr) {
    return nullptr;
  }
  return DokanFilenameTableAcquire(g_stub.table, g_stub.slot);
}

BOOL DokanIsVolumeRootPath(_In_opt_ LPCWSTR FileName) {
  return FileName != nullptr && wcscmp(FileName, L"\\") == 0;
}

VOID EventCompletion(PDOKAN_IO_EVENT EventInfo) {
  ++g_stub.event_completion_calls;
  if (EventInfo != nullptr && EventInfo->EventResult != nullptr) {
    g_stub.completed_status = EventInfo->EventResult->Status;
    g_stub.completed_buffer_length = EventInfo->EventResult->BufferLength;
    g_stub.completed_context = EventInfo->EventResult->Context;
  }
}

VOID ReleaseDokanOpenInfo(PDOKAN_IO_EVENT IoEvent) {
  if (g_stub.record_release_step) {
    g_stub.steps.push_back(StubStep::kReleaseOpenInfo);
  }
  ++g_stub.release_open_info_calls;
  g_stub.last_released_open_info =
      (IoEvent != nullptr) ? IoEvent->DokanOpenInfo : nullptr;
  if (g_stub.forward_release_open_info) {
    DokanReleaseOpenInfo(IoEvent);
    return;
  }
  if (g_stub.release_open_info_clears_ptr && IoEvent != nullptr) {
    IoEvent->DokanOpenInfo = nullptr;
  }
}

VOID CheckFileName(LPWSTR FileName) {
  if (FileName == nullptr) {
    return;
  }
  size_t len = wcslen(FileName);
  if (len >= 2 && FileName[0] == L'\\' && FileName[1] == L'\\') {
    std::memmove(FileName, FileName + 1, len * sizeof(WCHAR));
    --len;
  }
  if (len > 2 && FileName[len - 1] == L'\\') {
    FileName[len - 1] = L'\0';
  }
}

HANDLE DokanOpenRequestorTokenForEvent(_In_ PDOKAN_IO_EVENT) {
  ++g_stub.open_requestor_token_calls;
  return INVALID_HANDLE_VALUE;
}

PDOKAN_OPEN_INFO PopFileOpenInfo() {
  auto info = std::make_unique<DOKAN_OPEN_INFO>();
  std::memset(info.get(), 0, sizeof(*info));
  PDOKAN_OPEN_INFO raw = info.get();
  g_stub.owned_open_infos.push_back(std::move(info));
  return raw;
}

VOID PushFileOpenInfo(PDOKAN_OPEN_INFO OpenInfo) {
  g_stub.pushed_open_infos.push_back(OpenInfo);
}

VOID FreeIoEventResult(PEVENT_INFORMATION EventResult, ULONG EventResultSize,
                       BOOL PoolAllocated) {
  g_stub.steps.push_back(StubStep::kFreeResult);
  ++g_stub.free_event_result_calls;
  g_stub.last_freed_result = EventResult;
  g_stub.last_freed_size = EventResultSize;
  g_stub.last_freed_pool_allocated = PoolAllocated;
  if (EventResult != nullptr) {
    _aligned_free(EventResult);
  }
}

PDOKAN_IO_BATCH PopIoBatchBuffer() { return nullptr; }

VOID FreeIoBatchBuffer(PDOKAN_IO_BATCH IoBatch) {
  if (IoBatch != nullptr) {
    _aligned_free(IoBatch);
  }
}

VOID PushIoBatchBuffer(PDOKAN_IO_BATCH IoBatch) {
  g_stub.steps.push_back(StubStep::kPushBatch);
  g_stub.pushed_batches.push_back(IoBatch);
  if (IoBatch == nullptr) {
    return;
  }
  if (g_stub.track_batch_refcount) {
    if (std::find(g_stub.recycled_batches.begin(),
                  g_stub.recycled_batches.end(),
                  IoBatch) != g_stub.recycled_batches.end()) {
      ++g_stub.batch_use_after_recycle;
      return;
    }
    const LONG remaining =
        InterlockedDecrement(&IoBatch->EventContextBatchCount);
    if (remaining > 0) {
      return;
    }
    if (remaining < 0) {
      ++g_stub.batch_refcount_underflows;
    }
    g_stub.recycled_batches.push_back(IoBatch);
  }
  if (g_stub.poison_released_buffers) {
    std::memset(IoBatch, 0xDD, sizeof(DOKAN_IO_BATCH));
  }
}

BOOL SendReleaseIRP(LPCWSTR DeviceName) {
  g_stub.steps.push_back(StubStep::kSendRelease);
  const wchar_t *name = DeviceName != nullptr ? DeviceName : L"<null>";
  g_stub.released_devices.emplace_back(name);
  return g_stub.send_release_return;
}

VOID OnDeviceIoCtlFailed(PDOKAN_INSTANCE DokanInstance, DWORD Result) {
  g_stub.steps.push_back(StubStep::kIoCtlFailed);
  g_stub.failed_instances.emplace_back(DokanInstance, Result);
}

VOID PushIoEventBuffer(PDOKAN_IO_EVENT IoEvent) {
  g_stub.steps.push_back(StubStep::kPushEvent);
  g_stub.pushed_events.push_back(IoEvent);
  if (g_stub.poison_released_buffers && IoEvent != nullptr) {
    std::memset(IoEvent, 0xDD, sizeof(DOKAN_IO_EVENT));
  }
}

DWORD SendOverlappedDeviceIoControl(
    _In_ HANDLE Device, _In_ DWORD IoControlCode,
    _In_reads_bytes_opt_(InputLength) PVOID InputBuffer, _In_ DWORD InputLength,
    _Out_writes_bytes_opt_(OutputLength) PVOID OutputBuffer,
    _In_ DWORD OutputLength, _Inout_opt_ PDOKAN_IO_BATCH IoBatch,
    _Out_opt_ PDWORD BytesReturned) {
  g_stub.steps.push_back(StubStep::kIoctl);
  ++g_stub.ioctl_calls;
  g_stub.last_ioctl_device = Device;
  g_stub.last_ioctl_code = IoControlCode;
  g_stub.last_ioctl_input = InputBuffer;
  g_stub.last_ioctl_input_length = InputLength;
  g_stub.last_ioctl_output = OutputBuffer;
  g_stub.last_ioctl_output_length = OutputLength;
  g_stub.last_ioctl_batch = IoBatch;
  g_stub.last_ioctl_bytes_returned_ptr = BytesReturned;
  g_stub.has_captured_reply = false;
  std::memset(&g_stub.captured_reply, 0, sizeof(g_stub.captured_reply));
  if (InputBuffer != nullptr && InputLength >= sizeof(EVENT_INFORMATION)) {
    std::memcpy(&g_stub.captured_reply, InputBuffer, sizeof(EVENT_INFORMATION));
    g_stub.has_captured_reply = true;
  }
  if (g_stub.overwrite_output_prefix && OutputBuffer != nullptr &&
      OutputLength >= sizeof(EVENT_CONTEXT)) {
    std::memset(OutputBuffer, 0xEE, sizeof(EVENT_CONTEXT));
  }
  if (g_stub.has_ioctl_output_frame && OutputBuffer != nullptr &&
      OutputLength > 0u) {
    const size_t copy_len = (std::min)(static_cast<size_t>(OutputLength),
                                       sizeof(g_stub.ioctl_output_frame));
    std::memcpy(OutputBuffer, &g_stub.ioctl_output_frame, copy_len);
  }
  if (BytesReturned != nullptr) {
    *BytesReturned =
        (g_stub.ioctl_return_error == static_cast<DWORD>(ERROR_SUCCESS) ||
         g_stub.ioctl_populate_bytes_on_error)
            ? g_stub.ioctl_bytes_returned
            : 0u;
  }
  return g_stub.ioctl_return_error;
}

}  // extern "C"

namespace dokan_driver_test {
namespace {

TEST(DokanEventResultSuite, TryGetEventInformationLengthBoundariesAndWrap) {
  constexpr ULONG kBufOff =
      static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer));
  constexpr ULONG kMinStruct = static_cast<ULONG>(sizeof(EVENT_INFORMATION));
  constexpr ULONG kMaxUlong = std::numeric_limits<ULONG>::max();

  EXPECT_FALSE(DokanTryGetEventInformationLength(0, nullptr));

  ULONG length = 0;
  ASSERT_TRUE(DokanTryGetEventInformationLength(0, &length));
  EXPECT_EQ(length, kMinStruct);
  ASSERT_TRUE(DokanTryGetEventInformationLength(8, &length));
  EXPECT_EQ(length, kMinStruct);
  ASSERT_TRUE(DokanTryGetEventInformationLength(9, &length));
  EXPECT_EQ(length, kBufOff + 9u);
  ASSERT_TRUE(DokanTryGetEventInformationLength(4096, &length));
  EXPECT_EQ(length, kBufOff + 4096u);
  ASSERT_TRUE(DokanTryGetEventInformationLength(131072, &length));
  EXPECT_EQ(length, kBufOff + 131072u);

  const ULONG max_payload = kMaxUlong - kBufOff;
  EXPECT_EQ(max_payload, 0xFFFFFF7Fu);
  ASSERT_TRUE(DokanTryGetEventInformationLength(max_payload, &length));
  EXPECT_EQ(length, kMaxUlong);

  for (ULONG wrapping : {0xFFFFFF80UL, 0xFFFFFFD8UL, kMaxUlong}) {
    length = 123u;
    EXPECT_FALSE(DokanTryGetEventInformationLength(wrapping, &length));
    EXPECT_EQ(length, 0u);
  }
}

TEST(DokanEventResultSuite, PrepareDispatchResultRejectsWrapWithoutAllocating) {
  for (bool use_extra : {false, true}) {
    for (ULONG wrapping : {0xFFFFFF80u, 0xFFFFFFD8u, 0xFFFFFFFFu}) {
      ScopedStubState stub_guard;
      ScopedSecurityHarness harness(L"\\probe.txt");
      PDOKAN_SHARED_FILENAME fname =
          DokanAcquireEventFileNameOrFail(&harness.io_event());
      ASSERT_NE(fname, nullptr);
      const LONG refs_before = fname->RefCount;

      EXPECT_FALSE(DokanPrepareDispatchResult(
          &harness.io_event(), wrapping, use_extra ? TRUE : FALSE,
          /*ClearNonPoolBuffer=*/TRUE, fname));
      EXPECT_EQ(fname->RefCount, refs_before - 1);
      EXPECT_EQ(g_stub.aligned_alloc_calls, 0);
      EXPECT_EQ(g_stub.extra_pool_calls, 0);
      EXPECT_EQ(g_stub.default_pool_calls, 1);
      EXPECT_EQ(g_stub.event_completion_calls, 1);
      EXPECT_EQ(g_stub.release_open_info_calls, 0);
      EXPECT_EQ(g_stub.completed_status, STATUS_INVALID_PARAMETER);
      EXPECT_EQ(g_stub.completed_buffer_length, 0u);
    }
  }
}

TEST(DokanEventResultSuite, PrepareDispatchResultOomAndExtraPoolFallback) {
  // Default pool OOM leaves EventResult clean and does not retry
  // PopEventResult a second time.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_default_pool = true;
    EXPECT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_EQ(io_event.EventResult, nullptr);
    EXPECT_EQ(io_event.EventResultSize, 0u);
    EXPECT_FALSE(io_event.PoolAllocated);
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }

  // Non-pool OOM replies with STATUS_INSUFFICIENT_RESOURCES from default pool.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_aligned_alloc = true;
    EXPECT_FALSE(DokanPrepareDispatchResult(
        &io_event, 8192, /*UseExtraMemoryPool=*/FALSE,
        /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_EQ(g_stub.aligned_alloc_calls, 1);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    EXPECT_EQ(g_stub.release_open_info_calls, 0);
    EXPECT_EQ(g_stub.completed_status, STATUS_INSUFFICIENT_RESOURCES);
    FreeResult(&io_event);
  }

  // Extra pool OOM falling back to aligned alloc keeps PoolAllocated FALSE and
  // stores the exact requested EventResultSize (not the larger 16 KiB bucket).
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_READ;
    context.SerialNumber = 0x100000007ULL;
    context.Context = 99u;
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_extra_pool = true;
    constexpr ULONG kReq = 10000u;
    constexpr ULONG kExpected =
        static_cast<ULONG>(offsetof(EVENT_INFORMATION, Buffer)) + kReq;
    ASSERT_TRUE(
        DokanPrepareDispatchResult(&io_event, kReq, /*UseExtraMemoryPool=*/TRUE,
                                   /*ClearNonPoolBuffer=*/FALSE, nullptr));
    ASSERT_NE(io_event.EventResult, nullptr);
    EXPECT_EQ(io_event.EventResultSize, kExpected);
    EXPECT_FALSE(io_event.PoolAllocated);
    EXPECT_EQ(io_event.EventResult->SerialNumber, 0x100000007ULL);
    EXPECT_EQ(io_event.EventResult->Context, 0u);
    EXPECT_TRUE(DokanCoreValidateEventInfoReserved(
        io_event.EventResult->Flags, /*valid_flags=*/0u,
        io_event.EventResult->Reserved0, io_event.EventResult->MetadataOffset,
        io_event.EventResult->MetadataBytes, io_event.EventResult->Reserved));
    FreeResult(&io_event);

    // Extra pool hit sets PoolAllocated TRUE and skips aligned alloc.
    g_stub.fail_extra_pool = false;
    const int allocs_before = g_stub.aligned_alloc_calls;
    ASSERT_TRUE(
        DokanPrepareDispatchResult(&io_event, kReq, /*UseExtraMemoryPool=*/TRUE,
                                   /*ClearNonPoolBuffer=*/FALSE, nullptr));
    ASSERT_NE(io_event.EventResult, nullptr);
    EXPECT_EQ(io_event.EventResultSize,
              static_cast<ULONG>(DOKAN_EVENT_INFO_16K_SIZE));
    EXPECT_TRUE(io_event.PoolAllocated);
    EXPECT_EQ(g_stub.aligned_alloc_calls, allocs_before);
    FreeResult(&io_event);
  }
}

TEST(DokanEventResultSuite,
     DispatchQuerySecurityRejectsWrappedLengthWithoutOverflow) {
  for (bool with_callback : {false, true}) {
    for (ULONG wrapping : {0xFFFFFF80u, 0xFFFFFFD8u, 0xFFFFFFFFu}) {
      ScopedStubState stub_guard;
      ScopedSecurityHarness harness(L"\\probe.txt");
      if (with_callback) {
        harness.ops().GetFileSecurity = SpyGetFileSecurity;
      }
      harness.context().Operation.Security.BufferLength = wrapping;

      DispatchQuerySecurity(&harness.io_event());

      EXPECT_EQ(g_stub.aligned_alloc_calls, 0);
      EXPECT_EQ(g_stub.spy_get_security_calls, 0);
      EXPECT_EQ(g_stub.event_completion_calls, 1);
      EXPECT_EQ(g_stub.release_open_info_calls, 0);
      EXPECT_EQ(g_stub.completed_status, STATUS_INVALID_PARAMETER);
      EXPECT_EQ(g_stub.completed_buffer_length, 0u);
      ASSERT_NE(harness.io_event().EventResult, nullptr);
      EXPECT_TRUE(harness.io_event().PoolAllocated);
      EXPECT_EQ(harness.io_event().EventResultSize,
                static_cast<ULONG>(DOKAN_EVENT_INFO_DEFAULT_SIZE));
    }
  }
}

TEST(DokanEventResultSuite, DispatchQuerySecurityHandlesAllocationFailure) {
  // Large non-wrapping request failing aligned alloc replies with
  // STATUS_INSUFFICIENT_RESOURCES from the default pool.
  {
    ScopedStubState stub_guard;
    ScopedSecurityHarness harness(L"\\probe.txt");
    harness.ops().GetFileSecurity = SpyGetFileSecurity;
    harness.context().Operation.Security.BufferLength = 0xFFFFFF7Fu;
    g_stub.fail_aligned_alloc = true;

    DispatchQuerySecurity(&harness.io_event());

    EXPECT_EQ(g_stub.aligned_alloc_calls, 1);
    EXPECT_EQ(g_stub.last_alloc_size, static_cast<size_t>(0xFFFFFFFFu));
    EXPECT_EQ(g_stub.spy_get_security_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    EXPECT_EQ(g_stub.release_open_info_calls, 0);
    EXPECT_EQ(g_stub.completed_status, STATUS_INSUFFICIENT_RESOURCES);
    EXPECT_EQ(g_stub.completed_buffer_length, 0u);
  }

  // If the fallback default pool also fails, release open info cleanly without
  // dereferencing a NULL EventResult.
  {
    ScopedStubState stub_guard;
    ScopedSecurityHarness harness(L"\\probe.txt");
    harness.ops().GetFileSecurity = SpyGetFileSecurity;
    harness.context().Operation.Security.BufferLength = 0xFFFFFF7Fu;
    g_stub.fail_aligned_alloc = true;
    g_stub.fail_default_pool = true;

    DispatchQuerySecurity(&harness.io_event());

    EXPECT_EQ(g_stub.spy_get_security_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_EQ(harness.io_event().EventResult, nullptr);
    EXPECT_EQ(harness.io_event().EventResultSize, 0u);
    EXPECT_TRUE(harness.io_event().HasFallbackStatus);
    EXPECT_EQ(harness.io_event().FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }

  // Default-pool OOM on a small request releases open info without retrying
  // PopEventResult a second time.
  {
    ScopedStubState stub_guard;
    ScopedSecurityHarness harness(L"\\probe.txt");
    g_stub.fail_default_pool = true;
    harness.context().Operation.Security.BufferLength = 0u;

    DispatchQuerySecurity(&harness.io_event());

    EXPECT_EQ(g_stub.default_pool_calls, 1);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_EQ(harness.io_event().EventResult, nullptr);
    EXPECT_TRUE(harness.io_event().HasFallbackStatus);
    EXPECT_EQ(harness.io_event().FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }
}

TEST(DokanEventResultSuite, DefaultGetFileSecurityBufferBoundaries) {
  SECURITY_INFORMATION info = OWNER_SECURITY_INFORMATION |
                              GROUP_SECURITY_INFORMATION |
                              DACL_SECURITY_INFORMATION;
  DOKAN_FILE_INFO file_info{};
  ULONG needed = 0;

  // Zero-byte query reports required size without writing.
  EXPECT_EQ(DefaultGetFileSecurity(L"\\probe.txt", &info, nullptr, 0, &needed,
                                   &file_info),
            STATUS_BUFFER_OVERFLOW);
  ASSERT_GT(needed, 0u);

  // One byte short reports STATUS_BUFFER_OVERFLOW and leaves buffer untouched.
  constexpr uint8_t kCanary = 0xA5u;
  std::vector<uint8_t> small_buf(needed, kCanary);
  ULONG needed_small = 0;
  EXPECT_EQ(DefaultGetFileSecurity(L"\\probe.txt", &info, small_buf.data(),
                                   needed - 1u, &needed_small, &file_info),
            STATUS_BUFFER_OVERFLOW);
  EXPECT_EQ(needed_small, needed);
  for (uint8_t b : small_buf) {
    EXPECT_EQ(b, kCanary);
  }

  // Exact-size buffer succeeds and leaves the trailing canary byte untouched.
  std::vector<uint8_t> exact_buf(needed + 1u, kCanary);
  ULONG needed_exact = 0;
  ASSERT_EQ(DefaultGetFileSecurity(L"\\probe.txt", &info, exact_buf.data(),
                                   needed, &needed_exact, &file_info),
            STATUS_SUCCESS);
  EXPECT_EQ(needed_exact, needed);
  EXPECT_TRUE(IsValidSecurityDescriptor(exact_buf.data()));
  EXPECT_EQ(exact_buf[needed], kCanary);

  // DispatchQuerySecurity routes NULL GetFileSecurity to DefaultGetFileSecurity
  // cleanly for an exact-size request.
  ScopedStubState stub_guard;
  ScopedSecurityHarness harness(L"\\probe.txt");
  harness.context().Operation.Security.BufferLength = needed;
  DispatchQuerySecurity(&harness.io_event());
  EXPECT_EQ(g_stub.event_completion_calls, 1);
  EXPECT_EQ(g_stub.completed_status, STATUS_SUCCESS);
  EXPECT_EQ(g_stub.completed_buffer_length, needed);
  ASSERT_NE(harness.io_event().EventResult, nullptr);
  EXPECT_EQ(harness.io_event().EventResult->Operation.Security.LengthNeeded,
            0u);
  EXPECT_EQ(harness.io_event().EventResult->Operation.Security.Reserved0, 0u);
  EXPECT_TRUE(
      IsValidSecurityDescriptor(harness.io_event().EventResult->Buffer));
}

TEST(DokanEventResultSuite, DispatchQuerySecurityOverflowUsesLengthNeededArm) {
  struct Case {
    const char *name;
    ULONG requested;
    NTSTATUS cb_status;
    ULONG cb_needed;
    NTSTATUS expected_status;
    ULONG expected_buf_len;
    ULONG expected_length_needed;
  };
  constexpr Case kCases[] = {
      {"explicit_overflow", 0u, STATUS_BUFFER_OVERFLOW, 256u,
       STATUS_BUFFER_OVERFLOW, 0u, 256u},
      {"success_short_normalized", 64u, STATUS_SUCCESS, 256u,
       STATUS_BUFFER_OVERFLOW, 0u, 256u},
      {"success_exact_fit", 64u, STATUS_SUCCESS, 64u, STATUS_SUCCESS, 64u, 0u},
      {"error_clears_both", 64u, STATUS_ACCESS_DENIED, 256u,
       STATUS_ACCESS_DENIED, 0u, 0u},
  };
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedSecurityHarness harness(L"\\probe.txt");
    harness.ops().GetFileSecurity = SpyGetFileSecurity;
    harness.context().Operation.Security.BufferLength = tc.requested;
    g_stub.spy_get_security_status = tc.cb_status;
    g_stub.spy_get_security_needed = tc.cb_needed;
    g_stub.spy_get_security_write_needed = true;

    DispatchQuerySecurity(&harness.io_event());
    EXPECT_EQ(g_stub.spy_get_security_calls, 1);
    EXPECT_EQ(g_stub.last_get_security_info,
              static_cast<SECURITY_INFORMATION>(OWNER_SECURITY_INFORMATION |
                                                GROUP_SECURITY_INFORMATION |
                                                DACL_SECURITY_INFORMATION));
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(harness.io_event().EventResult, nullptr);
    const EVENT_INFORMATION *res = harness.io_event().EventResult;
    EXPECT_EQ(res->Status, tc.expected_status);
    EXPECT_EQ(res->BufferLength, tc.expected_buf_len);
    EXPECT_EQ(res->Operation.Security.LengthNeeded, tc.expected_length_needed);
    EXPECT_EQ(res->Operation.Security.Reserved0, 0u);
  }
}

TEST(DokanEventResultSuite,
     DispatchSetInformationZeroesRenameEchoAndDispositionArm) {
  constexpr ULONG kHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr ULONG64 kZeroOp[4] = {0u, 0u, 0u, 0u};

  auto build_setfile_ctx = [](ULONG info_class, const void *payload,
                              ULONG payload_len) {
    const ULONG total = (kHdr + payload_len + 7u) & ~7u;
    std::vector<uint64_t> words(total / sizeof(uint64_t), 0u);
    auto *raw = reinterpret_cast<uint8_t *>(words.data());
    auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);
    ctx->HeaderSize = static_cast<USHORT>(kHdr);
    ctx->Length = total;
    ctx->MajorFunction = IRP_MJ_SET_INFORMATION;
    ctx->SerialNumber = 99u;
    ctx->Operation.SetFile.FileInformationClass = info_class;
    ctx->Operation.SetFile.BufferOffset = kHdr;
    ctx->Operation.SetFile.BufferLength = payload_len;
    std::memcpy(raw + kHdr, payload, payload_len);
    return words;
  };

  // Rename (legacy and Ex, including a destination > 4 KiB default pool buffer)
  // allocates only from the default pool, emits BufferLength == 0 with a zeroed
  // Operation.SetFile arm, and still updates the cached filename table entry.
  const std::wstring long_dest = L"\\" + std::wstring(2200u, L'r');
  struct RenameCase {
    const char *name;
    ULONG info_class;
    std::wstring dest;
    ULONG expected_flags;
  };
  const RenameCase kRenameCases[] = {
      {"legacy_short", static_cast<ULONG>(FileRenameInformation), L"\\dst.txt",
       FILE_RENAME_REPLACE_IF_EXISTS},
      {"ex_over_4k", static_cast<ULONG>(FileRenameInformationEx), long_dest,
       FILE_RENAME_REPLACE_IF_EXISTS | FILE_RENAME_POSIX_SEMANTICS},
  };
  for (const auto &tc : kRenameCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\src.txt");
    const ULONG name_bytes = static_cast<ULONG>(tc.dest.size() * sizeof(WCHAR));
    const ULONG hdr_bytes =
        static_cast<ULONG>(offsetof(DOKAN_RENAME_INFORMATION, FileName));
    std::vector<uint8_t> payload(hdr_bytes + name_bytes, 0u);
    auto *ren = reinterpret_cast<DOKAN_RENAME_INFORMATION *>(payload.data());
    if (tc.info_class == static_cast<ULONG>(FileRenameInformationEx)) {
      ren->Flags = tc.expected_flags;
    } else {
      ren->ReplaceIfExists = TRUE;
    }
    ren->FileNameLength = name_bytes;
    std::memcpy(payload.data() + hdr_bytes, tc.dest.data(), name_bytes);

    auto words = build_setfile_ctx(tc.info_class, payload.data(),
                                   static_cast<ULONG>(payload.size()));
    harness.io_event().EventContext =
        reinterpret_cast<EVENT_CONTEXT *>(words.data());
    DispatchSetInformation(&harness.io_event());

    EXPECT_EQ(g_stub.spy_move_file_calls, 1);
    EXPECT_EQ(g_stub.last_move_file_flags, tc.expected_flags);
    EXPECT_EQ(g_stub.last_move_file_dest, tc.dest);
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    EXPECT_EQ(g_stub.aligned_alloc_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(harness.io_event().EventResult, nullptr);
    const EVENT_INFORMATION *res = harness.io_event().EventResult;
    EXPECT_EQ(res->Status, STATUS_SUCCESS);
    EXPECT_EQ(res->BufferLength, 0u);
    EXPECT_EQ(std::memcmp(&res->Operation, kZeroOp, sizeof(kZeroOp)), 0);

    PDOKAN_SHARED_FILENAME updated = DokanFilenameTableAcquire(
        &harness.instance().FileNameTable, harness.open_info().NameSlot);
    ASSERT_NE(updated, nullptr);
    EXPECT_EQ(std::wstring_view(updated->Buffer, updated->Length), tc.dest);
    DokanFilenameStringRelease(updated);
  }

  // Disposition (legacy and Ex) leaves BufferLength == 0 and Operation.SetFile
  // completely zeroed (no DeletePending echo).
  {
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\del.txt");
    FILE_DISPOSITION_INFORMATION disp{};
    disp.DeleteFile = TRUE;
    auto words = build_setfile_ctx(
        static_cast<ULONG>(FileDispositionInformation), &disp, sizeof(disp));
    harness.io_event().EventContext =
        reinterpret_cast<EVENT_CONTEXT *>(words.data());
    DispatchSetInformation(&harness.io_event());

    EXPECT_EQ(g_stub.spy_set_disposition_calls, 1);
    EXPECT_EQ(g_stub.last_set_disposition_flags,
              static_cast<ULONG>(FILE_DISPOSITION_DELETE));
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    EXPECT_EQ(g_stub.aligned_alloc_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(harness.io_event().EventResult, nullptr);
    const EVENT_INFORMATION *res = harness.io_event().EventResult;
    EXPECT_EQ(res->Status, STATUS_SUCCESS);
    EXPECT_EQ(res->BufferLength, 0u);
    EXPECT_EQ(std::memcmp(&res->Operation, kZeroOp, sizeof(kZeroOp)), 0);
  }
  {
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\del_ex.txt");
    FILE_DISPOSITION_INFORMATION_EX disp_ex{};
    disp_ex.Flags = FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS;
    auto words =
        build_setfile_ctx(static_cast<ULONG>(FileDispositionInformationEx),
                          &disp_ex, sizeof(disp_ex));
    harness.io_event().EventContext =
        reinterpret_cast<EVENT_CONTEXT *>(words.data());
    DispatchSetInformation(&harness.io_event());

    EXPECT_EQ(g_stub.spy_set_disposition_calls, 1);
    EXPECT_EQ(g_stub.last_set_disposition_flags,
              static_cast<ULONG>(FILE_DISPOSITION_DELETE |
                                 FILE_DISPOSITION_POSIX_SEMANTICS));
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(harness.io_event().EventResult, nullptr);
    const EVENT_INFORMATION *res = harness.io_event().EventResult;
    EXPECT_EQ(res->Status, STATUS_SUCCESS);
    EXPECT_EQ(res->BufferLength, 0u);
    EXPECT_EQ(std::memcmp(&res->Operation, kZeroOp, sizeof(kZeroOp)), 0);
  }
}

TEST(DokanEventResultSuite,
     FallbackStatusPreservedAndContextClearedOnCloseOrCreate) {
  EXPECT_FALSE(DokanHasPendingEventReply(nullptr));
  {
    DOKAN_IO_EVENT empty_event{};
    EXPECT_FALSE(DokanHasPendingEventReply(&empty_event));
  }

  // Length wraparound paired with default-pool OOM preserves
  // STATUS_INVALID_PARAMETER (not STATUS_INSUFFICIENT_RESOURCES) and releases
  // the shared filename reference.
  {
    ScopedStubState stub_guard;
    ScopedSecurityHarness harness(L"\\wrap.txt");
    PDOKAN_SHARED_FILENAME fname =
        DokanAcquireEventFileNameOrFail(&harness.io_event());
    ASSERT_NE(fname, nullptr);
    const LONG refs_before = fname->RefCount;
    g_stub.fail_default_pool = true;

    EXPECT_FALSE(DokanPrepareDispatchResult(
        &harness.io_event(), 0xFFFFFFFFu, /*UseExtraMemoryPool=*/FALSE,
        /*ClearNonPoolBuffer=*/TRUE, fname));
    EXPECT_EQ(fname->RefCount, refs_before - 1);
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_EQ(harness.io_event().EventResult, nullptr);
    EXPECT_TRUE(DokanHasPendingEventReply(&harness.io_event()));
    EXPECT_TRUE(harness.io_event().HasFallbackStatus);
    EXPECT_EQ(harness.io_event().FallbackStatus, STATUS_INVALID_PARAMETER);
  }

  // Direct DokanCompleteDispatchError (as called by
  // DokanAcquireEventFileNameOrFail) preserves STATUS_INVALID_PARAMETER on OOM.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_READ;
    context.SerialNumber = 11u;
    context.Context = 0x2222u;
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_default_pool = true;

    DokanCompleteDispatchError(&io_event, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_EQ(io_event.EventResult, nullptr);
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INVALID_PARAMETER);
  }

  // Dropping the last DOKAN_OPEN_INFO reference clears DokanOpenInfo while
  // recording the fallback error (fallback replies always send Context == 0).
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_READ;
    context.SerialNumber = 12u;
    context.Context = 0x3333u;
    DOKAN_OPEN_INFO open_info{};
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    io_event.DokanOpenInfo = &open_info;
    g_stub.fail_default_pool = true;
    g_stub.release_open_info_clears_ptr = true;

    EXPECT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_EQ(io_event.DokanOpenInfo, nullptr);
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }

  // Failed IRP_MJ_CREATE records the fallback error (Context is always 0).
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_CREATE;
    context.SerialNumber = 13u;
    context.Context = 0x4444u;
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_default_pool = true;

    EXPECT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }

  // Both staged large IRP_MJ_WRITE (RequestLength > 0, whose staged
  // DRIVER_CONTEXT_EVENT is released by DokanCompleteWrite) and inline
  // IRP_MJ_WRITE (RequestLength == 0) record the fallback reply.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_WRITE;
    context.SerialNumber = 14u;
    context.Context = 0x5555u;
    context.Operation.Write.RequestLength = EVENT_CONTEXT_MAX_SIZE + 4096u;
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_default_pool = true;

    EXPECT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_TRUE(DokanHasPendingEventReply(&io_event));
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
    EXPECT_EQ(io_event.EventResult, nullptr);
  }
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_WRITE;
    context.SerialNumber = 15u;
    context.Context = 0x5555u;
    context.Operation.Write.RequestLength = 0u;
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_default_pool = true;

    EXPECT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }

  // IRP_MJ_CLEANUP preserves the fallback OOM status so kernel
  // DokanCompleteCleanup knows user-mode Cleanup did not run before
  // normalizing the outward IRP_MJ_CLEANUP completion to STATUS_SUCCESS.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_CLEANUP;
    context.SerialNumber = 16u;
    context.Context = 0x6666u;
    DOKAN_IO_EVENT io_event{};
    io_event.EventContext = &context;
    g_stub.fail_default_pool = true;

    EXPECT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
    EXPECT_TRUE(io_event.HasFallbackStatus);
    EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
  }
}

struct ScopedInstanceOpenTable {
  PDOKAN_OPEN_TABLE table = nullptr;
  explicit ScopedInstanceOpenTable(PDOKAN_OPEN_TABLE target) noexcept
      : table(target) {}
  ~ScopedInstanceOpenTable() { DokanOpenTableDestroy(table, nullptr); }
  ScopedInstanceOpenTable(const ScopedInstanceOpenTable &) = delete;
  ScopedInstanceOpenTable &operator=(const ScopedInstanceOpenTable &) = delete;
};

void ExpectRejectedOpenId(PDOKAN_INSTANCE instance, UCHAR major,
                          ULONG64 open_id, NTSTATUS expected_status) {
  for (const bool fail_pool : {false, true}) {
    SCOPED_TRACE(fail_pool ? "oom_fallback" : "default_pool");
    ScopedStubState stub_guard;
    g_stub.fail_default_pool = fail_pool;
    g_stub.completed_context = 0xFFFFFFFFFFFFFFFFULL;

    EVENT_CONTEXT context{};
    context.MajorFunction = major;
    context.SerialNumber = 77u;
    context.ProcessId = 123u;
    context.Context = open_id;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = instance;
    io_event.EventContext = &context;

    ASSERT_EQ(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, nullptr);

    DokanRejectInvalidOpenId(&io_event);
    EXPECT_TRUE(DokanHasPendingEventReply(&io_event));
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    if (!fail_pool) {
      ASSERT_NE(io_event.EventResult, nullptr);
      EXPECT_EQ(g_stub.event_completion_calls, 1);
      EXPECT_EQ(g_stub.completed_status, expected_status);
      EXPECT_EQ(g_stub.completed_buffer_length, 0u);
      EXPECT_EQ(g_stub.completed_context, 0u);
      EXPECT_EQ(io_event.EventResult->Context, 0u);
      EXPECT_EQ(io_event.EventResult->Flags,
                major == IRP_MJ_CREATE ? DOKAN_EVENT_INFO_CREATE_REPLY : 0u);
      EXPECT_EQ(io_event.HasFallbackStatus, FALSE);
      FreeResult(&io_event);
    } else {
      EXPECT_EQ(io_event.EventResult, nullptr);
      EXPECT_EQ(g_stub.event_completion_calls, 0);
      EXPECT_EQ(g_stub.release_open_info_calls, 1);
      EXPECT_EQ(io_event.HasFallbackStatus, TRUE);
      EXPECT_EQ(io_event.FallbackStatus, expected_status);
    }
  }
}

void ExpectIgnoredClose(PDOKAN_INSTANCE instance, ULONG64 open_id) {
  ScopedStubState stub_guard;
  EVENT_CONTEXT context{};
  context.MajorFunction = IRP_MJ_CLOSE;
  context.SerialNumber = 0u;
  context.ProcessId = 456u;
  context.Context = open_id;
  DOKAN_IO_EVENT io_event{};
  io_event.DokanInstance = instance;
  io_event.EventContext = &context;

  ASSERT_EQ(DokanSetupIoEventForProcessing(&io_event), FALSE);
  EXPECT_EQ(io_event.DokanOpenInfo, nullptr);

  DokanRejectInvalidOpenId(&io_event);
  EXPECT_FALSE(DokanHasPendingEventReply(&io_event));
  EXPECT_EQ(g_stub.default_pool_calls, 0);
  EXPECT_EQ(g_stub.event_completion_calls, 0);
  EXPECT_EQ(g_stub.release_open_info_calls, 0);
}

TEST(DokanEventResultSuite, SetupIoEventForProcessingAndRejectInvalidOpenId) {
  // Declare open_info before the table guard so unwind never traverses freed
  // intrusive list storage.
  DOKAN_OPEN_INFO open_info{};
  DokanOpenEntryInit(&open_info.TableEntry);
  open_info.UserContext = 0x1122334455667788ULL;
  open_info.FcbId = 0xCAFEBABE00000042ULL;
  open_info.IsDirectory = TRUE;

  DOKAN_OPTIONS options{};
  DOKAN_INSTANCE instance{};
  instance.DokanOptions = &options;
  ASSERT_NE(DokanOpenTableInit(&instance.OpenTable), FALSE);
  ScopedInstanceOpenTable table_guard(&instance.OpenTable);

  const ULONG64 live_id =
      DokanOpenTableInsert(&instance.OpenTable, &open_info.TableEntry);
  ASSERT_NE(live_id, 0u);

  // DOKAN_IRP_LOG_MESSAGE skips table lookup even for a live or bogus Context.
  for (const ULONG64 ctx : {ULONG64{0}, ULONG64{0x9999}, live_id}) {
    EVENT_CONTEXT context{};
    context.MajorFunction = DOKAN_IRP_LOG_MESSAGE;
    context.ProcessId = 10u;
    context.Context = ctx;
    DOKAN_IO_EVENT io_event{};
    std::memset(&io_event.DokanFileInfo, 0xA5, sizeof(io_event.DokanFileInfo));
    io_event.FillFindContext = &options;
    io_event.FillStreamContext = &options;
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;
    EXPECT_NE(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, nullptr);
    EXPECT_EQ(io_event.FillFindContext, nullptr);
    EXPECT_EQ(io_event.FillStreamContext, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(io_event.DokanFileInfo.Flags, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Context, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.FcbId, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.LockKey, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Reserved0, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.ReservedPtr, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.DokanOptions, &options);
    EXPECT_EQ(io_event.DokanFileInfo.ProcessId, 10u);
    EXPECT_EQ(io_event.DokanFileInfo.DokanContext,
              static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&io_event)));
    EXPECT_EQ(open_info.TableEntry.RefCount, 1);
  }

  // IRP_MJ_CREATE accepts only Context == 0.
  {
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_CREATE;
    context.SerialNumber = 21u;
    context.ProcessId = 20u;
    context.Context = 0u;
    DOKAN_IO_EVENT io_event{};
    std::memset(&io_event.DokanFileInfo, 0xA5, sizeof(io_event.DokanFileInfo));
    io_event.FillFindContext = &options;
    io_event.FillStreamContext = &options;
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;
    EXPECT_NE(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, nullptr);
    EXPECT_EQ(io_event.FillFindContext, nullptr);
    EXPECT_EQ(io_event.FillStreamContext, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(io_event.DokanFileInfo.Flags, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.FcbId, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.LockKey, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Reserved0, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.ReservedPtr, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.ProcessId, 20u);
  }
  ExpectRejectedOpenId(&instance, IRP_MJ_CREATE, live_id,
                       STATUS_INVALID_PARAMETER);
  EXPECT_EQ(open_info.TableEntry.RefCount, 1);

  // IRP_MJ_QUERY_VOLUME_INFORMATION accepts Context == 0, but rejects unknown
  // non-zero OpenIds instead of falling through as a CCB-less volume query.
  {
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_QUERY_VOLUME_INFORMATION;
    context.SerialNumber = 22u;
    context.Context = 0u;
    DOKAN_IO_EVENT io_event{};
    std::memset(&io_event.DokanFileInfo, 0xA5, sizeof(io_event.DokanFileInfo));
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;
    EXPECT_NE(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(io_event.DokanFileInfo.Flags, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Context, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.FcbId, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.LockKey, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Reserved0, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.ReservedPtr, nullptr);
  }
  const ULONG64 unknown_id = (999ULL << DOKAN_OPEN_TABLE_SHARD_BITS) | 1ULL;
  ExpectRejectedOpenId(&instance, IRP_MJ_QUERY_VOLUME_INFORMATION, unknown_id,
                       STATUS_INVALID_HANDLE);

  // All other non-close IRPs reject Context == 0 with STATUS_INVALID_HANDLE.
  for (const UCHAR major : {UCHAR{IRP_MJ_READ}, UCHAR{IRP_MJ_CLEANUP},
                            UCHAR{IRP_MJ_SET_INFORMATION},
                            UCHAR{IRP_MJ_QUERY_INFORMATION}, UCHAR{0xFEu}}) {
    SCOPED_TRACE(static_cast<int>(major));
    ExpectRejectedOpenId(&instance, major, 0u, STATUS_INVALID_HANDLE);
  }
  ExpectIgnoredClose(&instance, 0u);

  // Live OpenId acquires a reference and copies immutable fields and flags.
  {
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_READ;
    context.SerialNumber = 31u;
    context.ProcessId = 30u;
    context.Context = live_id;
    context.FileFlags = DOKAN_PAGING_IO | DOKAN_WRITE_TO_END_OF_FILE |
                        DOKAN_SYNCHRONOUS_IO | DOKAN_NOCACHE;
    DOKAN_IO_EVENT io_event{};
    std::memset(&io_event.DokanFileInfo, 0xA5, sizeof(io_event.DokanFileInfo));
    io_event.FillFindContext = &options;
    io_event.FillStreamContext = &options;
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;
    ASSERT_NE(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, &open_info);
    EXPECT_EQ(io_event.FillFindContext, nullptr);
    EXPECT_EQ(io_event.FillStreamContext, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(io_event.DokanFileInfo.Flags, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Context, 0x1122334455667788ULL);
    EXPECT_EQ(io_event.DokanFileInfo.FcbId, 0xCAFEBABE00000042ULL);
    EXPECT_EQ(io_event.DokanFileInfo.LockKey, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.IsDirectory, 1u);
    EXPECT_EQ(io_event.DokanFileInfo.DeletePending, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.CaseSensitive, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.Reserved0, 0u);
    EXPECT_EQ(io_event.DokanFileInfo.ReservedPtr, nullptr);
    EXPECT_EQ(io_event.DokanFileInfo.PagingIo, 1u);
    EXPECT_EQ(io_event.DokanFileInfo.WriteToEndOfFile, 1u);
    EXPECT_EQ(io_event.DokanFileInfo.SynchronousIo, 1u);
    EXPECT_EQ(io_event.DokanFileInfo.Nocache, 1u);
    EXPECT_EQ(open_info.TableEntry.RefCount, 2);
  }

  // IRP_MJ_CLOSE unlinks the entry and transfers the table's reference while
  // the earlier read still holds its reference.
  {
    EVENT_CONTEXT context{};
    context.MajorFunction = IRP_MJ_CLOSE;
    context.ProcessId = 888u;
    context.Context = live_id;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;
    ASSERT_NE(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, &open_info);
    EXPECT_EQ(open_info.TableEntry.RefCount, 2);
  }

  // Late requests and duplicate closes are rejected/ignored even before the
  // in-flight read releases the final reference.
  ExpectRejectedOpenId(&instance, IRP_MJ_READ, live_id, STATUS_INVALID_HANDLE);
  ExpectRejectedOpenId(&instance, IRP_MJ_CLEANUP, live_id,
                       STATUS_INVALID_HANDLE);
  ExpectRejectedOpenId(&instance, IRP_MJ_QUERY_VOLUME_INFORMATION, live_id,
                       STATUS_INVALID_HANDLE);
  ExpectIgnoredClose(&instance, live_id);

  EXPECT_EQ(DokanOpenEntryRelease(&open_info.TableEntry), FALSE);
  ASSERT_NE(DokanOpenEntryRelease(&open_info.TableEntry), FALSE);
  EXPECT_NE(open_info.TableEntry.ClosePending, FALSE);
  EXPECT_EQ(open_info.TableEntry.CloseProcessId, 888u);
}

void ExpectIgnoredNoReplyReject(PDOKAN_INSTANCE instance, UCHAR major,
                                ULONG64 open_id, ULONG64 serial) {
  ScopedStubState stub_guard;
  EVENT_CONTEXT context{};
  context.MajorFunction = major;
  context.SerialNumber = serial;
  context.ProcessId = 321u;
  context.Context = open_id;
  DOKAN_IO_EVENT io_event{};
  io_event.DokanInstance = instance;
  io_event.EventContext = &context;

  ASSERT_EQ(DokanSetupIoEventForProcessing(&io_event), FALSE);
  EXPECT_EQ(io_event.DokanOpenInfo, nullptr);
  DokanRejectInvalidOpenId(&io_event);
  EXPECT_FALSE(DokanHasPendingEventReply(&io_event));
  EXPECT_EQ(io_event.EventResult, nullptr);
  EXPECT_EQ(io_event.HasFallbackStatus, FALSE);
  EXPECT_EQ(g_stub.default_pool_calls, 0);
  EXPECT_EQ(g_stub.event_completion_calls, 0);
  EXPECT_EQ(g_stub.release_open_info_calls, 0);
}

TEST(DokanEventResultSuite, UnknownAndZeroSerialEventsEmitNoReply) {
  DOKAN_OPEN_INFO open_info{};
  DokanOpenEntryInit(&open_info.TableEntry);
  open_info.UserContext = 0xAABBCCDDEEFF0011ULL;

  DOKAN_OPTIONS options{};
  DOKAN_INSTANCE instance{};
  instance.DokanOptions = &options;
  ASSERT_NE(DokanOpenTableInit(&instance.OpenTable), FALSE);
  ScopedInstanceOpenTable table_guard(&instance.OpenTable);

  const ULONG64 live_id =
      DokanOpenTableInsert(&instance.OpenTable, &open_info.TableEntry);
  ASSERT_NE(live_id, 0u);
  const ULONG64 unknown_id = (777ULL << DOKAN_OPEN_TABLE_SHARD_BITS) | 1ULL;

  // Unknown MajorFunction notifications and unexpected SerialNumber == 0
  // frames for reply-expecting IRPs skip OpenTable lookup (even for zero,
  // invalid, or live OpenIds), refuse admission, and emit no reply when
  // DispatchEvent routes them to DokanRejectInvalidOpenId.
  const UCHAR kSerialZeroMajors[] = {IRP_MJ_CREATE,
                                     IRP_MJ_READ,
                                     IRP_MJ_QUERY_VOLUME_INFORMATION,
                                     IRP_MJ_QUERY_EA,
                                     0x22u,
                                     0x23u,
                                     0xFEu};
  const ULONG64 kContexts[] = {0u, unknown_id, live_id};
  for (const UCHAR major : kSerialZeroMajors) {
    for (const ULONG64 ctx : kContexts) {
      SCOPED_TRACE(static_cast<int>(major));
      SCOPED_TRACE(ctx);
      ASSERT_NO_FATAL_FAILURE(
          ExpectIgnoredNoReplyReject(&instance, major, ctx, 0u));
      EXPECT_EQ(open_info.TableEntry.RefCount, 1);
    }
  }

  // Direct HandleUnknownEvent with SerialNumber == 0 releases any attached
  // DokanOpenInfo (including NULL) without allocating or sending a reply.
  for (PDOKAN_OPEN_INFO attached :
       {static_cast<PDOKAN_OPEN_INFO>(nullptr), &open_info}) {
    SCOPED_TRACE(attached != nullptr ? "attached_open_info" : "null_open_info");
    ScopedStubState stub_guard;
    g_stub.release_open_info_clears_ptr = true;
    EVENT_CONTEXT context{};
    context.MajorFunction = 0x22u;
    context.SerialNumber = 0u;
    context.Context = attached != nullptr ? live_id : 0u;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;
    io_event.DokanOpenInfo = attached;

    HandleUnknownEvent(&io_event);
    EXPECT_FALSE(DokanHasPendingEventReply(&io_event));
    EXPECT_EQ(io_event.EventResult, nullptr);
    EXPECT_EQ(io_event.HasFallbackStatus, FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, nullptr);
    EXPECT_EQ(g_stub.default_pool_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 1);
  }

  // Unknown MajorFunction with non-zero SerialNumber still resolves OpenTable
  // and replies with STATUS_INVALID_PARAMETER (or fallback error on OOM).
  for (const bool fail_pool : {false, true}) {
    SCOPED_TRACE(fail_pool ? "oom_fallback" : "default_pool");
    ScopedStubState stub_guard;
    g_stub.fail_default_pool = fail_pool;
    EVENT_CONTEXT context{};
    context.MajorFunction = 0x22u;
    context.SerialNumber = 77u;
    context.Context = live_id;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &context;

    ASSERT_NE(DokanSetupIoEventForProcessing(&io_event), FALSE);
    EXPECT_EQ(io_event.DokanOpenInfo, &open_info);
    EXPECT_EQ(open_info.TableEntry.RefCount, 2);

    HandleUnknownEvent(&io_event);
    EXPECT_TRUE(DokanHasPendingEventReply(&io_event));
    EXPECT_EQ(g_stub.default_pool_calls, 1);
    if (!fail_pool) {
      ASSERT_NE(io_event.EventResult, nullptr);
      EXPECT_EQ(io_event.EventResult->SerialNumber, 77u);
      EXPECT_EQ(io_event.EventResult->Context, 0u);
      EXPECT_EQ(g_stub.event_completion_calls, 1);
      EXPECT_EQ(g_stub.completed_status, STATUS_INVALID_PARAMETER);
      EXPECT_EQ(g_stub.completed_buffer_length, 0u);
      FreeResult(&io_event);
    } else {
      EXPECT_EQ(io_event.EventResult, nullptr);
      EXPECT_EQ(g_stub.event_completion_calls, 0);
      EXPECT_EQ(g_stub.release_open_info_calls, 1);
      EXPECT_EQ(io_event.HasFallbackStatus, TRUE);
      EXPECT_EQ(io_event.FallbackStatus, STATUS_INSUFFICIENT_RESOURCES);
    }
    // Stubbed EventCompletion/ReleaseDokanOpenInfo do not decrement RefCount.
    EXPECT_EQ(DokanOpenEntryRelease(&open_info.TableEntry), FALSE);
    EXPECT_EQ(open_info.TableEntry.RefCount, 1);
  }

  // IRP_MJ_CLOSE failing admission with any serial is also dropped by
  // DokanRejectInvalidOpenId without replying.
  ASSERT_NO_FATAL_FAILURE(
      ExpectIgnoredNoReplyReject(&instance, IRP_MJ_CLOSE, unknown_id, 0u));
  ASSERT_NO_FATAL_FAILURE(
      ExpectIgnoredNoReplyReject(&instance, IRP_MJ_CLOSE, unknown_id, 77u));

  PDOKAN_OPEN_ENTRY taken =
      DokanOpenTableTakeForClose(&instance.OpenTable, live_id, 999u);
  ASSERT_EQ(taken, &open_info.TableEntry);
  EXPECT_NE(DokanOpenEntryRelease(taken), FALSE);
}

TEST(DokanEventResultSuite,
     ValidateEventContextFrameChecksLengthAndHeaderSize) {
  constexpr size_t kMinHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr size_t kBufBytes = 256u;
  // Heap-allocate uint64_t words so EVENT_CONTEXT is 8-byte aligned on Win32.
  std::vector<uint64_t> words(kBufBytes / sizeof(uint64_t), 0u);
  auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(words.data());
  size_t advance = 99u;

  EXPECT_FALSE(DokanValidateEventContextFrame(nullptr, kMinHdr, &advance));
  EXPECT_EQ(advance, 0u);

  ctx->Length = static_cast<ULONG>(kMinHdr);
  ctx->HeaderSize = static_cast<USHORT>(kMinHdr);
  for (const size_t short_rem : {size_t{0u}, kMinHdr - 1u}) {
    advance = 99u;
    EXPECT_FALSE(DokanValidateEventContextFrame(ctx, short_rem, &advance));
    EXPECT_EQ(advance, 0u);
  }

  // Exact v3.0 header-only frame and a forward-compatible larger HeaderSize.
  EXPECT_TRUE(DokanValidateEventContextFrame(ctx, kMinHdr, &advance));
  EXPECT_EQ(advance, kMinHdr);
  EXPECT_TRUE(DokanValidateEventContextFrame(ctx, kBufBytes, &advance));
  EXPECT_EQ(advance, kMinHdr);

  ctx->Length = 144u;
  ctx->HeaderSize = 136u;
  EXPECT_TRUE(DokanValidateEventContextFrame(ctx, 144u, &advance));
  EXPECT_EQ(advance, 144u);
  ctx->HeaderSize = 144u;
  EXPECT_TRUE(DokanValidateEventContextFrame(ctx, 144u, &advance));
  EXPECT_EQ(advance, 144u);

  // Invalid HeaderSize values (< 128 or > Length) fail and zero OutAdvance.
  const USHORT kBadHeaderSizes[] = {0u, static_cast<USHORT>(kMinHdr - 1u), 145u,
                                    UINT16_MAX};
  for (const USHORT bad_hdr : kBadHeaderSizes) {
    SCOPED_TRACE(bad_hdr);
    ctx->Length = 144u;
    ctx->HeaderSize = bad_hdr;
    advance = 99u;
    EXPECT_FALSE(DokanValidateEventContextFrame(ctx, kBufBytes, &advance));
    EXPECT_EQ(advance, 0u);
  }

  // Unaligned, undersized, or overrun Length values fail and zero OutAdvance.
  ctx->HeaderSize = static_cast<USHORT>(kMinHdr);
  for (const ULONG bad_len : {ULONG{0u}, static_cast<ULONG>(kMinHdr - 8u),
                              static_cast<ULONG>(kMinHdr + 4u), ULONG{152u}}) {
    SCOPED_TRACE(bad_len);
    ctx->Length = bad_len;
    advance = 99u;
    EXPECT_FALSE(DokanValidateEventContextFrame(ctx, 144u, &advance));
    EXPECT_EQ(advance, 0u);
  }

  // Staged FSCTL_EVENT_WRITE frames may exceed EVENT_CONTEXT_MAX_SIZE.
  constexpr size_t kLargeBytes = EVENT_CONTEXT_MAX_SIZE + 4096u;
  std::vector<uint64_t> large_words(kLargeBytes / sizeof(uint64_t), 0u);
  auto *large_ctx = reinterpret_cast<EVENT_CONTEXT *>(large_words.data());
  large_ctx->Length = static_cast<ULONG>(kLargeBytes);
  large_ctx->HeaderSize = static_cast<USHORT>(kMinHdr);
  EXPECT_TRUE(DokanValidateEventContextFrame(large_ctx, kLargeBytes, &advance));
  EXPECT_EQ(advance, kLargeBytes);
}

void WriteIntermediateUnicode(uint8_t *base, ULONG offset, USHORT len,
                              USHORT max_len, std::wstring_view text) {
  std::memcpy(
      base + offset + offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Length), &len,
      sizeof(len));
  std::memcpy(base + offset +
                  offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, MaximumLength),
              &max_len, sizeof(max_len));
  if (!text.empty()) {
    std::memcpy(
        base + offset + offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer),
        text.data(), text.size() * sizeof(WCHAR));
  }
}

void InitExtendedCreateFrame(std::vector<uint64_t> *words) {
  constexpr USHORT kExtHdr = 136u;
  constexpr ULONG kFrameLen = 256u;
  words->assign(kFrameLen / sizeof(uint64_t), 0u);
  auto *raw = reinterpret_cast<uint8_t *>(words->data());
  std::memset(raw + DOKAN_EVENT_CONTEXT_V3_0_SIZE, 0xEE,
              kExtHdr - DOKAN_EVENT_CONTEXT_V3_0_SIZE);

  auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);
  ctx->Length = kFrameLen;
  ctx->HeaderSize = kExtHdr;
  ctx->MajorFunction = IRP_MJ_CREATE;
  ctx->SerialNumber = 11u;

  SECURITY_DESCRIPTOR_RELATIVE sd{};
  sd.Revision = SECURITY_DESCRIPTOR_REVISION;
  sd.Control = SE_SELF_RELATIVE;
  std::memcpy(raw + 136u, &sd, sizeof(sd));

  WriteIntermediateUnicode(raw, 160u, 4u, 12u, L"ab");
  WriteIntermediateUnicode(raw, 176u, 8u, 12u, L"File");
  constexpr WCHAR kFileName[] = L"\\a.txt";
  std::memcpy(raw + 192u, kFileName, sizeof(kFileName));

  auto &create = ctx->Operation.Create;
  auto &as = create.SecurityContext.AccessState;
  as.SecurityEvaluated = TRUE;
  as.GenerateAudit = TRUE;
  as.Flags = 0x55u;
  as.RemainingDesiredAccess = FILE_READ_DATA;
  as.PreviouslyGrantedAccess = SYNCHRONIZE;
  as.OriginalDesiredAccess = GENERIC_READ;
  as.SecurityDescriptorOffset = 136u;
  as.UnicodeStringObjectNameOffset = 160u;
  as.UnicodeStringObjectTypeOffset = 176u;
  create.SecurityContext.DesiredAccess = FILE_READ_DATA | SYNCHRONIZE;
  create.SecurityDescriptorLength = static_cast<ULONG>(sizeof(sd));
  create.FileNameOffset = 192u;
  create.FileNameLength = static_cast<ULONG>(sizeof(kFileName) - sizeof(WCHAR));
}

TEST(DokanEventResultSuite, DecodeEventContextPayloadsWithExtendedHeaderSize) {
  static_assert(DOKAN_IO_BATCH_ALIGNMENT == 64u);
  static_assert(offsetof(DOKAN_IO_BATCH, EventContext) == 64u);
  static_assert(sizeof(DOKAN_IO_BATCH) == 192u);

  constexpr USHORT kExtHdr = 136u;
  constexpr size_t kBufBytes = 1024u;
  // Heap-allocate uint64_t words so EVENT_CONTEXT is 8-byte aligned on Win32.
  std::vector<uint64_t> words(kBufBytes / sizeof(uint64_t), 0u);
  auto *raw = reinterpret_cast<uint8_t *>(words.data());
  auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);

  // (a) DokanResolveEventContextSlice (including LOG_CONTEXT framing).
  {
    std::memset(raw, 0, kBufBytes);
    std::memset(raw + DOKAN_EVENT_CONTEXT_V3_0_SIZE, 0xEE,
                kExtHdr - DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    ctx->HeaderSize = kExtHdr;
    ctx->Length = 160u;

    const VOID *out = raw;
    EXPECT_FALSE(DokanResolveEventContextSlice(nullptr, 0u, 0u, 1u, &out));
    EXPECT_EQ(out, nullptr);
    for (ULONG bad_align : {0u, 3u, 6u}) {
      EXPECT_FALSE(
          DokanResolveEventContextSlice(ctx, 136u, 8u, bad_align, &out));
      EXPECT_EQ(out, nullptr);
    }

    ctx->HeaderSize = 120u;
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 0u, 0u, 1u, &out));
    ctx->HeaderSize = 200u;
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 0u, 0u, 1u, &out));
    ctx->HeaderSize = kExtHdr;

    EXPECT_TRUE(DokanResolveEventContextSlice(ctx, 0u, 0u, 8u, &out));
    EXPECT_EQ(out, nullptr);
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 136u, 0u, 1u, &out));
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 0u, 4u, 1u, &out));
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 128u, 8u, 1u, &out));
    EXPECT_TRUE(DokanResolveEventContextSlice(ctx, 136u, 24u, 8u, &out));
    EXPECT_EQ(out, raw + 136u);
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 136u, 25u, 1u, &out));
    EXPECT_FALSE(
        DokanResolveEventContextSlice(ctx, 136u, 0xFFFFFFFFu, 1u, &out));
    EXPECT_FALSE(
        DokanResolveEventContextSlice(ctx, 0xFFFFFFF0u, 32u, 1u, &out));

    EXPECT_TRUE(DokanResolveEventContextSlice(ctx, 138u, 4u, 2u, &out));
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 138u, 4u, 4u, &out));
    EXPECT_TRUE(DokanResolveEventContextSlice(ctx, 140u, 4u, 4u, &out));
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 140u, 4u, 8u, &out));

    // LOG_CONTEXT payload slice.
    ctx->MajorFunction = DOKAN_IRP_LOG_MESSAGE;
    ctx->Length = 144u;
    ctx->Operation.Log.MessageOffset = 136u;
    ctx->Operation.Log.MessageLength = 5u;
    std::memcpy(raw + 136u, "hello", 5u);
    EXPECT_TRUE(DokanResolveEventContextSlice(
        ctx, ctx->Operation.Log.MessageOffset, ctx->Operation.Log.MessageLength,
        1u, &out));
    ASSERT_EQ(out, raw + 136u);
    EXPECT_EQ(std::string_view(static_cast<const char *>(out), 5u), "hello");
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 128u, 5u, 1u, &out));
    EXPECT_FALSE(DokanResolveEventContextSlice(ctx, 136u, 0u, 1u, &out));
  }

  // (b) DokanDecodeCreateEventPayload: valid full, valid absent optionals, and
  // malformed/overlapping/pre-HeaderSize rejections.
  {
    std::vector<uint64_t> cwords;
    InitExtendedCreateFrame(&cwords);
    auto *craw = reinterpret_cast<uint8_t *>(cwords.data());
    auto *cctx = reinterpret_cast<EVENT_CONTEXT *>(craw);

    DOKAN_IO_SECURITY_CONTEXT sec{};
    PWCHAR file_name = nullptr;
    ASSERT_TRUE(DokanDecodeCreateEventPayload(cctx, &sec, &file_name));
    EXPECT_EQ(sec.AccessState.SecurityEvaluated, TRUE);
    EXPECT_EQ(sec.AccessState.GenerateAudit, TRUE);
    EXPECT_EQ(sec.AccessState.Flags, 0x55u);
    EXPECT_EQ(sec.AccessState.RemainingDesiredAccess,
              static_cast<ACCESS_MASK>(FILE_READ_DATA));
    EXPECT_EQ(sec.AccessState.PreviouslyGrantedAccess,
              static_cast<ACCESS_MASK>(SYNCHRONIZE));
    EXPECT_EQ(sec.AccessState.OriginalDesiredAccess,
              static_cast<ACCESS_MASK>(GENERIC_READ));
    EXPECT_EQ(sec.DesiredAccess,
              static_cast<ACCESS_MASK>(FILE_READ_DATA | SYNCHRONIZE));
    EXPECT_EQ(sec.AccessState.SecurityDescriptor, craw + 136u);
    EXPECT_EQ(sec.AccessState.ObjectName.Length, 4u);
    EXPECT_EQ(sec.AccessState.ObjectName.MaximumLength, 12u);
    EXPECT_EQ(
        reinterpret_cast<const uint8_t *>(sec.AccessState.ObjectName.Buffer),
        craw + 164u);
    EXPECT_EQ(sec.AccessState.ObjectType.Length, 8u);
    EXPECT_EQ(sec.AccessState.ObjectType.MaximumLength, 12u);
    EXPECT_EQ(
        reinterpret_cast<const uint8_t *>(sec.AccessState.ObjectType.Buffer),
        craw + 180u);
    ASSERT_EQ(reinterpret_cast<uint8_t *>(file_name), craw + 192u);
    EXPECT_STREQ(file_name, L"\\a.txt");

    // Absent SD, ObjectName, and ObjectType decode to zero/NULL.
    InitExtendedCreateFrame(&cwords);
    cctx->Operation.Create.SecurityContext.AccessState
        .SecurityDescriptorOffset = 0u;
    cctx->Operation.Create.SecurityDescriptorLength = 0u;
    cctx->Operation.Create.SecurityContext.AccessState
        .UnicodeStringObjectNameOffset = 0u;
    cctx->Operation.Create.SecurityContext.AccessState
        .UnicodeStringObjectTypeOffset = 0u;
    constexpr WCHAR kRoot[] = L"\\";
    std::memcpy(craw + 136u, kRoot, sizeof(kRoot));
    cctx->Operation.Create.FileNameOffset = 136u;
    cctx->Operation.Create.FileNameLength = sizeof(WCHAR);
    ASSERT_TRUE(DokanDecodeCreateEventPayload(cctx, &sec, &file_name));
    EXPECT_EQ(sec.AccessState.SecurityDescriptor, nullptr);
    EXPECT_EQ(sec.AccessState.ObjectName.Length, 0u);
    EXPECT_EQ(sec.AccessState.ObjectName.MaximumLength, 0u);
    EXPECT_EQ(sec.AccessState.ObjectName.Buffer, nullptr);
    EXPECT_EQ(sec.AccessState.ObjectType.Length, 0u);
    EXPECT_EQ(sec.AccessState.ObjectType.MaximumLength, 0u);
    EXPECT_EQ(sec.AccessState.ObjectType.Buffer, nullptr);
    EXPECT_STREQ(file_name, L"\\");

    // DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED is valid with a failing
    // SdAssignStatus and an absent security descriptor.
    cctx->Operation.Create.CreateFlags = DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED;
    cctx->Operation.Create.SdAssignStatus = STATUS_INVALID_OWNER;
    ASSERT_TRUE(DokanDecodeCreateEventPayload(cctx, &sec, &file_name));
    EXPECT_EQ(sec.AccessState.SecurityDescriptor, nullptr);
    EXPECT_STREQ(file_name, L"\\");

    // NULL EventContext fails closed and zeroes outputs.
    EXPECT_FALSE(DokanDecodeCreateEventPayload(nullptr, &sec, &file_name));
    EXPECT_EQ(file_name, nullptr);
    EXPECT_EQ(sec.DesiredAccess, 0u);

    auto expect_rejected = [&](const char *label, auto mutate) {
      SCOPED_TRACE(label);
      InitExtendedCreateFrame(&cwords);
      auto *mraw = reinterpret_cast<uint8_t *>(cwords.data());
      auto *mctx = reinterpret_cast<EVENT_CONTEXT *>(mraw);
      mutate(mctx, mraw);
      sec.DesiredAccess = 0x1234u;
      file_name = reinterpret_cast<PWCHAR>(mraw);
      EXPECT_FALSE(DokanDecodeCreateEventPayload(mctx, &sec, &file_name));
      EXPECT_EQ(file_name, nullptr);
      EXPECT_EQ(sec.AccessState.SecurityDescriptor, nullptr);
      EXPECT_EQ(sec.DesiredAccess, 0u);
    };

    expect_rejected("sd_below_header", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState.SecurityDescriptorOffset =
          128u;
    });
    expect_rejected("sd_off_without_len", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityDescriptorLength = 0u;
    });
    expect_rejected("sd_len_without_off", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState.SecurityDescriptorOffset =
          0u;
    });
    expect_rejected("sd_misaligned", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState.SecurityDescriptorOffset =
          138u;
    });
    expect_rejected("sd_too_short", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityDescriptorLength = 16u;
    });
    expect_rejected("sd_not_self_relative", [](EVENT_CONTEXT *, uint8_t *r) {
      SECURITY_DESCRIPTOR_RELATIVE sd{};
      sd.Revision = SECURITY_DESCRIPTOR_REVISION;
      std::memcpy(r + 136u, &sd, sizeof(sd));
    });
    expect_rejected("sd_overlaps_obj_name", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityDescriptorLength = 25u;
    });
    expect_rejected("sd_assign_failed_with_success_status", [](EVENT_CONTEXT *c,
                                                               uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState.SecurityDescriptorOffset =
          0u;
      c->Operation.Create.SecurityDescriptorLength = 0u;
      c->Operation.Create.CreateFlags = DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED;
      c->Operation.Create.SdAssignStatus = STATUS_SUCCESS;
    });
    expect_rejected(
        "sd_assign_failed_with_sd", [](EVENT_CONTEXT *c, uint8_t *) {
          c->Operation.Create.CreateFlags = DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED;
          c->Operation.Create.SdAssignStatus = STATUS_INVALID_OWNER;
        });
    expect_rejected("obj_name_below_header", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState
          .UnicodeStringObjectNameOffset = 128u;
    });
    expect_rejected("obj_name_odd_offset", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState
          .UnicodeStringObjectNameOffset = 161u;
    });
    expect_rejected("obj_name_zero_len", [](EVENT_CONTEXT *, uint8_t *r) {
      WriteIntermediateUnicode(r, 160u, 0u, 12u, L"");
    });
    expect_rejected("obj_name_odd_len", [](EVENT_CONTEXT *, uint8_t *r) {
      WriteIntermediateUnicode(r, 160u, 3u, 12u, L"");
    });
    expect_rejected("obj_name_odd_max", [](EVENT_CONTEXT *, uint8_t *r) {
      WriteIntermediateUnicode(r, 160u, 4u, 11u, L"");
    });
    expect_rejected("obj_name_len_gt_max", [](EVENT_CONTEXT *, uint8_t *r) {
      WriteIntermediateUnicode(r, 160u, 14u, 12u, L"");
    });
    expect_rejected("obj_name_overlaps_type", [](EVENT_CONTEXT *, uint8_t *r) {
      WriteIntermediateUnicode(r, 160u, 4u, 14u, L"");
    });
    expect_rejected("obj_type_exceeds_frame", [](EVENT_CONTEXT *, uint8_t *r) {
      WriteIntermediateUnicode(r, 176u, 8u, 100u, L"");
    });
    expect_rejected("obj_type_truncated_hdr", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.SecurityContext.AccessState
          .UnicodeStringObjectTypeOffset = 254u;
    });
    expect_rejected("file_name_empty", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.FileNameOffset = 0u;
      c->Operation.Create.FileNameLength = 0u;
    });
    expect_rejected("file_name_below_header", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.FileNameOffset = 128u;
    });
    expect_rejected("file_name_odd_offset", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.FileNameOffset = 193u;
    });
    expect_rejected("file_name_odd_len", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.FileNameLength = 11u;
    });
    expect_rejected("file_name_len_overflow", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.FileNameLength = 0xFFFFFFFEu;
    });
    expect_rejected("file_name_missing_nul", [](EVENT_CONTEXT *, uint8_t *r) {
      const WCHAR non_nul = L'Z';
      std::memcpy(r + 192u + 12u, &non_nul, sizeof(non_nul));
    });
    expect_rejected("file_name_nul_past_end", [](EVENT_CONTEXT *c, uint8_t *) {
      c->Operation.Create.FileNameOffset = 244u;
      c->Operation.Create.FileNameLength = 12u;
    });
    expect_rejected("file_name_overlaps_type",
                    [](EVENT_CONTEXT *c, uint8_t *r) {
                      c->Operation.Create.FileNameOffset = 190u;
                      const WCHAR nul = L'\0';
                      std::memcpy(r + 190u + 12u, &nul, sizeof(nul));
                    });
    expect_rejected(
        "file_name_nul_overlaps_sd", [](EVENT_CONTEXT *c, uint8_t *r) {
          // FileName chars occupy [136, 148) and its trailing NUL
          // occupies [148, 150), overlapping SD [148, 168) while
          // keeping SD.Control == SE_SELF_RELATIVE intact.
          auto &as = c->Operation.Create.SecurityContext.AccessState;
          as.UnicodeStringObjectNameOffset = 0u;
          as.UnicodeStringObjectTypeOffset = 0u;
          as.SecurityDescriptorOffset = 148u;
          c->Operation.Create.SecurityDescriptorLength =
              static_cast<ULONG>(sizeof(SECURITY_DESCRIPTOR_RELATIVE));
          SECURITY_DESCRIPTOR_RELATIVE sd{};
          sd.Control = SE_SELF_RELATIVE;
          std::memcpy(r + 148u, &sd, sizeof(sd));
          constexpr WCHAR kName[] = L"\\a.txt";
          std::memcpy(r + 136u, kName, sizeof(kName));
          c->Operation.Create.FileNameOffset = 136u;
          c->Operation.Create.FileNameLength =
              static_cast<ULONG>(sizeof(kName) - sizeof(WCHAR));
        });
  }

  // (c) DokanCopyDirectorySearchPattern: absent, exact 8-byte multiples
  // followed by 0x5A poison, 259/260/264-WCHAR stack-vs-heap boundary, and
  // malformed slices.
  {
    constexpr size_t kStackCap = 260u;
    WCHAR stack[kStackCap];
    LPCWSTR pat = nullptr;
    PWCHAR heap = nullptr;

    EXPECT_EQ(
        DokanCopyDirectorySearchPattern(nullptr, stack, kStackCap, &pat, &heap),
        STATUS_INVALID_PARAMETER);

    auto prepare_dir = [&](std::wstring_view text) {
      std::memset(raw, 0x5A, kBufBytes);
      std::memset(raw, 0, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
      std::memset(raw + DOKAN_EVENT_CONTEXT_V3_0_SIZE, 0xEE,
                  kExtHdr - DOKAN_EVENT_CONTEXT_V3_0_SIZE);
      const ULONG bytes = static_cast<ULONG>(text.size() * sizeof(WCHAR));
      ctx->HeaderSize = kExtHdr;
      ctx->Length = (kExtHdr + bytes + 7u) & ~7u;
      ctx->MajorFunction = IRP_MJ_DIRECTORY_CONTROL;
      ctx->Operation.Directory.SearchPatternLength = bytes;
      ctx->Operation.Directory.SearchPatternOffset = bytes > 0u ? kExtHdr : 0u;
      if (bytes > 0u) {
        std::memcpy(raw + kExtHdr, text.data(), bytes);
      }
    };

    prepare_dir(L"");
    EXPECT_EQ(
        DokanCopyDirectorySearchPattern(ctx, stack, kStackCap, &pat, &heap),
        STATUS_SUCCESS);
    EXPECT_EQ(pat, nullptr);
    EXPECT_EQ(heap, nullptr);

    for (std::wstring_view exact :
         {std::wstring_view(L"abcd"), std::wstring_view(L"kept.txt")}) {
      prepare_dir(exact);
      EXPECT_EQ(ctx->Length,
                kExtHdr + static_cast<ULONG>(exact.size() * sizeof(WCHAR)));
      ASSERT_EQ(
          DokanCopyDirectorySearchPattern(ctx, stack, kStackCap, &pat, &heap),
          STATUS_SUCCESS);
      EXPECT_EQ(pat, stack);
      EXPECT_EQ(heap, nullptr);
      EXPECT_EQ(std::wstring_view(pat), exact);
    }

    const std::wstring fit_stack(kStackCap - 1u, L's');
    prepare_dir(fit_stack);
    ASSERT_EQ(
        DokanCopyDirectorySearchPattern(ctx, stack, kStackCap, &pat, &heap),
        STATUS_SUCCESS);
    EXPECT_EQ(pat, stack);
    EXPECT_EQ(heap, nullptr);
    EXPECT_EQ(std::wstring_view(pat), fit_stack);

    for (size_t chars : {kStackCap, size_t{264u}}) {
      const std::wstring long_pat(chars, L'h');
      prepare_dir(long_pat);
      ASSERT_EQ(
          DokanCopyDirectorySearchPattern(ctx, stack, kStackCap, &pat, &heap),
          STATUS_SUCCESS);
      ASSERT_NE(heap, nullptr);
      EXPECT_EQ(pat, heap);
      EXPECT_EQ(std::wstring_view(pat), long_pat);
      std::free(heap);
      heap = nullptr;
    }

    struct BadDir {
      ULONG off;
      ULONG len;
    };
    const BadDir kBadDirs[] = {
        {128u, 8u}, {136u, 0u}, {0u, 8u}, {137u, 6u}, {136u, 7u}, {136u, 10u},
    };
    for (const BadDir &bd : kBadDirs) {
      prepare_dir(L"abcd");
      ctx->Operation.Directory.SearchPatternOffset = bd.off;
      ctx->Operation.Directory.SearchPatternLength = bd.len;
      EXPECT_EQ(
          DokanCopyDirectorySearchPattern(ctx, stack, kStackCap, &pat, &heap),
          STATUS_INVALID_PARAMETER);
      EXPECT_EQ(pat, nullptr);
      EXPECT_EQ(heap, nullptr);
    }
  }

  // (d) DispatchSetSecurity honors extended HeaderSize = 136 and validates
  // alignment, minimum length, and SE_SELF_RELATIVE.
  {
    auto run_set_sec = [&](ULONG off, ULONG len,
                           SECURITY_DESCRIPTOR_CONTROL ctl,
                           NTSTATUS expected_status, int expected_calls) {
      ScopedStubState stub_guard;
      ScopedSecurityHarness harness(L"\\sec.txt");
      harness.ops().SetFileSecurity = SpySetFileSecurity;

      std::vector<uint64_t> swords(256u / sizeof(uint64_t), 0u);
      auto *sraw = reinterpret_cast<uint8_t *>(swords.data());
      std::memset(sraw + DOKAN_EVENT_CONTEXT_V3_0_SIZE, 0xEE,
                  kExtHdr - DOKAN_EVENT_CONTEXT_V3_0_SIZE);
      auto *sctx = reinterpret_cast<EVENT_CONTEXT *>(sraw);
      sctx->HeaderSize = kExtHdr;
      sctx->Length = 160u;
      sctx->MajorFunction = IRP_MJ_SET_SECURITY;
      sctx->SerialNumber = 77u;
      sctx->Operation.SetSecurity.SecurityInformation =
          DACL_SECURITY_INFORMATION;
      sctx->Operation.SetSecurity.BufferOffset = off;
      sctx->Operation.SetSecurity.BufferLength = len;

      SECURITY_DESCRIPTOR_RELATIVE sd{};
      sd.Revision = SECURITY_DESCRIPTOR_REVISION;
      sd.Control = ctl;
      if (off + sizeof(sd) <= 256u) {
        std::memcpy(sraw + off, &sd, sizeof(sd));
      }

      harness.io_event().EventContext = sctx;
      DispatchSetSecurity(&harness.io_event());

      EXPECT_EQ(g_stub.event_completion_calls, 1);
      EXPECT_EQ(g_stub.completed_status, expected_status);
      EXPECT_EQ(g_stub.spy_set_security_calls, expected_calls);
      if (expected_calls == 1) {
        EXPECT_EQ(g_stub.last_set_security_info,
                  static_cast<SECURITY_INFORMATION>(DACL_SECURITY_INFORMATION));
        EXPECT_EQ(g_stub.last_set_security_sd, sraw + off);
        EXPECT_EQ(g_stub.last_set_security_len, len);
      }
    };

    constexpr ULONG kSdLen =
        static_cast<ULONG>(sizeof(SECURITY_DESCRIPTOR_RELATIVE));
    run_set_sec(136u, kSdLen, SE_SELF_RELATIVE, STATUS_SUCCESS, 1);
    run_set_sec(128u, kSdLen, SE_SELF_RELATIVE, STATUS_INVALID_PARAMETER, 0);
    run_set_sec(136u, kSdLen, 0u, STATUS_INVALID_PARAMETER, 0);
    run_set_sec(136u, 16u, SE_SELF_RELATIVE, STATUS_INVALID_PARAMETER, 0);
    run_set_sec(138u, kSdLen, SE_SELF_RELATIVE, STATUS_INVALID_PARAMETER, 0);
  }
}

TEST(DokanEventResultSuite,
     SendAndPullSendsFallbackReplyOnNonMainThreadAndReleasesBeforeIoctl) {
  const HANDLE kFakeDevice =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xCAFEu));
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_QUERY_SECURITY;
    prev_batch.EventContext[0].SerialNumber = 0x10000002AULL;
    prev_batch.EventContext[0].Context = 0x123456789ABCDEF0ULL;

    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;

    g_stub.fail_default_pool = true;
    DokanCompleteDispatchError(&io_event, STATUS_INVALID_PARAMETER);
    ASSERT_TRUE(DokanHasPendingEventReply(&io_event));

    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = FALSE;
    g_stub.poison_released_buffers = true;
    g_stub.ioctl_bytes_returned = static_cast<DWORD>(sizeof(EVENT_CONTEXT));

    EXPECT_EQ(SendAndPullEventInformation(&io_event, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_SUCCESS));

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kPushEvent, StubStep::kIoctl};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    ASSERT_EQ(g_stub.pushed_batches.size(), 1u);
    EXPECT_EQ(g_stub.pushed_batches[0], &prev_batch);
    ASSERT_EQ(g_stub.pushed_events.size(), 1u);
    EXPECT_EQ(g_stub.pushed_events[0], &io_event);
    EXPECT_EQ(g_stub.free_event_result_calls, 0);

    EXPECT_EQ(g_stub.last_ioctl_device, kFakeDevice);
    EXPECT_EQ(g_stub.last_ioctl_code,
              static_cast<DWORD>(FSCTL_EVENT_PROCESS_N_PULL));
    EXPECT_EQ(g_stub.last_ioctl_input_length,
              static_cast<DWORD>(sizeof(EVENT_INFORMATION)));
    // FSCTL_EVENT_PROCESS_N_PULL uses METHOD_BUFFERED, so the I/O manager
    // copies input into an aligned kernel SystemBuffer; do not require
    // alignof(EVENT_INFORMATION) (8) because MSVC x86 only guarantees 4-byte
    // stack alignment for plain EVENT_INFORMATION locals.
    EXPECT_NE(g_stub.last_ioctl_input, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_output, &next_batch.EventContext[0]);
    EXPECT_EQ(g_stub.last_ioctl_output_length,
              static_cast<DWORD>(BATCH_EVENT_CONTEXT_SIZE));
    EXPECT_EQ(g_stub.last_ioctl_batch, &next_batch);
    EXPECT_EQ(g_stub.last_ioctl_bytes_returned_ptr,
              &next_batch.NumberOfBytesTransferred);
    EXPECT_EQ(next_batch.NumberOfBytesTransferred,
              static_cast<DWORD>(sizeof(EVENT_CONTEXT)));

    ASSERT_TRUE(g_stub.has_captured_reply);
    EVENT_INFORMATION expected{};
    expected.Length = static_cast<ULONG>(sizeof(EVENT_INFORMATION));
    expected.SerialNumber = 0x10000002AULL;
    expected.Status = STATUS_INVALID_PARAMETER;
    expected.Context = 0u;
    expected.BufferLength = 0u;
    expected.PullEventTimeoutMs = DOKAN_PULL_EVENT_TIMEOUT_MS;
    EXPECT_EQ(std::memcmp(&g_stub.captured_reply, &expected, sizeof(expected)),
              0);

    uint32_t advance = 0;
    const uint32_t min_header =
        static_cast<uint32_t>(offsetof(EVENT_INFORMATION, Buffer));
    EXPECT_TRUE(
        DokanCoreValidateReplyFrame(g_stub.captured_reply.Length, min_header,
                                    g_stub.last_ioctl_input_length, &advance));
    EXPECT_EQ(advance, static_cast<uint32_t>(sizeof(EVENT_INFORMATION)));
    EXPECT_TRUE(
        DokanCoreValidateReplyPayload(g_stub.captured_reply.Length, min_header,
                                      g_stub.captured_reply.BufferLength));
    EXPECT_TRUE(DokanCoreValidateEventInfoReserved(
        g_stub.captured_reply.Flags, DOKAN_EVENT_INFO_VALID_FLAGS,
        g_stub.captured_reply.Reserved0, g_stub.captured_reply.MetadataOffset,
        g_stub.captured_reply.MetadataBytes, g_stub.captured_reply.Reserved));
  }

  // IOCTL failure on a fallback reply propagates the error without freeing the
  // stack-allocated EVENT_INFORMATION.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.FileSystemStopped = TRUE;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
    prev_batch.EventContext[0].SerialNumber = 77u;

    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    g_stub.fail_default_pool = true;
    ASSERT_FALSE(
        DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));

    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = FALSE;
    g_stub.ioctl_return_error = ERROR_OPERATION_ABORTED;

    EXPECT_EQ(SendAndPullEventInformation(&io_event, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    EXPECT_EQ(g_stub.free_event_result_calls, 0);
    EXPECT_EQ(g_stub.pushed_batches.size(), 1u);
    EXPECT_EQ(g_stub.pushed_events.size(), 1u);
  }
}

TEST(DokanEventResultSuite, SendAndPullFallbackReplyDedicatedThreadAliases) {
  ScopedStubState stub_guard;
  DOKAN_INSTANCE instance{};
  instance.Device = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xBEEFu));
  DOKAN_IO_BATCH io_batch{};
  io_batch.DokanInstance = &instance;
  io_batch.MainPullThread = TRUE;
  io_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
  io_batch.EventContext[0].SerialNumber = 99u;
  io_batch.EventContext[0].Context = 0x5678u;

  DOKAN_IO_EVENT io_event{};
  io_event.DokanInstance = &instance;
  io_event.EventContext = &io_batch.EventContext[0];
  io_event.IoBatch = &io_batch;
  g_stub.fail_default_pool = true;
  ASSERT_FALSE(
      DokanPrepareDispatchResult(&io_event, 0, /*UseExtraMemoryPool=*/FALSE,
                                 /*ClearNonPoolBuffer=*/TRUE, nullptr));

  g_stub.overwrite_output_prefix = true;
  g_stub.ioctl_bytes_returned = static_cast<DWORD>(sizeof(EVENT_CONTEXT));
  EXPECT_EQ(SendAndPullEventInformation(&io_event, &io_batch,
                                        /*ReleaseBatchBuffers=*/FALSE),
            static_cast<DWORD>(ERROR_SUCCESS));

  const std::vector<StubStep> kExpectedSteps = {StubStep::kIoctl};
  EXPECT_EQ(g_stub.steps, kExpectedSteps);
  EXPECT_NE(g_stub.last_ioctl_input, g_stub.last_ioctl_output);
  ASSERT_TRUE(g_stub.has_captured_reply);
  EXPECT_EQ(g_stub.captured_reply.Length,
            static_cast<ULONG>(sizeof(EVENT_INFORMATION)));
  EXPECT_EQ(g_stub.captured_reply.SerialNumber, 99u);
  EXPECT_EQ(g_stub.captured_reply.Status, STATUS_INSUFFICIENT_RESOURCES);
  EXPECT_EQ(g_stub.captured_reply.Context, 0u);
  EXPECT_EQ(g_stub.captured_reply.BufferLength, 0u);
  EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
  EXPECT_EQ(io_batch.NumberOfBytesTransferred,
            static_cast<DWORD>(sizeof(EVENT_CONTEXT)));

  // Reply fields are cleared while batch ownership pointers remain intact.
  EXPECT_FALSE(DokanHasPendingEventReply(&io_event));
  EXPECT_FALSE(io_event.HasFallbackStatus);
  EXPECT_EQ(io_event.FallbackStatus, STATUS_SUCCESS);
  EXPECT_EQ(io_event.IoBatch, &io_batch);
  EXPECT_EQ(io_event.EventContext, &io_batch.EventContext[0]);

  // Normal allocated EventResult on the dedicated aliased path
  // (ReleaseBatchBuffers == FALSE): ClearIoEventReplyState runs before
  // FreeIoEventResult, which must still free using the saved snapshot.
  {
    ScopedStubState alloc_stub_guard;
    io_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
    io_batch.EventContext[0].SerialNumber = 100u;
    io_batch.EventContext[0].Context = 0x789Au;
    ASSERT_TRUE(
        DokanPrepareDispatchResult(&io_event, 64u, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    PEVENT_INFORMATION expected_ptr = io_event.EventResult;
    const ULONG expected_size = io_event.EventResultSize;
    expected_ptr->Status = STATUS_SUCCESS;
    expected_ptr->BufferLength = 16u;

    g_stub.overwrite_output_prefix = true;
    EXPECT_EQ(SendAndPullEventInformation(&io_event, &io_batch,
                                          /*ReleaseBatchBuffers=*/FALSE),
              static_cast<DWORD>(ERROR_SUCCESS));
    const std::vector<StubStep> kAllocSteps = {StubStep::kIoctl,
                                               StubStep::kFreeResult};
    EXPECT_EQ(g_stub.steps, kAllocSteps);
    EXPECT_EQ(g_stub.last_ioctl_input, expected_ptr);
    EXPECT_EQ(g_stub.last_freed_result, expected_ptr);
    EXPECT_EQ(g_stub.last_freed_size, expected_size);
    EXPECT_TRUE(g_stub.last_freed_pool_allocated);
    EXPECT_EQ(io_event.EventResult, nullptr);
    EXPECT_EQ(io_event.EventResultSize, 0u);
    EXPECT_FALSE(io_event.PoolAllocated);
    EXPECT_FALSE(DokanHasPendingEventReply(&io_event));
    EXPECT_EQ(io_event.IoBatch, &io_batch);
    EXPECT_EQ(io_event.EventContext, &io_batch.EventContext[0]);
  }
}

TEST(DokanEventResultSuite, SendAndPullNoReplyEventsAndStartupEvent) {
  const HANDLE kFakeDevice =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xD00Du));

  // Dedicated main thread after IRP_MJ_CLOSE: pull-only, no buffer release.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_BATCH io_batch{};
    io_batch.DokanInstance = &instance;
    io_batch.MainPullThread = TRUE;
    io_batch.EventContext[0].MajorFunction = IRP_MJ_CLOSE;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &io_batch.EventContext[0];
    io_event.IoBatch = &io_batch;

    EXPECT_EQ(SendAndPullEventInformation(&io_event, &io_batch,
                                          /*ReleaseBatchBuffers=*/FALSE),
              static_cast<DWORD>(ERROR_SUCCESS));
    const std::vector<StubStep> kExpectedSteps = {StubStep::kIoctl};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.last_ioctl_input, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_input_length, 0u);
  }

  // Main thread with DOKAN_IRP_LOG_MESSAGE and ReleaseBatchBuffers=TRUE:
  // releases both prev_batch and io_event before the pull-only IOCTL.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = DOKAN_IRP_LOG_MESSAGE;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = TRUE;
    g_stub.poison_released_buffers = true;

    EXPECT_EQ(SendAndPullEventInformation(&io_event, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_SUCCESS));
    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kPushEvent, StubStep::kIoctl};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.last_ioctl_input, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_input_length, 0u);
  }

  // Startup IoEvent with EventContext == nullptr and IoBatch == nullptr:
  // pushes only IoEvent (never PushIoBatchBuffer(nullptr)).
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_EVENT startup_event{};
    startup_event.DokanInstance = &instance;
    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = TRUE;

    EXPECT_EQ(SendAndPullEventInformation(&startup_event, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_SUCCESS));
    const std::vector<StubStep> kExpectedSteps = {StubStep::kPushEvent,
                                                  StubStep::kIoctl};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_TRUE(g_stub.pushed_batches.empty());
    ASSERT_EQ(g_stub.pushed_events.size(), 1u);
    EXPECT_EQ(g_stub.pushed_events[0], &startup_event);
  }

  // Non-main thread with a no-reply event: releases buffers, clears transfer
  // count, and skips the IOCTL instead of issuing an infinite pull.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_CLOSE;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = FALSE;
    next_batch.NumberOfBytesTransferred = 123u;

    EXPECT_EQ(SendAndPullEventInformation(&io_event, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_SUCCESS));
    const std::vector<StubStep> kExpectedSteps = {StubStep::kPushBatch,
                                                  StubStep::kPushEvent};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.ioctl_calls, 0);
    EXPECT_EQ(next_batch.NumberOfBytesTransferred, 0u);
  }

  // NULL IoEvent on main pull thread pulls directly; NULL/NULL is rejected.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = TRUE;

    EXPECT_EQ(SendAndPullEventInformation(nullptr, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_SUCCESS));
    EXPECT_EQ(g_stub.ioctl_calls, 1);
    EXPECT_EQ(g_stub.last_ioctl_input, nullptr);
  }
  {
    ScopedStubState stub_guard;
    EXPECT_EQ(SendAndPullEventInformation(nullptr, nullptr,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_INVALID_PARAMETER));
    EXPECT_TRUE(g_stub.steps.empty());
  }
}

TEST(DokanEventResultSuite, SendAndPullReplyOnlyWithoutOutputBatch) {
  const HANDLE kFakeDevice =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xFEEDu));

  // Fallback reply when PopIoBatchBuffer() failed (IoBatch == nullptr).
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.FileSystemStopped = TRUE;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
    prev_batch.EventContext[0].SerialNumber = 55u;
    prev_batch.EventContext[0].Context = 0xAAu;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    g_stub.fail_default_pool = true;
    DokanCompleteDispatchError(&io_event, STATUS_INVALID_PARAMETER);

    g_stub.poison_released_buffers = true;
    g_stub.ioctl_return_error = ERROR_NOT_ENOUGH_MEMORY;
    EXPECT_EQ(SendAndPullEventInformation(&io_event, nullptr,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_NOT_ENOUGH_MEMORY));
    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kPushEvent, StubStep::kIoctl};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.free_event_result_calls, 0);
    EXPECT_EQ(g_stub.last_ioctl_device, kFakeDevice);
    EXPECT_EQ(g_stub.last_ioctl_output, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_output_length, 0u);
    EXPECT_EQ(g_stub.last_ioctl_batch, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_bytes_returned_ptr, nullptr);
    ASSERT_TRUE(g_stub.has_captured_reply);
    EXPECT_EQ(g_stub.captured_reply.SerialNumber, 55u);
    EXPECT_EQ(g_stub.captured_reply.Status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(g_stub.captured_reply.Context, 0u);
    EXPECT_EQ(g_stub.captured_reply.Flags, DOKAN_EVENT_INFO_NO_PULL);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
  }

  // Allocated non-pool EventResult when IoBatch == nullptr is still freed after
  // a failed reply-only IOCTL.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.FileSystemStopped = TRUE;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
    prev_batch.EventContext[0].SerialNumber = 56u;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    ASSERT_TRUE(DokanPrepareDispatchResult(
        &io_event, 8192u, /*UseExtraMemoryPool=*/FALSE,
        /*ClearNonPoolBuffer=*/FALSE, nullptr));
    PEVENT_INFORMATION expected_ptr = io_event.EventResult;
    const ULONG expected_size = io_event.EventResultSize;
    expected_ptr->Status = STATUS_SUCCESS;
    expected_ptr->BufferLength = 16u;

    g_stub.poison_released_buffers = true;
    g_stub.ioctl_return_error = ERROR_NOT_ENOUGH_MEMORY;
    EXPECT_EQ(SendAndPullEventInformation(&io_event, nullptr,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_NOT_ENOUGH_MEMORY));
    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kPushEvent, StubStep::kIoctl,
        StubStep::kFreeResult};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.last_freed_result, expected_ptr);
    EXPECT_EQ(g_stub.last_freed_size, expected_size);
    EXPECT_FALSE(g_stub.last_freed_pool_allocated);
  }

  // Dedicated-callback startup IoEvent (no reply, IoBatch == nullptr) when
  // PopIoBatchBuffer() failed: releases only IoEvent and skips the IOCTL.
  {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    DOKAN_IO_EVENT startup_event{};
    startup_event.DokanInstance = &instance;

    EXPECT_EQ(SendAndPullEventInformation(&startup_event, nullptr,
                                          /*ReleaseBatchBuffers=*/TRUE),
              static_cast<DWORD>(ERROR_SUCCESS));
    const std::vector<StubStep> kExpectedSteps = {StubStep::kPushEvent};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_TRUE(g_stub.pushed_batches.empty());
  }
}

TEST(DokanEventResultSuite, SendAndPullNormalReplySizingAndOrdering) {
  const HANDLE kFakeDevice =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1234u));
  struct Case {
    UCHAR major;
    NTSTATUS status;
    ULONG buffer_length;
    ULONG bytes_written;
    ULONG length_needed;
    DWORD expected_input_length;
    DWORD ioctl_error;
  };
  constexpr DWORD kHdrPlus32 =
      static_cast<DWORD>(offsetof(EVENT_INFORMATION, Buffer) + 32u);
  constexpr DWORD kMinFrame = static_cast<DWORD>(sizeof(EVENT_INFORMATION));
  const Case kCases[] = {
      {IRP_MJ_READ, STATUS_SUCCESS, 32u, 0u, 0u, kHdrPlus32,
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_WRITE, STATUS_SUCCESS, 0u, 1024u, 0u, kMinFrame,
       static_cast<DWORD>(ERROR_SUCCESS)},
      // No per-IRP BufferLength exemption remains on write or QuerySecurity.
      {IRP_MJ_WRITE, STATUS_SUCCESS, 32u, 0u, 0u, kHdrPlus32,
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_QUERY_SECURITY, STATUS_BUFFER_OVERFLOW, 0u, 0u, 512u, kMinFrame,
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_QUERY_SECURITY, STATUS_BUFFER_OVERFLOW, 32u, 0u, 0u, kHdrPlus32,
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_READ, STATUS_SUCCESS, 0xFFFFFFFFu, 0u, 0u, kMinFrame,
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_READ, STATUS_SUCCESS, 32u, 0u, 0u, kHdrPlus32,
       static_cast<DWORD>(ERROR_GEN_FAILURE)},
  };

  for (const Case &tc : kCases) {
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.FileSystemStopped = TRUE;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = tc.major;
    prev_batch.EventContext[0].SerialNumber = 101u;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    ASSERT_TRUE(
        DokanPrepareDispatchResult(&io_event, 64u, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    PEVENT_INFORMATION expected_ptr = io_event.EventResult;
    const ULONG expected_size = io_event.EventResultSize;
    expected_ptr->Status = tc.status;
    expected_ptr->BufferLength = tc.buffer_length;
    if (tc.bytes_written > 0u) {
      expected_ptr->Operation.Write.BytesWritten = tc.bytes_written;
    }
    if (tc.length_needed > 0u) {
      expected_ptr->Operation.Security.LengthNeeded = tc.length_needed;
    }

    DOKAN_IO_BATCH next_batch{};
    next_batch.DokanInstance = &instance;
    next_batch.MainPullThread = FALSE;
    g_stub.ioctl_return_error = tc.ioctl_error;

    EXPECT_EQ(SendAndPullEventInformation(&io_event, &next_batch,
                                          /*ReleaseBatchBuffers=*/TRUE),
              tc.ioctl_error);
    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kPushEvent, StubStep::kIoctl,
        StubStep::kFreeResult};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.last_ioctl_input, expected_ptr);
    EXPECT_EQ(g_stub.last_ioctl_input_length, tc.expected_input_length);
    ASSERT_TRUE(g_stub.has_captured_reply);
    EXPECT_EQ(g_stub.captured_reply.Length, tc.expected_input_length);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs,
              static_cast<ULONG>(DOKAN_PULL_EVENT_TIMEOUT_MS));
    EXPECT_EQ(g_stub.last_freed_result, expected_ptr);
    EXPECT_EQ(g_stub.last_freed_size, expected_size);
    EXPECT_TRUE(g_stub.last_freed_pool_allocated);
  }
}

TEST(DokanEventResultSuite, RetireRemainingBatchBalancesReferences) {
  // Unqueued IoEvent plus remaining unpopped frames while one earlier frame is
  // still owned by a queued worker (N = 4, 1 in flight, 1 popped, 2 unpopped).
  {
    ScopedStubState stub_guard;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    DOKAN_INSTANCE instance{};
    DOKAN_IO_BATCH batch{};
    batch.DokanInstance = &instance;
    batch.EventContextBatchCount = 4;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.IoBatch = &batch;

    DokanRetireRemainingBatch(&batch, &io_event, 2);
    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushEvent, StubStep::kPushBatch, StubStep::kPushBatch,
        StubStep::kPushBatch};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    ASSERT_EQ(g_stub.pushed_events.size(), 1u);
    EXPECT_EQ(g_stub.pushed_events[0], &io_event);
    EXPECT_EQ(batch.EventContextBatchCount, 1);
    EXPECT_EQ(batch.DokanInstance, &instance);
    EXPECT_TRUE(g_stub.recycled_batches.empty());
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);

    // Earlier queued worker completes and releases the final reference.
    PushIoBatchBuffer(&batch);
    ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(g_stub.recycled_batches[0], &batch);
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);
  }

  // Single popped IoEvent with zero remaining unpopped frames drops 1 ref.
  {
    ScopedStubState stub_guard;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    DOKAN_IO_BATCH batch{};
    batch.EventContextBatchCount = 1;
    DOKAN_IO_EVENT io_event{};
    io_event.IoBatch = &batch;

    DokanRetireRemainingBatch(&batch, &io_event, 0);
    const std::vector<StubStep> kExpectedSteps = {StubStep::kPushEvent,
                                                  StubStep::kPushBatch};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    ASSERT_EQ(g_stub.pushed_events.size(), 1u);
    EXPECT_EQ(g_stub.pushed_events[0], &io_event);
    ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(g_stub.recycled_batches[0], &batch);
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);
  }

  // NULL IoEvent drops only RemainingFrames references (no extra +1, no event
  // push), and zero remaining frames with NULL IoEvent is a no-op.
  {
    ScopedStubState stub_guard;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    DOKAN_IO_BATCH batch{};
    batch.EventContextBatchCount = 2;

    DokanRetireRemainingBatch(&batch, nullptr, 0);
    EXPECT_TRUE(g_stub.steps.empty());
    EXPECT_EQ(batch.EventContextBatchCount, 2);

    DokanRetireRemainingBatch(&batch, nullptr, 2);
    const std::vector<StubStep> kExpectedSteps = {StubStep::kPushBatch,
                                                  StubStep::kPushBatch};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_TRUE(g_stub.pushed_events.empty());
    ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(g_stub.recycled_batches[0], &batch);
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);
  }
}

TEST(DokanEventResultSuite, HandleMissingIoEventRetiresBatchBeforeRelease) {
  wchar_t device_name[] = L"\\Volume{00000000-0000-0000-0000-0001}";
  struct Case {
    const char *name;
    LONG live_refs;
    LONG remaining_frames;
    LONG in_flight_workers;
    BOOL send_release_return;
  };
  const Case kCases[] = {
      {"single_frame_none_queued", 1, 1, 0, TRUE},
      {"multi_frame_none_queued", 3, 3, 0, TRUE},
      {"two_queued_still_in_flight", 4, 2, 2, TRUE},
      {"two_queued_one_finished", 3, 2, 1, TRUE},
      {"two_queued_all_finished", 2, 2, 0, TRUE},
      {"release_irp_fails", 2, 2, 0, FALSE},
  };

  for (const Case &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    g_stub.send_release_return = tc.send_release_return;

    DOKAN_INSTANCE instance{};
    instance.DeviceName = device_name;
    DOKAN_IO_BATCH batch{};
    batch.DokanInstance = &instance;
    batch.EventContextBatchCount = tc.live_refs;

    DokanHandleMissingIoEvent(&instance, &batch, /*NextContext=*/nullptr,
                              tc.remaining_frames);

    std::vector<StubStep> expected_steps(
        static_cast<size_t>(tc.remaining_frames), StubStep::kPushBatch);
    expected_steps.push_back(StubStep::kSendRelease);
    expected_steps.push_back(StubStep::kIoCtlFailed);
    EXPECT_EQ(g_stub.steps, expected_steps);
    EXPECT_TRUE(g_stub.pushed_events.empty());
    ASSERT_EQ(g_stub.released_devices.size(), 1u);
    EXPECT_EQ(g_stub.released_devices[0], device_name);
    ASSERT_EQ(g_stub.failed_instances.size(), 1u);
    EXPECT_EQ(g_stub.failed_instances[0].first, &instance);
    EXPECT_EQ(g_stub.failed_instances[0].second,
              static_cast<DWORD>(ERROR_OUTOFMEMORY));
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);

    if (tc.in_flight_workers == 0) {
      ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
      EXPECT_EQ(g_stub.recycled_batches[0], &batch);
      continue;
    }

    EXPECT_TRUE(g_stub.recycled_batches.empty());
    EXPECT_EQ(batch.EventContextBatchCount, tc.in_flight_workers);
    EXPECT_EQ(batch.DokanInstance, &instance);
    for (LONG i = 0; i < tc.in_flight_workers; ++i) {
      PushIoBatchBuffer(&batch);
    }
    ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(g_stub.recycled_batches[0], &batch);
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);
  }
}

TEST(DokanEventResultSuite, HandleMissingIoBatchOrdersReplyReleaseAndFailure) {
  wchar_t device_name[] = L"\\Volume{00000000-0000-0000-0000-0002}";
  const HANDLE kFakeDevice =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xFACEu));

  // Batch main pull thread with no IoEvent (startup, no-reply, or empty pull).
  for (const bool release_ok : {true, false}) {
    SCOPED_TRACE(release_ok);
    ScopedStubState stub_guard;
    g_stub.send_release_return = release_ok;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.DeviceName = device_name;

    DokanHandleMissingIoBatch(&instance, nullptr);

    const std::vector<StubStep> kExpectedSteps = {StubStep::kSendRelease,
                                                  StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    ASSERT_EQ(g_stub.released_devices.size(), 1u);
    EXPECT_EQ(g_stub.released_devices[0], device_name);
    ASSERT_EQ(g_stub.failed_instances.size(), 1u);
    EXPECT_EQ(g_stub.failed_instances[0].first, &instance);
    EXPECT_EQ(g_stub.failed_instances[0].second,
              static_cast<DWORD>(ERROR_OUTOFMEMORY));
  }

  // Dedicated-callback startup IoEvent (EventContext == NULL, IoBatch == NULL):
  // releases only IoEvent, skips the reply IOCTL, then releases and fails.
  {
    ScopedStubState stub_guard;
    g_stub.poison_released_buffers = true;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.DeviceName = device_name;
    DOKAN_IO_EVENT startup_event{};
    startup_event.DokanInstance = &instance;

    DokanHandleMissingIoBatch(&instance, &startup_event);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushEvent, StubStep::kSendRelease, StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    ASSERT_EQ(g_stub.pushed_events.size(), 1u);
    EXPECT_EQ(g_stub.pushed_events[0], &startup_event);
    EXPECT_TRUE(g_stub.pushed_batches.empty());
    EXPECT_EQ(g_stub.ioctl_calls, 0);
    ASSERT_EQ(g_stub.released_devices.size(), 1u);
    EXPECT_EQ(g_stub.released_devices[0], device_name);
    ASSERT_EQ(g_stub.failed_instances.size(), 1u);
    EXPECT_EQ(g_stub.failed_instances[0].first, &instance);
    EXPECT_EQ(g_stub.failed_instances[0].second,
              static_cast<DWORD>(ERROR_OUTOFMEMORY));
  }

  // Pending allocated EventResult is sent reply-only and freed before
  // SendReleaseIRP and OnDeviceIoCtlFailed, even when the reply IOCTL fails.
  for (const DWORD ioctl_error :
       {static_cast<DWORD>(ERROR_SUCCESS),
        static_cast<DWORD>(ERROR_NOT_ENOUGH_MEMORY)}) {
    SCOPED_TRACE(ioctl_error);
    ScopedStubState stub_guard;
    g_stub.poison_released_buffers = true;
    g_stub.ioctl_return_error = ioctl_error;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.FileSystemStopped = TRUE;
    instance.DeviceName = device_name;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
    prev_batch.EventContext[0].SerialNumber = 88u;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    ASSERT_TRUE(
        DokanPrepareDispatchResult(&io_event, 64u, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE, nullptr));
    PEVENT_INFORMATION expected_result = io_event.EventResult;
    expected_result->Status = STATUS_SUCCESS;
    expected_result->BufferLength = 8u;

    DokanHandleMissingIoBatch(&instance, &io_event);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch,  StubStep::kPushEvent,   StubStep::kIoctl,
        StubStep::kFreeResult, StubStep::kSendRelease, StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.last_ioctl_output, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_output_length, 0u);
    EXPECT_EQ(g_stub.last_freed_result, expected_result);
    ASSERT_TRUE(g_stub.has_captured_reply);
    EXPECT_EQ(g_stub.captured_reply.SerialNumber, 88u);
    EXPECT_EQ(g_stub.captured_reply.Flags, DOKAN_EVENT_INFO_NO_PULL);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
    ASSERT_EQ(g_stub.released_devices.size(), 1u);
    EXPECT_EQ(g_stub.released_devices[0], device_name);
    ASSERT_EQ(g_stub.failed_instances.size(), 1u);
    EXPECT_EQ(g_stub.failed_instances[0].first, &instance);
    EXPECT_EQ(g_stub.failed_instances[0].second,
              static_cast<DWORD>(ERROR_OUTOFMEMORY));
  }

  // Pending stack fallback reply is sent before SendReleaseIRP without calling
  // FreeIoEventResult.
  {
    ScopedStubState stub_guard;
    g_stub.fail_default_pool = true;
    g_stub.poison_released_buffers = true;
    DOKAN_INSTANCE instance{};
    instance.Device = kFakeDevice;
    instance.DeviceName = device_name;
    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_READ;
    prev_batch.EventContext[0].SerialNumber = 89u;
    DOKAN_IO_EVENT io_event{};
    io_event.DokanInstance = &instance;
    io_event.EventContext = &prev_batch.EventContext[0];
    io_event.IoBatch = &prev_batch;
    DokanCompleteDispatchError(&io_event, STATUS_INSUFFICIENT_RESOURCES);

    DokanHandleMissingIoBatch(&instance, &io_event);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kPushEvent, StubStep::kIoctl,
        StubStep::kSendRelease, StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.last_ioctl_output, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_output_length, 0u);
    EXPECT_EQ(g_stub.free_event_result_calls, 0);
    ASSERT_TRUE(g_stub.has_captured_reply);
    EXPECT_EQ(g_stub.captured_reply.SerialNumber, 89u);
    EXPECT_EQ(g_stub.captured_reply.Flags, DOKAN_EVENT_INFO_NO_PULL);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
    EXPECT_EQ(g_stub.captured_reply.Status, STATUS_INSUFFICIENT_RESOURCES);
    ASSERT_EQ(g_stub.released_devices.size(), 1u);
    EXPECT_EQ(g_stub.released_devices[0], device_name);
    ASSERT_EQ(g_stub.failed_instances.size(), 1u);
    EXPECT_EQ(g_stub.failed_instances[0].first, &instance);
    EXPECT_EQ(g_stub.failed_instances[0].second,
              static_cast<DWORD>(ERROR_OUTOFMEMORY));
  }
}

EVENT_CONTEXT MakeOrphanCreateFrame(ULONG64 open_id, ULONG64 orig_serial,
                                    NTSTATUS reason = STATUS_CANCELLED) {
  EVENT_CONTEXT frame{};
  frame.Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  frame.MountId = 1u;
  frame.SerialNumber = 0u;
  frame.MajorFunction = DOKAN_IRP_ORPHAN_CREATE;
  frame.HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  frame.Context = open_id;
  frame.Operation.OrphanCreate.OriginalSerialNumber = orig_serial;
  frame.Operation.OrphanCreate.Reason = reason;
  return frame;
}

struct OrphanCallbackRecord {
  bool is_cleanup = false;
  std::wstring path;
  ULONG struct_size = 0u;
  ULONG flags = 0xFFFFFFFFu;
  ULONG64 context = 0u;
  ULONG64 dokan_context = UINT64_MAX;
  ULONG64 fcb_id = 0u;
  ULONG process_id = 0u;
  ULONG lock_key = 0xFFFFFFFFu;
  UCHAR is_directory = 0u;
  UCHAR delete_pending = 0xFFu;
  UCHAR case_sensitive = 0xFFu;
  UCHAR reserved0 = 0xFFu;
  const DOKAN_OPTIONS *options = nullptr;
  PVOID reserved_ptr = reinterpret_cast<PVOID>(static_cast<uintptr_t>(1u));
  bool name_slot_detached = false;
  bool open_info_pushed = false;
};

struct OrphanCallbackSpy {
  PDOKAN_OPEN_INFO watched_open_info = nullptr;
  PDOKAN_INSTANCE flip_unmounted_instance = nullptr;
  std::vector<OrphanCallbackRecord> calls;

  void Record(bool is_cleanup, LPCWSTR file_name, const DOKAN_FILE_INFO *info) {
    OrphanCallbackRecord rec{};
    rec.is_cleanup = is_cleanup;
    rec.path = (file_name != nullptr) ? file_name : L"";
    if (info != nullptr) {
      rec.struct_size = info->StructSize;
      rec.flags = info->Flags;
      rec.context = info->Context;
      rec.dokan_context = info->DokanContext;
      rec.fcb_id = info->FcbId;
      rec.process_id = info->ProcessId;
      rec.lock_key = info->LockKey;
      rec.is_directory = info->IsDirectory;
      rec.delete_pending = info->DeletePending;
      rec.case_sensitive = info->CaseSensitive;
      rec.reserved0 = info->Reserved0;
      rec.options = info->DokanOptions;
      rec.reserved_ptr = info->ReservedPtr;
    }
    rec.name_slot_detached = (watched_open_info != nullptr &&
                              watched_open_info->NameSlot == nullptr);
    rec.open_info_pushed =
        std::find(g_stub.pushed_open_infos.begin(),
                  g_stub.pushed_open_infos.end(),
                  watched_open_info) != g_stub.pushed_open_infos.end();
    calls.push_back(std::move(rec));
  }
};

OrphanCallbackSpy *g_orphan_spy = nullptr;

VOID DOKAN_CALLBACK SpyOrphanCleanup(LPCWSTR file_name,
                                     DOKAN_MUTATION_RESULT *result,
                                     const DOKAN_FILE_INFO *info) {
  if (result != nullptr) {
    EXPECT_EQ(result->StructSize, sizeof(*result));
    const auto *raw = reinterpret_cast<const UCHAR *>(result);
    EXPECT_NE(
        DokanIsZeroByteRange(raw, sizeof(result->StructSize), sizeof(*result)),
        FALSE);
    // Synthetic orphan cleanup must ignore any callback writes to Result.
    result->Flags = 0xFFu;
    result->Outcome = 99u;
  } else {
    ADD_FAILURE() << "SpyOrphanCleanup received null DOKAN_MUTATION_RESULT";
  }
  if (g_orphan_spy == nullptr) {
    return;
  }
  g_orphan_spy->Record(/*is_cleanup=*/true, file_name, info);
  if (g_orphan_spy->flip_unmounted_instance != nullptr) {
    InterlockedExchange(&g_orphan_spy->flip_unmounted_instance->UnmountedCalled,
                        1);
  }
}

VOID DOKAN_CALLBACK SpyOrphanClose(LPCWSTR file_name,
                                   const DOKAN_FILE_INFO *info) {
  if (g_orphan_spy != nullptr) {
    g_orphan_spy->Record(/*is_cleanup=*/false, file_name, info);
  }
}

class ScopedOrphanReleaseHarness {
 public:
  ScopedOrphanReleaseHarness(LPCWSTR path, ULONG64 user_context,
                             ULONG64 create_serial, ULONG create_pid,
                             BOOLEAN is_dir) {
    DokanFilenameTableInit(&instance_.FileNameTable, /*CaseSensitive=*/FALSE,
                           /*UseAltStream=*/FALSE, nullptr);
    table_ok_ = DokanOpenTableInit(&instance_.OpenTable) != FALSE;
    ops_.Cleanup = SpyOrphanCleanup;
    ops_.CloseFile = SpyOrphanClose;
    instance_.DokanOperations = &ops_;
    instance_.DokanOptions = &options_;
    instance_.Device =
        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xCAFEu));

    DokanOpenEntryInit(&open_info_.TableEntry);
    open_info_.DokanInstance = &instance_;
    open_info_.UserContext = user_context;
    open_info_.IsDirectory = is_dir;
    open_info_.CreateProcessId = create_pid;
    open_info_.CleanedUp = 0;
    open_info_.TableEntry.CreateSerialNumber = create_serial;
    PDOKAN_FILENAME_SLOT prepared =
        DokanFilenameTablePrepare(&instance_.FileNameTable, path);
    open_info_.NameSlot =
        DokanFilenameTableCommit(&instance_.FileNameTable, prepared);
    if (table_ok_) {
      open_id_ =
          DokanOpenTableInsert(&instance_.OpenTable, &open_info_.TableEntry);
    }
    spy_.watched_open_info = &open_info_;
    g_orphan_spy = &spy_;
  }

  ~ScopedOrphanReleaseHarness() {
    g_orphan_spy = nullptr;
    if (table_ok_) {
      DokanOpenTableDestroy(&instance_.OpenTable, nullptr);
    }
    if (open_info_.NameSlot != nullptr) {
      DokanFilenameTableDetach(&instance_.FileNameTable, &open_info_.NameSlot);
    }
    DokanFilenameTableDestroy(&instance_.FileNameTable);
  }

  ScopedOrphanReleaseHarness(const ScopedOrphanReleaseHarness &) = delete;
  ScopedOrphanReleaseHarness &operator=(const ScopedOrphanReleaseHarness &) =
      delete;

  bool valid() const noexcept {
    return table_ok_ && open_id_ != 0u && open_info_.NameSlot != nullptr;
  }
  DOKAN_INSTANCE &instance() noexcept { return instance_; }
  DOKAN_OPTIONS &options() noexcept { return options_; }
  DOKAN_OPEN_INFO &open_info() noexcept { return open_info_; }
  OrphanCallbackSpy &spy() noexcept { return spy_; }
  ULONG64 open_id() const noexcept { return open_id_; }

 private:
  DOKAN_OPTIONS options_{};
  DOKAN_OPERATIONS ops_{};
  DOKAN_INSTANCE instance_{};
  DOKAN_OPEN_INFO open_info_{};
  OrphanCallbackSpy spy_{};
  ULONG64 open_id_ = 0u;
  bool table_ok_ = false;
};

void RunCreateReplyFlagCase(UCHAR major, bool fail_pool, bool with_batch) {
  const HANDLE kFakeDevice =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xBEEFu));
  SCOPED_TRACE(std::string(major == IRP_MJ_CREATE ? "create" : "read") +
               (fail_pool ? "_oom" : "_pool") +
               (with_batch ? "_batch" : "_nopull"));
  ScopedStubState stub_guard;
  g_stub.fail_default_pool = fail_pool;
  DOKAN_INSTANCE instance{};
  instance.Device = kFakeDevice;
  EVENT_CONTEXT context{};
  context.MajorFunction = major;
  context.SerialNumber = 101u;
  context.Context = 0x777u;
  DOKAN_IO_EVENT io_event{};
  io_event.DokanInstance = &instance;
  io_event.EventContext = &context;
  if (major == IRP_MJ_CREATE) {
    // Non-zero Context on IRP_MJ_CREATE goes through
    // DokanRejectInvalidOpenId -> DokanCompleteDispatchError.
    ASSERT_EQ(DokanSetupIoEventForProcessing(&io_event), FALSE);
    DokanRejectInvalidOpenId(&io_event);
  } else {
    DokanCompleteDispatchError(&io_event, STATUS_INVALID_PARAMETER);
  }
  DOKAN_IO_BATCH out_batch{};
  out_batch.DokanInstance = &instance;
  ASSERT_EQ(
      SendAndPullEventInformation(&io_event, with_batch ? &out_batch : nullptr,
                                  /*ReleaseBatchBuffers=*/FALSE),
      static_cast<DWORD>(ERROR_SUCCESS));
  ASSERT_TRUE(g_stub.has_captured_reply);
  ULONG expected_flags =
      (major == IRP_MJ_CREATE) ? DOKAN_EVENT_INFO_CREATE_REPLY : 0u;
  if (!with_batch) {
    expected_flags |= DOKAN_EVENT_INFO_NO_PULL;
    // Failed create and non-create replies have C == 0, so no 128 B orphan
    // output buffer is supplied.
    EXPECT_EQ(g_stub.last_ioctl_output, nullptr);
    EXPECT_EQ(g_stub.last_ioctl_output_length, 0u);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
  }
  EXPECT_EQ(g_stub.captured_reply.Flags, expected_flags);
  EXPECT_EQ(g_stub.captured_reply.Context, 0u);
  EXPECT_EQ(g_stub.captured_reply.Status, STATUS_INVALID_PARAMETER);
}

TEST(DokanEventResultSuite, CreateReplyFlagSetOnErrorAndFallbackReplies) {
  for (const UCHAR major :
       {static_cast<UCHAR>(IRP_MJ_CREATE), static_cast<UCHAR>(IRP_MJ_READ)}) {
    for (const bool fail_pool : {false, true}) {
      for (const bool with_batch : {false, true}) {
        ASSERT_NO_FATAL_FAILURE(
            RunCreateReplyFlagCase(major, fail_pool, with_batch));
      }
    }
  }
}

TEST(DokanEventResultSuite, OrphanCreateAdmissionAndNoReplyRejection) {
  constexpr ULONG64 kSerial = 0x200000009ULL;
  DOKAN_INSTANCE instance{};
  ASSERT_NE(DokanOpenTableInit(&instance.OpenTable), FALSE);
  ScopedInstanceOpenTable table_guard(&instance.OpenTable);

  DOKAN_OPEN_INFO open_info{};
  DokanOpenEntryInit(&open_info.TableEntry);
  open_info.DokanInstance = &instance;
  open_info.TableEntry.CreateSerialNumber = kSerial;
  const ULONG64 live_id =
      DokanOpenTableInsert(&instance.OpenTable, &open_info.TableEntry);
  ASSERT_NE(live_id, 0u);
  const ULONG64 unknown_id = (999ULL << DOKAN_OPEN_TABLE_SHARD_BITS) | 2ULL;

  struct RejectCase {
    const char *name;
    ULONG64 frame_serial;
    ULONG64 open_id;
    ULONG64 orig_serial;
  };
  const RejectCase kRejects[] = {
      {"zero_context", 0u, 0u, kSerial},
      {"unknown_open_id", 0u, unknown_id, kSerial},
      {"zero_orig_serial", 0u, live_id, 0u},
      {"mismatched_orig_serial", 0u, live_id, kSerial + 1u},
      {"nonzero_frame_serial", 55u, live_id, kSerial},
  };
  for (const auto &tc : kRejects) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    EVENT_CONTEXT ctx = MakeOrphanCreateFrame(tc.open_id, tc.orig_serial);
    ctx.SerialNumber = tc.frame_serial;
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &instance;
    ev.EventContext = &ctx;
    EXPECT_EQ(DokanSetupIoEventForProcessing(&ev), FALSE);
    EXPECT_EQ(ev.DokanOpenInfo, nullptr);
    DokanRejectInvalidOpenId(&ev);
    EXPECT_FALSE(DokanHasPendingEventReply(&ev));
    EXPECT_EQ(g_stub.default_pool_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.release_open_info_calls, 0);
    EXPECT_EQ(open_info.TableEntry.RefCount, 1);
    EXPECT_EQ(open_info.TableEntry.ClosePending, FALSE);
    EXPECT_EQ(open_info.TableEntry.OrphanCleanupPending, FALSE);
  }

  // Valid matching 0x21 detaches the entry with OrphanCleanupPending == TRUE.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT ctx = MakeOrphanCreateFrame(live_id, kSerial);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &instance;
    ev.EventContext = &ctx;
    ASSERT_EQ(DokanSetupIoEventForProcessing(&ev), TRUE);
    ASSERT_EQ(ev.DokanOpenInfo, &open_info);
    EXPECT_EQ(open_info.TableEntry.ClosePending, TRUE);
    EXPECT_EQ(open_info.TableEntry.OrphanCleanupPending, TRUE);
    EXPECT_EQ(open_info.TableEntry.CloseProcessId, 0u);
    EXPECT_EQ(DokanOpenEntryRelease(&open_info.TableEntry), TRUE);
  }

  // Duplicate 0x21 is ignored without replying.
  {
    ScopedStubState stub_guard;
    EVENT_CONTEXT ctx = MakeOrphanCreateFrame(live_id, kSerial);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &instance;
    ev.EventContext = &ctx;
    EXPECT_EQ(DokanSetupIoEventForProcessing(&ev), FALSE);
    DokanRejectInvalidOpenId(&ev);
    EXPECT_FALSE(DokanHasPendingEventReply(&ev));
    EXPECT_EQ(g_stub.default_pool_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
  }
}

TEST(DokanEventResultSuite,
     SendAndPullNoPullAndMissingIoBatchDispatchInlineOrphanCreate) {
  constexpr ULONG64 kSerial = 303u;
  constexpr ULONG kCreatePid = 4242u;
  wchar_t device_name[] = L"\\Device\\Volume{orphan-test}";

  // 1. Buffer-sizing matrix for IoBatch == nullptr: 128 B stack buffer is
  // supplied iff CREATE_REPLY && NT_SUCCESS(Status) (including STATUS_PENDING).
  struct SizingCase {
    const char *name;
    UCHAR major;
    NTSTATUS status;
    bool expect_out_buf;
  };
  const SizingCase kSizing[] = {
      {"create_success", IRP_MJ_CREATE, STATUS_SUCCESS, true},
      {"create_pending", IRP_MJ_CREATE, STATUS_PENDING, true},
      {"create_failed", IRP_MJ_CREATE, STATUS_ACCESS_DENIED, false},
      {"read_success", IRP_MJ_READ, STATUS_SUCCESS, false},
  };
  for (const auto &tc : kSizing) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    DOKAN_INSTANCE instance{};
    instance.Device = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x123u));
    EVENT_CONTEXT ctx{};
    ctx.MajorFunction = tc.major;
    ctx.SerialNumber = kSerial;
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &instance;
    ev.EventContext = &ctx;
    ASSERT_TRUE(DokanPrepareDispatchResult(&ev, 0u, FALSE, TRUE, nullptr));
    ev.EventResult->Status = tc.status;
    ASSERT_EQ(SendAndPullEventInformation(&ev, nullptr, FALSE),
              static_cast<DWORD>(ERROR_SUCCESS));
    ASSERT_TRUE(g_stub.has_captured_reply);
    const ULONG want_flags =
        DOKAN_EVENT_INFO_NO_PULL |
        (tc.major == IRP_MJ_CREATE ? DOKAN_EVENT_INFO_CREATE_REPLY : 0u);
    EXPECT_EQ(g_stub.captured_reply.Flags, want_flags);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
    if (tc.expect_out_buf) {
      EXPECT_NE(g_stub.last_ioctl_output, nullptr);
      EXPECT_EQ(g_stub.last_ioctl_output_length,
                static_cast<DWORD>(DOKAN_EVENT_CONTEXT_V3_0_SIZE));
      EXPECT_NE(g_stub.last_ioctl_bytes_returned_ptr, nullptr);
    } else {
      EXPECT_EQ(g_stub.last_ioctl_output, nullptr);
      EXPECT_EQ(g_stub.last_ioctl_output_length, 0u);
      EXPECT_EQ(g_stub.last_ioctl_bytes_returned_ptr, nullptr);
    }
    EXPECT_EQ(g_stub.release_open_info_calls, 0);
  }

  // 2. DokanHandleMissingIoBatch dispatches a returned 0x21 via
  // ReleaseDokanOpenInfo AFTER FreeIoEventResult and BEFORE SendReleaseIRP.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\oom_orphan.bin", 0xABCDu, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.instance().DeviceName = device_name;
    g_stub.poison_released_buffers = true;
    g_stub.record_release_step = true;
    g_stub.forward_release_open_info = true;
    g_stub.has_ioctl_output_frame = true;
    g_stub.ioctl_output_frame = MakeOrphanCreateFrame(h.open_id(), kSerial);
    g_stub.ioctl_bytes_returned = DOKAN_EVENT_CONTEXT_V3_0_SIZE;

    DOKAN_IO_BATCH prev_batch{};
    prev_batch.EventContext[0].MajorFunction = IRP_MJ_CREATE;
    prev_batch.EventContext[0].SerialNumber = kSerial;
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.EventContext = &prev_batch.EventContext[0];
    ev.IoBatch = &prev_batch;
    ASSERT_TRUE(DokanPrepareDispatchResult(&ev, 0u, FALSE, TRUE, nullptr));
    ev.EventResult->Status = STATUS_SUCCESS;
    ev.EventResult->Context = h.open_id();

    DokanHandleMissingIoBatch(&h.instance(), &ev);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch,       StubStep::kPushEvent,
        StubStep::kIoctl,           StubStep::kFreeResult,
        StubStep::kReleaseOpenInfo, StubStep::kSendRelease,
        StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.captured_reply.Flags,
              DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
    ASSERT_EQ(h.spy().calls.size(), 2u);
    EXPECT_TRUE(h.spy().calls[0].is_cleanup);
    EXPECT_FALSE(h.spy().calls[1].is_cleanup);
    EXPECT_EQ(h.spy().calls[0].context, 0xABCDu);
    EXPECT_EQ(h.spy().calls[0].process_id, kCreatePid);
    EXPECT_EQ(h.spy().calls[0].dokan_context, 0u);
    EXPECT_EQ(h.spy().calls[1].dokan_context, 0u);
  }

  // 3. Malformed inline 0x21 frames and IOCTL errors never retire a live open
  // or emit a reply.
  struct BadInlineCase {
    const char *name;
    DWORD ioctl_err;
    DWORD bytes;
    void (*mutate)(EVENT_CONTEXT *);
  };
  const BadInlineCase kBad[] = {
      {"short_bytes", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE - 1u,
       nullptr},
      {"long_bytes", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE + 1u,
       nullptr},
      {"bad_length", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE,
       [](EVENT_CONTEXT *c) { c->Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE + 8; }},
      {"bad_header_size", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE,
       [](EVENT_CONTEXT *c) {
         c->HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE - 8);
       }},
      {"wrong_major", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE,
       [](EVENT_CONTEXT *c) { c->MajorFunction = IRP_MJ_CLOSE; }},
      {"nonzero_serial", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE,
       [](EVENT_CONTEXT *c) { c->SerialNumber = 1u; }},
      {"mismatched_orig_serial", ERROR_SUCCESS, DOKAN_EVENT_CONTEXT_V3_0_SIZE,
       [](EVENT_CONTEXT *c) {
         c->Operation.OrphanCreate.OriginalSerialNumber += 1u;
       }},
      {"ioctl_dev_not_exist", ERROR_DEV_NOT_EXIST,
       DOKAN_EVENT_CONTEXT_V3_0_SIZE, nullptr},
      {"ioctl_aborted", ERROR_OPERATION_ABORTED, DOKAN_EVENT_CONTEXT_V3_0_SIZE,
       nullptr},
  };
  for (const auto &tc : kBad) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\keep_live.bin", 0x99u, kSerial, kCreatePid,
                                 /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.instance().FileSystemStopped = TRUE;
    g_stub.ioctl_return_error = tc.ioctl_err;
    g_stub.ioctl_populate_bytes_on_error = true;
    g_stub.has_ioctl_output_frame = true;
    g_stub.ioctl_output_frame = MakeOrphanCreateFrame(h.open_id(), kSerial);
    if (tc.mutate != nullptr) {
      tc.mutate(&g_stub.ioctl_output_frame);
    }
    g_stub.ioctl_bytes_returned = tc.bytes;

    EVENT_CONTEXT ctx{};
    ctx.MajorFunction = IRP_MJ_CREATE;
    ctx.SerialNumber = kSerial;
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.EventContext = &ctx;
    ASSERT_TRUE(DokanPrepareDispatchResult(&ev, 0u, FALSE, TRUE, nullptr));
    ev.EventResult->Status = STATUS_SUCCESS;
    ev.EventResult->Context = h.open_id();

    EXPECT_EQ(SendAndPullEventInformation(&ev, nullptr, FALSE), tc.ioctl_err);
    EXPECT_EQ(g_stub.ioctl_calls, 1);
    EXPECT_EQ(g_stub.release_open_info_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(h.open_info().TableEntry.RefCount, 1);
    EXPECT_EQ(h.open_info().TableEntry.ClosePending, FALSE);
    EXPECT_TRUE(h.spy().calls.empty());
  }
}

TEST(DokanEventResultSuite,
     HandleMissingIoEventDispatchesOrphanCreateBeforeRetire) {
  constexpr ULONG64 kSerial = 404u;
  constexpr ULONG kCreatePid = 5150u;
  wchar_t device_name[] = L"\\Device\\Volume{missing-event-orphan}";

  // 1. Sole validated 0x21 frame when PopIoEventBuffer() returns NULL:
  // dispatches one Cleanup/CloseFile pair on a stack DOKAN_IO_EVENT before
  // releasing the batch once and initiating kernel release.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\missing_ev_orphan.bin", 0xBEEFu, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.instance().DeviceName = device_name;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    g_stub.record_release_step = true;
    g_stub.forward_release_open_info = true;

    DOKAN_IO_BATCH batch{};
    batch.DokanInstance = &h.instance();
    batch.EventContextBatchCount = 1;
    batch.NumberOfBytesTransferred = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    batch.EventContext[0] = MakeOrphanCreateFrame(h.open_id(), kSerial);

    DokanHandleMissingIoEvent(&h.instance(), &batch, &batch.EventContext[0], 1);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kReleaseOpenInfo, StubStep::kPushBatch,
        StubStep::kSendRelease, StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_TRUE(g_stub.pushed_events.empty());
    ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(g_stub.recycled_batches[0], &batch);
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);
    ASSERT_EQ(g_stub.released_devices.size(), 1u);
    EXPECT_EQ(g_stub.released_devices[0], device_name);
    ASSERT_EQ(g_stub.failed_instances.size(), 1u);
    EXPECT_EQ(g_stub.failed_instances[0].second,
              static_cast<DWORD>(ERROR_OUTOFMEMORY));
    ASSERT_EQ(h.spy().calls.size(), 2u);
    EXPECT_TRUE(h.spy().calls[0].is_cleanup);
    EXPECT_FALSE(h.spy().calls[1].is_cleanup);
    EXPECT_EQ(h.spy().calls[0].context, 0xBEEFu);
    EXPECT_EQ(h.spy().calls[0].delete_pending, FALSE);
    EXPECT_EQ(h.spy().calls[0].process_id, kCreatePid);
    EXPECT_EQ(h.spy().calls[0].dokan_context, 0u);
    EXPECT_EQ(h.spy().calls[1].context, 0xBEEFu);
    EXPECT_EQ(h.spy().calls[1].process_id, kCreatePid);
    EXPECT_EQ(h.spy().calls[1].dokan_context, 0u);
  }

  // 2. Trailing 0x21 frame after an earlier frame is already in flight:
  // dispatches only from NextContext and keeps the batch alive until the
  // in-flight worker drops its reference.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\missing_ev_tail.bin", 0xCAFEu, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.instance().DeviceName = device_name;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    g_stub.record_release_step = true;
    g_stub.forward_release_open_info = true;

    constexpr size_t kTwoFrameBytes = offsetof(DOKAN_IO_BATCH, EventContext) +
                                      2u * DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    static_assert(kTwoFrameBytes >= sizeof(DOKAN_IO_BATCH));
    std::vector<uint64_t> raw((kTwoFrameBytes + 7u) / 8u, 0u);
    auto *batch = reinterpret_cast<PDOKAN_IO_BATCH>(raw.data());
    batch->DokanInstance = &h.instance();
    batch->EventContextBatchCount = 2;
    batch->NumberOfBytesTransferred = 2u * DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    batch->EventContext[0].Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    batch->EventContext[0].HeaderSize =
        static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    batch->EventContext[0].MajorFunction = IRP_MJ_READ;
    auto *frame1 = reinterpret_cast<PEVENT_CONTEXT>(
        reinterpret_cast<uint8_t *>(&batch->EventContext[0]) +
        DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    *frame1 = MakeOrphanCreateFrame(h.open_id(), kSerial);

    DokanHandleMissingIoEvent(&h.instance(), batch, frame1, 1);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kReleaseOpenInfo, StubStep::kPushBatch,
        StubStep::kSendRelease, StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_TRUE(g_stub.recycled_batches.empty());
    EXPECT_EQ(batch->EventContextBatchCount, 1);
    ASSERT_EQ(h.spy().calls.size(), 2u);
    EXPECT_TRUE(h.spy().calls[0].is_cleanup);
    EXPECT_FALSE(h.spy().calls[1].is_cleanup);
    PushIoBatchBuffer(batch);
    ASSERT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(g_stub.batch_refcount_underflows, 0);
    EXPECT_EQ(g_stub.batch_use_after_recycle, 0);
  }

  // 3. Non-orphan and mismatched-serial 0x21 frames leave live opens intact
  // while still retiring the batch once and initiating release.
  for (const bool is_mismatched_orphan : {false, true}) {
    SCOPED_TRACE(is_mismatched_orphan ? "mismatched_orphan" : "non_orphan");
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\missing_ev_live.bin", 0x77u, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.instance().DeviceName = device_name;
    g_stub.track_batch_refcount = true;
    g_stub.poison_released_buffers = true;
    g_stub.record_release_step = true;
    g_stub.forward_release_open_info = true;

    DOKAN_IO_BATCH batch{};
    batch.DokanInstance = &h.instance();
    batch.EventContextBatchCount = 1;
    batch.NumberOfBytesTransferred = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    batch.EventContext[0] = MakeOrphanCreateFrame(h.open_id(), kSerial + 1u);
    if (!is_mismatched_orphan) {
      batch.EventContext[0].MajorFunction = IRP_MJ_READ;
      batch.EventContext[0].SerialNumber = kSerial + 2u;
    }

    DokanHandleMissingIoEvent(&h.instance(), &batch, &batch.EventContext[0], 1);

    const std::vector<StubStep> kExpectedSteps = {
        StubStep::kPushBatch, StubStep::kSendRelease, StubStep::kIoCtlFailed};
    EXPECT_EQ(g_stub.steps, kExpectedSteps);
    EXPECT_EQ(g_stub.release_open_info_calls, 0);
    EXPECT_EQ(g_stub.event_completion_calls, 0);
    EXPECT_EQ(g_stub.recycled_batches.size(), 1u);
    EXPECT_EQ(h.open_info().TableEntry.RefCount, 1);
    EXPECT_EQ(h.open_info().TableEntry.ClosePending, FALSE);
    EXPECT_TRUE(h.spy().calls.empty());
  }
}

TEST(DokanEventResultSuite, DokanReleaseOpenInfoOrphanCallbacksAndLifecycle) {
  constexpr ULONG64 kSerial = 707u;
  constexpr ULONG kCreatePid = 5150u;
  constexpr ULONG64 kFcbId = 0x00001234ABCD0009ULL;

  // (a) Immediate orphan release (including UserContext == 0 and IsDirectory):
  // NameSlot is detached and PushFileOpenInfo has already run before Cleanup.
  for (const ULONG64 user_ctx : {ULONG64{0x12345678ULL}, ULONG64{0u}}) {
    SCOPED_TRACE(user_ctx);
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\orphan_dir", user_ctx, kSerial, kCreatePid,
                                 /*is_dir=*/TRUE);
    ASSERT_TRUE(h.valid());
    h.open_info().FcbId = kFcbId;
    ASSERT_EQ(DokanOpenTableTakeForOrphan(&h.instance().OpenTable, h.open_id(),
                                          kSerial),
              &h.open_info().TableEntry);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.DokanOpenInfo = &h.open_info();
    DokanReleaseOpenInfo(&ev);

    EXPECT_EQ(ev.DokanOpenInfo, nullptr);
    ASSERT_EQ(h.spy().calls.size(), 2u);
    for (size_t i = 0; i < 2u; ++i) {
      const auto &rec = h.spy().calls[i];
      EXPECT_EQ(rec.is_cleanup, i == 0u);
      EXPECT_EQ(rec.path, L"\\orphan_dir");
      EXPECT_EQ(rec.struct_size, sizeof(DOKAN_FILE_INFO));
      EXPECT_EQ(rec.flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
      EXPECT_EQ(rec.context, user_ctx);
      EXPECT_EQ(rec.dokan_context, 0u);
      EXPECT_EQ(rec.fcb_id, kFcbId);
      EXPECT_EQ(rec.process_id, kCreatePid);
      EXPECT_EQ(rec.lock_key, 0u);
      EXPECT_EQ(rec.is_directory, TRUE);
      EXPECT_EQ(rec.delete_pending, FALSE);
      EXPECT_EQ(rec.case_sensitive, FALSE);
      EXPECT_EQ(rec.reserved0, 0u);
      EXPECT_EQ(rec.options, &h.options());
      EXPECT_EQ(rec.reserved_ptr, nullptr);
      EXPECT_TRUE(rec.name_slot_detached);
      EXPECT_TRUE(rec.open_info_pushed);
    }
  }

  // (b) Deferred behind an already-admitted Acquire until RefCount reaches 0;
  // fresh DOKAN_FILE_INFO ignores the last in-flight request's fields and
  // zeroes any attached EventResult->Context.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\deferred.bin", 0x44u, kSerial, kCreatePid,
                                 /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.open_info().FcbId = kFcbId + 1u;
    ASSERT_EQ(DokanOpenTableAcquire(&h.instance().OpenTable, h.open_id()),
              &h.open_info().TableEntry);
    ASSERT_EQ(DokanOpenTableTakeForOrphan(&h.instance().OpenTable, h.open_id(),
                                          kSerial),
              &h.open_info().TableEntry);

    DOKAN_IO_EVENT orphan_ev{};
    orphan_ev.DokanInstance = &h.instance();
    orphan_ev.DokanOpenInfo = &h.open_info();
    DokanReleaseOpenInfo(&orphan_ev);
    EXPECT_TRUE(h.spy().calls.empty());
    EXPECT_TRUE(g_stub.pushed_open_infos.empty());
    EXPECT_NE(h.open_info().NameSlot, nullptr);

    EVENT_INFORMATION late_reply{};
    late_reply.Context = 0xDEADu;
    DOKAN_IO_EVENT inflight_ev{};
    inflight_ev.DokanInstance = &h.instance();
    inflight_ev.DokanOpenInfo = &h.open_info();
    inflight_ev.DokanFileInfo.Flags = DOKAN_FILE_INFO_FLAG_NESTED;
    inflight_ev.DokanFileInfo.FcbId = 0xBADu;
    inflight_ev.DokanFileInfo.ProcessId = 9999u;
    inflight_ev.DokanFileInfo.LockKey = 77u;
    inflight_ev.DokanFileInfo.DeletePending = TRUE;
    inflight_ev.DokanFileInfo.CaseSensitive = TRUE;
    inflight_ev.DokanFileInfo.Reserved0 = 0x5Au;
    inflight_ev.DokanFileInfo.ReservedPtr = &late_reply;
    inflight_ev.DokanFileInfo.DokanContext = 0xBADu;
    inflight_ev.EventResult = &late_reply;
    DokanReleaseOpenInfo(&inflight_ev);

    EXPECT_EQ(inflight_ev.DokanOpenInfo, nullptr);
    EXPECT_EQ(late_reply.Context, 0u);
    ASSERT_EQ(h.spy().calls.size(), 2u);
    for (size_t i = 0; i < 2u; ++i) {
      const auto &rec = h.spy().calls[i];
      EXPECT_EQ(rec.is_cleanup, i == 0u);
      EXPECT_EQ(rec.struct_size, sizeof(DOKAN_FILE_INFO));
      EXPECT_EQ(rec.flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
      EXPECT_EQ(rec.fcb_id, kFcbId + 1u);
      EXPECT_EQ(rec.lock_key, 0u);
      EXPECT_EQ(rec.delete_pending, FALSE);
      EXPECT_EQ(rec.case_sensitive, FALSE);
      EXPECT_EQ(rec.reserved0, 0u);
      EXPECT_EQ(rec.reserved_ptr, nullptr);
      EXPECT_EQ(rec.process_id, kCreatePid);
      EXPECT_EQ(rec.dokan_context, 0u);
    }
  }

  // (c) CleanedUp == 1 skips Cleanup and still calls CloseFile.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\already_clean.bin", 0x55u, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.open_info().FcbId = kFcbId + 2u;
    h.open_info().CleanedUp = 1;
    ASSERT_EQ(DokanOpenTableTakeForOrphan(&h.instance().OpenTable, h.open_id(),
                                          kSerial),
              &h.open_info().TableEntry);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.DokanOpenInfo = &h.open_info();
    DokanReleaseOpenInfo(&ev);
    ASSERT_EQ(h.spy().calls.size(), 1u);
    EXPECT_FALSE(h.spy().calls[0].is_cleanup);
    EXPECT_EQ(h.spy().calls[0].struct_size, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(h.spy().calls[0].flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    EXPECT_EQ(h.spy().calls[0].fcb_id, kFcbId + 2u);
    EXPECT_EQ(h.spy().calls[0].process_id, kCreatePid);
  }

  // (d) UnmountedCalled != 0 skips both orphan callbacks while still reclaiming
  // NameSlot and DOKAN_OPEN_INFO.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\after_unmount.bin", 0x66u, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.instance().UnmountedCalled = 1;
    ASSERT_EQ(DokanOpenTableTakeForOrphan(&h.instance().OpenTable, h.open_id(),
                                          kSerial),
              &h.open_info().TableEntry);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.DokanOpenInfo = &h.open_info();
    DokanReleaseOpenInfo(&ev);
    EXPECT_TRUE(h.spy().calls.empty());
    EXPECT_EQ(h.open_info().NameSlot, nullptr);
    ASSERT_EQ(g_stub.pushed_open_infos.size(), 1u);
    EXPECT_EQ(g_stub.pushed_open_infos[0], &h.open_info());
  }

  // (e) UnmountedCalled flipping 0 -> 1 inside Cleanup does not split the
  // Cleanup + CloseFile pair.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\mid_unmount.bin", 0x77u, kSerial,
                                 kCreatePid, /*is_dir=*/FALSE);
    ASSERT_TRUE(h.valid());
    h.spy().flip_unmounted_instance = &h.instance();
    ASSERT_EQ(DokanOpenTableTakeForOrphan(&h.instance().OpenTable, h.open_id(),
                                          kSerial),
              &h.open_info().TableEntry);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.DokanOpenInfo = &h.open_info();
    DokanReleaseOpenInfo(&ev);
    ASSERT_EQ(h.spy().calls.size(), 2u);
    EXPECT_TRUE(h.spy().calls[0].is_cleanup);
    EXPECT_FALSE(h.spy().calls[1].is_cleanup);
    EXPECT_EQ(h.spy().calls[0].flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    EXPECT_EQ(h.spy().calls[1].flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  }

  // (f) Normal IRP_MJ_CLOSE preserves FcbId and normalized IsDirectory with
  // Flags == 0, DokanContext == 0, and CaseSensitive == FALSE.
  {
    ScopedStubState stub_guard;
    ScopedOrphanReleaseHarness h(L"\\normal_dir", 0x88u, kSerial, kCreatePid,
                                 /*is_dir=*/TRUE);
    ASSERT_TRUE(h.valid());
    h.open_info().FcbId = kFcbId + 3u;
    h.open_info().IsDirectory = 7;  // Non-zero BOOL normalizes to 1.
    constexpr ULONG kClosePid = 6262u;
    ASSERT_EQ(DokanOpenTableTakeForClose(&h.instance().OpenTable, h.open_id(),
                                         kClosePid),
              &h.open_info().TableEntry);
    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = &h.instance();
    ev.DokanOpenInfo = &h.open_info();
    ev.DokanFileInfo.Flags = DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED;
    ev.DokanFileInfo.CaseSensitive = TRUE;
    ev.DokanFileInfo.DokanContext = 0xBADu;
    DokanReleaseOpenInfo(&ev);
    ASSERT_EQ(h.spy().calls.size(), 1u);
    const auto &rec = h.spy().calls[0];
    EXPECT_FALSE(rec.is_cleanup);
    EXPECT_EQ(rec.struct_size, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(rec.flags, 0u);
    EXPECT_EQ(rec.context, 0x88u);
    EXPECT_EQ(rec.dokan_context, 0u);
    EXPECT_EQ(rec.fcb_id, kFcbId + 3u);
    EXPECT_EQ(rec.process_id, kClosePid);
    EXPECT_EQ(rec.lock_key, 0u);
    EXPECT_EQ(rec.is_directory, 1u);
    EXPECT_EQ(rec.delete_pending, FALSE);
    EXPECT_EQ(rec.case_sensitive, FALSE);
    EXPECT_EQ(rec.reserved0, 0u);
    EXPECT_EQ(rec.options, &h.options());
    EXPECT_EQ(rec.reserved_ptr, nullptr);
  }
}

struct FileInfoDispatchSpy {
  int cleanup_calls = 0;
  int get_file_info_calls = 0;
  int set_basic_info_calls = 0;
  int set_disp_calls = 0;
  int get_vol_info_calls = 0;
  DWORD file_attributes = FILE_ATTRIBUTE_NORMAL;
  ULONG file_info_flags = 0u;
  ACCESS_MASK effective_access = 0u;
  ULONG get_file_info_buf_struct_size = 0u;
  bool get_file_info_buf_body_zero = false;
  ULONG64 volume_serial = 0x1122334420261231ULL;
  ULONG cleanup_result_struct_size = 0u;
  bool cleanup_result_body_zero = false;
  bool apply_cleanup_result = false;
  DOKAN_MUTATION_RESULT cleanup_result_out{};
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO get_file_info{};
  DOKAN_BASIC_INFORMATION set_basic_info{};
  DOKAN_FILE_INFO set_disp_info{};
  DOKAN_FILE_INFO get_vol_info{};
};

FileInfoDispatchSpy *SpyFromOptions(const DOKAN_FILE_INFO *info) noexcept {
  if (info == nullptr || info->DokanOptions == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<FileInfoDispatchSpy *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
}

VOID DOKAN_CALLBACK SpyDispatchCleanup(LPCWSTR, DOKAN_MUTATION_RESULT *result,
                                       const DOKAN_FILE_INFO *info) {
  if (auto *spy = SpyFromOptions(info); spy != nullptr) {
    ++spy->cleanup_calls;
    spy->cleanup_info = *info;
    if (result != nullptr) {
      spy->cleanup_result_struct_size = result->StructSize;
      const auto *raw = reinterpret_cast<const UCHAR *>(result);
      spy->cleanup_result_body_zero =
          DokanIsZeroByteRange(raw, sizeof(result->StructSize),
                               sizeof(*result)) != FALSE;
      if (spy->apply_cleanup_result) {
        *result = spy->cleanup_result_out;
      }
    }
  }
}

NTSTATUS DOKAN_CALLBACK SpyNestedGetFileInfo(LPCWSTR,
                                             PDOKAN_FILE_INFORMATION buf,
                                             const DOKAN_FILE_INFO *info) {
  if (auto *spy = SpyFromOptions(info); spy != nullptr) {
    ++spy->get_file_info_calls;
    spy->get_file_info = *info;
    spy->get_file_info_buf_struct_size = buf->StructSize;
    const auto *raw = reinterpret_cast<const UCHAR *>(buf);
    spy->get_file_info_buf_body_zero =
        DokanIsZeroByteRange(raw, sizeof(buf->StructSize), sizeof(*buf)) !=
        FALSE;
    buf->Flags = spy->file_info_flags;
    buf->FileAttributes = spy->file_attributes;
    buf->EffectiveAccess = spy->effective_access;
  }
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK SpySetBasicInfo(LPCWSTR,
                                        const DOKAN_BASIC_INFORMATION *basic,
                                        const DOKAN_FILE_INFO *info) {
  if (auto *spy = SpyFromOptions(info); spy != nullptr) {
    ++spy->set_basic_info_calls;
    spy->set_basic_info = *basic;
  }
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK SpyNestedSetDisposition(LPCWSTR, ULONG,
                                                const DOKAN_FILE_INFO *info) {
  if (auto *spy = SpyFromOptions(info); spy != nullptr) {
    ++spy->set_disp_calls;
    spy->set_disp_info = *info;
  }
  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK SpyNestedGetVolumeInfo(
    DOKAN_VOLUME_INFORMATION *vol_info, const DOKAN_FILE_INFO *info) {
  auto *spy = SpyFromOptions(info);
  if (spy != nullptr) {
    ++spy->get_vol_info_calls;
    spy->get_vol_info = *info;
    vol_info->VolumeSerialNumber = spy->volume_serial;
  }
  wcscpy_s(vol_info->VolumeNameBuffer, vol_info->VolumeNameSize, L"SPY");
  vol_info->MaximumComponentLength = 255u;
  vol_info->FileSystemFlags = FILE_UNICODE_ON_DISK;
  wcscpy_s(vol_info->FileSystemNameBuffer, vol_info->FileSystemNameSize,
           L"NTFS");
  return STATUS_SUCCESS;
}

TEST(DokanEventResultSuite, DispatchCleanupMapsWireFlagsAndDeletePending) {
  struct CleanupCase {
    const char *label;
    ULONG wire_flags;
    ULONG file_flags;
    ULONG expected_flags;
    UCHAR expected_delete_pending;
  };
  const CleanupCase kCases[] = {
      {"none", 0u, 0u, 0u, 0u},
      {"handle_delete_on_close", DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE, 0u,
       DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE, 0u},
      {"open_cancelled", DOKAN_CLEANUP_FLAG_OPEN_CANCELLED, 0u,
       DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, 0u},
      {"both_flags",
       DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE |
           DOKAN_CLEANUP_FLAG_OPEN_CANCELLED,
       0u,
       DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE |
           DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED,
       0u},
      {"open_cancelled_with_delete_pending", DOKAN_CLEANUP_FLAG_OPEN_CANCELLED,
       DOKAN_DELETE_ON_CLOSE, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, 1u},
      {"unknown_wire_bits_ignored", (1u << 31) | (1u << 2) | (1u << 3), 0u, 0u,
       0u},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.label);
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\cleanup.bin");
    FileInfoDispatchSpy spy;
    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&spy));
    harness.instance().DokanOptions = &options;
    harness.ops().Cleanup = SpyDispatchCleanup;
    harness.open_info().CleanedUp = 0;

    EVENT_CONTEXT ctx{};
    ctx.HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    ctx.Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    ctx.MajorFunction = IRP_MJ_CLEANUP;
    ctx.SerialNumber = 51u;
    ctx.ProcessId = 3133u;
    ctx.FileFlags = tc.file_flags;
    ctx.Operation.Cleanup.Flags = tc.wire_flags;

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = &ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.DokanContext =
        static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&ev));
    ev.DokanFileInfo.Context = 0x55AAULL;
    ev.DokanFileInfo.FcbId = 0x123456789ABCDEF0ULL;
    ev.DokanFileInfo.ProcessId = ctx.ProcessId;
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchCleanup(&ev);

    EXPECT_EQ(spy.cleanup_calls, 1);
    EXPECT_EQ(harness.open_info().CleanedUp, 1);
    EXPECT_EQ(spy.cleanup_info.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(spy.cleanup_info.Flags, tc.expected_flags);
    EXPECT_EQ(spy.cleanup_info.DeletePending, tc.expected_delete_pending);
    EXPECT_EQ(spy.cleanup_info.Context, 0x55AAULL);
    EXPECT_EQ(spy.cleanup_info.FcbId, 0x123456789ABCDEF0ULL);
    EXPECT_EQ(spy.cleanup_info.DokanContext,
              static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&ev)));
    EXPECT_EQ(spy.cleanup_info.LockKey, 0u);
    EXPECT_EQ(spy.cleanup_info.Reserved0, 0u);
    EXPECT_EQ(spy.cleanup_info.ReservedPtr, nullptr);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    EXPECT_EQ(g_stub.completed_status, STATUS_SUCCESS);
  }
}

TEST(DokanEventResultSuite, NestedVolumeAndSetFileCallbacksIsolateFileInfo) {
  // (a) Lazy DokanGetCachedVolumeSerialNumber builds a fresh NESTED descriptor
  // with Context == 0 and FcbId == 0 without mutating IoEvent->DokanFileInfo.
  {
    FileInfoDispatchSpy spy;
    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&spy));
    DOKAN_OPERATIONS ops{};
    ops.GetVolumeInformation = SpyNestedGetVolumeInfo;
    // Heap-allocate so CachedVolumeSerialNumber is 8-byte aligned on Win32 x86
    // (required by Interlocked*64) without relying on 4-byte x86 stack frames.
    auto instance = std::make_unique<DOKAN_INSTANCE>();
    ASSERT_EQ(
        reinterpret_cast<uintptr_t>(&instance->CachedVolumeSerialNumber) % 8u,
        0u);
    instance->DokanOptions = &options;
    instance->DokanOperations = &ops;

    DOKAN_IO_EVENT ev{};
    ev.DokanInstance = instance.get();
    const ULONG64 expected_dokan_ctx =
        static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&ev));
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.Context = 0xCAFEULL;
    ev.DokanFileInfo.DokanContext = expected_dokan_ctx;
    ev.DokanFileInfo.FcbId = 0x7777ULL;
    ev.DokanFileInfo.ProcessId = 4242u;
    ev.DokanFileInfo.LockKey = 9u;
    ev.DokanFileInfo.IsDirectory = 1u;
    ev.DokanFileInfo.DeletePending = 1u;
    ev.DokanFileInfo.PagingIo = 1u;
    ev.DokanFileInfo.SynchronousIo = 1u;
    ev.DokanFileInfo.Nocache = 1u;
    ev.DokanFileInfo.WriteToEndOfFile = 1u;
    ev.DokanFileInfo.CaseSensitive = 1u;
    ev.DokanFileInfo.Reserved0 = 0x5Au;
    ev.DokanFileInfo.DokanOptions = &options;
    ev.DokanFileInfo.ReservedPtr = &options;

    ULONG64 serial = 0ULL;
    ASSERT_EQ(DokanGetCachedVolumeSerialNumber(&ev, &serial), STATUS_SUCCESS);
    EXPECT_EQ(serial, 0x1122334420261231ULL);
    ASSERT_EQ(spy.get_vol_info_calls, 1);
    EXPECT_EQ(spy.get_vol_info.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(spy.get_vol_info.Flags, DOKAN_FILE_INFO_FLAG_NESTED);
    EXPECT_EQ(spy.get_vol_info.Context, 0u);
    EXPECT_EQ(spy.get_vol_info.DokanContext, expected_dokan_ctx);
    EXPECT_EQ(spy.get_vol_info.FcbId, 0u);
    EXPECT_EQ(spy.get_vol_info.ProcessId, 4242u);
    EXPECT_EQ(spy.get_vol_info.LockKey, 0u);
    EXPECT_EQ(spy.get_vol_info.IsDirectory, 0u);
    EXPECT_EQ(spy.get_vol_info.DeletePending, 0u);
    EXPECT_EQ(spy.get_vol_info.PagingIo, 0u);
    EXPECT_EQ(spy.get_vol_info.SynchronousIo, 0u);
    EXPECT_EQ(spy.get_vol_info.Nocache, 0u);
    EXPECT_EQ(spy.get_vol_info.WriteToEndOfFile, 0u);
    EXPECT_EQ(spy.get_vol_info.CaseSensitive, 0u);
    EXPECT_EQ(spy.get_vol_info.Reserved0, 0u);
    EXPECT_EQ(spy.get_vol_info.DokanOptions, &options);
    EXPECT_EQ(spy.get_vol_info.ReservedPtr, nullptr);
    EXPECT_EQ(ev.DokanFileInfo.Flags, 0u);
    EXPECT_EQ(ev.DokanFileInfo.Context, 0xCAFEULL);
    EXPECT_EQ(ev.DokanFileInfo.FcbId, 0x7777ULL);

    ULONG64 cached_serial = 0ULL;
    EXPECT_EQ(DokanGetCachedVolumeSerialNumber(&ev, &cached_serial),
              STATUS_SUCCESS);
    EXPECT_EQ(cached_serial, 0x1122334420261231ULL);
    EXPECT_EQ(spy.get_vol_info_calls, 1);
  }

  // (b) DispatchSetInformation's read-only check passes a NESTED copy (keeping
  // Context and FcbId) without leaking NESTED into SetFileDisposition, and
  // FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE skips the nested query.
  auto run_disp = [](ULONG info_class, const void *payload, ULONG payload_len,
                     DWORD attrs, FileInfoDispatchSpy *spy_out,
                     NTSTATUS *status_out) {
    constexpr ULONG kHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    const ULONG total = (kHdr + payload_len + 7u) & ~7u;
    std::vector<uint64_t> words(total / sizeof(uint64_t), 0u);
    auto *raw = reinterpret_cast<uint8_t *>(words.data());
    auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);
    ctx->HeaderSize = static_cast<USHORT>(kHdr);
    ctx->Length = total;
    ctx->MajorFunction = IRP_MJ_SET_INFORMATION;
    ctx->SerialNumber = 77u;
    ctx->ProcessId = 1234u;
    ctx->Operation.SetFile.FileInformationClass = info_class;
    ctx->Operation.SetFile.BufferOffset = kHdr;
    ctx->Operation.SetFile.BufferLength = payload_len;
    std::memcpy(raw + kHdr, payload, payload_len);

    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\disp.bin");
    spy_out->file_attributes = attrs;
    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(spy_out));
    harness.instance().DokanOptions = &options;
    harness.ops().GetFileInformation = SpyNestedGetFileInfo;
    harness.ops().SetFileDisposition = SpyNestedSetDisposition;

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.Context = 0xBEEFULL;
    ev.DokanFileInfo.FcbId = 0x8888ULL;
    ev.DokanFileInfo.ProcessId = 1234u;
    ev.DokanFileInfo.DokanContext =
        static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&ev));
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchSetInformation(&ev);
    *status_out = g_stub.completed_status;
  };

  {
    FILE_DISPOSITION_INFORMATION disp{};
    disp.DeleteFile = TRUE;
    FileInfoDispatchSpy spy;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    run_disp(static_cast<ULONG>(FileDispositionInformation), &disp,
             sizeof(disp), FILE_ATTRIBUTE_NORMAL, &spy, &status);
    EXPECT_EQ(status, STATUS_SUCCESS);
    ASSERT_EQ(spy.get_file_info_calls, 1);
    EXPECT_EQ(spy.get_file_info_buf_struct_size, 80u);
    EXPECT_TRUE(spy.get_file_info_buf_body_zero);
    EXPECT_EQ(spy.get_file_info.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(spy.get_file_info.Flags, DOKAN_FILE_INFO_FLAG_NESTED);
    EXPECT_EQ(spy.get_file_info.Context, 0xBEEFULL);
    EXPECT_EQ(spy.get_file_info.FcbId, 0x8888ULL);
    EXPECT_EQ(spy.get_file_info.DeletePending, 0u);
    EXPECT_EQ(spy.get_file_info.Reserved0, 0u);
    EXPECT_EQ(spy.get_file_info.ReservedPtr, nullptr);
    ASSERT_EQ(spy.set_disp_calls, 1);
    EXPECT_EQ(spy.set_disp_info.Flags, 0u);
    EXPECT_EQ(spy.set_disp_info.DeletePending, TRUE);
    EXPECT_EQ(spy.set_disp_info.Context, 0xBEEFULL);
    EXPECT_EQ(spy.set_disp_info.FcbId, 0x8888ULL);
  }
  {
    FILE_DISPOSITION_INFORMATION disp{};
    disp.DeleteFile = TRUE;
    FileInfoDispatchSpy spy;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    run_disp(static_cast<ULONG>(FileDispositionInformation), &disp,
             sizeof(disp), FILE_ATTRIBUTE_READONLY, &spy, &status);
    EXPECT_EQ(status, STATUS_CANNOT_DELETE);
    EXPECT_EQ(spy.get_file_info_calls, 1);
    EXPECT_EQ(spy.get_file_info.Flags, DOKAN_FILE_INFO_FLAG_NESTED);
    EXPECT_EQ(spy.set_disp_calls, 0);
  }
  {
    FILE_DISPOSITION_INFORMATION_EX disp_ex{};
    disp_ex.Flags =
        FILE_DISPOSITION_DELETE | FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE;
    FileInfoDispatchSpy spy;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    run_disp(static_cast<ULONG>(FileDispositionInformationEx), &disp_ex,
             sizeof(disp_ex), FILE_ATTRIBUTE_READONLY, &spy, &status);
    EXPECT_EQ(status, STATUS_SUCCESS);
    EXPECT_EQ(spy.get_file_info_calls, 0);
    ASSERT_EQ(spy.set_disp_calls, 1);
    EXPECT_EQ(spy.set_disp_info.Flags, 0u);
    EXPECT_EQ(spy.set_disp_info.DeletePending, TRUE);
  }
  // Nested GetFileInformation enforces DOKAN_FILE_INFORMATION.Flags and
  // EffectiveAccess invariants on STATUS_SUCCESS before SetFileDisposition.
  {
    FILE_DISPOSITION_INFORMATION disp{};
    disp.DeleteFile = TRUE;
    FileInfoDispatchSpy spy;
    spy.file_info_flags = DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS;
    spy.effective_access = 0u;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    run_disp(static_cast<ULONG>(FileDispositionInformation), &disp,
             sizeof(disp), FILE_ATTRIBUTE_NORMAL, &spy, &status);
    EXPECT_EQ(status, STATUS_SUCCESS);
    EXPECT_EQ(spy.get_file_info_buf_struct_size, 80u);
    EXPECT_EQ(spy.set_disp_calls, 1);
  }
  for (const auto &[flags, access] :
       std::array<std::pair<ULONG, ACCESS_MASK>, 3>{{
           {0u, FILE_READ_DATA},
           {1u << 1, 0u},
           {DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS | (1u << 31), 0u},
       }}) {
    SCOPED_TRACE(flags);
    FILE_DISPOSITION_INFORMATION disp{};
    disp.DeleteFile = TRUE;
    FileInfoDispatchSpy spy;
    spy.file_info_flags = flags;
    spy.effective_access = access;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    run_disp(static_cast<ULONG>(FileDispositionInformation), &disp,
             sizeof(disp), FILE_ATTRIBUTE_NORMAL, &spy, &status);
    EXPECT_EQ(status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(spy.get_file_info_calls, 1);
    EXPECT_EQ(spy.set_disp_calls, 0);
  }
}

TEST(DokanEventResultSuite,
     MetadataValidationHelpersAndSetBasicInfoFieldMapping) {
  const UCHAR kBuf[8] = {0xFFu, 0u, 0u, 0u, 0u, 0x01u, 0u, 0u};
  EXPECT_NE(DokanIsZeroByteRange(kBuf, 4u, 4u), FALSE);
  EXPECT_NE(DokanIsZeroByteRange(kBuf, 6u, 4u), FALSE);
  EXPECT_NE(DokanIsZeroByteRange(kBuf, 1u, 5u), FALSE);
  EXPECT_EQ(DokanIsZeroByteRange(kBuf, 0u, 5u), FALSE);
  EXPECT_EQ(DokanIsZeroByteRange(kBuf, 1u, 6u), FALSE);
  EXPECT_NE(DokanIsZeroByteRange(kBuf, 6u, 8u), FALSE);

  EXPECT_EQ(DokanValidateFileInformation(nullptr), FALSE);
  DOKAN_FILE_INFORMATION fi{};
  fi.StructSize = sizeof(fi);
  EXPECT_NE(DokanValidateFileInformation(&fi), FALSE);
  fi.EffectiveAccess = FILE_READ_ATTRIBUTES;
  EXPECT_EQ(DokanValidateFileInformation(&fi), FALSE);
  fi.Flags = DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS;
  EXPECT_NE(DokanValidateFileInformation(&fi), FALSE);
  fi.EffectiveAccess = 0u;
  EXPECT_NE(DokanValidateFileInformation(&fi), FALSE);
  fi.Flags = 1u << 1;
  EXPECT_EQ(DokanValidateFileInformation(&fi), FALSE);
  fi.Flags = DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS | (1u << 31);
  EXPECT_EQ(DokanValidateFileInformation(&fi), FALSE);

  auto run_basic = [](const FILE_BASIC_INFORMATION &in,
                      FileInfoDispatchSpy *spy_out) -> NTSTATUS {
    constexpr ULONG kHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    constexpr ULONG kPayloadLen =
        static_cast<ULONG>(sizeof(FILE_BASIC_INFORMATION));
    constexpr ULONG kTotal = (kHdr + kPayloadLen + 7u) & ~7u;
    std::vector<uint64_t> words(kTotal / sizeof(uint64_t), 0u);
    auto *raw = reinterpret_cast<uint8_t *>(words.data());
    auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);
    ctx->HeaderSize = static_cast<USHORT>(kHdr);
    ctx->Length = kTotal;
    ctx->MajorFunction = IRP_MJ_SET_INFORMATION;
    ctx->SerialNumber = 88u;
    ctx->ProcessId = 555u;
    ctx->Operation.SetFile.FileInformationClass =
        static_cast<ULONG>(FileBasicInformation);
    ctx->Operation.SetFile.BufferOffset = kHdr;
    ctx->Operation.SetFile.BufferLength = kPayloadLen;
    std::memcpy(raw + kHdr, &in, sizeof(in));

    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\basic.bin");
    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(spy_out));
    harness.instance().DokanOptions = &options;
    harness.ops().SetFileBasicInformation = SpySetBasicInfo;

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.DokanContext =
        static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&ev));
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchSetInformation(&ev);
    return g_stub.completed_status;
  };

  // Poison FILE_BASIC_INFORMATION's 4-byte trailing pad to confirm
  // DokanSetBasicInformation copies field by field rather than via memcpy.
  FILE_BASIC_INFORMATION in{};
  std::memset(&in, 0xCC, sizeof(in));
  in.CreationTime.QuadPart = 0x01D9000100020003LL;
  in.LastAccessTime.QuadPart = 0x01D9000400050006LL;
  in.LastWriteTime.QuadPart = 0x01D9000700080009LL;
  in.ChangeTime.QuadPart = 0x01D9000A000B000CLL;
  in.FileAttributes = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN;

  FileInfoDispatchSpy spy;
  EXPECT_EQ(run_basic(in, &spy), STATUS_SUCCESS);
  ASSERT_EQ(spy.set_basic_info_calls, 1);
  EXPECT_EQ(spy.set_basic_info.StructSize, 40u);
  EXPECT_EQ(spy.set_basic_info.FileAttributes,
            static_cast<ULONG>(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN));
  EXPECT_EQ(spy.set_basic_info.CreationTime.QuadPart, 0x01D9000100020003LL);
  EXPECT_EQ(spy.set_basic_info.LastAccessTime.QuadPart, 0x01D9000400050006LL);
  EXPECT_EQ(spy.set_basic_info.LastWriteTime.QuadPart, 0x01D9000700080009LL);
  EXPECT_EQ(spy.set_basic_info.ChangeTime.QuadPart, 0x01D9000A000B000CLL);

  FILE_BASIC_INFORMATION sentinels{};
  sentinels.CreationTime.QuadPart = -1;
  sentinels.LastAccessTime.QuadPart = -2;
  sentinels.LastWriteTime.QuadPart = 0;
  sentinels.ChangeTime.QuadPart = -1;
  sentinels.FileAttributes = 0u;
  FileInfoDispatchSpy sentinel_spy;
  EXPECT_EQ(run_basic(sentinels, &sentinel_spy), STATUS_SUCCESS);
  ASSERT_EQ(sentinel_spy.set_basic_info_calls, 1);
  EXPECT_EQ(sentinel_spy.set_basic_info.StructSize, 40u);
  EXPECT_EQ(sentinel_spy.set_basic_info.FileAttributes, 0u);
  EXPECT_EQ(sentinel_spy.set_basic_info.CreationTime.QuadPart, -1);
  EXPECT_EQ(sentinel_spy.set_basic_info.LastAccessTime.QuadPart, -2);
  EXPECT_EQ(sentinel_spy.set_basic_info.LastWriteTime.QuadPart, 0);
  EXPECT_EQ(sentinel_spy.set_basic_info.ChangeTime.QuadPart, -1);
}

// ---------------------------------------------------------------------------
// Live-driver FSCTL_EVENT_PROCESS_N_PULL reply-batch ordering and logging tests
// ---------------------------------------------------------------------------

constexpr size_t kBatchReplyHeaderBytes = offsetof(EVENT_INFORMATION, Buffer);
constexpr size_t kBatchFileAllHeaderBytes =
    offsetof(fstest::nt::FileAllInfo, name_information) +
    offsetof(fstest::nt::FileNameInfo, file_name);
static_assert(kBatchFileAllHeaderBytes == 100u);
static_assert(sizeof(fstest::nt::FileStandardInfo) == 24u);
static_assert(sizeof(fstest::nt::FileNetworkOpenInfo) == 56u);
static_assert((sizeof(EVENT_INFORMATION) & 7u) == 0u);

constexpr LONGLONG kBatchInitialFileSize = 4096;
constexpr ULONG kBatchCoveredWriteLength = 2048u;
constexpr ULONG kBatchWriteLength = 4096u;
constexpr LONGLONG kBatchWriteOffset = 4096;
constexpr LONGLONG kBatchExtendedFileSize =
    kBatchWriteOffset + static_cast<LONGLONG>(kBatchWriteLength);
constexpr LONGLONG kBatchLargeFileSize = 16384;
constexpr ULONG kBatchAllInfoQueryBytes = 512u;
constexpr wchar_t kBatchReadyProbeName[] = L"batch_ready_probe.bin";
constexpr wchar_t kBatchReadyProbePath[] = L"\\batch_ready_probe.bin";
constexpr wchar_t kBatchPeerName[] = L"batch_peer.bin";
constexpr wchar_t kBatchPeerPath[] = L"\\batch_peer.bin";
constexpr wchar_t kBatchUnmountLogMsg[] =
    L"Unmounting to avoid hanging requests due to incorrect usage.";

constexpr ULONG64 kBatchRootCtx = 1u;
constexpr ULONG64 kBatchOtherCtx = 2u;
constexpr ULONG64 kBatchTargetCtx = 3u;
constexpr ULONG64 kBatchQueryCtx = 4u;
constexpr ULONG64 kBatchMapCtx = 5u;
constexpr ULONG64 kBatchPeerCtx = 6u;
constexpr ULONG64 kBatchMultiCtxBase = 100u;
constexpr ULONG64 kBatchMultiQueryCtxBase = 200u;
constexpr size_t kBatchMultiMax = 32u;

constexpr ULONG kBatchFileBasicClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileBasicInformation);
constexpr ULONG kBatchFileStandardClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileStandardInformation);
constexpr ULONG kBatchFileAllClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileAllInformation);
constexpr ULONG kBatchFileEndOfFileClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileEndOfFileInformation);
constexpr ULONG kBatchFileNetworkOpenClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileNetworkOpenInformation);
constexpr ULONG kBatchFileAttrTagClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileAttributeTagInformation);
constexpr ULONG kBatchFsAttrClass =
    static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);

// Appends a single EVENT_INFORMATION frame to `out`, writing any inline payload
// through a byte offset from the backing vector (never via
// EVENT_INFORMATION::Buffer[8]) so payloads > 8 bytes stay within bounds.
void AppendReplyBatchFrame(std::vector<uint8_t> *out,
                           const EVENT_INFORMATION &header, const void *payload,
                           ULONG payload_bytes, bool pad_to_8) {
  const size_t raw_size =
      (std::max)(kBatchReplyHeaderBytes + static_cast<size_t>(payload_bytes),
                 sizeof(EVENT_INFORMATION));
  const size_t stored_size =
      pad_to_8 ? ((raw_size + 7u) & ~size_t{7u}) : raw_size;
  const size_t start = out->size();
  out->resize(start + stored_size, 0u);

  EVENT_INFORMATION copy = header;
  copy.Length = static_cast<ULONG>(raw_size);
  std::memcpy(out->data() + start, &copy, kBatchReplyHeaderBytes);
  if (payload != nullptr && payload_bytes > 0u) {
    std::memcpy(out->data() + start + kBatchReplyHeaderBytes, payload,
                payload_bytes);
  }
}

std::vector<uint8_t> MakeStatusReplyFrame(ULONG64 serial, ULONG64 context,
                                          NTSTATUS status, ULONG flags = 0u) {
  EVENT_INFORMATION hdr{};
  hdr.Flags = flags;
  hdr.SerialNumber = serial;
  hdr.Context = context;
  hdr.Status = status;
  std::vector<uint8_t> frame;
  AppendReplyBatchFrame(&frame, hdr, nullptr, 0u, /*pad_to_8=*/false);
  return frame;
}

std::vector<uint8_t> MakeFixedQueryReplyFrame(const EVENT_CONTEXT &ev,
                                              const void *payload,
                                              ULONG payload_bytes) {
  if (ev.Operation.File.BufferLength < payload_bytes) {
    return MakeStatusReplyFrame(ev.SerialNumber, 0u,
                                STATUS_INFO_LENGTH_MISMATCH);
  }
  EVENT_INFORMATION hdr{};
  hdr.SerialNumber = ev.SerialNumber;
  hdr.Status = STATUS_SUCCESS;
  hdr.BufferLength = payload_bytes;
  std::vector<uint8_t> frame;
  AppendReplyBatchFrame(&frame, hdr, payload, payload_bytes,
                        /*pad_to_8=*/false);
  return frame;
}

void AppendStdInfoReplyFrame(std::vector<uint8_t> *out, ULONG64 serial,
                             LONGLONG end_of_file, bool pad_to_8) {
  fstest::nt::FileStandardInfo info{};
  info.allocation_size.QuadPart = end_of_file;
  info.end_of_file.QuadPart = end_of_file;
  info.number_of_links = 1u;
  info.delete_pending = FALSE;
  info.directory = FALSE;

  EVENT_INFORMATION hdr{};
  hdr.SerialNumber = serial;
  hdr.Status = STATUS_SUCCESS;
  hdr.BufferLength = static_cast<ULONG>(sizeof(info));
  AppendReplyBatchFrame(out, hdr, &info, static_cast<ULONG>(sizeof(info)),
                        pad_to_8);
}

void AppendNetworkOpenInfoReplyFrame(std::vector<uint8_t> *out, ULONG64 serial,
                                     LONGLONG end_of_file, bool pad_to_8) {
  fstest::nt::FileNetworkOpenInfo info{};
  info.allocation_size.QuadPart = end_of_file;
  info.end_of_file.QuadPart = end_of_file;
  info.file_attributes = FILE_ATTRIBUTE_NORMAL;

  EVENT_INFORMATION hdr{};
  hdr.SerialNumber = serial;
  hdr.Status = STATUS_SUCCESS;
  hdr.BufferLength = static_cast<ULONG>(sizeof(info));
  AppendReplyBatchFrame(out, hdr, &info, static_cast<ULONG>(sizeof(info)),
                        pad_to_8);
}

void AppendFileAllSizeReplyFrame(std::vector<uint8_t> *out, ULONG64 serial,
                                 LONGLONG end_of_file, bool pad_to_8,
                                 NTSTATUS status = STATUS_SUCCESS) {
  fstest::nt::FileAllInfo info{};
  info.basic_information.file_attributes = FILE_ATTRIBUTE_NORMAL;
  info.standard_information.allocation_size.QuadPart = end_of_file;
  info.standard_information.end_of_file.QuadPart = end_of_file;
  info.standard_information.number_of_links = 1u;

  EVENT_INFORMATION hdr{};
  hdr.SerialNumber = serial;
  hdr.Status = status;
  hdr.BufferLength = static_cast<ULONG>(kBatchFileAllHeaderBytes);
  AppendReplyBatchFrame(out, hdr, &info,
                        static_cast<ULONG>(kBatchFileAllHeaderBytes), pad_to_8);
}

void AppendSizeQueryReplyFrame(std::vector<uint8_t> *out,
                               fstest::nt::FileInfoClass info_class,
                               ULONG64 serial, LONGLONG end_of_file,
                               bool pad_to_8) {
  if (info_class == fstest::nt::FileInfoClass::FileNetworkOpenInformation) {
    AppendNetworkOpenInfoReplyFrame(out, serial, end_of_file, pad_to_8);
    return;
  }
  if (info_class == fstest::nt::FileInfoClass::FileAllInformation) {
    AppendFileAllSizeReplyFrame(out, serial, end_of_file, pad_to_8);
    return;
  }
  AppendStdInfoReplyFrame(out, serial, end_of_file, pad_to_8);
}

size_t CountSuccessfulCreateReplies(const std::vector<uint8_t> &bytes) {
  constexpr uint32_t kMinHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
  size_t off = 0u;
  size_t count = 0u;
  while (off < bytes.size()) {
    const size_t rem = bytes.size() - off;
    if (rem < kMinHdr) {
      return 0u;
    }
    EVENT_INFORMATION hdr{};
    std::memcpy(&hdr, bytes.data() + off, kMinHdr);
    uint32_t advance = 0u;
    if (!DokanCoreValidateReplyFrame(hdr.Length, kMinHdr,
                                     static_cast<uint32_t>(rem), &advance)) {
      return 0u;
    }
    if ((hdr.Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u && hdr.Status >= 0) {
      ++count;
    }
    off += advance;
  }
  return count;
}

FsctlOutcome SendReplyBatchBuffer(HANDLE disk,
                                  const std::vector<uint8_t> &bytes,
                                  DWORD timeout_ms) {
  const size_t create_success = CountSuccessfulCreateReplies(bytes);
  if (create_success == 0u) {
    return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, bytes.data(),
                            static_cast<ULONG>(bytes.size()), nullptr, 0u,
                            timeout_ms);
  }
  std::vector<uint8_t> copy = bytes;
  ULONG flags0 = 0u;
  std::memcpy(&flags0, copy.data() + offsetof(EVENT_INFORMATION, Flags),
              sizeof(flags0));
  size_t out_len = create_success * DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  if ((flags0 & DOKAN_EVENT_INFO_NONBLOCKING) == 0u) {
    flags0 |= DOKAN_EVENT_INFO_NO_PULL;
    std::memcpy(copy.data() + offsetof(EVENT_INFORMATION, Flags), &flags0,
                sizeof(flags0));
  } else {
    out_len = (std::max)(out_len, static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE));
  }
  std::vector<uint8_t> orphan_out(out_len, 0u);
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, copy.data(),
                          static_cast<ULONG>(copy.size()), orphan_out.data(),
                          static_cast<ULONG>(orphan_out.size()), timeout_ms);
}

FsctlOutcome ArmReplyBatchSession(HANDLE disk, DWORD timeout_ms) {
  EVENT_INFORMATION probe{};
  probe.Length = static_cast<ULONG>(sizeof(probe));
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                          static_cast<ULONG>(sizeof(probe)), nullptr, 0u,
                          timeout_ms);
}

fstest::core::NtResult<fstest::core::UniqueHandle> OpenRawDiskControlHandle(
    std::wstring_view kernel_device_name) {
  return OpenNtObject(KernelDeviceToNtPath(kernel_device_name),
                      FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                      /*create_options=*/0u);
}

bool ExtractBatchCreatePath(const uint8_t *frame, size_t frame_len,
                            const EVENT_CONTEXT &ev, std::wstring *name_out) {
  const size_t hdr_size = ev.HeaderSize;
  const ULONG name_off = ev.Operation.Create.FileNameOffset;
  const ULONG name_len = ev.Operation.Create.FileNameLength;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > frame_len ||
      (name_len % sizeof(wchar_t)) != 0u) {
    return false;
  }
  if (name_len == 0u) {
    if (name_off != 0u) {
      return false;
    }
    name_out->clear();
    return true;
  }
  if (name_off < hdr_size || name_off > frame_len ||
      name_len > frame_len - name_off) {
    return false;
  }
  name_out->assign(name_len / sizeof(wchar_t), L'\0');
  std::memcpy(name_out->data(), frame + name_off, name_len);
  return true;
}

struct HeldBatchEvent {
  ULONG64 serial = 0u;
  ULONG64 context = 0u;
  bool is_create = false;
};

enum class HoldFirstKind {
  kNone,
  kTargetCreate,
  kWrite,
  kAllInfo,
};

struct ReplyBatchPumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  fstest::core::UniqueHandle dispatch_ready;
  fstest::core::UniqueHandle first_held;
  fstest::core::UniqueHandle std_info_held;
  fstest::core::UniqueHandle query2_held;
  fstest::core::UniqueHandle query3_held;
  fstest::core::UniqueHandle set_eof_held;
  fstest::core::UniqueHandle covered_write_held;
  DWORD self_pid = 0u;
  DWORD timeout_ms = 0u;
  std::wstring target_path;

  std::atomic<bool> stop{false};
  std::atomic<bool> expect_unmount{false};
  std::atomic<bool> auto_ack_target_writes{false};
  std::atomic<bool> suppress_target_std_info{false};
  std::atomic<bool> last_timed_out{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};

  std::mutex mu;
  ULONG64 next_target_ctx = kBatchTargetCtx;
  LONGLONG target_std_info_eof = kBatchInitialFileSize;
  LONGLONG map_std_info_eof = kBatchInitialFileSize;
  HoldFirstKind hold_first = HoldFirstKind::kNone;
  ULONG64 hold_write_ctx = kBatchTargetCtx;
  bool hold_std_info = false;
  ULONG hold_query2_class = 0u;
  ULONG64 hold_query3_ctx = 0u;
  bool hold_set_eof = false;
  bool hold_covered_write = false;
  std::optional<HeldBatchEvent> held_first_ev;
  std::optional<HeldBatchEvent> held_std_info_ev;
  std::optional<HeldBatchEvent> held_query2_ev;
  std::optional<HeldBatchEvent> held_query3_ev;
  std::optional<HeldBatchEvent> held_set_eof_ev;
  std::optional<HeldBatchEvent> held_covered_write_ev;

  bool Init(fstest::core::UniqueHandle pump_disk, std::wstring target,
            DWORD timeout) {
    disk = std::move(pump_disk);
    target_path = std::move(target);
    self_pid = ::GetCurrentProcessId();
    timeout_ms = timeout;
    pump_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    dispatch_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    first_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    std_info_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    query2_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    query3_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    set_eof_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    covered_write_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return disk.valid() && pump_ready.valid() && dispatch_ready.valid() &&
           first_held.valid() && std_info_held.valid() && query2_held.valid() &&
           query3_held.valid() && set_eof_held.valid() &&
           covered_write_held.valid();
  }
};

void RecordReplyBatchPumpFailure(ReplyBatchPumpState *st,
                                 const FsctlOutcome &res) {
  if (res.timed_out) {
    st->last_timed_out.store(true, std::memory_order_release);
    return;
  }
  if (st->stop.load(std::memory_order_acquire)) {
    return;
  }
  if (st->expect_unmount.load(std::memory_order_acquire) &&
      (res.status == STATUS_NO_SUCH_DEVICE || res.status == STATUS_CANCELLED)) {
    return;
  }
  st->last_status.store(res.status, std::memory_order_release);
}

bool TryHoldFirstEvent(ReplyBatchPumpState *st, HoldFirstKind expected,
                       ULONG64 serial, ULONG64 context) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (st->hold_first != expected) {
      return false;
    }
    st->hold_first = HoldFirstKind::kNone;
    st->held_first_ev = HeldBatchEvent{
        serial, context, expected == HoldFirstKind::kTargetCreate};
  }
  ::SetEvent(st->first_held.get());
  return true;
}

bool TryParseBatchMultiIndex(std::wstring_view name, size_t *idx_out) {
  constexpr std::wstring_view kPrefix = L"\\batch_multi_";
  constexpr std::wstring_view kSuffix = L".bin";
  if (name.size() <= kPrefix.size() + kSuffix.size() ||
      !fstest::core::EqualsIgnoreCase(name.substr(0u, kPrefix.size()),
                                      kPrefix) ||
      !fstest::core::EqualsIgnoreCase(name.substr(name.size() - kSuffix.size()),
                                      kSuffix)) {
    return false;
  }
  const std::wstring_view digits = name.substr(
      kPrefix.size(), name.size() - kPrefix.size() - kSuffix.size());
  size_t val = 0u;
  for (const wchar_t ch : digits) {
    if (ch < L'0' || ch > L'9') {
      return false;
    }
    val = val * 10u + static_cast<size_t>(ch - L'0');
    if (val >= kBatchMultiMax) {
      return false;
    }
  }
  *idx_out = val;
  return true;
}

bool HandleReplyBatchCreate(ReplyBatchPumpState *st, const uint8_t *frame,
                            size_t frame_len, const EVENT_CONTEXT &ev,
                            std::vector<uint8_t> *reply_out) {
  ::SetEvent(st->dispatch_ready.get());
  std::wstring name;
  if (!ExtractBatchCreatePath(frame, frame_len, ev, &name)) {
    *reply_out =
        MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_INVALID_PARAMETER,
                             DOKAN_EVENT_INFO_CREATE_REPLY);
    return true;
  }
  const bool is_root = name.empty() || name == L"\\";
  const bool is_probe =
      fstest::core::EqualsIgnoreCase(name, kBatchReadyProbePath);
  const bool is_target = fstest::core::EqualsIgnoreCase(name, st->target_path);
  const bool is_peer = fstest::core::EqualsIgnoreCase(name, kBatchPeerPath);
  size_t multi_idx = 0u;
  const bool is_multi = TryParseBatchMultiIndex(name, &multi_idx);
  if (!is_root && !is_probe && !is_target && !is_peer && !is_multi) {
    *reply_out =
        MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_OBJECT_NAME_NOT_FOUND,
                             DOKAN_EVENT_INFO_CREATE_REPLY);
    return true;
  }
  if ((is_target || is_peer || is_multi) && ev.ProcessId != st->self_pid) {
    // Reject external-PID opens of tracked files so a background
    // IRP_MJ_CLEANUP cannot block the single-threaded pump on
    // Fcb->MainResource RW or leave a cached DataSectionObject behind.
    *reply_out = MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_ACCESS_DENIED,
                                      DOKAN_EVENT_INFO_CREATE_REPLY);
    return true;
  }
  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  const bool is_filter_probe =
      (ev.Operation.Create.CreateOptions & kFilterProbeOpts) != 0u;
  if (is_target && !is_filter_probe &&
      TryHoldFirstEvent(st, HoldFirstKind::kTargetCreate, ev.SerialNumber,
                        kBatchTargetCtx)) {
    return false;
  }

  ULONG64 ctx = kBatchOtherCtx;
  if (is_root) {
    ctx = kBatchRootCtx;
  } else if (is_peer) {
    ctx = kBatchPeerCtx;
  } else if (is_multi) {
    const bool wants_write =
        (ev.Operation.Create.SecurityContext.DesiredAccess & FILE_WRITE_DATA) !=
        0u;
    ctx = (wants_write ? kBatchMultiCtxBase : kBatchMultiQueryCtxBase) +
          static_cast<ULONG64>(multi_idx);
  } else if (is_target) {
    std::lock_guard<std::mutex> lock(st->mu);
    ctx = st->next_target_ctx;
  }

  EVENT_INFORMATION hdr{};
  hdr.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
  hdr.SerialNumber = ev.SerialNumber;
  hdr.Context = ctx;
  hdr.Status = STATUS_SUCCESS;
  hdr.Operation.Create.Information =
      static_cast<ULONG>(fstest::nt::kFileOpened);
  if (is_root) {
    hdr.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
  }
  reply_out->clear();
  AppendReplyBatchFrame(reply_out, hdr, nullptr, 0u, /*pad_to_8=*/false);
  return true;
}

bool TryHoldStdInfoEvent(ReplyBatchPumpState *st, const EVENT_CONTEXT &ev,
                         LONGLONG *eof_out) {
  if (ev.Context != kBatchMapCtx ||
      ev.Operation.File.BufferLength <
          static_cast<ULONG>(sizeof(fstest::nt::FileStandardInfo))) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    *eof_out = st->map_std_info_eof;
    if (!st->hold_std_info) {
      return false;
    }
    st->hold_std_info = false;
    st->held_std_info_ev = HeldBatchEvent{ev.SerialNumber, ev.Context};
  }
  ::SetEvent(st->std_info_held.get());
  return true;
}

bool TryHoldQuery2Event(ReplyBatchPumpState *st, const EVENT_CONTEXT &ev,
                        ULONG info_class, ULONG min_bytes) {
  if (ev.Context != kBatchQueryCtx || ev.ProcessId != st->self_pid ||
      ev.Operation.File.BufferLength < min_bytes) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (st->hold_query2_class != info_class) {
      return false;
    }
    st->hold_query2_class = 0u;
    st->held_query2_ev = HeldBatchEvent{ev.SerialNumber, ev.Context};
  }
  ::SetEvent(st->query2_held.get());
  return true;
}

bool TryHoldQuery3Event(ReplyBatchPumpState *st, const EVENT_CONTEXT &ev) {
  if (ev.ProcessId != st->self_pid ||
      ev.Operation.File.BufferLength <
          static_cast<ULONG>(sizeof(fstest::nt::FileStandardInfo))) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (st->hold_query3_ctx == 0u || ev.Context != st->hold_query3_ctx) {
      return false;
    }
    st->hold_query3_ctx = 0u;
    st->held_query3_ev = HeldBatchEvent{ev.SerialNumber, ev.Context};
  }
  ::SetEvent(st->query3_held.get());
  return true;
}

bool HandleReplyBatchQueryInfo(ReplyBatchPumpState *st, const EVENT_CONTEXT &ev,
                               std::vector<uint8_t> *reply_out) {
  const ULONG info_class = ev.Operation.File.FileInformationClass;
  const bool is_dir = (ev.Context == kBatchRootCtx);
  const ULONG attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
  if (info_class == kBatchFileBasicClass) {
    fstest::nt::FileBasicInfo info{};
    info.file_attributes = attrs;
    *reply_out =
        MakeFixedQueryReplyFrame(ev, &info, static_cast<ULONG>(sizeof(info)));
    return true;
  }
  if (info_class == kBatchFileStandardClass) {
    LONGLONG eof = is_dir ? 0 : kBatchInitialFileSize;
    if (TryHoldStdInfoEvent(st, ev, &eof) ||
        TryHoldQuery2Event(
            st, ev, kBatchFileStandardClass,
            static_cast<ULONG>(sizeof(fstest::nt::FileStandardInfo))) ||
        TryHoldQuery3Event(st, ev)) {
      return false;
    }
    if (!is_dir && ev.Context != kBatchOtherCtx &&
        st->suppress_target_std_info.load(std::memory_order_acquire)) {
      *reply_out =
          MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_NOT_IMPLEMENTED);
      return true;
    }
    if (ev.Context == kBatchTargetCtx || ev.Context == kBatchQueryCtx) {
      std::lock_guard<std::mutex> lock(st->mu);
      eof = st->target_std_info_eof;
    }
    fstest::nt::FileStandardInfo info{};
    info.allocation_size.QuadPart = eof;
    info.end_of_file.QuadPart = eof;
    info.number_of_links = 1u;
    info.directory = static_cast<BOOLEAN>(is_dir);
    *reply_out =
        MakeFixedQueryReplyFrame(ev, &info, static_cast<ULONG>(sizeof(info)));
    return true;
  }
  if (info_class == kBatchFileNetworkOpenClass &&
      TryHoldQuery2Event(
          st, ev, kBatchFileNetworkOpenClass,
          static_cast<ULONG>(sizeof(fstest::nt::FileNetworkOpenInfo)))) {
    return false;
  }
  if (info_class == kBatchFileAllClass &&
      ev.Operation.File.BufferLength == kBatchAllInfoQueryBytes) {
    if (TryHoldQuery2Event(st, ev, kBatchFileAllClass,
                           kBatchAllInfoQueryBytes)) {
      return false;
    }
    if (ev.Context == kBatchTargetCtx && ev.ProcessId == st->self_pid &&
        TryHoldFirstEvent(st, HoldFirstKind::kAllInfo, ev.SerialNumber,
                          ev.Context)) {
      return false;
    }
  }
  if (info_class == kBatchFileAttrTagClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    *reply_out =
        MakeFixedQueryReplyFrame(ev, &info, static_cast<ULONG>(sizeof(info)));
    return true;
  }
  *reply_out =
      MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_NOT_IMPLEMENTED);
  return true;
}

std::vector<uint8_t> MakeReplyBatchVolumeInfo(const EVENT_CONTEXT &ev) {
  if (ev.Operation.Volume.FsInformationClass != kBatchFsAttrClass) {
    return MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_NOT_IMPLEMENTED);
  }
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kFsNameBytes =
      static_cast<ULONG>((std::size(kFsName) - 1u) * sizeof(wchar_t));
  constexpr size_t kNameOffset =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  constexpr ULONG kRequired = static_cast<ULONG>(kNameOffset + kFsNameBytes);
  if (ev.Operation.Volume.BufferLength < kRequired) {
    return MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_BUFFER_TOO_SMALL);
  }
  fstest::nt::FileFsAttributeInfo attr{};
  attr.file_system_attributes =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
  attr.maximum_component_name_length = 255u;
  attr.file_system_name_length = kFsNameBytes;
  std::vector<uint8_t> payload(kRequired, 0u);
  std::memcpy(payload.data(), &attr, kNameOffset);
  std::memcpy(payload.data() + kNameOffset, kFsName, kFsNameBytes);

  EVENT_INFORMATION hdr{};
  hdr.SerialNumber = ev.SerialNumber;
  hdr.Status = STATUS_SUCCESS;
  hdr.BufferLength = kRequired;
  std::vector<uint8_t> frame;
  AppendReplyBatchFrame(&frame, hdr, payload.data(), kRequired,
                        /*pad_to_8=*/false);
  return frame;
}

std::vector<uint8_t> MakeReplyBatchRead(const EVENT_CONTEXT &ev) {
  const LONGLONG offset = ev.Operation.Read.ByteOffset.QuadPart;
  if (offset < 0 || offset >= kBatchInitialFileSize) {
    return MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_END_OF_FILE);
  }
  const ULONG avail = static_cast<ULONG>(kBatchInitialFileSize - offset);
  const ULONG to_read = (std::min)(ev.Operation.Read.BufferLength, avail);
  std::vector<uint8_t> zeros(to_read, 0u);
  EVENT_INFORMATION hdr{};
  hdr.SerialNumber = ev.SerialNumber;
  hdr.Status = STATUS_SUCCESS;
  hdr.BufferLength = to_read;
  std::vector<uint8_t> frame;
  AppendReplyBatchFrame(&frame, hdr, zeros.data(), to_read, /*pad_to_8=*/false);
  return frame;
}

bool TryHoldBoolSlot(ReplyBatchPumpState *st, bool *flag,
                     std::optional<HeldBatchEvent> *slot, HANDLE event_h,
                     const EVENT_CONTEXT &ev) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (!(*flag)) {
      return false;
    }
    *flag = false;
    *slot = HeldBatchEvent{ev.SerialNumber, ev.Context};
  }
  ::SetEvent(event_h);
  return true;
}

bool TryHoldExtendingWriteEvent(ReplyBatchPumpState *st,
                                const EVENT_CONTEXT &ev) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (st->hold_first != HoldFirstKind::kWrite ||
        ev.Context != st->hold_write_ctx) {
      return false;
    }
    st->hold_first = HoldFirstKind::kNone;
    st->hold_write_ctx = kBatchTargetCtx;
    st->held_first_ev = HeldBatchEvent{ev.SerialNumber, ev.Context};
  }
  ::SetEvent(st->first_held.get());
  return true;
}

bool HandleReplyBatchWrite(ReplyBatchPumpState *st, const EVENT_CONTEXT &ev,
                           std::vector<uint8_t> *reply_out) {
  const bool is_self_nonpaging =
      ev.ProcessId == st->self_pid && (ev.FileFlags & DOKAN_PAGING_IO) == 0u;
  const LONGLONG offset = ev.Operation.Write.ByteOffset.QuadPart;
  const ULONG length = ev.Operation.Write.BufferLength;
  if (is_self_nonpaging && offset == kBatchWriteOffset &&
      length == kBatchWriteLength && TryHoldExtendingWriteEvent(st, ev)) {
    return false;
  }
  if (is_self_nonpaging && ev.Context == kBatchTargetCtx && offset == 0 &&
      length == kBatchCoveredWriteLength &&
      TryHoldBoolSlot(st, &st->hold_covered_write, &st->held_covered_write_ev,
                      st->covered_write_held.get(), ev)) {
    return false;
  }
  const bool is_multi_write =
      ev.Context >= kBatchMultiCtxBase &&
      ev.Context < kBatchMultiCtxBase + static_cast<ULONG64>(kBatchMultiMax);
  const bool auto_ack =
      ev.Context == kBatchPeerCtx ||
      ((ev.Context == kBatchTargetCtx || is_multi_write) &&
       st->auto_ack_target_writes.load(std::memory_order_acquire));
  if (is_self_nonpaging && auto_ack && offset >= 0) {
    EVENT_INFORMATION hdr{};
    hdr.SerialNumber = ev.SerialNumber;
    hdr.Status = STATUS_SUCCESS;
    hdr.BufferLength = 0u;
    hdr.Operation.Write.BytesWritten = length;
    hdr.Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
    hdr.Operation.Write.EndOffset.QuadPart =
        offset + static_cast<LONGLONG>(length);
    reply_out->clear();
    AppendReplyBatchFrame(reply_out, hdr, nullptr, 0u, /*pad_to_8=*/false);
    return true;
  }
  *reply_out =
      MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_NOT_IMPLEMENTED);
  return true;
}

bool DispatchReplyBatchEvent(ReplyBatchPumpState *st, const uint8_t *frame,
                             size_t frame_len, const EVENT_CONTEXT &ev,
                             std::vector<uint8_t> *reply_out) {
  if (ev.SerialNumber == 0u) {
    return false;
  }
  switch (ev.MajorFunction) {
    case IRP_MJ_CLOSE:
    case DOKAN_IRP_LOG_MESSAGE:
    case DOKAN_IRP_ORPHAN_CREATE:
      return false;
    case IRP_MJ_CREATE:
      return HandleReplyBatchCreate(st, frame, frame_len, ev, reply_out);
    case IRP_MJ_CLEANUP:
      *reply_out = MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_SUCCESS);
      return true;
    case IRP_MJ_QUERY_INFORMATION:
      return HandleReplyBatchQueryInfo(st, ev, reply_out);
    case IRP_MJ_QUERY_VOLUME_INFORMATION:
      *reply_out = MakeReplyBatchVolumeInfo(ev);
      return true;
    case IRP_MJ_READ:
      *reply_out = MakeReplyBatchRead(ev);
      return true;
    case IRP_MJ_WRITE:
      return HandleReplyBatchWrite(st, ev, reply_out);
    case IRP_MJ_SET_INFORMATION:
      if (ev.ProcessId == st->self_pid &&
          (ev.FileFlags & DOKAN_PAGING_IO) == 0u &&
          ev.Context == kBatchTargetCtx &&
          ev.Operation.SetFile.FileInformationClass ==
              kBatchFileEndOfFileClass &&
          TryHoldBoolSlot(st, &st->hold_set_eof, &st->held_set_eof_ev,
                          st->set_eof_held.get(), ev)) {
        return false;
      }
      *reply_out =
          MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_NOT_IMPLEMENTED);
      return true;
    default:
      *reply_out =
          MakeStatusReplyFrame(ev.SerialNumber, 0u, STATUS_NOT_IMPLEMENTED);
      return true;
  }
}

bool ProcessReplyBatchPullBuffer(ReplyBatchPumpState *st, const uint8_t *buf,
                                 size_t total_bytes) {
  size_t offset = 0u;
  std::vector<uint8_t> reply;
  while (offset < total_bytes) {
    const size_t remaining = total_bytes - offset;
    if (remaining < sizeof(EVENT_CONTEXT)) {
      FsctlOutcome bad;
      bad.status = STATUS_INVALID_BUFFER_SIZE;
      RecordReplyBatchPumpFailure(st, bad);
      return false;
    }
    EVENT_CONTEXT ev{};
    std::memcpy(&ev, buf + offset, sizeof(ev));
    size_t advance = 0u;
    if (!DokanCoreStepEventContextBatch(
            remaining, ev.Length, static_cast<uint32_t>(sizeof(EVENT_CONTEXT)),
            &advance)) {
      FsctlOutcome bad;
      bad.status = STATUS_INVALID_BUFFER_SIZE;
      RecordReplyBatchPumpFailure(st, bad);
      return false;
    }
    if (DispatchReplyBatchEvent(st, buf + offset, advance, ev, &reply)) {
      const FsctlOutcome ack =
          SendReplyBatchBuffer(st->disk.get(), reply, st->timeout_ms);
      if (!ack.ok()) {
        RecordReplyBatchPumpFailure(st, ack);
        return false;
      }
    }
    offset += advance;
  }
  return true;
}

void RunReplyBatchPump(const std::shared_ptr<ReplyBatchPumpState> &st) {
  // Use a finite zero-serial pull timeout so idle periods (such as polling the
  // System Event Log fence) return STATUS_SUCCESS with Information == 0 instead
  // of hitting SendFsctlBounded's hang timeout and exiting the pump.
  EVENT_INFORMATION pull_in{};
  pull_in.Length = static_cast<ULONG>(sizeof(pull_in));
  pull_in.PullEventTimeoutMs = 200u;
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 2u, 0u);
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
                         static_cast<ULONG>(sizeof(pull_in)), out_buf.data(),
                         static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      RecordReplyBatchPumpFailure(st.get(), res);
      return;
    }
    if (res.information == 0u) {
      continue;
    }
    if (!ProcessReplyBatchPullBuffer(st.get(), out_buf.data(),
                                     static_cast<size_t>(res.information))) {
      return;
    }
  }
}

void WaitForReplyBatchDispatch(const std::shared_ptr<ReplyBatchPumpState> &st,
                               const std::wstring &nt_prefix,
                               DWORD timeout_ms) {
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  const std::wstring probe_path = nt_prefix + kBatchReadyProbeName;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  NTSTATUS last_status = STATUS_UNSUCCESSFUL;
  while (::WaitForSingleObject(st->dispatch_ready.get(), 0u) != WAIT_OBJECT_0 &&
         ::GetTickCount64() < deadline) {
    auto probe = OpenNtObject(probe_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              fstest::core::kShareAll,
                              fstest::nt::kFileSynchronousIoNonalert);
    last_status = probe.status;
    if (probe.ok()) {
      probe.value->reset();
    }
    if (::WaitForSingleObject(st->dispatch_ready.get(), 0u) != WAIT_OBJECT_0) {
      WaitBoundedMs(10u);
    }
  }
  ASSERT_EQ(::WaitForSingleObject(st->dispatch_ready.get(), 0u), WAIT_OBJECT_0)
      << "Raw pump did not observe IRP_MJ_CREATE; last probe="
      << fstest::core::FormatNtStatus(last_status);
}

struct ReplyBatchMountHarness {
  MountSlot slot;
  std::unique_ptr<SlotAbandonGuard> slot_guard;
  RawDriverSession session;
  std::shared_ptr<ReplyBatchPumpState> st;
  std::shared_ptr<fstest::core::UniqueHandle> reply_disk;
  std::shared_ptr<fstest::core::UniqueHandle> batch_disk;
  std::unique_ptr<ScopedWorker> pump;
  std::unique_ptr<RawSessionStopGuard> release_guard;
  std::wstring nt_prefix;

  void Start(ULONG64 event_flags, std::wstring_view target_leaf,
             DWORD timeout_ms) {
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    slot_guard = std::make_unique<SlotAbandonGuard>(&slot);
    ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
                              /*gc_interval_ms=*/0u, timeout_ms, &error))
        << error;
    ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
    auto pump_disk = OpenRawDiskControlHandle(session.info().device_name);
    auto rep_disk = OpenRawDiskControlHandle(session.info().device_name);
    auto bat_disk = OpenRawDiskControlHandle(session.info().device_name);
    ASSERT_TRUE(pump_disk.ok())
        << fstest::core::FormatNtStatus(pump_disk.status);
    ASSERT_TRUE(rep_disk.ok()) << fstest::core::FormatNtStatus(rep_disk.status);
    ASSERT_TRUE(bat_disk.ok()) << fstest::core::FormatNtStatus(bat_disk.status);
    const FsctlOutcome armed =
        ArmReplyBatchSession(rep_disk.value->get(), timeout_ms);
    ASSERT_TRUE(armed.succeeded_strict())
        << fstest::core::FormatNtStatus(armed.status);

    reply_disk = std::make_shared<fstest::core::UniqueHandle>(
        std::move(*rep_disk.value));
    batch_disk = std::make_shared<fstest::core::UniqueHandle>(
        std::move(*bat_disk.value));
    st = std::make_shared<ReplyBatchPumpState>();
    ASSERT_TRUE(st->Init(std::move(*pump_disk.value),
                         L"\\" + std::wstring(target_leaf), timeout_ms));
    pump = std::make_unique<ScopedWorker>(timeout_ms);
    release_guard = std::make_unique<RawSessionStopGuard>(
        &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop),
        timeout_ms);
    ASSERT_TRUE(pump->Start([state = st] { RunReplyBatchPump(state); }));
    nt_prefix = L"\\??\\" + std::wstring(1u, slot.drive_letter()) + L":\\";
    ASSERT_NO_FATAL_FAILURE(
        WaitForReplyBatchDispatch(st, nt_prefix, timeout_ms));
  }

  void ReleaseAndExpectClean(DWORD timeout_ms, bool require_primary_release) {
    batch_disk.reset();
    reply_disk.reset();
    st->stop.store(true, std::memory_order_release);
    bool primary_ok = false;
    const bool released = session.Release(timeout_ms, &primary_ok);
    release_guard->released = true;
    ASSERT_TRUE(pump->Join(timeout_ms));
    EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
    const NTSTATUS pump_status =
        st->last_status.load(std::memory_order_acquire);
    EXPECT_EQ(pump_status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(pump_status);
    if (require_primary_release) {
      EXPECT_TRUE(released);
      EXPECT_TRUE(primary_ok);
    }
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard->Disarm();
  }
};

struct BatchNameProbeResult {
  fstest::core::UniqueHandle started;
  fstest::core::UniqueHandle done;
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};

  bool Init() {
    started.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return started.valid() && done.valid();
  }
};

void SendZeroStdInfoIfHeld(HANDLE disk, const std::optional<HeldBatchEvent> &ev,
                           DWORD timeout_ms) {
  if (!ev.has_value()) {
    return;
  }
  std::vector<uint8_t> frame;
  AppendStdInfoReplyFrame(&frame, ev->serial, /*end_of_file=*/0,
                          /*pad_to_8=*/false);
  static_cast<void>(SendReplyBatchBuffer(disk, frame, timeout_ms));
}

void SendCancelReplyIfHeld(HANDLE disk, const std::optional<HeldBatchEvent> &ev,
                           DWORD timeout_ms) {
  if (!ev.has_value()) {
    return;
  }
  const ULONG flags = ev->is_create ? DOKAN_EVENT_INFO_CREATE_REPLY : 0u;
  const std::vector<uint8_t> frame =
      MakeStatusReplyFrame(ev->serial, 0u, STATUS_CANCELLED, flags);
  static_cast<void>(SendReplyBatchBuffer(disk, frame, timeout_ms));
}

struct HeldBatchRepliesGuard {
  std::shared_ptr<ReplyBatchPumpState> st;
  std::shared_ptr<fstest::core::UniqueHandle> reply_disk;
  DWORD timeout_ms = 0u;
  std::optional<HeldBatchEvent> first_ev;
  std::optional<HeldBatchEvent> std_info_ev;
  std::optional<HeldBatchEvent> query2_ev;
  std::optional<HeldBatchEvent> query3_ev;
  std::optional<HeldBatchEvent> set_eof_ev;
  std::optional<HeldBatchEvent> covered_write_ev;
  std::vector<HeldBatchEvent> extra_evs;

  HeldBatchRepliesGuard(std::shared_ptr<ReplyBatchPumpState> state,
                        std::shared_ptr<fstest::core::UniqueHandle> disk,
                        DWORD timeout) noexcept
      : st(std::move(state)),
        reply_disk(std::move(disk)),
        timeout_ms(timeout) {}
  HeldBatchRepliesGuard(const HeldBatchRepliesGuard &) = delete;
  HeldBatchRepliesGuard &operator=(const HeldBatchRepliesGuard &) = delete;

  static void TakeHeldIfEmpty(std::optional<HeldBatchEvent> *dst,
                              std::optional<HeldBatchEvent> *src) noexcept {
    if (!dst->has_value() && src->has_value()) {
      *dst = *src;
      src->reset();
    }
  }

  void ClearPending() noexcept {
    first_ev.reset();
    std_info_ev.reset();
    query2_ev.reset();
    query3_ev.reset();
    set_eof_ev.reset();
    covered_write_ev.reset();
    extra_evs.clear();
  }

  ~HeldBatchRepliesGuard() {
    std::optional<HeldBatchEvent> extra_std;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->hold_first = HoldFirstKind::kNone;
      st->hold_write_ctx = kBatchTargetCtx;
      st->hold_std_info = false;
      st->hold_query2_class = 0u;
      st->hold_query3_ctx = 0u;
      st->hold_set_eof = false;
      st->hold_covered_write = false;
      st->map_std_info_eof = 0;
      if (st->held_std_info_ev.has_value()) {
        if (!std_info_ev.has_value()) {
          std_info_ev = st->held_std_info_ev;
        } else {
          extra_std = st->held_std_info_ev;
        }
        st->held_std_info_ev.reset();
      }
      TakeHeldIfEmpty(&query2_ev, &st->held_query2_ev);
      TakeHeldIfEmpty(&query3_ev, &st->held_query3_ev);
      TakeHeldIfEmpty(&set_eof_ev, &st->held_set_eof_ev);
      TakeHeldIfEmpty(&covered_write_ev, &st->held_covered_write_ev);
      TakeHeldIfEmpty(&first_ev, &st->held_first_ev);
    }
    if (reply_disk == nullptr || !reply_disk->valid()) {
      return;
    }
    // Always unblock the section's FileStandardInformation first (with EOF = 0)
    // so NtCreateSection drops Fcb->MainResource RW before unwinding any
    // remaining held query or first_ev (and unblocks a stalled preflight
    // batch_worker running on batch_disk).
    SendZeroStdInfoIfHeld(reply_disk->get(), std_info_ev, timeout_ms);
    SendZeroStdInfoIfHeld(reply_disk->get(), extra_std, timeout_ms);
    SendCancelReplyIfHeld(reply_disk->get(), query2_ev, timeout_ms);
    SendCancelReplyIfHeld(reply_disk->get(), query3_ev, timeout_ms);
    SendCancelReplyIfHeld(reply_disk->get(), set_eof_ev, timeout_ms);
    SendCancelReplyIfHeld(reply_disk->get(), covered_write_ev, timeout_ms);
    SendCancelReplyIfHeld(reply_disk->get(), first_ev, timeout_ms);
    for (const HeldBatchEvent &ev : extra_evs) {
      SendCancelReplyIfHeld(reply_disk->get(), ev, timeout_ms);
    }
  }
};

struct BatchTargetHandles {
  std::shared_ptr<fstest::core::UniqueHandle> op_h;
  std::shared_ptr<fstest::core::UniqueHandle> map_h;
  std::shared_ptr<fstest::core::UniqueHandle> probe_h;
  std::shared_ptr<fstest::core::UniqueHandle> query_h;

  void Reset() noexcept {
    query_h.reset();
    probe_h.reset();
    map_h.reset();
    op_h.reset();
  }
};

fstest::core::NtResult<fstest::core::UniqueHandle> OpenBatchTargetWithContext(
    const ReplyBatchMountHarness &env, const std::wstring &nt_file,
    ACCESS_MASK access, ULONG64 ctx) {
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->next_target_ctx = ctx;
  }
  auto res = OpenNtObject(nt_file, access, fstest::core::kShareAll, kFileOpts);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->next_target_ctx = kBatchTargetCtx;
  }
  return res;
}

void OpenBatchTargetHandles(const ReplyBatchMountHarness &env,
                            std::wstring_view target_leaf,
                            ACCESS_MASK op_access, BatchTargetHandles *out) {
  const std::wstring nt_file = env.nt_prefix + std::wstring(target_leaf);
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  auto op =
      OpenNtObject(nt_file, op_access, fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(op.ok()) << fstest::core::FormatNtStatus(op.status);
  auto probe = OpenNtObject(nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(probe.ok()) << fstest::core::FormatNtStatus(probe.status);
  auto map = OpenBatchTargetWithContext(
      env, nt_file, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kBatchMapCtx);
  ASSERT_TRUE(map.ok()) << fstest::core::FormatNtStatus(map.status);
  auto query = OpenBatchTargetWithContext(
      env, nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kBatchQueryCtx);
  ASSERT_TRUE(query.ok()) << fstest::core::FormatNtStatus(query.status);

  out->op_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*op.value));
  out->map_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*map.value));
  out->probe_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*probe.value));
  out->query_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*query.value));
}

bool WaitForLockedBatchStdInfo(
    const std::shared_ptr<ReplyBatchPumpState> &st,
    const std::shared_ptr<fstest::core::UniqueHandle> &reply_disk,
    const std::shared_ptr<fstest::core::UniqueHandle> &probe_h, HANDLE map_done,
    DWORD wait_ms, HeldBatchRepliesGuard *guard, ScopedWorker *probe_worker,
    std::shared_ptr<BatchNameProbeResult> *probe_out) {
  constexpr DWORD kProbeBlockMs = 150u;
  for (int attempt = 0; attempt < 5; ++attempt) {
    HANDLE waits[2] = {st->std_info_held.get(), map_done};
    if (::WaitForMultipleObjects(2u, waits, FALSE, wait_ms) != WAIT_OBJECT_0) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      guard->std_info_ev = st->held_std_info_ev;
      st->held_std_info_ev.reset();
    }
    if (!guard->std_info_ev.has_value()) {
      return false;
    }
    auto probe = std::make_shared<BatchNameProbeResult>();
    if (!probe->Init()) {
      return false;
    }
    const bool started = probe_worker->Start([probe_h, probe] {
      ::SetEvent(probe->started.get());
      const auto res = fstest::core::QueryFileNameInfo(probe_h->get());
      probe->status.store(res.status, std::memory_order_release);
      ::SetEvent(probe->done.get());
    });
    if (!started ||
        ::WaitForSingleObject(probe->started.get(), wait_ms) != WAIT_OBJECT_0) {
      return false;
    }
    if (::WaitForSingleObject(probe->done.get(), kProbeBlockMs) ==
        WAIT_TIMEOUT) {
      *probe_out = std::move(probe);
      return true;
    }
    // A minifilter queried FileStandardInformation before section creation
    // acquired Fcb->MainResource RW; reply and wait for the locked query.
    if (!probe_worker->Join(wait_ms)) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      ::ResetEvent(st->std_info_held.get());
      st->hold_std_info = true;
    }
    std::vector<uint8_t> frame;
    AppendStdInfoReplyFrame(&frame, guard->std_info_ev->serial,
                            kBatchInitialFileSize, /*pad_to_8=*/false);
    if (!SendReplyBatchBuffer(reply_disk->get(), frame, wait_ms)
             .succeeded_strict()) {
      return false;
    }
    guard->std_info_ev.reset();
  }
  return false;
}

struct BatchSubmitResult {
  fstest::core::UniqueHandle done;
  std::atomic<bool> timed_out{false};
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

void StartReplyBatchWorker(
    const std::shared_ptr<fstest::core::UniqueHandle> &batch_disk,
    std::vector<uint8_t> batch, DWORD wait_ms, ScopedWorker *batch_worker,
    std::shared_ptr<BatchSubmitResult> *result_out) {
  auto result = std::make_shared<BatchSubmitResult>();
  ASSERT_TRUE(result->Init());
  ASSERT_TRUE(batch_worker->Start(
      [batch_disk, bytes = std::move(batch), wait_ms, result] {
        const FsctlOutcome ack =
            SendReplyBatchBuffer(batch_disk->get(), bytes, wait_ms);
        result->timed_out.store(ack.timed_out, std::memory_order_release);
        result->status.store(ack.status, std::memory_order_release);
        ::SetEvent(result->done.get());
      }));
  *result_out = std::move(result);
}

void WaitReplyBatchWorker(const BatchSubmitResult &result, DWORD wait_ms,
                          ScopedWorker *batch_worker,
                          HeldBatchRepliesGuard *guard) {
  ASSERT_EQ(::WaitForSingleObject(result.done.get(), wait_ms), WAIT_OBJECT_0)
      << "Batched FSCTL_EVENT_PROCESS_N_PULL stalled behind MainResource";
  const bool timed_out = result.timed_out.load(std::memory_order_acquire);
  const NTSTATUS status = result.status.load(std::memory_order_acquire);
  if (!timed_out && status == STATUS_SUCCESS) {
    guard->ClearPending();
  }
  EXPECT_FALSE(timed_out);
  ASSERT_EQ(status, STATUS_SUCCESS) << fstest::core::FormatNtStatus(status);
  ASSERT_TRUE(batch_worker->Join(wait_ms));
}

void SubmitReplyBatchOnWorker(
    const std::shared_ptr<fstest::core::UniqueHandle> &batch_disk,
    std::vector<uint8_t> batch, DWORD wait_ms, ScopedWorker *batch_worker,
    HeldBatchRepliesGuard *guard) {
  std::shared_ptr<BatchSubmitResult> result;
  ASSERT_NO_FATAL_FAILURE(StartReplyBatchWorker(
      batch_disk, std::move(batch), wait_ms, batch_worker, &result));
  ASSERT_NO_FATAL_FAILURE(
      WaitReplyBatchWorker(*result, wait_ms, batch_worker, guard));
}

struct BatchWriteResult {
  fstest::core::UniqueHandle done;
  std::atomic<bool> ok{false};
  std::atomic<DWORD> err{ERROR_SUCCESS};
  std::atomic<DWORD> bytes{0u};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

void AppendExtendingWriteReplyFrame(
    std::vector<uint8_t> *out, const HeldBatchEvent &ev, bool pad_to_8,
    ULONG flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET,
    LONGLONG end_offset = kBatchExtendedFileSize) {
  EVENT_INFORMATION write_hdr{};
  write_hdr.SerialNumber = ev.serial;
  write_hdr.Status = STATUS_SUCCESS;
  write_hdr.BufferLength = 0u;
  write_hdr.Operation.Write.BytesWritten = kBatchWriteLength;
  write_hdr.Operation.Write.Flags = flags;
  write_hdr.Operation.Write.EndOffset.QuadPart = end_offset;
  AppendReplyBatchFrame(out, write_hdr, nullptr, 0u, pad_to_8);
}

void StartAndHoldExtendingWrite(
    const ReplyBatchMountHarness &env,
    const std::shared_ptr<fstest::core::UniqueHandle> &op_h, DWORD wait_ms,
    ScopedWorker *write_worker, HeldBatchRepliesGuard *guard,
    std::shared_ptr<BatchWriteResult> *res_out,
    ULONG64 expected_ctx = kBatchTargetCtx) {
  auto res = std::make_shared<BatchWriteResult>();
  ASSERT_TRUE(res->Init());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->first_held.get());
    env.st->hold_write_ctx = expected_ctx;
    env.st->hold_first = HoldFirstKind::kWrite;
  }
  ASSERT_TRUE(write_worker->Start([op_h, res] {
    std::vector<uint8_t> data(kBatchWriteLength, 0x5Au);
    DWORD written = 0u;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::WriteFile(op_h->get(), data.data(), kBatchWriteLength,
                                &written, nullptr);
    res->ok.store(ok != FALSE, std::memory_order_release);
    if (ok == FALSE) {
      res->err.store(::GetLastError(), std::memory_order_release);
    }
    res->bytes.store(written, std::memory_order_release);
    ::SetEvent(res->done.get());
  }));
  HANDLE waits[2] = {env.st->first_held.get(), res->done.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms), WAIT_OBJECT_0)
      << "Write completed before pump held it; err="
      << fstest::core::FormatWin32Error(
             res->err.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard->first_ev = env.st->held_first_ev;
    env.st->held_first_ev.reset();
  }
  ASSERT_TRUE(guard->first_ev.has_value());
  *res_out = std::move(res);
}

struct SizeQueryResult {
  fstest::core::UniqueHandle done;
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  std::atomic<LONGLONG> end_of_file{-1};
  std::atomic<LONGLONG> allocation_size{-1};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

void ExecuteSizeQuery(HANDLE h, fstest::nt::FileInfoClass info_class,
                      SizeQueryResult *res) {
  const auto query_fn = fstest::core::Ntdll().NtQueryInformationFile;
  if (info_class == fstest::nt::FileInfoClass::FileNetworkOpenInformation) {
    alignas(8) fstest::nt::FileNetworkOpenInfo info{};
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS st =
        query_fn(h, &iosb, &info, static_cast<ULONG>(sizeof(info)), info_class);
    if (st == STATUS_SUCCESS) {
      res->end_of_file.store(info.end_of_file.QuadPart,
                             std::memory_order_release);
      res->allocation_size.store(info.allocation_size.QuadPart,
                                 std::memory_order_release);
    }
    res->status.store(st, std::memory_order_release);
  } else if (info_class == fstest::nt::FileInfoClass::FileAllInformation) {
    // uint64_t backing guarantees 8-byte alignment on both x64 and Win32.
    std::vector<uint64_t> words(kBatchAllInfoQueryBytes / sizeof(uint64_t), 0u);
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS st =
        query_fn(h, &iosb, words.data(), kBatchAllInfoQueryBytes, info_class);
    if (st == STATUS_SUCCESS && iosb.information >= kBatchFileAllHeaderBytes) {
      fstest::nt::FileAllInfo info{};
      std::memcpy(&info, words.data(), kBatchFileAllHeaderBytes);
      res->end_of_file.store(info.standard_information.end_of_file.QuadPart,
                             std::memory_order_release);
      res->allocation_size.store(
          info.standard_information.allocation_size.QuadPart,
          std::memory_order_release);
    }
    res->status.store(st, std::memory_order_release);
  } else {
    const auto q = fstest::core::QueryStandardInfo(h);
    if (q.ok()) {
      res->end_of_file.store(q.value->end_of_file.QuadPart,
                             std::memory_order_release);
      res->allocation_size.store(q.value->allocation_size.QuadPart,
                                 std::memory_order_release);
    }
    res->status.store(q.status, std::memory_order_release);
  }
  ::SetEvent(res->done.get());
}

void StartAndHoldSizeQuery(
    const ReplyBatchMountHarness &env,
    const std::shared_ptr<fstest::core::UniqueHandle> &query_h,
    fstest::nt::FileInfoClass info_class, DWORD wait_ms,
    ScopedWorker *query_worker, HeldBatchRepliesGuard *guard,
    std::shared_ptr<SizeQueryResult> *res_out) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryInformationFile, nullptr);
  auto res = std::make_shared<SizeQueryResult>();
  ASSERT_TRUE(res->Init());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->query2_held.get());
    env.st->hold_query2_class = static_cast<ULONG>(info_class);
  }
  ASSERT_TRUE(query_worker->Start([query_h, info_class, res] {
    ExecuteSizeQuery(query_h->get(), info_class, res.get());
  }));
  HANDLE waits[2] = {env.st->query2_held.get(), res->done.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms), WAIT_OBJECT_0)
      << "Size query completed before pump held it; status="
      << fstest::core::FormatNtStatus(
             res->status.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard->query2_ev = env.st->held_query2_ev;
    env.st->held_query2_ev.reset();
  }
  ASSERT_TRUE(guard->query2_ev.has_value());
  *res_out = std::move(res);
}

void StartAndHoldThirdStdInfo(
    const ReplyBatchMountHarness &env,
    const std::shared_ptr<fstest::core::UniqueHandle> &query_h,
    ULONG64 expected_ctx, DWORD wait_ms, ScopedWorker *query_worker,
    HeldBatchRepliesGuard *guard, std::shared_ptr<SizeQueryResult> *res_out) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryInformationFile, nullptr);
  auto res = std::make_shared<SizeQueryResult>();
  ASSERT_TRUE(res->Init());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->query3_held.get());
    env.st->hold_query3_ctx = expected_ctx;
  }
  ASSERT_TRUE(query_worker->Start([query_h, res] {
    ExecuteSizeQuery(query_h->get(),
                     fstest::nt::FileInfoClass::FileStandardInformation,
                     res.get());
  }));
  HANDLE waits[2] = {env.st->query3_held.get(), res->done.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms), WAIT_OBJECT_0)
      << "Third FileStandardInformation completed before pump held it; status="
      << fstest::core::FormatNtStatus(
             res->status.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard->query3_ev = env.st->held_query3_ev;
    env.st->held_query3_ev.reset();
  }
  ASSERT_TRUE(guard->query3_ev.has_value());
  *res_out = std::move(res);
}

struct PreflightBatchWait {
  HANDLE first_done = nullptr;
  HANDLE map_done = nullptr;
  const SizeQueryResult *q2_res = nullptr;
  ScopedWorker *q2_worker = nullptr;
  ScopedWorker *batch_worker = nullptr;
};

// Submits [first, Q2] on env.batch_disk while the section's locked
// FileStandardInformation (guard->std_info_ev) stays separately queued in
// PendingIrp. If a regression drains `first` before Q2, Q2's bounded wait fails
// and ~HeldBatchRepliesGuard still answers the section query on env.reply_disk
// so Fcb->MainResource RW, batch_worker (holding Dcb->RemoveLock), and
// session.Release() all unwind without hanging the test process.
void RunPreflightBatchWhileSectionLocked(const ReplyBatchMountHarness &env,
                                         std::vector<uint8_t> batch,
                                         DWORD wait_ms,
                                         const PreflightBatchWait &ctx,
                                         HeldBatchRepliesGuard *guard) {
  AppendStdInfoReplyFrame(&batch, guard->query2_ev->serial,
                          kBatchInitialFileSize, /*pad_to_8=*/false);
  std::shared_ptr<BatchSubmitResult> batch_res;
  ASSERT_NO_FATAL_FAILURE(StartReplyBatchWorker(
      env.batch_disk, std::move(batch), wait_ms, ctx.batch_worker, &batch_res));

  const DWORD preflight_wait_ms = (std::min)(wait_ms, DWORD{5000});
  ASSERT_EQ(::WaitForSingleObject(ctx.q2_res->done.get(), preflight_wait_ms),
            WAIT_OBJECT_0)
      << "Preflight FileStandardInformation did not drain ahead of blocked "
         "reply; releasing separately held section query";
  const NTSTATUS q2_status = ctx.q2_res->status.load(std::memory_order_acquire);
  ASSERT_EQ(q2_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(q2_status);
  EXPECT_EQ(ctx.q2_res->end_of_file.load(std::memory_order_acquire),
            kBatchInitialFileSize);
  // Confirm `first` is genuinely still blocked on Fcb->MainResource RW while
  // the section query remains held. Do not assert batch_res->done is
  // WAIT_TIMEOUT so deferring a contended write off the reply thread remains
  // valid.
  ASSERT_EQ(::WaitForSingleObject(ctx.first_done, 0u), WAIT_TIMEOUT);
  ASSERT_EQ(::WaitForSingleObject(ctx.map_done, 0u), WAIT_TIMEOUT);

  // Latch EOF = 0 on kBatchMapCtx before replying so if a post-acquire
  // minifilter consumed the held query ahead of Mm's FsRtlGetFileSize, the
  // follow-on query also receives 0 and CreateFileMappingW returns
  // ERROR_FILE_INVALID.
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->map_std_info_eof = 0;
  }
  std::vector<uint8_t> unlock_frame;
  AppendStdInfoReplyFrame(&unlock_frame, guard->std_info_ev->serial,
                          /*end_of_file=*/0, /*pad_to_8=*/false);
  const FsctlOutcome unlock_ack =
      SendReplyBatchBuffer(env.reply_disk->get(), unlock_frame, wait_ms);
  if (unlock_ack.succeeded_strict()) {
    guard->std_info_ev.reset();
  }
  ASSERT_TRUE(unlock_ack.succeeded_strict())
      << fstest::core::FormatNtStatus(unlock_ack.status);

  ASSERT_NO_FATAL_FAILURE(
      WaitReplyBatchWorker(*batch_res, wait_ms, ctx.batch_worker, guard));
  ASSERT_TRUE(ctx.q2_worker->Join(wait_ms));
}

bool StartSectionMapAndHoldStdInfo(
    const ReplyBatchMountHarness &env, const BatchTargetHandles &handles,
    DWORD wait_ms, ScopedWorker *map_worker, ScopedWorker *probe_worker,
    HeldBatchRepliesGuard *guard,
    const std::shared_ptr<std::atomic<DWORD>> &map_err,
    const std::shared_ptr<fstest::core::UniqueHandle> &map_done,
    std::shared_ptr<BatchNameProbeResult> *probe_out) {
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->std_info_held.get());
    env.st->map_std_info_eof = kBatchInitialFileSize;
    env.st->hold_std_info = true;
  }
  if (!map_worker->Start([h = handles.map_h, map_err, map_done] {
        ::SetLastError(ERROR_SUCCESS);
        fstest::core::UniqueHandle sec(::CreateFileMappingW(
            h->get(), nullptr, PAGE_READONLY, 0u, 0u, nullptr));
        if (!sec.valid()) {
          map_err->store(::GetLastError(), std::memory_order_release);
        }
        ::SetEvent(map_done->get());
      })) {
    return false;
  }
  return WaitForLockedBatchStdInfo(env.st, env.reply_disk, handles.probe_h,
                                   map_done->get(), wait_ms, guard,
                                   probe_worker, probe_out);
}

void SeedAndSeekBatchWriteTarget(const BatchTargetHandles &handles) {
  // Seed cached Fcb->FileSize to 4096 so the extending write to 8192 takes
  // DokanFCBLockRO(fcb) in DokanUpdateFileSizeOnWriteComplete.
  const auto seeded = fstest::core::QueryStandardInfo(handles.probe_h->get());
  ASSERT_TRUE(seeded.ok()) << fstest::core::FormatNtStatus(seeded.status);
  ASSERT_EQ(seeded.value->end_of_file.QuadPart, kBatchInitialFileSize);

  LARGE_INTEGER seek_pos{};
  seek_pos.QuadPart = kBatchWriteOffset;
  ASSERT_NE(
      ::SetFilePointerEx(handles.op_h->get(), seek_pos, nullptr, FILE_BEGIN),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
}

void ExpectBatchWriteFinalPosition(HANDLE op_h) {
  LARGE_INTEGER zero{};
  LARGE_INTEGER final_pos{};
  ASSERT_NE(::SetFilePointerEx(op_h, zero, &final_pos, FILE_CURRENT), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(final_pos.QuadPart, kBatchExtendedFileSize);
}

void RunBatchedWriteAndStdInfoCase(bool preflight) {
  SCOPED_TRACE(preflight ? "preflight_separate_section_query"
                         : "exact_locked_section_query_batch");
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_write.bin";
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  {
    auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
    auto map_done = std::make_shared<fstest::core::UniqueHandle>(
        ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ASSERT_TRUE(map_done->valid());

    ScopedWorker write_worker(wait_ms);
    ScopedWorker q2_worker(wait_ms);
    ScopedWorker map_worker(wait_ms);
    ScopedWorker probe_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<BatchWriteResult> write_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &write_worker, &guard, &write_res));

    std::shared_ptr<SizeQueryResult> q2_res;
    if (preflight) {
      ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
          env, handles.query_h,
          fstest::nt::FileInfoClass::FileStandardInformation, wait_ms,
          &q2_worker, &guard, &q2_res));
      ASSERT_LT(guard.first_ev->serial, guard.query2_ev->serial);
    }

    std::shared_ptr<BatchNameProbeResult> probe;
    ASSERT_TRUE(StartSectionMapAndHoldStdInfo(
        env, handles, wait_ms, &map_worker, &probe_worker, &guard, map_err,
        map_done, &probe))
        << "CreateFileMappingW did not hold Fcb->MainResource across "
           "FileStandardInformation; map_err="
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));
    ASSERT_LT(guard.first_ev->serial, guard.std_info_ev->serial);
    EXPECT_EQ(::WaitForSingleObject(write_res->done.get(), 0u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(map_done->get(), 0u), WAIT_TIMEOUT);

    // Pack [W, Q] in ascending serial order. Q must drain in LockFreeQueryList
    // before W enters DokanFCBLockRO(fcb) in CompleteList.
    std::vector<uint8_t> batch;
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/true);
    if (preflight) {
      const PreflightBatchWait ctx{write_res->done.get(), map_done->get(),
                                   q2_res.get(), &q2_worker, &batch_worker};
      ASSERT_NO_FATAL_FAILURE(RunPreflightBatchWhileSectionLocked(
          env, std::move(batch), wait_ms, ctx, &guard));
    } else {
      AppendStdInfoReplyFrame(&batch, guard.std_info_ev->serial,
                              kBatchInitialFileSize, /*pad_to_8=*/false);
      ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
          env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));
    }

    ASSERT_TRUE(map_worker.Join(wait_ms));
    ASSERT_TRUE(write_worker.Join(wait_ms));
    ASSERT_TRUE(probe_worker.Join(wait_ms));

    const DWORD expected_map_err = preflight
                                       ? static_cast<DWORD>(ERROR_FILE_INVALID)
                                       : static_cast<DWORD>(ERROR_SUCCESS);
    EXPECT_EQ(map_err->load(std::memory_order_acquire), expected_map_err)
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));
    EXPECT_TRUE(write_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               write_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(write_res->bytes.load(std::memory_order_acquire),
              kBatchWriteLength);
    EXPECT_EQ(probe->status.load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               probe->status.load(std::memory_order_acquire));
  }

  ASSERT_NO_FATAL_FAILURE(ExpectBatchWriteFinalPosition(handles.op_h->get()));
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

TEST(DokanEventResultSuite,
     BatchedReplyCompletesFileStandardInfoBeforeBlockedWrite) {
  // Run the bounded-failure preflight first so a regression unwinds cleanly
  // before attempting the exact locked-section-query batch.
  ASSERT_NO_FATAL_FAILURE(RunBatchedWriteAndStdInfoCase(/*preflight=*/true));
  ASSERT_NO_FATAL_FAILURE(RunBatchedWriteAndStdInfoCase(/*preflight=*/false));
}

void ArmBatchSizeNotify(HANDLE root_dir, AsyncRequestGuard *guard) {
  guard->req->Reset();
  DWORD ignored = 0u;
  const BOOL ok =
      ::ReadDirectoryChangesW(root_dir, guard->req->bytes(), guard->req->size(),
                              /*bWatchSubtree=*/FALSE, FILE_NOTIFY_CHANGE_SIZE,
                              &ignored, &guard->req->ov, nullptr);
  ASSERT_NE(ok, FALSE) << fstest::core::FormatWin32Error(::GetLastError());
  guard->req->pending = true;
}

void OpenAndArmRootSizeNotify(const ReplyBatchMountHarness &env,
                              fstest::core::UniqueHandle *root_out,
                              AsyncRequestGuard *notify_guard) {
  const std::wstring root_dos =
      std::wstring(1u, env.slot.drive_letter()) + L":\\";
  auto root_dir = fstest::core::CreateWin32File(
      root_dos, FILE_LIST_DIRECTORY, fstest::core::kShareAll, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
  ASSERT_TRUE(root_dir.ok()) << fstest::core::FormatWin32Error(root_dir.error);
  *root_out = std::move(*root_dir.value);
  notify_guard->handle = root_out->get();
  notify_guard->req = std::make_unique<AsyncRequest>(4096u);
  ASSERT_TRUE(notify_guard->req->valid());
  ASSERT_NO_FATAL_FAILURE(ArmBatchSizeNotify(root_out->get(), notify_guard));
}

void CollectBatchSizeNotifyUntil(HANDLE root_dir, AsyncRequestGuard *guard,
                                 std::wstring_view stop_leaf, DWORD timeout_ms,
                                 std::vector<NotifyRecord> *seen_out) {
  if (seen_out != nullptr) {
    seen_out->clear();
  }
  const DWORD notify_wait_ms = (std::min)(timeout_ms, DWORD{5000});
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0u;
    ASSERT_TRUE(WaitOverlappedError(root_dir, guard->req.get(), notify_wait_ms,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(err);
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(guard->req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    bool found = false;
    for (const NotifyRecord &rec : records) {
      if (seen_out != nullptr) {
        seen_out->push_back(rec);
      }
      if (rec.action == FILE_ACTION_MODIFIED &&
          fstest::core::EqualsIgnoreCase(rec.name, stop_leaf)) {
        found = true;
      }
    }
    if (found) {
      return;
    }
    ASSERT_NO_FATAL_FAILURE(ArmBatchSizeNotify(root_dir, guard));
  }
  FAIL() << "Did not observe FILE_NOTIFY_CHANGE_SIZE for "
         << fstest::core::WideToUtf8(stop_leaf);
}

void WriteSyncBytesAtOffset(HANDLE h, LONGLONG offset, DWORD length) {
  LARGE_INTEGER pos{};
  pos.QuadPart = offset;
  ASSERT_NE(::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  std::vector<uint8_t> data(length, 0x3Cu);
  DWORD written = 0u;
  ASSERT_NE(::WriteFile(h, data.data(), length, &written, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, length);
}

void ExpectSizeQueryResult(const SizeQueryResult &res, LONGLONG expected_eof) {
  const NTSTATUS status = res.status.load(std::memory_order_acquire);
  EXPECT_EQ(status, STATUS_SUCCESS) << fstest::core::FormatNtStatus(status);
  EXPECT_EQ(res.end_of_file.load(std::memory_order_acquire), expected_eof);
  EXPECT_EQ(res.allocation_size.load(std::memory_order_acquire), expected_eof);
}

void RunBatchedWriteSizeNotifyCase(
    const char *label, fstest::nt::FileInfoClass info_class,
    ULONG write_flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET,
    LONGLONG write_end_offset = kBatchExtendedFileSize) {
  SCOPED_TRACE(label);
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_notify.bin";
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker write_worker(wait_ms);
    ScopedWorker q2_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<BatchWriteResult> write_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &write_worker, &guard, &write_res));
    std::shared_ptr<SizeQueryResult> q2_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(env, handles.query_h,
                                                  info_class, wait_ms,
                                                  &q2_worker, &guard, &q2_res));
    ASSERT_LT(guard.first_ev->serial, guard.query2_ev->serial);

    // Pack uncontended [W, Q] where W extends 4096 -> 8192 and Q already
    // reports 8192. Promoting Q must still return 8192 to Q's caller without
    // publishing 8192 over Fcb->FileSize ahead of W and suppressing W's
    // FILE_NOTIFY_CHANGE_SIZE notification.
    std::vector<uint8_t> batch;
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/true,
                                   write_flags, write_end_offset);
    AppendSizeQueryReplyFrame(&batch, info_class, guard.query2_ev->serial,
                              kBatchExtendedFileSize, /*pad_to_8=*/false);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(write_worker.Join(wait_ms));
    ASSERT_TRUE(q2_worker.Join(wait_ms));

    EXPECT_TRUE(write_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               write_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(write_res->bytes.load(std::memory_order_acquire),
              kBatchWriteLength);
    ExpectSizeQueryResult(*q2_res, kBatchExtendedFileSize);
  }

  ASSERT_NO_FATAL_FAILURE(ExpectBatchWriteFinalPosition(handles.op_h->get()));
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kLeaf, wait_ms, /*seen_out=*/nullptr));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

void RunBatchedFileAllShrinkBeforeWriteCase() {
  SCOPED_TRACE("FileAllShrinkThenWriteThenStdInfo");
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_shrink.bin";
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->target_std_info_eof = kBatchLargeFileSize;
    env.st->map_std_info_eof = kBatchLargeFileSize;
  }

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  // Seed cached Fcb->FileSize to 16384 so W_A (4096 -> 8192) is below the
  // initial cached size and only becomes extending after FileAll_A(4096) runs.
  const auto seeded = fstest::core::QueryStandardInfo(handles.probe_h->get());
  ASSERT_TRUE(seeded.ok()) << fstest::core::FormatNtStatus(seeded.status);
  ASSERT_EQ(seeded.value->end_of_file.QuadPart, kBatchLargeFileSize);
  LARGE_INTEGER seek_pos{};
  seek_pos.QuadPart = kBatchWriteOffset;
  ASSERT_NE(
      ::SetFilePointerEx(handles.op_h->get(), seek_pos, nullptr, FILE_BEGIN),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker qa_worker(wait_ms);
    ScopedWorker write_worker(wait_ms);
    ScopedWorker q2_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<SizeQueryResult> qa_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h, fstest::nt::FileInfoClass::FileAllInformation,
        wait_ms, &qa_worker, &guard, &qa_res));
    std::shared_ptr<BatchWriteResult> write_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &write_worker, &guard, &write_res));
    std::shared_ptr<SizeQueryResult> q2_res;
    ASSERT_NO_FATAL_FAILURE(
        StartAndHoldThirdStdInfo(env, handles.map_h, kBatchMapCtx, wait_ms,
                                 &q2_worker, &guard, &q2_res));
    ASSERT_LT(guard.query2_ev->serial, guard.first_ev->serial);
    ASSERT_LT(guard.first_ev->serial, guard.query3_ev->serial);

    // [FileAll_A(4096), W_A(end=8192), FileStandard_A(8192)]: the promoted
    // FileStandard_A must still return 8192 without preempting FileAll_A(4096),
    // so FileAll_A lowers cached FileSize to 4096 and W_A emits
    // FILE_NOTIFY_CHANGE_SIZE.
    std::vector<uint8_t> batch;
    AppendSizeQueryReplyFrame(
        &batch, fstest::nt::FileInfoClass::FileAllInformation,
        guard.query2_ev->serial, kBatchInitialFileSize, /*pad_to_8=*/true);
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/true);
    AppendStdInfoReplyFrame(&batch, guard.query3_ev->serial,
                            kBatchExtendedFileSize, /*pad_to_8=*/false);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(qa_worker.Join(wait_ms));
    ASSERT_TRUE(write_worker.Join(wait_ms));
    ASSERT_TRUE(q2_worker.Join(wait_ms));

    ExpectSizeQueryResult(*qa_res, kBatchInitialFileSize);
    EXPECT_TRUE(write_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               write_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(write_res->bytes.load(std::memory_order_acquire),
              kBatchWriteLength);
    ExpectSizeQueryResult(*q2_res, kBatchExtendedFileSize);
  }

  ASSERT_NO_FATAL_FAILURE(ExpectBatchWriteFinalPosition(handles.op_h->get()));
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kLeaf, wait_ms, /*seen_out=*/nullptr));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

TEST(DokanEventResultSuite,
     BatchedReplyPreservesSizeNotificationForExtendingWrite) {
  ASSERT_NO_FATAL_FAILURE(RunBatchedWriteSizeNotifyCase(
      "FileStandardInformation",
      fstest::nt::FileInfoClass::FileStandardInformation));
  ASSERT_NO_FATAL_FAILURE(RunBatchedWriteSizeNotifyCase(
      "FileNetworkOpenInformation",
      fstest::nt::FileInfoClass::FileNetworkOpenInformation));
  // Non-append extending writes still act as size barriers when HAS_END_OFFSET
  // is clear (EndOffset == 0) or when EndOffset is smaller than start + len.
  ASSERT_NO_FATAL_FAILURE(RunBatchedWriteSizeNotifyCase(
      "FileStandard_NoHasEndOffset",
      fstest::nt::FileInfoClass::FileStandardInformation, /*write_flags=*/0u,
      /*write_end_offset=*/0));
  ASSERT_NO_FATAL_FAILURE(RunBatchedWriteSizeNotifyCase(
      "FileStandard_SmallerEndOffset",
      fstest::nt::FileInfoClass::FileStandardInformation,
      DOKAN_WRITE_REPLY_HAS_END_OFFSET,
      static_cast<LONGLONG>(kBatchWriteLength)));
  ASSERT_NO_FATAL_FAILURE(RunBatchedFileAllShrinkBeforeWriteCase());
}

void RunBatchedEarlierQueryBeforeInPlaceWriteCase(
    const char *label, fstest::nt::FileInfoClass first_query_class) {
  SCOPED_TRACE(label);
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_inplace.bin";
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  auto peer_open =
      OpenNtObject(env.nt_prefix + kBatchPeerName,
                   FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(peer_open.ok()) << fstest::core::FormatNtStatus(peer_open.status);
  auto peer_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*peer_open.value));
  const auto peer_seed = fstest::core::QueryStandardInfo(peer_h->get());
  ASSERT_TRUE(peer_seed.ok()) << fstest::core::FormatNtStatus(peer_seed.status);
  ASSERT_EQ(peer_seed.value->end_of_file.QuadPart, kBatchInitialFileSize);

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker qa_worker(wait_ms);
    ScopedWorker write_worker(wait_ms);
    ScopedWorker qb_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<SizeQueryResult> qa_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(env, handles.query_h,
                                                  first_query_class, wait_ms,
                                                  &qa_worker, &guard, &qa_res));
    std::shared_ptr<BatchWriteResult> write_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &write_worker, &guard, &write_res));
    std::shared_ptr<SizeQueryResult> qb_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldThirdStdInfo(
        env, peer_h, kBatchPeerCtx, wait_ms, &qb_worker, &guard, &qb_res));
    ASSERT_LT(guard.query2_ev->serial, guard.first_ev->serial);
    ASSERT_LT(guard.first_ev->serial, guard.query3_ev->serial);

    // [Q_A(16384), W_A(end=8192), Q_B(4096)] with A's cached FileSize still at
    // 4096: the trailing unrelated Q_B must not invalidate the earlier Q_A, so
    // Q_A publishes 16384 before W_A completes and W_A stays a covered in-place
    // write without emitting a spurious FILE_NOTIFY_CHANGE_SIZE.
    std::vector<uint8_t> batch;
    AppendSizeQueryReplyFrame(&batch, first_query_class,
                              guard.query2_ev->serial, kBatchLargeFileSize,
                              /*pad_to_8=*/true);
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/true);
    AppendStdInfoReplyFrame(&batch, guard.query3_ev->serial,
                            kBatchInitialFileSize, /*pad_to_8=*/false);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(qa_worker.Join(wait_ms));
    ASSERT_TRUE(write_worker.Join(wait_ms));
    ASSERT_TRUE(qb_worker.Join(wait_ms));

    ExpectSizeQueryResult(*qa_res, kBatchLargeFileSize);
    EXPECT_TRUE(write_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               write_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(write_res->bytes.load(std::memory_order_acquire),
              kBatchWriteLength);
    ExpectSizeQueryResult(*qb_res, kBatchInitialFileSize);
  }

  ASSERT_NO_FATAL_FAILURE(ExpectBatchWriteFinalPosition(handles.op_h->get()));

  // Emit a synchronous sentinel FILE_NOTIFY_CHANGE_SIZE on batch_peer.bin
  // (4096 + 16 = 4112 > 4096) and verify batch_inplace.bin did not notify.
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h->get(), kBatchInitialFileSize, 16u));
  std::vector<NotifyRecord> seen;
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kBatchPeerName, wait_ms, &seen));
  for (const NotifyRecord &rec : seen) {
    EXPECT_FALSE(fstest::core::EqualsIgnoreCase(rec.name, kLeaf))
        << "In-place write after earlier 16384-byte query spuriously emitted "
           "FILE_NOTIFY_CHANGE_SIZE";
  }

  // Confirm extending batch_inplace.bin past 16384 still notifies.
  env.st->auto_ack_target_writes.store(true, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(ArmBatchSizeNotify(root_dir.get(), &notify_guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(handles.op_h->get(), kBatchLargeFileSize, 16u));
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kLeaf, wait_ms, /*seen_out=*/nullptr));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

void OpenAndSeedPeerFile(const ReplyBatchMountHarness &env,
                         std::shared_ptr<fstest::core::UniqueHandle> *out) {
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  auto peer_open =
      OpenNtObject(env.nt_prefix + kBatchPeerName,
                   FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(peer_open.ok()) << fstest::core::FormatNtStatus(peer_open.status);
  auto peer_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*peer_open.value));
  const auto peer_seed = fstest::core::QueryStandardInfo(peer_h->get());
  ASSERT_TRUE(peer_seed.ok()) << fstest::core::FormatNtStatus(peer_seed.status);
  ASSERT_EQ(peer_seed.value->end_of_file.QuadPart, kBatchInitialFileSize);
  *out = std::move(peer_h);
}

void ExpectNoSizeNotifyThenPositiveGrowth(const ReplyBatchMountHarness &env,
                                          HANDLE root_dir,
                                          AsyncRequestGuard *notify_guard,
                                          HANDLE peer_h, HANDLE target_h,
                                          std::wstring_view target_leaf,
                                          DWORD wait_ms) {
  // Emit a synchronous sentinel FILE_NOTIFY_CHANGE_SIZE on batch_peer.bin
  // (4096 + 16 = 4112 > 4096) and verify target_leaf did not notify.
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h, kBatchInitialFileSize, 16u));
  std::vector<NotifyRecord> seen;
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir, notify_guard, kBatchPeerName, wait_ms, &seen));
  for (const NotifyRecord &rec : seen) {
    EXPECT_FALSE(fstest::core::EqualsIgnoreCase(rec.name, target_leaf))
        << "In-place write after earlier 16384-byte query spuriously emitted "
           "FILE_NOTIFY_CHANGE_SIZE";
  }

  // Confirm extending target_leaf past 16384 still notifies.
  env.st->auto_ack_target_writes.store(true, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(ArmBatchSizeNotify(root_dir, notify_guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(target_h, kBatchLargeFileSize, 16u));
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir, notify_guard, target_leaf, wait_ms, /*seen_out=*/nullptr));
}

void StartAndHoldSetEndOfFile(
    const ReplyBatchMountHarness &env,
    const std::shared_ptr<fstest::core::UniqueHandle> &seteof_h, DWORD wait_ms,
    ScopedWorker *worker, HeldBatchRepliesGuard *guard,
    std::shared_ptr<BatchSubmitResult> *res_out) {
  auto res = std::make_shared<BatchSubmitResult>();
  ASSERT_TRUE(res->Init());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->set_eof_held.get());
    env.st->hold_set_eof = true;
  }
  ASSERT_TRUE(worker->Start([seteof_h, res] {
    const auto r = fstest::core::SetEndOfFileNt(seteof_h->get(), 1024);
    res->status.store(r.status, std::memory_order_release);
    ::SetEvent(res->done.get());
  }));
  HANDLE waits[2] = {env.st->set_eof_held.get(), res->done.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms), WAIT_OBJECT_0)
      << "SetEndOfFile completed before pump held it; status="
      << fstest::core::FormatNtStatus(
             res->status.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard->set_eof_ev = env.st->held_set_eof_ev;
    env.st->held_set_eof_ev.reset();
  }
  ASSERT_TRUE(guard->set_eof_ev.has_value());
  *res_out = std::move(res);
}

void StartAndHoldCoveredWrite(
    const ReplyBatchMountHarness &env,
    const std::shared_ptr<fstest::core::UniqueHandle> &w1_h, DWORD wait_ms,
    ScopedWorker *worker, HeldBatchRepliesGuard *guard,
    std::shared_ptr<BatchWriteResult> *res_out) {
  auto res = std::make_shared<BatchWriteResult>();
  ASSERT_TRUE(res->Init());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->covered_write_held.get());
    env.st->hold_covered_write = true;
  }
  ASSERT_TRUE(worker->Start([w1_h, res] {
    std::vector<uint8_t> data(kBatchCoveredWriteLength, 0x2Bu);
    DWORD written = 0u;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::WriteFile(w1_h->get(), data.data(),
                                kBatchCoveredWriteLength, &written, nullptr);
    res->ok.store(ok != FALSE, std::memory_order_release);
    if (ok == FALSE) {
      res->err.store(::GetLastError(), std::memory_order_release);
    }
    res->bytes.store(written, std::memory_order_release);
    ::SetEvent(res->done.get());
  }));
  HANDLE waits[2] = {env.st->covered_write_held.get(), res->done.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms), WAIT_OBJECT_0)
      << "Covered write completed before pump held it; err="
      << fstest::core::FormatWin32Error(
             res->err.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard->covered_write_ev = env.st->held_covered_write_ev;
    env.st->held_covered_write_ev.reset();
  }
  ASSERT_TRUE(guard->covered_write_ev.has_value());
  *res_out = std::move(res);
}

void RunBatchedFailedResizeBeforeCoveredWriteCase() {
  SCOPED_TRACE("FailedSetEofThenCoveredWriteThenQueryThenWrite");
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_failed_resize.bin";
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  constexpr ACCESS_MASK kWriteAccess =
      FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(
      OpenBatchTargetHandles(env, kLeaf, kWriteAccess, &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  const std::wstring nt_file = env.nt_prefix + kLeaf;
  auto seteof_open =
      OpenNtObject(nt_file, kWriteAccess, fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(seteof_open.ok())
      << fstest::core::FormatNtStatus(seteof_open.status);
  auto seteof_h = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*seteof_open.value));
  auto w1_open =
      OpenNtObject(nt_file, kWriteAccess, fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(w1_open.ok()) << fstest::core::FormatNtStatus(w1_open.status);
  auto w1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*w1_open.value));

  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker seteof_worker(wait_ms);
    ScopedWorker w1_worker(wait_ms);
    ScopedWorker q_worker(wait_ms);
    ScopedWorker w2_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<BatchSubmitResult> seteof_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSetEndOfFile(
        env, seteof_h, wait_ms, &seteof_worker, &guard, &seteof_res));
    std::shared_ptr<BatchWriteResult> w1_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldCoveredWrite(
        env, w1_h, wait_ms, &w1_worker, &guard, &w1_res));
    std::shared_ptr<SizeQueryResult> q_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h,
        fstest::nt::FileInfoClass::FileStandardInformation, wait_ms, &q_worker,
        &guard, &q_res));
    std::shared_ptr<BatchWriteResult> w2_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &w2_worker, &guard, &w2_res));

    ASSERT_LT(guard.set_eof_ev->serial, guard.covered_write_ev->serial);
    ASSERT_LT(guard.covered_write_ev->serial, guard.query2_ev->serial);
    ASSERT_LT(guard.query2_ev->serial, guard.first_ev->serial);

    // [failed SetEOF, W1(0..2048), FileStandard(16384), W2(4096..8192)] on A
    // (cached 4096): SetEOF's failure releases the sole PendingOverwriteCount
    // reservation without bumping SizeEpoch, so covered W1 does not bump
    // SizeEpoch either, Q must still publish 16384, and W2 must not emit a
    // spurious FILE_NOTIFY_CHANGE_SIZE.
    std::vector<uint8_t> batch;
    EVENT_INFORMATION seteof_hdr{};
    seteof_hdr.SerialNumber = guard.set_eof_ev->serial;
    seteof_hdr.Status = STATUS_ACCESS_DENIED;
    AppendReplyBatchFrame(&batch, seteof_hdr, nullptr, 0u, /*pad_to_8=*/true);

    EVENT_INFORMATION w1_hdr{};
    w1_hdr.SerialNumber = guard.covered_write_ev->serial;
    w1_hdr.Status = STATUS_SUCCESS;
    w1_hdr.BufferLength = 0u;
    w1_hdr.Operation.Write.BytesWritten = kBatchCoveredWriteLength;
    w1_hdr.Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
    w1_hdr.Operation.Write.EndOffset.QuadPart =
        static_cast<LONGLONG>(kBatchCoveredWriteLength);
    AppendReplyBatchFrame(&batch, w1_hdr, nullptr, 0u, /*pad_to_8=*/true);

    AppendStdInfoReplyFrame(&batch, guard.query2_ev->serial,
                            kBatchLargeFileSize, /*pad_to_8=*/true);
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/false);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(seteof_worker.Join(wait_ms));
    ASSERT_TRUE(w1_worker.Join(wait_ms));
    ASSERT_TRUE(q_worker.Join(wait_ms));
    ASSERT_TRUE(w2_worker.Join(wait_ms));

    const NTSTATUS seteof_status =
        seteof_res->status.load(std::memory_order_acquire);
    EXPECT_EQ(seteof_status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(seteof_status);
    EXPECT_TRUE(w1_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               w1_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(w1_res->bytes.load(std::memory_order_acquire),
              kBatchCoveredWriteLength);
    ExpectSizeQueryResult(*q_res, kBatchLargeFileSize);
    EXPECT_TRUE(w2_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               w2_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(w2_res->bytes.load(std::memory_order_acquire), kBatchWriteLength);
  }

  ASSERT_NO_FATAL_FAILURE(ExpectBatchWriteFinalPosition(handles.op_h->get()));
  ASSERT_NO_FATAL_FAILURE(ExpectNoSizeNotifyThenPositiveGrowth(
      env, root_dir.get(), &notify_guard, peer_h->get(), handles.op_h->get(),
      kLeaf, wait_ms));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  w1_h.reset();
  seteof_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

void RunBatchedNonZeroSuccessFileAllBeforeStdInfoCase() {
  SCOPED_TRACE("NonZeroSuccessFileAllThenStdInfoThenWrite");
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_fileall_nz.bin";
  constexpr LONGLONG kRejectedFileAllSize = kBatchInitialFileSize / 2;
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker qa_worker(wait_ms);
    ScopedWorker q2_worker(wait_ms);
    ScopedWorker write_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<SizeQueryResult> qa_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h, fstest::nt::FileInfoClass::FileAllInformation,
        wait_ms, &qa_worker, &guard, &qa_res));
    std::shared_ptr<SizeQueryResult> q2_res;
    ASSERT_NO_FATAL_FAILURE(
        StartAndHoldThirdStdInfo(env, handles.map_h, kBatchMapCtx, wait_ms,
                                 &q2_worker, &guard, &q2_res));
    std::shared_ptr<BatchWriteResult> write_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &write_worker, &guard, &write_res));
    ASSERT_LT(guard.query2_ev->serial, guard.query3_ev->serial);
    ASSERT_LT(guard.query3_ev->serial, guard.first_ev->serial);

    // [FileAll_A(STATUS_OBJECT_NAME_EXISTS, 2048), FileStandard_A(16384),
    // W_A(end=8192)] with cached FileSize at 4096: the rejected non-zero
    // NT_SUCCESS FileAll_A must not act as a SizeEpoch barrier for the promoted
    // FileStandard_A, so FileStandard_A publishes 16384 and W_A stays in-place
    // without emitting FILE_NOTIFY_CHANGE_SIZE.
    std::vector<uint8_t> batch;
    AppendFileAllSizeReplyFrame(&batch, guard.query2_ev->serial,
                                kRejectedFileAllSize, /*pad_to_8=*/true,
                                STATUS_OBJECT_NAME_EXISTS);
    AppendStdInfoReplyFrame(&batch, guard.query3_ev->serial,
                            kBatchLargeFileSize, /*pad_to_8=*/true);
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/false);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(qa_worker.Join(wait_ms));
    ASSERT_TRUE(q2_worker.Join(wait_ms));
    ASSERT_TRUE(write_worker.Join(wait_ms));

    const NTSTATUS qa_status = qa_res->status.load(std::memory_order_acquire);
    EXPECT_EQ(qa_status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(qa_status);
    EXPECT_EQ(qa_res->end_of_file.load(std::memory_order_acquire), -1);
    ExpectSizeQueryResult(*q2_res, kBatchLargeFileSize);
    EXPECT_TRUE(write_res->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               write_res->err.load(std::memory_order_acquire));
    EXPECT_EQ(write_res->bytes.load(std::memory_order_acquire),
              kBatchWriteLength);
  }

  ASSERT_NO_FATAL_FAILURE(ExpectBatchWriteFinalPosition(handles.op_h->get()));
  ASSERT_NO_FATAL_FAILURE(ExpectNoSizeNotifyThenPositiveGrowth(
      env, root_dir.get(), &notify_guard, peer_h->get(), handles.op_h->get(),
      kLeaf, wait_ms));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

TEST(DokanEventResultSuite,
     BatchedReplyPreservesEarlierQueryBeforeInPlaceWrite) {
  ASSERT_NO_FATAL_FAILURE(RunBatchedEarlierQueryBeforeInPlaceWriteCase(
      "FileStandardInformation",
      fstest::nt::FileInfoClass::FileStandardInformation));
  ASSERT_NO_FATAL_FAILURE(RunBatchedEarlierQueryBeforeInPlaceWriteCase(
      "FileAllInformation", fstest::nt::FileInfoClass::FileAllInformation));
  ASSERT_NO_FATAL_FAILURE(RunBatchedFailedResizeBeforeCoveredWriteCase());
  ASSERT_NO_FATAL_FAILURE(RunBatchedNonZeroSuccessFileAllBeforeStdInfoCase());
}

struct NonBarrierWriteCase {
  const char *name;
  ULONG buf_len;
  ULONG bytes_written;
  ULONG flags;
  LONGLONG end_offset;
  LONGLONG eof;
  LONGLONG alloc;
  bool expect_w1_ok;
  DWORD expected_w1_bytes;
};

void RunBatchedNonBarrierWriteCase(const NonBarrierWriteCase &tc) {
  SCOPED_TRACE(tc.name);
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_nonbarrier.bin";
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  constexpr ACCESS_MASK kWriteAccess =
      FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(
      OpenBatchTargetHandles(env, kLeaf, kWriteAccess, &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  auto w1_open = OpenNtObject(env.nt_prefix + kLeaf, kWriteAccess,
                              fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(w1_open.ok()) << fstest::core::FormatNtStatus(w1_open.status);
  auto w1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*w1_open.value));

  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker w1_worker(wait_ms);
    ScopedWorker q_worker(wait_ms);
    ScopedWorker w2_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<BatchWriteResult> w1_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldCoveredWrite(
        env, w1_h, wait_ms, &w1_worker, &guard, &w1_res));
    std::shared_ptr<SizeQueryResult> q_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h,
        fstest::nt::FileInfoClass::FileStandardInformation, wait_ms, &q_worker,
        &guard, &q_res));
    std::shared_ptr<BatchWriteResult> w2_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
        env, handles.op_h, wait_ms, &w2_worker, &guard, &w2_res));
    ASSERT_LT(guard.covered_write_ev->serial, guard.query2_ev->serial);
    ASSERT_LT(guard.query2_ev->serial, guard.first_ev->serial);

    // [W1 (non-barrier), FileStandard(16384), W2(4096..8192)]: Q must still
    // publish 16384 so W2 does not emit FILE_NOTIFY_CHANGE_SIZE.
    std::vector<uint8_t> batch;
    EVENT_INFORMATION w1_hdr{};
    w1_hdr.SerialNumber = guard.covered_write_ev->serial;
    w1_hdr.Status = STATUS_SUCCESS;
    w1_hdr.BufferLength = tc.buf_len;
    w1_hdr.Operation.Write.BytesWritten = tc.bytes_written;
    w1_hdr.Operation.Write.Flags = tc.flags;
    w1_hdr.Operation.Write.EndOffset.QuadPart = tc.end_offset;
    w1_hdr.Operation.Write.EndOfFile.QuadPart = tc.eof;
    w1_hdr.Operation.Write.AllocationSize.QuadPart = tc.alloc;
    constexpr uint8_t kDummy[4] = {1u, 2u, 3u, 4u};
    AppendReplyBatchFrame(&batch, w1_hdr, tc.buf_len > 0u ? kDummy : nullptr,
                          tc.buf_len, /*pad_to_8=*/true);
    AppendStdInfoReplyFrame(&batch, guard.query2_ev->serial,
                            kBatchLargeFileSize, /*pad_to_8=*/true);
    AppendExtendingWriteReplyFrame(&batch, *guard.first_ev, /*pad_to_8=*/false);
    env.st->suppress_target_std_info.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(w1_worker.Join(wait_ms));
    ASSERT_TRUE(q_worker.Join(wait_ms));
    ASSERT_TRUE(w2_worker.Join(wait_ms));

    EXPECT_EQ(w1_res->ok.load(std::memory_order_acquire), tc.expect_w1_ok);
    if (tc.expect_w1_ok) {
      EXPECT_EQ(w1_res->bytes.load(std::memory_order_acquire),
                tc.expected_w1_bytes);
    } else {
      EXPECT_EQ(w1_res->err.load(std::memory_order_acquire),
                static_cast<DWORD>(ERROR_INVALID_PARAMETER));
    }
    ExpectSizeQueryResult(*q_res, kBatchLargeFileSize);
    EXPECT_TRUE(w2_res->ok.load(std::memory_order_acquire));
  }

  ASSERT_NO_FATAL_FAILURE(ExpectNoSizeNotifyThenPositiveGrowth(
      env, root_dir.get(), &notify_guard, peer_h->get(), handles.op_h->get(),
      kLeaf, wait_ms));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  w1_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

struct BarrierWriteCase {
  const char *name;
  ULONG flags;
  LONGLONG eof;
  LONGLONG alloc;
  bool expect_w1_notify;
  LONGLONG probe_offset;
};

void RunBatchedWriteBarrierCase(const BarrierWriteCase &tc) {
  SCOPED_TRACE(tc.name);
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_wbarrier.bin";
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  constexpr ACCESS_MASK kWriteAccess =
      FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(
      OpenBatchTargetHandles(env, kLeaf, kWriteAccess, &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  auto w1_open = OpenNtObject(env.nt_prefix + kLeaf, kWriteAccess,
                              fstest::core::kShareAll, kFileOpts);
  ASSERT_TRUE(w1_open.ok()) << fstest::core::FormatNtStatus(w1_open.status);
  auto w1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*w1_open.value));
  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  {
    ScopedWorker w1_worker(wait_ms);
    ScopedWorker q_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::shared_ptr<BatchWriteResult> w1_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldCoveredWrite(
        env, w1_h, wait_ms, &w1_worker, &guard, &w1_res));
    std::shared_ptr<SizeQueryResult> q_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h,
        fstest::nt::FileInfoClass::FileStandardInformation, wait_ms, &q_worker,
        &guard, &q_res));
    ASSERT_LT(guard.covered_write_ev->serial, guard.query2_ev->serial);

    std::vector<uint8_t> batch;
    EVENT_INFORMATION w1_hdr{};
    w1_hdr.SerialNumber = guard.covered_write_ev->serial;
    w1_hdr.Status = STATUS_SUCCESS;
    w1_hdr.Operation.Write.BytesWritten = kBatchCoveredWriteLength;
    w1_hdr.Operation.Write.Flags = tc.flags;
    w1_hdr.Operation.Write.EndOffset.QuadPart =
        static_cast<LONGLONG>(kBatchCoveredWriteLength);
    w1_hdr.Operation.Write.EndOfFile.QuadPart = tc.eof;
    w1_hdr.Operation.Write.AllocationSize.QuadPart = tc.alloc;
    AppendReplyBatchFrame(&batch, w1_hdr, nullptr, 0u, /*pad_to_8=*/true);
    AppendStdInfoReplyFrame(&batch, guard.query2_ev->serial,
                            kBatchLargeFileSize, /*pad_to_8=*/false);
    env.st->suppress_target_std_info.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(w1_worker.Join(wait_ms));
    ASSERT_TRUE(q_worker.Join(wait_ms));
    EXPECT_TRUE(w1_res->ok.load(std::memory_order_acquire));
    ExpectSizeQueryResult(*q_res, kBatchLargeFileSize);
  }

  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h->get(), kBatchInitialFileSize, 16u));
  std::vector<NotifyRecord> seen;
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kBatchPeerName, wait_ms, &seen));
  bool saw_target = false;
  for (const NotifyRecord &rec : seen) {
    if (fstest::core::EqualsIgnoreCase(rec.name, kLeaf)) {
      saw_target = true;
    }
  }
  EXPECT_EQ(saw_target, tc.expect_w1_notify);

  // Writing 16 bytes at probe_offset (< 16384) must emit
  // FILE_NOTIFY_CHANGE_SIZE, proving Q(16384) was suppressed by W1's barrier.
  env.st->auto_ack_target_writes.store(true, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(ArmBatchSizeNotify(root_dir.get(), &notify_guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(handles.op_h->get(), tc.probe_offset, 16u));
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kLeaf, wait_ms, /*seen_out=*/nullptr));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  w1_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

TEST(DokanEventResultSuite, BatchedReplyWriteSizeBarrierClassification) {
  constexpr ULONG kHasEnd = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
  constexpr ULONG kHasSizes = DOKAN_WRITE_REPLY_HAS_SIZES;
  constexpr ULONG kGrowth = DOKAN_WRITE_REPLY_GROWTH_KNOWN;
  constexpr ULONG kExtended = DOKAN_WRITE_REPLY_EOF_EXTENDED;
  constexpr ULONG kAll = kHasEnd | kHasSizes | kGrowth | kExtended;

  constexpr NonBarrierWriteCase kNonBarriers[] = {
      {"zero_byte_write", 0u, 0u, kAll, 32768, 32768, 32768, true, 0u},
      {"oversized_write", 0u, kBatchCoveredWriteLength + 1u, kAll, 32768, 32768,
       32768, false, 0u},
      {"inbounds_buflen_write", 4u, kBatchCoveredWriteLength, kAll,
       kBatchCoveredWriteLength, 32768, 32768, false, 0u},
      {"invalid_flags_write", 0u, kBatchCoveredWriteLength, kExtended, 0, 0, 0,
       false, 0u},
      {"growth_known_unchanged", 0u, kBatchCoveredWriteLength,
       kHasEnd | kHasSizes | kGrowth, kBatchCoveredWriteLength,
       kBatchInitialFileSize, kBatchInitialFileSize, true,
       kBatchCoveredWriteLength},
  };
  for (const auto &tc : kNonBarriers) {
    ASSERT_NO_FATAL_FAILURE(RunBatchedNonBarrierWriteCase(tc));
  }

  constexpr BarrierWriteCase kBarriers[] = {
      {"has_sizes_eof_growth", kHasEnd | kHasSizes, 6000, 6000, true, 6000},
      {"has_sizes_alloc_only", kHasEnd | kHasSizes, kBatchInitialFileSize, 8192,
       false, kBatchInitialFileSize},
      {"sub_4k_eof_extended", kHasEnd | kGrowth | kExtended, 0, 0, true,
       kBatchInitialFileSize},
  };
  for (const auto &tc : kBarriers) {
    ASSERT_NO_FATAL_FAILURE(RunBatchedWriteBarrierCase(tc));
  }
}

// Exercises DokanGrowSizeBarrierTable (sys/event.c) with 18 distinct FCBs in a
// single reply batch (exceeding DOKAN_SIZE_BARRIER_STACK_MAX == 16), confirming
// barriers hold for both stack-copied (index 0) and overflow (indices 16, 17)
// FCBs while an unrelated peer FCB still publishes its size query.
TEST(DokanEventResultSuite, BatchedReplySizeBarrierTableGrowsPastStackMax) {
  constexpr size_t kNumFcbs = 18u;
  constexpr std::array<size_t, 3> kChecked = {0u, 16u, 17u};
  constexpr ULONG kFileOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{15000});

  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING,
                                    L"batch_grow_unused.bin", wait_ms));

  auto leaf_of = [](size_t i) {
    return L"batch_multi_" + std::to_wstring(i) + L".bin";
  };

  std::vector<std::shared_ptr<fstest::core::UniqueHandle>> w_handles;
  w_handles.reserve(kNumFcbs);
  for (size_t i = 0; i < kNumFcbs; ++i) {
    auto opened =
        OpenNtObject(env.nt_prefix + leaf_of(i),
                     FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     fstest::core::kShareAll, kFileOpts);
    ASSERT_TRUE(opened.ok()) << fstest::core::FormatNtStatus(opened.status);
    const auto seed = fstest::core::QueryStandardInfo(opened.value->get());
    ASSERT_TRUE(seed.ok());
    ASSERT_EQ(seed.value->end_of_file.QuadPart, kBatchInitialFileSize);
    LARGE_INTEGER pos{};
    pos.QuadPart = kBatchWriteOffset;
    ASSERT_NE(::SetFilePointerEx(opened.value->get(), pos, nullptr, FILE_BEGIN),
              FALSE);
    w_handles.push_back(
        std::make_shared<fstest::core::UniqueHandle>(std::move(*opened.value)));
  }

  std::array<std::shared_ptr<fstest::core::UniqueHandle>, 3> q_handles;
  for (size_t k = 0; k < kChecked.size(); ++k) {
    auto opened = OpenNtObject(env.nt_prefix + leaf_of(kChecked[k]),
                               FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               fstest::core::kShareAll, kFileOpts);
    ASSERT_TRUE(opened.ok()) << fstest::core::FormatNtStatus(opened.status);
    q_handles[k] =
        std::make_shared<fstest::core::UniqueHandle>(std::move(*opened.value));
  }
  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  {
    std::vector<std::unique_ptr<ScopedWorker>> w_workers;
    std::vector<std::unique_ptr<ScopedWorker>> q_workers;
    for (size_t i = 0; i < kNumFcbs; ++i) {
      w_workers.push_back(std::make_unique<ScopedWorker>(wait_ms));
    }
    for (size_t k = 0; k < 4u; ++k) {
      q_workers.push_back(std::make_unique<ScopedWorker>(wait_ms));
    }
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    std::vector<std::shared_ptr<BatchWriteResult>> w_results(kNumFcbs);
    std::vector<HeldBatchEvent> w_evs;
    for (size_t i = 0; i < kNumFcbs; ++i) {
      ASSERT_NO_FATAL_FAILURE(StartAndHoldExtendingWrite(
          env, w_handles[i], wait_ms, w_workers[i].get(), &guard, &w_results[i],
          kBatchMultiCtxBase + static_cast<ULONG64>(i)));
      w_evs.push_back(*guard.first_ev);
      guard.extra_evs.push_back(*guard.first_ev);
      guard.first_ev.reset();
    }

    std::array<std::shared_ptr<SizeQueryResult>, 4> q_results;
    std::vector<HeldBatchEvent> q_evs;
    for (size_t k = 0; k < kChecked.size(); ++k) {
      ASSERT_NO_FATAL_FAILURE(StartAndHoldThirdStdInfo(
          env, q_handles[k],
          kBatchMultiQueryCtxBase + static_cast<ULONG64>(kChecked[k]), wait_ms,
          q_workers[k].get(), &guard, &q_results[k]));
      q_evs.push_back(*guard.query3_ev);
      guard.extra_evs.push_back(*guard.query3_ev);
      guard.query3_ev.reset();
    }
    ASSERT_NO_FATAL_FAILURE(
        StartAndHoldThirdStdInfo(env, peer_h, kBatchPeerCtx, wait_ms,
                                 q_workers[3].get(), &guard, &q_results[3]));
    q_evs.push_back(*guard.query3_ev);
    guard.extra_evs.push_back(*guard.query3_ev);
    guard.query3_ev.reset();

    for (size_t i = 1; i < guard.extra_evs.size(); ++i) {
      ASSERT_LT(guard.extra_evs[i - 1u].serial, guard.extra_evs[i].serial);
    }

    std::vector<uint8_t> batch;
    for (const HeldBatchEvent &ev : w_evs) {
      AppendExtendingWriteReplyFrame(&batch, ev, /*pad_to_8=*/true);
    }
    for (size_t k = 0; k < q_evs.size(); ++k) {
      AppendStdInfoReplyFrame(&batch, q_evs[k].serial, kBatchLargeFileSize,
                              /*pad_to_8=*/(k + 1u < q_evs.size()));
    }
    env.st->suppress_target_std_info.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    for (size_t i = 0; i < kNumFcbs; ++i) {
      ASSERT_TRUE(w_workers[i]->Join(wait_ms));
      EXPECT_TRUE(w_results[i]->ok.load(std::memory_order_acquire));
      EXPECT_EQ(w_results[i]->bytes.load(std::memory_order_acquire),
                kBatchWriteLength);
    }
    for (size_t k = 0; k < 4u; ++k) {
      ASSERT_TRUE(q_workers[k]->Join(wait_ms));
      ExpectSizeQueryResult(*q_results[k], kBatchLargeFileSize);
    }
  }

  // Verify peer published 16384 (8192+16 does not notify) while indices 0, 16,
  // and 17 stayed at 8192 (8192+16 notifies for each).
  env.st->auto_ack_target_writes.store(true, std::memory_order_release);
  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));

  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h->get(), kBatchExtendedFileSize, 16u));
  for (size_t k = 0; k < kChecked.size(); ++k) {
    if (k > 0u) {
      ASSERT_NO_FATAL_FAILURE(
          ArmBatchSizeNotify(root_dir.get(), &notify_guard));
    }
    const size_t idx = kChecked[k];
    ASSERT_NO_FATAL_FAILURE(WriteSyncBytesAtOffset(
        w_handles[idx]->get(), kBatchExtendedFileSize, 16u));
    std::vector<NotifyRecord> seen;
    ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
        root_dir.get(), &notify_guard, leaf_of(idx), wait_ms, &seen));
    if (k == 0u) {
      for (const NotifyRecord &rec : seen) {
        EXPECT_FALSE(fstest::core::EqualsIgnoreCase(rec.name, kBatchPeerName))
            << "Unrelated peer FCB query was unexpectedly suppressed";
      }
    }
  }
  ASSERT_NO_FATAL_FAILURE(ArmBatchSizeNotify(root_dir.get(), &notify_guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h->get(), kBatchLargeFileSize, 16u));
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kBatchPeerName, wait_ms,
      /*seen_out=*/nullptr));

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  for (auto &qh : q_handles) {
    qh.reset();
  }
  w_handles.clear();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

void ExpectBatchAllocSizeBound(HANDLE lock_h, HANDLE oplock_h,
                               DWORD lock_offset, bool expect_at_most_offset,
                               DWORD wait_ms) {
  // Probe Fcb->AdvancedFCBHeader.AllocationSize via
  // FsRtlCheckLockForOplockRequest (sys/fscontrol.c).
  ASSERT_NE(::LockFile(lock_h, lock_offset, 0u, 1u, 0u), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  {
    AsyncRequestGuard op_guard;
    DWORD err = ERROR_SUCCESS;
    const auto started = StartPendingOplockRequest(
        oplock_h, OPLOCK_LEVEL_CACHE_READ, &op_guard, &err);
    if (expect_at_most_offset) {
      EXPECT_TRUE(started) << "Expected AllocationSize <= " << lock_offset
                           << "; err=" << fstest::core::FormatWin32Error(err);
      if (op_guard.req != nullptr && op_guard.req->pending) {
        EXPECT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 50u),
                  WAIT_TIMEOUT);
      }
    } else if (err == ERROR_IO_PENDING && op_guard.req != nullptr) {
      DWORD done_err = ERROR_SUCCESS;
      EXPECT_TRUE(WaitOverlappedError(oplock_h, op_guard.req.get(), wait_ms,
                                      &done_err));
      EXPECT_EQ(done_err, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
          << fstest::core::FormatWin32Error(done_err);
    } else {
      EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
          << fstest::core::FormatWin32Error(err);
    }
    op_guard.CancelAndDrain();
  }
  ASSERT_NE(::UnlockFile(lock_h, lock_offset, 0u, 1u, 0u), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
}

struct CreateSizeEffectCase {
  const char *name;
  ULONG disposition;
  ULONG create_info;
  ULONG create_flags;
  LONGLONG eof;
  LONGLONG alloc;
  bool expect_barrier;
  LONGLONG notify_probe_offset;
  NTSTATUS expected_create_status = STATUS_SUCCESS;
};

void RunBatchedCreateSizeEffectCase(const CreateSizeEffectCase &tc) {
  SCOPED_TRACE(tc.name);
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_create_eff.bin";
  constexpr ULONG kSyncOpts = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  const std::wstring nt_file = env.nt_prefix + kLeaf;
  auto op_open =
      OpenNtObject(nt_file, FILE_READ_DATA | SYNCHRONIZE,
                   fstest::core::kShareAll, fstest::nt::kFileNonDirectoryFile);
  ASSERT_TRUE(op_open.ok()) << fstest::core::FormatNtStatus(op_open.status);
  fstest::core::UniqueHandle oplock_h = std::move(*op_open.value);

  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  auto created_h = std::make_shared<fstest::core::UniqueHandle>();
  auto create_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto create_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(create_done->valid());

  {
    ScopedWorker create_worker(wait_ms);
    ScopedWorker q_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->first_held.get());
      env.st->hold_first = HoldFirstKind::kTargetCreate;
    }
    const ULONG disp = tc.disposition;
    ASSERT_TRUE(create_worker.Start(
        [nt_file, disp, created_h, create_status, create_done] {
          // Use NtCreateFile directly so FILE_OVERWRITE / FILE_SUPERSEDE reach
          // IRP_MJ_CREATE rather than Win32 TRUNCATE_EXISTING's SetAllocation.
          auto r = fstest::core::NtCreateFilePath(
              nt_file, DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
              FILE_ATTRIBUTE_NORMAL, fstest::core::kShareAll, disp, kSyncOpts);
          create_status->store(r.status, std::memory_order_release);
          if (r.ok()) {
            *created_h = std::move(*r.value);
          }
          ::SetEvent(create_done->get());
        }));
    HANDLE waits[2] = {env.st->first_held.get(), create_done->get()};
    ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms),
              WAIT_OBJECT_0);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.first_ev = env.st->held_first_ev;
      env.st->held_first_ev.reset();
    }
    ASSERT_TRUE(guard.first_ev.has_value());

    std::shared_ptr<SizeQueryResult> q_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h,
        fstest::nt::FileInfoClass::FileStandardInformation, wait_ms, &q_worker,
        &guard, &q_res));
    ASSERT_LT(guard.first_ev->serial, guard.query2_ev->serial);

    std::vector<uint8_t> batch;
    EVENT_INFORMATION c_hdr{};
    c_hdr.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    c_hdr.SerialNumber = guard.first_ev->serial;
    c_hdr.Context = kBatchTargetCtx;
    c_hdr.Status = STATUS_SUCCESS;
    c_hdr.Operation.Create.Flags = tc.create_flags;
    c_hdr.Operation.Create.Information = tc.create_info;
    c_hdr.Operation.Create.EndOfFile.QuadPart = tc.eof;
    c_hdr.Operation.Create.AllocationSize.QuadPart = tc.alloc;
    AppendReplyBatchFrame(&batch, c_hdr, nullptr, 0u, /*pad_to_8=*/true);
    AppendStdInfoReplyFrame(&batch, guard.query2_ev->serial,
                            kBatchLargeFileSize, /*pad_to_8=*/false);
    env.st->suppress_target_std_info.store(true, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
        env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));

    ASSERT_TRUE(create_worker.Join(wait_ms));
    ASSERT_TRUE(q_worker.Join(wait_ms));
    EXPECT_EQ(create_status->load(std::memory_order_acquire),
              tc.expected_create_status)
        << fstest::core::FormatNtStatus(
               create_status->load(std::memory_order_acquire));
    ExpectSizeQueryResult(*q_res, kBatchLargeFileSize);
  }
  created_h->reset();

  // Overwrite/supersede resets FileSize to 0 while leaving AllocationSize
  // untouched (4096), so probing AllocationSize at 12288 distinguishes a
  // suppressed Q(16384) (Alloc <= 8192) from a published Q(16384) (16384).
  ASSERT_NO_FATAL_FAILURE(ExpectBatchAllocSizeBound(
      handles.op_h->get(), oplock_h.get(), /*lock_offset=*/12288u,
      /*expect_at_most_offset=*/tc.expect_barrier, wait_ms));

  env.st->auto_ack_target_writes.store(true, std::memory_order_release);
  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(handles.op_h->get(), tc.notify_probe_offset, 16u));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h->get(), kBatchInitialFileSize, 16u));
  std::vector<NotifyRecord> seen;
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kBatchPeerName, wait_ms, &seen));
  bool saw_target = false;
  for (const NotifyRecord &rec : seen) {
    if (fstest::core::EqualsIgnoreCase(rec.name, kLeaf)) {
      saw_target = true;
    }
  }
  EXPECT_EQ(saw_target, tc.expect_barrier);

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  oplock_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

// Exercises DokanClassifyCreateSizeEffect (sys/event.c) for batched
// FILE_OVERWRITTEN, FILE_SUPERSEDED, and DOKAN_CREATE_REPLY_HAS_SIZES replies.
TEST(DokanEventResultSuite, BatchedReplyCreateSizeEffectBarriers) {
  constexpr ULONG kHasSizes = DOKAN_CREATE_REPLY_HAS_SIZES;
  constexpr CreateSizeEffectCase kCases[] = {
      {"file_overwrite", fstest::nt::kFileOverwrite,
       static_cast<ULONG>(fstest::nt::kFileOverwritten), 0u, 0, 0, true, 0},
      {"file_overwrite_if", fstest::nt::kFileOverwriteIf,
       static_cast<ULONG>(fstest::nt::kFileOverwritten), 0u, 0, 0, true, 0},
      {"file_supersede", fstest::nt::kFileSupersede,
       static_cast<ULONG>(fstest::nt::kFileSuperseded), 0u, 0, 0, true, 0},
      {"has_sizes_diff_eof", fstest::nt::kFileOpen,
       static_cast<ULONG>(fstest::nt::kFileOpened), kHasSizes, 8192, 8192, true,
       8192},
      {"has_sizes_diff_alloc", fstest::nt::kFileOpen,
       static_cast<ULONG>(fstest::nt::kFileOpened), kHasSizes,
       kBatchInitialFileSize, 8192, true, 8192},
      {"has_sizes_same", fstest::nt::kFileOpen,
       static_cast<ULONG>(fstest::nt::kFileOpened), kHasSizes,
       kBatchInitialFileSize, kBatchInitialFileSize, false, 8192},
      {"plain_open", fstest::nt::kFileOpen,
       static_cast<ULONG>(fstest::nt::kFileOpened), 0u, 0, 0, false, 8192},
      {"rejected_info_has_sizes", fstest::nt::kFileOpen,
       static_cast<ULONG>(fstest::nt::kFileCreated), kHasSizes, 8192, 8192,
       false, 8192, STATUS_INVALID_PARAMETER},
  };
  for (const auto &tc : kCases) {
    ASSERT_NO_FATAL_FAILURE(RunBatchedCreateSizeEffectCase(tc));
  }
}

struct HeldTargetCreateResult {
  fstest::core::UniqueHandle done;
  fstest::core::UniqueHandle handle;
  std::atomic<NTSTATUS> status{STATUS_PENDING};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

void StartAndHoldTargetCreate(
    const ReplyBatchMountHarness &env, const std::wstring &nt_file,
    ACCESS_MASK access, ULONG disposition, ULONG create_options, DWORD wait_ms,
    ScopedWorker *worker, HeldBatchEvent *ev_out,
    std::shared_ptr<HeldTargetCreateResult> *res_out) {
  auto res = std::make_shared<HeldTargetCreateResult>();
  ASSERT_TRUE(res->Init());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->first_held.get());
    env.st->hold_first = HoldFirstKind::kTargetCreate;
  }
  ASSERT_TRUE(
      worker->Start([nt_file, access, disposition, create_options, res] {
        auto r = fstest::core::NtCreateFilePath(
            nt_file, access, FILE_ATTRIBUTE_NORMAL, fstest::core::kShareAll,
            disposition, create_options);
        res->status.store(r.status, std::memory_order_release);
        if (r.ok()) {
          res->handle = std::move(*r.value);
        }
        ::SetEvent(res->done.get());
      }));
  HANDLE waits[2] = {env.st->first_held.get(), res->done.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, wait_ms), WAIT_OBJECT_0)
      << "Target create finished before pump held it; status="
      << fstest::core::FormatNtStatus(
             res->status.load(std::memory_order_acquire));
  std::optional<HeldBatchEvent> held;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    held = env.st->held_first_ev;
    env.st->held_first_ev.reset();
  }
  ASSERT_TRUE(held.has_value());
  *ev_out = *held;
  *res_out = std::move(res);
}

// Verifies that a rejected DOKAN_CREATE_REPLY_DIRECTORY reply on a live
// regular-file FCB does not emit DOKAN_SIZE_EFFECT_MARK_DIR in
// DokanClassifyCreateSizeEffect and therefore does not suppress the size-epoch
// barrier of a subsequent FILE_OVERWRITE reply in the same batch.
TEST(DokanEventResultSuite,
     BatchedReplyRejectedDirCreateDoesNotMaskOverwriteBarrier) {
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_rej_dir.bin";
  constexpr ULONG64 kRejectedCtx = 0x7711ULL;
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));
  ASSERT_NO_FATAL_FAILURE(SeedAndSeekBatchWriteTarget(handles));

  const std::wstring nt_file = env.nt_prefix + kLeaf;
  auto op_open =
      OpenNtObject(nt_file, FILE_READ_DATA | SYNCHRONIZE,
                   fstest::core::kShareAll, fstest::nt::kFileNonDirectoryFile);
  ASSERT_TRUE(op_open.ok()) << fstest::core::FormatNtStatus(op_open.status);
  fstest::core::UniqueHandle oplock_h = std::move(*op_open.value);

  std::shared_ptr<fstest::core::UniqueHandle> peer_h;
  ASSERT_NO_FATAL_FAILURE(OpenAndSeedPeerFile(env, &peer_h));

  std::shared_ptr<HeldTargetCreateResult> c1_res;
  std::shared_ptr<HeldTargetCreateResult> c2_res;
  {
    ScopedWorker c1_worker(wait_ms);
    ScopedWorker c2_worker(wait_ms);
    ScopedWorker q_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    HeldBatchEvent c1_ev{};
    ASSERT_NO_FATAL_FAILURE(StartAndHoldTargetCreate(
        env, nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE, fstest::nt::kFileOpen,
        fstest::nt::kFileSynchronousIoNonalert, wait_ms, &c1_worker, &c1_ev,
        &c1_res));
    guard.extra_evs.push_back(c1_ev);

    HeldBatchEvent c2_ev{};
    ASSERT_NO_FATAL_FAILURE(StartAndHoldTargetCreate(
        env, nt_file, DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
        fstest::nt::kFileOverwrite,
        fstest::nt::kFileNonDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert,
        wait_ms, &c2_worker, &c2_ev, &c2_res));
    guard.first_ev = c2_ev;
    ASSERT_LT(c1_ev.serial, c2_ev.serial);

    std::shared_ptr<SizeQueryResult> q_res;
    ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
        env, handles.query_h,
        fstest::nt::FileInfoClass::FileStandardInformation, wait_ms, &q_worker,
        &guard, &q_res));
    ASSERT_LT(c2_ev.serial, guard.query2_ev->serial);

    std::vector<uint8_t> batch;
    EVENT_INFORMATION c1_hdr{};
    c1_hdr.Flags = DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
    c1_hdr.SerialNumber = c1_ev.serial;
    c1_hdr.Context = kRejectedCtx;
    c1_hdr.Status = STATUS_SUCCESS;
    c1_hdr.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
    c1_hdr.Operation.Create.Information =
        static_cast<ULONG>(fstest::nt::kFileOpened);
    AppendReplyBatchFrame(&batch, c1_hdr, nullptr, 0u, /*pad_to_8=*/true);

    EVENT_INFORMATION c2_hdr{};
    c2_hdr.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    c2_hdr.SerialNumber = c2_ev.serial;
    c2_hdr.Context = kBatchTargetCtx;
    c2_hdr.Status = STATUS_SUCCESS;
    c2_hdr.Operation.Create.Information =
        static_cast<ULONG>(fstest::nt::kFileOverwritten);
    AppendReplyBatchFrame(&batch, c2_hdr, nullptr, 0u, /*pad_to_8=*/true);

    AppendStdInfoReplyFrame(&batch, guard.query2_ev->serial,
                            kBatchLargeFileSize, /*pad_to_8=*/false);
    env.st->suppress_target_std_info.store(true, std::memory_order_release);

    constexpr ULONG kFrame = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    std::vector<uint64_t> orphan_words((2u * kFrame) / sizeof(uint64_t), 0u);
    const FsctlOutcome ack =
        SendFsctlBounded(env.batch_disk->get(), FSCTL_EVENT_PROCESS_N_PULL,
                         batch.data(), static_cast<ULONG>(batch.size()),
                         orphan_words.data(), 2u * kFrame, wait_ms);
    if (!ack.timed_out && ack.status == STATUS_SUCCESS) {
      guard.ClearPending();
    }
    ASSERT_FALSE(ack.timed_out);
    ASSERT_EQ(ack.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ack.status);
    ASSERT_EQ(ack.information, kFrame);
    EVENT_CONTEXT orphan{};
    std::memcpy(&orphan, orphan_words.data(), kFrame);
    EXPECT_EQ(orphan.MajorFunction,
              static_cast<UCHAR>(DOKAN_IRP_ORPHAN_CREATE));
    EXPECT_EQ(orphan.Context, kRejectedCtx);
    EXPECT_EQ(orphan.Operation.OrphanCreate.OriginalSerialNumber, c1_ev.serial);
    EXPECT_EQ(orphan.Operation.OrphanCreate.Reason, STATUS_INVALID_PARAMETER);

    ASSERT_TRUE(c1_worker.Join(wait_ms));
    ASSERT_TRUE(c2_worker.Join(wait_ms));
    ASSERT_TRUE(q_worker.Join(wait_ms));
    EXPECT_EQ(c1_res->status.load(std::memory_order_acquire),
              STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(
               c1_res->status.load(std::memory_order_acquire));
    EXPECT_FALSE(c1_res->handle.valid());
    EXPECT_EQ(c2_res->status.load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               c2_res->status.load(std::memory_order_acquire));
    EXPECT_TRUE(c2_res->handle.valid());
    ExpectSizeQueryResult(*q_res, kBatchLargeFileSize);
  }
  c2_res->handle.reset();
  c1_res->handle.reset();

  // Q(16384) must remain suppressed so cached AllocationSize stays 4096 and
  // cached FileSize stays 0 after C2's overwrite.
  ASSERT_NO_FATAL_FAILURE(ExpectBatchAllocSizeBound(
      handles.op_h->get(), oplock_h.get(), /*lock_offset=*/12288u,
      /*expect_at_most_offset=*/true, wait_ms));

  env.st->auto_ack_target_writes.store(true, std::memory_order_release);
  fstest::core::UniqueHandle root_dir;
  AsyncRequestGuard notify_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndArmRootSizeNotify(env, &root_dir, &notify_guard));
  ASSERT_NO_FATAL_FAILURE(WriteSyncBytesAtOffset(handles.op_h->get(), 0, 16u));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncBytesAtOffset(peer_h->get(), kBatchInitialFileSize, 16u));
  std::vector<NotifyRecord> seen;
  ASSERT_NO_FATAL_FAILURE(CollectBatchSizeNotifyUntil(
      root_dir.get(), &notify_guard, kBatchPeerName, wait_ms, &seen));
  bool saw_target = false;
  for (const NotifyRecord &rec : seen) {
    if (fstest::core::EqualsIgnoreCase(rec.name, kLeaf)) {
      saw_target = true;
    }
  }
  EXPECT_TRUE(saw_target);

  notify_guard.CancelAndDrain();
  root_dir.reset();
  peer_h.reset();
  oplock_h.reset();
  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

struct AllInfoQueryResult {
  fstest::core::UniqueHandle done;
  // uint64_t backing guarantees 8-byte alignment on both x64 and Win32.
  std::vector<uint64_t> words =
      std::vector<uint64_t>(kBatchAllInfoQueryBytes / sizeof(uint64_t), 0u);
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  std::atomic<ULONG_PTR> information{0u};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

void RunBatchedAllInfoAndStdInfoCase(bool preflight) {
  SCOPED_TRACE(preflight ? "preflight_separate_section_query"
                         : "exact_locked_section_query_batch");
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr wchar_t kLeaf[] = L"batch_allinfo.bin";
  const std::wstring expected_name = L"\\" + std::wstring(kLeaf);
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, wait_ms));

  BatchTargetHandles handles;
  ASSERT_NO_FATAL_FAILURE(OpenBatchTargetHandles(
      env, kLeaf, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      &handles));

  auto all_res = std::make_shared<AllInfoQueryResult>();
  ASSERT_TRUE(all_res->Init());
  {
    auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
    auto map_done = std::make_shared<fstest::core::UniqueHandle>(
        ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ASSERT_TRUE(map_done->valid());

    ScopedWorker all_worker(wait_ms);
    ScopedWorker q2_worker(wait_ms);
    ScopedWorker map_worker(wait_ms);
    ScopedWorker probe_worker(wait_ms);
    ScopedWorker batch_worker(wait_ms);
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, wait_ms);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->first_held.get());
      env.st->hold_first = HoldFirstKind::kAllInfo;
    }
    const auto query_fn = ntdll.NtQueryInformationFile;
    ASSERT_TRUE(all_worker.Start([h = handles.op_h, query_fn, all_res] {
      fstest::nt::IoStatusBlock iosb{};
      const NTSTATUS st = query_fn(
          h->get(), &iosb, all_res->words.data(), kBatchAllInfoQueryBytes,
          fstest::nt::FileInfoClass::FileAllInformation);
      all_res->information.store(iosb.information, std::memory_order_release);
      all_res->status.store(st, std::memory_order_release);
      ::SetEvent(all_res->done.get());
    }));
    HANDLE all_waits[2] = {env.st->first_held.get(), all_res->done.get()};
    ASSERT_EQ(::WaitForMultipleObjects(2u, all_waits, FALSE, wait_ms),
              WAIT_OBJECT_0)
        << "FileAllInformation completed before pump held it; status="
        << fstest::core::FormatNtStatus(
               all_res->status.load(std::memory_order_acquire));
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.first_ev = env.st->held_first_ev;
      env.st->held_first_ev.reset();
    }
    ASSERT_TRUE(guard.first_ev.has_value());

    std::shared_ptr<SizeQueryResult> q2_res;
    if (preflight) {
      ASSERT_NO_FATAL_FAILURE(StartAndHoldSizeQuery(
          env, handles.query_h,
          fstest::nt::FileInfoClass::FileStandardInformation, wait_ms,
          &q2_worker, &guard, &q2_res));
      ASSERT_LT(guard.first_ev->serial, guard.query2_ev->serial);
    }

    // Hold Fcb->MainResource RW across FileStandardInformation Q. Because
    // serial(FileAllInformation) < serial(Q) and
    // DokanCompleteFileAllInformation acquires DokanFCBLockRO(fcb), completing
    // [FileAllInformation, Q] without deadlock proves Q drains in
    // LockFreeQueryList while FileAllInformation stays in CompleteList.
    std::shared_ptr<BatchNameProbeResult> probe;
    ASSERT_TRUE(StartSectionMapAndHoldStdInfo(
        env, handles, wait_ms, &map_worker, &probe_worker, &guard, map_err,
        map_done, &probe))
        << "CreateFileMappingW did not hold Fcb->MainResource across "
           "FileStandardInformation; map_err="
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));
    ASSERT_LT(guard.first_ev->serial, guard.std_info_ev->serial);

    fstest::nt::FileAllInfo payload{};
    payload.basic_information.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
    payload.standard_information.allocation_size.QuadPart =
        kBatchInitialFileSize;
    payload.standard_information.end_of_file.QuadPart = kBatchInitialFileSize;
    payload.standard_information.number_of_links = 1u;
    payload.standard_information.delete_pending = TRUE;
    payload.standard_information.directory = FALSE;
    payload.internal_information.index_number.QuadPart = 0x1122334455667788LL;
    payload.ea_information.ea_size = 42u;
    payload.access_information.access_flags = 0xDEADBEEFUL;
    payload.position_information.current_byte_offset.QuadPart = 999999LL;
    payload.name_information.file_name_length = 0x7777UL;

    std::vector<uint8_t> batch;
    EVENT_INFORMATION all_hdr{};
    all_hdr.SerialNumber = guard.first_ev->serial;
    all_hdr.Status = STATUS_SUCCESS;
    all_hdr.BufferLength = static_cast<ULONG>(kBatchFileAllHeaderBytes);
    // 128 + 100 = 228 bytes; pad_to_8 advances the second frame to offset 232.
    AppendReplyBatchFrame(&batch, all_hdr, &payload,
                          static_cast<ULONG>(kBatchFileAllHeaderBytes),
                          /*pad_to_8=*/true);
    if (preflight) {
      const PreflightBatchWait ctx{all_res->done.get(), map_done->get(),
                                   q2_res.get(), &q2_worker, &batch_worker};
      ASSERT_NO_FATAL_FAILURE(RunPreflightBatchWhileSectionLocked(
          env, std::move(batch), wait_ms, ctx, &guard));
    } else {
      AppendStdInfoReplyFrame(&batch, guard.std_info_ev->serial,
                              kBatchInitialFileSize, /*pad_to_8=*/false);
      ASSERT_NO_FATAL_FAILURE(SubmitReplyBatchOnWorker(
          env.batch_disk, std::move(batch), wait_ms, &batch_worker, &guard));
    }

    ASSERT_TRUE(map_worker.Join(wait_ms));
    ASSERT_TRUE(all_worker.Join(wait_ms));
    ASSERT_TRUE(probe_worker.Join(wait_ms));

    const DWORD expected_map_err = preflight
                                       ? static_cast<DWORD>(ERROR_FILE_INVALID)
                                       : static_cast<DWORD>(ERROR_SUCCESS);
    EXPECT_EQ(map_err->load(std::memory_order_acquire), expected_map_err)
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));
    EXPECT_EQ(probe->status.load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               probe->status.load(std::memory_order_acquire));
  }

  const NTSTATUS all_status = all_res->status.load(std::memory_order_acquire);
  ASSERT_EQ(all_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(all_status);
  const size_t expected_name_bytes = expected_name.size() * sizeof(wchar_t);
  ASSERT_EQ(all_res->information.load(std::memory_order_acquire),
            kBatchFileAllHeaderBytes + expected_name_bytes);

  const auto *raw = reinterpret_cast<const uint8_t *>(all_res->words.data());
  fstest::nt::FileAllInfo got{};
  std::memcpy(&got, raw, kBatchFileAllHeaderBytes);
  EXPECT_EQ(got.basic_information.file_attributes,
            static_cast<ULONG>(FILE_ATTRIBUTE_ARCHIVE));
  EXPECT_EQ(got.standard_information.allocation_size.QuadPart,
            kBatchInitialFileSize);
  EXPECT_EQ(got.standard_information.end_of_file.QuadPart,
            kBatchInitialFileSize);
  EXPECT_EQ(got.standard_information.number_of_links, 1u);
  EXPECT_EQ(got.standard_information.delete_pending, FALSE);
  EXPECT_EQ(got.standard_information.directory, FALSE);
  EXPECT_EQ(got.internal_information.index_number.QuadPart,
            0x1122334455667788LL);
  EXPECT_EQ(got.ea_information.ea_size, 42u);
  EXPECT_NE(got.access_information.access_flags, 0xDEADBEEFUL);
  EXPECT_NE(got.access_information.access_flags & FILE_READ_ATTRIBUTES, 0u);
  EXPECT_EQ(got.position_information.current_byte_offset.QuadPart, 0);
  EXPECT_EQ(got.name_information.file_name_length,
            static_cast<ULONG>(expected_name_bytes));
  std::wstring got_name(expected_name.size(), L'\0');
  std::memcpy(got_name.data(), raw + kBatchFileAllHeaderBytes,
              expected_name_bytes);
  EXPECT_EQ(got_name, expected_name);

  handles.Reset();
  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(wait_ms, /*require_primary_release=*/true));
}

TEST(DokanEventResultSuite, BatchedReplyKeepsFileAllInfoSafe) {
  // Run the bounded-failure preflight first so a regression unwinds cleanly
  // before attempting the exact locked-section-query batch.
  ASSERT_NO_FATAL_FAILURE(RunBatchedAllInfoAndStdInfoCase(/*preflight=*/true));
  ASSERT_NO_FATAL_FAILURE(RunBatchedAllInfoAndStdInfoCase(/*preflight=*/false));
}

// Waits for this mount's DokanEventStart System event-log entry to drain as a
// FIFO fence before snapshotting baseline_out, preventing delayed error-log
// packets from earlier tests or subcases from matching the next assertion.
bool WaitForMountStartEventLogFence(DWORD pre_start_record, ULONG mount_id,
                                    DWORD timeout_ms, DWORD *baseline_out,
                                    DWORD *error_out) {
  *baseline_out = 0u;
  *error_out = ERROR_SUCCESS;
  const std::wstring marker = L"Event start using mount ID: " +
                              std::to_wstring(static_cast<int>(mount_id)) +
                              L";";
  const ULONGLONG deadline =
      ::GetTickCount64() + (std::min)(timeout_ms, DWORD{10000});
  bool saw_marker = false;
  for (;;) {
    const bool ok = ScanSystemEventLogStringsAfter(
        pre_start_record,
        [&](const EVENTLOGRECORD &rec, std::wstring_view text) {
          if (rec.EventType == EVENTLOG_INFORMATION_TYPE &&
              text.find(marker) != std::wstring_view::npos) {
            saw_marker = true;
          }
        },
        error_out);
    if (ok && saw_marker) {
      return QueryLatestSystemEventRecord(baseline_out, error_out);
    }
    if (::GetTickCount64() >= deadline) {
      if (ok) {
        *error_out = ERROR_TIMEOUT;
      }
      return false;
    }
    WaitBoundedMs(50u);
  }
}

void ExpectSystemEventLogBatchError(DWORD baseline_record,
                                    std::wstring_view expected_reason,
                                    DWORD timeout_ms) {
  bool saw_reason = false;
  bool saw_unmount = false;
  bool last_ok = false;
  DWORD last_err = ERROR_SUCCESS;
  const ULONGLONG deadline =
      ::GetTickCount64() + (std::min)(timeout_ms, DWORD{10000});
  for (;;) {
    last_ok = ScanSystemEventLogStringsAfter(
        baseline_record,
        [&](const EVENTLOGRECORD &rec, std::wstring_view text) {
          if (rec.EventType == EVENTLOG_ERROR_TYPE && text == expected_reason) {
            saw_reason = true;
          }
          if (rec.EventType == EVENTLOG_INFORMATION_TYPE &&
              text == kBatchUnmountLogMsg) {
            saw_unmount = true;
          }
        },
        &last_err);
    if ((last_ok && saw_reason && saw_unmount) ||
        ::GetTickCount64() >= deadline) {
      break;
    }
    WaitBoundedMs(50u);
  }
  ASSERT_TRUE(last_ok) << fstest::core::FormatWin32Error(last_err);
  EXPECT_TRUE(saw_reason) << "Missing System Event Log error: "
                          << fstest::core::WideToUtf8(expected_reason);
  EXPECT_TRUE(saw_unmount) << "Missing System Event Log unmount notice";
}

std::vector<uint8_t> PackTwoRawReplyHeaders(const EVENT_INFORMATION &first,
                                            const EVENT_INFORMATION &second) {
  std::vector<uint8_t> buf(sizeof(EVENT_INFORMATION) * 2u, 0u);
  std::memcpy(buf.data(), &first, sizeof(first));
  std::memcpy(buf.data() + sizeof(first), &second, sizeof(second));
  return buf;
}

void RunUnmatchedMalformedBatchLogCase(const char *label, ULONG64 event_flags,
                                       const std::vector<uint8_t> &payload,
                                       std::wstring_view expected_reason,
                                       DWORD timeout_ms) {
  SCOPED_TRACE(label);
  DWORD pre_start = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
                            /*gc_interval_ms=*/0u, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  DWORD baseline = 0u;
  ASSERT_TRUE(WaitForMountStartEventLogFence(pre_start, session.info().mount_id,
                                             timeout_ms, &baseline, &ev_err))
      << "mount_id=" << session.info().mount_id
      << " err=" << fstest::core::FormatWin32Error(ev_err);

  const FsctlOutcome res =
      SendReplyBatchBuffer(session.disk_handle(), payload, timeout_ms);
  EXPECT_FALSE(res.timed_out);
  EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
      << fstest::core::FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);

  // DokanCompleteIrp's pre-lock ValidateReplyBatch queues a deferred unmount,
  // so Release may lose the race and return false once the mount point is
  // already gone.
  static_cast<void>(session.Release(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();

  ASSERT_NO_FATAL_FAILURE(
      ExpectSystemEventLogBatchError(baseline, expected_reason, timeout_ms));
}

void RunOversizedMatchedPayloadLogCase(DWORD timeout_ms) {
  SCOPED_TRACE("oversized_matched_payload");
  DWORD pre_start = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  constexpr wchar_t kLeaf[] = L"oversized_probe.bin";
  ReplyBatchMountHarness env;
  ASSERT_NO_FATAL_FAILURE(
      env.Start(DOKAN_EVENT_ALLOW_IPC_BATCHING, kLeaf, timeout_ms));

  DWORD baseline = 0u;
  ASSERT_TRUE(WaitForMountStartEventLogFence(
      pre_start, env.session.info().mount_id, timeout_ms, &baseline, &ev_err))
      << "mount_id=" << env.session.info().mount_id
      << " err=" << fstest::core::FormatWin32Error(ev_err);

  auto client_ok = std::make_shared<std::atomic<bool>>(false);
  auto client_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(client_done->valid());

  ScopedWorker client(timeout_ms);
  {
    HeldBatchRepliesGuard guard(env.st, env.reply_disk, timeout_ms);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->first_held.get());
      env.st->hold_first = HoldFirstKind::kTargetCreate;
    }
    const std::wstring target = env.nt_prefix + kLeaf;
    ASSERT_TRUE(client.Start([target, client_ok, client_done] {
      auto opened = OpenNtObject(target, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 fstest::core::kShareAll,
                                 fstest::nt::kFileSynchronousIoNonalert);
      client_ok->store(opened.ok(), std::memory_order_release);
      ::SetEvent(client_done->get());
    }));
    HANDLE waits[2] = {env.st->first_held.get(), client_done->get()};
    ASSERT_EQ(::WaitForMultipleObjects(2u, waits, FALSE, timeout_ms),
              WAIT_OBJECT_0);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.first_ev = env.st->held_first_ev;
      env.st->held_first_ev.reset();
    }
    ASSERT_TRUE(guard.first_ev.has_value());

    // BufferLength (64) exceeds sizeof(EVENT_INFORMATION) - offsetof(Buffer)
    // (8) on a matched IRP_MJ_CREATE, which ValidateReplyBatch rejects
    // unconditionally before acquiring PendingIrp.ListLock.
    EVENT_INFORMATION bad{};
    bad.Length = static_cast<ULONG>(sizeof(bad));
    bad.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    bad.SerialNumber = guard.first_ev->serial;
    bad.Context = guard.first_ev->context;
    bad.Status = STATUS_SUCCESS;
    bad.BufferLength = 64u;
    std::vector<uint8_t> payload(sizeof(bad), 0u);
    std::memcpy(payload.data(), &bad, sizeof(bad));

    env.st->expect_unmount.store(true, std::memory_order_release);
    const FsctlOutcome res =
        SendReplyBatchBuffer(env.reply_disk->get(), payload, timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u);
    // Deferred unmount (or ReleaseAndExpectClean below) cancels the
    // still-queued IRP_MJ_CREATE without sending a second reply.
    guard.first_ev.reset();
  }

  ASSERT_NO_FATAL_FAILURE(
      env.ReleaseAndExpectClean(timeout_ms, /*require_primary_release=*/false));
  ASSERT_TRUE(client.Join(timeout_ms));
  EXPECT_FALSE(client_ok->load(std::memory_order_acquire));

  ASSERT_NO_FATAL_FAILURE(ExpectSystemEventLogBatchError(
      baseline, L"Full EVENT_INFORMATION size too large for passed-in buffer.",
      timeout_ms));
}

TEST(DokanEventResultSuite,
     MalformedReplyBatchLogsSpecificReasonAtPassiveLevel) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr ULONG64 kUnmatchedSerial1 = 0x100000001ULL;
  constexpr ULONG64 kUnmatchedSerial2 = 0x100000002ULL;
  constexpr ULONG kFrameSize = static_cast<ULONG>(sizeof(EVENT_INFORMATION));

  EVENT_INFORMATION valid1{};
  valid1.Length = kFrameSize;
  valid1.SerialNumber = kUnmatchedSerial1;

  EVENT_INFORMATION valid2{};
  valid2.Length = kFrameSize;
  valid2.SerialNumber = kUnmatchedSerial2;

  // Frame 0 has a valid Length and non-zero SerialNumber, so
  // DokanParsePullInput either accepts it (for frame-1 violations) or forwards
  // its Truncated/BatchDisabled step status (sys/fscontrol.c) to
  // DokanCompleteIrp's pre-lock ValidateReplyBatch. Note that
  // truncated_trailing_entry hits DokanCoreReplyStepTruncated on frame 0 rather
  // than the defensive remaining < MinHeaderSize guard in ValidateReplyBatch.
  std::vector<uint8_t> truncated(sizeof(valid1) + 4u, 0u);
  std::memcpy(truncated.data(), &valid1, sizeof(valid1));

  EVENT_INFORMATION bad_size = valid2;
  bad_size.Length = static_cast<ULONG>(kBatchReplyHeaderBytes - 1u);

  EVENT_INFORMATION zero_serial = valid2;
  zero_serial.SerialNumber = 0u;

  EVENT_INFORMATION trailing_nonblocking = valid2;
  trailing_nonblocking.Flags = DOKAN_EVENT_INFO_NONBLOCKING;

  EVENT_INFORMATION trailing_no_pull = valid2;
  trailing_no_pull.Flags = DOKAN_EVENT_INFO_NO_PULL;

  EVENT_INFORMATION trailing_timeout = valid2;
  trailing_timeout.PullEventTimeoutMs = 1u;

  EVENT_INFORMATION nonzero_noncreate_ctx = valid2;
  nonzero_noncreate_ctx.Context = 1u;

  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "truncated_trailing_entry", DOKAN_EVENT_ALLOW_IPC_BATCHING, truncated,
      L"Truncated EVENT_INFORMATION entry in batch.", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "invalid_length", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, bad_size),
      L"Invalid EVENT_INFORMATION Length in batch.", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "zero_serial", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, zero_serial),
      L"Reply batch has zero, duplicate, or unsorted serial number.",
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "duplicate_serial", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, valid1),
      L"Reply batch has zero, duplicate, or unsorted serial number.",
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "unsorted_serial", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid2, valid1),
      L"Reply batch has zero, duplicate, or unsorted serial number.",
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "trailing_nonblocking", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, trailing_nonblocking),
      L"Invalid EVENT_INFORMATION flags or reserved fields.", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "trailing_no_pull", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, trailing_no_pull),
      L"Invalid EVENT_INFORMATION flags or reserved fields.", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "trailing_pull_timeout", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, trailing_timeout),
      L"Invalid EVENT_INFORMATION flags or reserved fields.", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "nonzero_noncreate_context", DOKAN_EVENT_ALLOW_IPC_BATCHING,
      PackTwoRawReplyHeaders(valid1, nonzero_noncreate_ctx),
      L"Non-zero EVENT_INFORMATION.Context on non-create or failed create "
      L"reply.",
      timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUnmatchedMalformedBatchLogCase(
      "batch_disabled", /*event_flags=*/0u,
      PackTwoRawReplyHeaders(valid1, valid2),
      L"Unexpected batch reply with batching flagged off.", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunOversizedMatchedPayloadLogCase(timeout_ms));
}

constexpr uint8_t kVolPoisonByte = 0xCCu;
constexpr uint64_t kVolPoisonWord = 0xCCCCCCCCCCCCCCCCULL;
constexpr size_t kVolHeaderBytes =
    offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
constexpr size_t kAttrHeaderBytes =
    offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
constexpr ULONG kBaseAttrFlags =
    FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
static_assert(kVolHeaderBytes == 18u);
static_assert(sizeof(fstest::nt::FileFsVolumeInfo) == 24u);
static_assert(offsetof(fstest::nt::FileFsVolumeInfo, supports_objects) == 16u);
static_assert(kAttrHeaderBytes == 12u);
static_assert(sizeof(fstest::nt::FileFsAttributeInfo) == 16u);
static_assert(sizeof(fstest::nt::FileFsSizeInfo) == 24u);
static_assert(sizeof(fstest::nt::FileFsFullSizeInfo) == 32u);
static_assert(fstest::nt::NtWarning(STATUS_NO_MORE_FILES));
static_assert(fstest::nt::NtWarning(STATUS_DEVICE_BUSY));
static_assert(fstest::nt::NtInformation(STATUS_OBJECT_NAME_EXISTS));

struct VolumeQuerySample {
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  NTSTATUS iosb_status = STATUS_PENDING;
  ULONG_PTR information = 0;
  size_t matched_hits = 0;
  size_t extra_matches = 0;
  std::vector<uint8_t> bytes;
};

struct ScriptedVolumeCase {
  const char *name = "";
  fstest::nt::FsInfoClass info_class =
      fstest::nt::FsInfoClass::FileFsVolumeInformation;
  ULONG request_len = 0;
  NTSTATUS reply_status = STATUS_SUCCESS;
  std::vector<uint8_t> payload;
  ULONG_PTR seed_iosb_info = 0;
};

struct RawVolumeReplyBuffer {
  std::vector<uint64_t> words;
  ULONG byte_size = 0;

  // Heap-allocate uint64_t words so EVENT_INFORMATION stays 8-byte aligned on
  // both x64 and Win32 (MSVC x86 guarantees only 4-byte stack alignment).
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
    auto *info = reinterpret_cast<EVENT_INFORMATION *>(words.data());
    info->Length = byte_size;
    info->SerialNumber = serial_number;
    info->Context = context;
    info->BufferLength = payload_bytes;
    return info;
  }

  // Compute the payload pointer via offsetof rather than indexing the fixed
  // 8-byte EVENT_INFORMATION::Buffer member.
  uint8_t *payload() noexcept {
    return reinterpret_cast<uint8_t *>(words.data()) +
           offsetof(EVENT_INFORMATION, Buffer);
  }

  const void *data() const noexcept { return words.data(); }
};

struct RawVolumePumpState {
  fstest::core::UniqueHandle disk;
  std::shared_ptr<std::atomic<bool>> stop;
  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
  std::mutex mu;
  std::optional<ScriptedVolumeCase> armed;
  size_t armed_hits = 0;
  size_t extra_matches = 0;
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
};

std::vector<uint8_t> MakeVolumeInfoPayload(ULONG serial,
                                           ULONG declared_label_len,
                                           const void *label_bytes,
                                           size_t copy_bytes) {
  std::vector<uint8_t> out(kVolHeaderBytes + copy_bytes, 0u);
  fstest::nt::FileFsVolumeInfo hdr{};
  hdr.volume_serial_number = serial;
  hdr.volume_label_length = declared_label_len;
  hdr.supports_objects = FALSE;
  constexpr size_t kVolFieldsBytes =
      offsetof(fstest::nt::FileFsVolumeInfo, supports_objects) +
      sizeof(hdr.supports_objects);
  static_assert(kVolFieldsBytes == 17u);
  // Copy only through supports_objects so reserved alignment byte 17 stays
  // zero instead of copying indeterminate aggregate-initialization padding.
  std::memcpy(out.data(), &hdr, kVolFieldsBytes);
  if (copy_bytes > 0u && label_bytes != nullptr) {
    std::memcpy(out.data() + kVolHeaderBytes, label_bytes, copy_bytes);
  }
  return out;
}

std::vector<uint8_t> MakeAttrInfoPayload(ULONG attrs, LONG max_comp,
                                         ULONG declared_name_len,
                                         const void *name_bytes,
                                         size_t copy_bytes) {
  std::vector<uint8_t> out(kAttrHeaderBytes + copy_bytes, 0u);
  fstest::nt::FileFsAttributeInfo hdr{};
  hdr.file_system_attributes = attrs;
  hdr.maximum_component_name_length = max_comp;
  hdr.file_system_name_length = declared_name_len;
  std::memcpy(out.data(), &hdr, kAttrHeaderBytes);
  if (copy_bytes > 0u && name_bytes != nullptr) {
    std::memcpy(out.data() + kAttrHeaderBytes, name_bytes, copy_bytes);
  }
  return out;
}

template <typename T>
std::vector<uint8_t> ToBytes(const T &value) {
  std::vector<uint8_t> out(sizeof(T), 0u);
  std::memcpy(out.data(), &value, sizeof(T));
  return out;
}

VolumeQuerySample QueryVolumeInfoPoisoned(HANDLE handle,
                                          fstest::nt::FsInfoClass info_class,
                                          ULONG request_len,
                                          ULONG_PTR seed_iosb_info = 0u) {
  constexpr size_t kMinWords = 8u;
  const size_t needed_words =
      (static_cast<size_t>(request_len) + sizeof(uint64_t) - 1u) /
          sizeof(uint64_t) +
      1u;
  const size_t word_count = (std::max)(kMinWords, needed_words);
  const size_t total_bytes = word_count * sizeof(uint64_t);
  std::vector<uint64_t> words(word_count, kVolPoisonWord);

  fstest::nt::IoStatusBlock iosb{};
  iosb.status = STATUS_PENDING;
  iosb.information = seed_iosb_info;

  VolumeQuerySample sample;
  sample.status = fstest::core::Ntdll().NtQueryVolumeInformationFile(
      handle, &iosb, words.data(), request_len, info_class);
  sample.iosb_status = iosb.status;
  sample.information = iosb.information;
  sample.bytes.resize(total_bytes);
  std::memcpy(sample.bytes.data(), words.data(), total_bytes);
  return sample;
}

void ExpectVolPoisonTail(const std::vector<uint8_t> &bytes,
                         size_t start_offset) {
  for (size_t i = start_offset; i < bytes.size(); ++i) {
    if (bytes[i] != kVolPoisonByte) {
      ADD_FAILURE() << "Unexpected write at byte offset " << i << ": got 0x"
                    << std::hex << static_cast<unsigned>(bytes[i])
                    << ", expected 0xcc";
      return;
    }
  }
}

void ExpectRejectedVolumeSample(const ScriptedVolumeCase &tc,
                                const VolumeQuerySample &sample,
                                NTSTATUS expected_status) {
  SCOPED_TRACE(tc.name);
  EXPECT_EQ(sample.matched_hits, 1u);
  EXPECT_EQ(sample.extra_matches, 0u);
  EXPECT_EQ(sample.status, expected_status)
      << fstest::core::FormatNtStatus(sample.status);
  EXPECT_EQ(sample.information, 0u);
  ExpectVolPoisonTail(sample.bytes, 0u);
}

void ExpectVolumeLabelSample(
    const VolumeQuerySample &sample, ULONG request_len,
    std::wstring_view expected_label,
    std::optional<ULONG> expected_serial = std::nullopt) {
  SCOPED_TRACE("req_len=" + std::to_string(request_len));
  const size_t full_bytes = expected_label.size() * sizeof(wchar_t);
  const size_t avail = static_cast<size_t>(request_len) - kVolHeaderBytes;
  const bool overflow = full_bytes > avail;
  const size_t expected_copy = overflow ? avail : full_bytes;
  const size_t expected_info = kVolHeaderBytes + expected_copy;
  const NTSTATUS expected_status =
      overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;

  ASSERT_EQ(sample.status, expected_status)
      << fstest::core::FormatNtStatus(sample.status);
  EXPECT_EQ(sample.information, expected_info);
  ASSERT_GE(sample.bytes.size(), expected_info);
  fstest::nt::FileFsVolumeInfo hdr{};
  std::memcpy(&hdr, sample.bytes.data(), kVolHeaderBytes);
  EXPECT_EQ(hdr.volume_label_length, static_cast<ULONG>(full_bytes));
  EXPECT_EQ(hdr.supports_objects, BOOLEAN{FALSE});
  if (expected_serial.has_value()) {
    EXPECT_EQ(hdr.volume_serial_number, *expected_serial);
  }
  // For dokan3.dll queries, verify reserved alignment byte 17 is zeroed
  // unconditionally (including Windows Server 2016, where fstest gates this
  // check for real NTFS). For raw scripted replies, MakeVolumeInfoPayload
  // zeroes byte 17 and this verifies the driver preserves it across copy and
  // label override.
  EXPECT_EQ(sample.bytes[17], 0u);
  if (expected_copy > 0u) {
    EXPECT_EQ(std::memcmp(sample.bytes.data() + kVolHeaderBytes,
                          expected_label.data(), expected_copy),
              0);
  }
  ExpectVolPoisonTail(sample.bytes, expected_info);
}

NTSTATUS SetVolumeLabelNt(HANDLE handle, std::wstring_view label) {
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtSetVolumeInformationFile == nullptr) {
    return STATUS_PROCEDURE_NOT_FOUND;
  }
  constexpr size_t kLabelOffset =
      offsetof(fstest::nt::FileFsLabelInfo, volume_label);
  const size_t byte_len = label.size() * sizeof(wchar_t);
  const size_t total_len =
      (std::max)(sizeof(fstest::nt::FileFsLabelInfo), kLabelOffset + byte_len);
  const size_t word_count =
      (total_len + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> words(word_count, 0u);
  auto *raw = reinterpret_cast<uint8_t *>(words.data());
  const ULONG declared_len = static_cast<ULONG>(byte_len);
  std::memcpy(raw, &declared_len, sizeof(declared_len));
  if (byte_len > 0u) {
    std::memcpy(raw + kLabelOffset, label.data(), byte_len);
  }
  fstest::nt::IoStatusBlock iosb{};
  return ntdll.NtSetVolumeInformationFile(
      handle, &iosb, words.data(), static_cast<ULONG>(total_len),
      fstest::nt::FsInfoClass::FileFsLabelInformation);
}

bool TryConsumeScriptedReply(RawVolumePumpState *state, const EVENT_CONTEXT *ev,
                             NTSTATUS *status_out,
                             std::vector<uint8_t> *payload_out) {
  if (ev->ProcessId != state->self_pid) {
    return false;
  }
  std::lock_guard<std::mutex> lock(state->mu);
  if (!state->armed.has_value()) {
    return false;
  }
  const ULONG want_class = static_cast<ULONG>(state->armed->info_class);
  if (ev->Operation.Volume.FsInformationClass != want_class ||
      ev->Operation.Volume.BufferLength != state->armed->request_len) {
    return false;
  }
  if (state->armed_hits > 0u) {
    ++state->extra_matches;
    return false;
  }
  ++state->armed_hits;
  *status_out = state->armed->reply_status;
  *payload_out = state->armed->payload;
  return true;
}

void FillDefaultVolumeReply(const EVENT_CONTEXT *ev,
                            RawVolumeReplyBuffer *reply_buf) {
  constexpr ULONG kAttrClass =
      static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);
  if (ev->Operation.Volume.FsInformationClass != kAttrClass) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }
  const ULONG caller_len = ev->Operation.Volume.BufferLength;
  if (caller_len < sizeof(fstest::nt::FileFsAttributeInfo)) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_BUFFER_OVERFLOW;
    return;
  }
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr size_t kFsNameBytes = (std::size(kFsName) - 1u) * sizeof(wchar_t);
  const size_t avail = static_cast<size_t>(caller_len) - kAttrHeaderBytes;
  const bool overflow = avail < kFsNameBytes;
  const size_t copy_bytes = overflow ? avail : kFsNameBytes;
  const std::vector<uint8_t> payload = MakeAttrInfoPayload(
      kBaseAttrFlags, 255, static_cast<ULONG>(copy_bytes), kFsName, copy_bytes);
  EVENT_INFORMATION *reply = reply_buf->Reset(
      ev->SerialNumber, 0u, static_cast<ULONG>(payload.size()));
  std::memcpy(reply_buf->payload(), payload.data(), payload.size());
  reply->Status = overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

void FillRawVolumePumpReply(RawVolumePumpState *state, const EVENT_CONTEXT *ev,
                            RawVolumeReplyBuffer *reply_buf) {
  if (ev->MajorFunction == IRP_MJ_CREATE) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_OBJECT_NAME_NOT_FOUND;
    return;
  }
  if (ev->MajorFunction == IRP_MJ_CLEANUP) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
    return;
  }
  if (ev->MajorFunction != IRP_MJ_QUERY_VOLUME_INFORMATION) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }

  NTSTATUS scripted_status = STATUS_SUCCESS;
  std::vector<uint8_t> scripted_payload;
  if (!TryConsumeScriptedReply(state, ev, &scripted_status,
                               &scripted_payload)) {
    FillDefaultVolumeReply(ev, reply_buf);
    return;
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(
      ev->SerialNumber, 0u, static_cast<ULONG>(scripted_payload.size()));
  if (!scripted_payload.empty()) {
    std::memcpy(reply_buf->payload(), scripted_payload.data(),
                scripted_payload.size());
  }
  reply->Status = scripted_status;
}

void RunRawVolumeQueryPump(const std::shared_ptr<RawVolumePumpState> &state) {
  constexpr size_t kOutWords =
      (EVENT_CONTEXT_MAX_SIZE + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> out_words(kOutWords, 0u);
  RawVolumeReplyBuffer reply_buf;
  const void *in_ptr = nullptr;
  ULONG in_size = 0;

  while (!state->stop->load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        state->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_words.data(), static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE),
        state->timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      if (!state->stop->load(std::memory_order_acquire)) {
        state->last_status.store(res.status, std::memory_order_release);
      }
      if (res.timed_out) {
        state->last_timed_out.store(true, std::memory_order_release);
      }
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_words.data());
    if (ev->SerialNumber == 0u || ev->MajorFunction == IRP_MJ_CLOSE ||
        ev->MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
      continue;
    }
    FillRawVolumePumpReply(state.get(), ev, &reply_buf);
    in_ptr = reply_buf.data();
    in_size = reply_buf.byte_size;
  }

  if (in_ptr != nullptr) {
    static_cast<void>(SendFsctlBounded(state->disk.get(),
                                       FSCTL_EVENT_PROCESS_N_PULL, in_ptr,
                                       in_size, nullptr, 0, state->timeout_ms));
  }
}

void ExecuteScriptedVolumeBatch(
    HANDLE root_handle, std::wstring_view vol_nt,
    const std::optional<std::wstring> &initial_label,
    const std::vector<ScriptedVolumeCase> &cases,
    const std::shared_ptr<RawVolumePumpState> &pump_state,
    NTSTATUS *set_label_status_out,
    std::vector<VolumeQuerySample> *samples_out) {
  if (initial_label.has_value()) {
    auto vol = OpenNtObject(
        vol_nt, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        fstest::core::kShareAll, fstest::nt::kFileSynchronousIoNonalert);
    if (!vol.ok()) {
      *set_label_status_out = vol.status;
      return;
    }
    *set_label_status_out = SetVolumeLabelNt(vol.value->get(), *initial_label);
    if (*set_label_status_out != STATUS_SUCCESS) {
      return;
    }
  }
  for (const ScriptedVolumeCase &tc : cases) {
    {
      std::lock_guard<std::mutex> lock(pump_state->mu);
      pump_state->armed = tc;
      pump_state->armed_hits = 0u;
      pump_state->extra_matches = 0u;
    }
    VolumeQuerySample sample = QueryVolumeInfoPoisoned(
        root_handle, tc.info_class, tc.request_len, tc.seed_iosb_info);
    {
      std::lock_guard<std::mutex> lock(pump_state->mu);
      sample.matched_hits = pump_state->armed_hits;
      sample.extra_matches = pump_state->extra_matches;
      pump_state->armed.reset();
    }
    samples_out->push_back(std::move(sample));
  }
}

void RunScriptedVolumeQueries(bool write_protect,
                              std::optional<std::wstring> initial_label,
                              const std::vector<ScriptedVolumeCase> &cases,
                              std::vector<VolumeQuerySample> *samples_out) {
  ASSERT_NE(fstest::core::Ntdll().NtQueryVolumeInformationFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  const ULONG64 event_flags = write_protect ? DOKAN_EVENT_WRITE_PROTECT : 0ULL;
  ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  const std::wstring vol_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  const std::wstring root_nt = vol_nt + L"\\";
  auto root_handle = std::make_shared<fstest::core::UniqueHandle>();
  auto open_status = std::make_shared<NTSTATUS>(STATUS_UNSUCCESSFUL);
  {
    ScopedWorker open_worker(timeout_ms);
    ASSERT_TRUE(open_worker.Start([root_nt, root_handle, open_status] {
      auto root = OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               fstest::core::kShareAll,
                               fstest::nt::kFileSynchronousIoNonalert);
      *open_status = root.status;
      if (root.ok()) {
        *root_handle = std::move(*root.value);
      }
    }));
    ASSERT_TRUE(open_worker.Join(timeout_ms))
        << "Pre-start root open deadlocked";
  }
  ASSERT_EQ(*open_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(*open_status);

  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto pump_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);

  // Arm Vcb->HasEventWait deterministically so subsequent queries enter the
  // post-start user-mode completion path.
  RawVolumeReplyBuffer arm_in;
  arm_in.Reset(/*serial_number=*/0u, /*context=*/0u)->Flags =
      DOKAN_EVENT_INFO_NONBLOCKING;
  const FsctlOutcome arm_res =
      SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                       arm_in.data(), arm_in.byte_size, nullptr, 0, timeout_ms);
  ASSERT_TRUE(arm_res.succeeded_strict())
      << fstest::core::FormatNtStatus(arm_res.status);

  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto pump_state = std::make_shared<RawVolumePumpState>();
  pump_state->disk = std::move(*pump_disk.value);
  pump_state->stop = stop;
  pump_state->self_pid = ::GetCurrentProcessId();
  pump_state->timeout_ms = timeout_ms;

  auto cases_copy = std::make_shared<std::vector<ScriptedVolumeCase>>(cases);
  auto set_label_status = std::make_shared<NTSTATUS>(STATUS_SUCCESS);
  auto batch_samples = std::make_shared<std::vector<VolumeQuerySample>>();
  bool released = false;
  bool primary_release = false;
  bool pump_joined = false;
  {
    ScopedWorker pump_worker(timeout_ms);
    ScopedWorker query_worker(timeout_ms);
    RawSessionStopGuard stop_guard(&session, stop, timeout_ms);

    ASSERT_TRUE(
        pump_worker.Start([pump_state] { RunRawVolumeQueryPump(pump_state); }));
    ASSERT_TRUE(query_worker.Start([root_handle, vol_nt, initial_label,
                                    cases_copy, pump_state, set_label_status,
                                    batch_samples] {
      ExecuteScriptedVolumeBatch(root_handle->get(), vol_nt, initial_label,
                                 *cases_copy, pump_state,
                                 set_label_status.get(), batch_samples.get());
    }));
    ASSERT_TRUE(query_worker.Join(timeout_ms))
        << "Scripted QueryVolumeInformation batch deadlocked";
    root_handle->reset();

    stop->store(true, std::memory_order_release);
    released = session.Release(timeout_ms, &primary_release);
    stop_guard.released = true;
    pump_joined = pump_worker.Join(timeout_ms);
    EXPECT_TRUE(pump_joined);
  }
  if (pump_joined) {
    pump_state->disk.reset();
  }

  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(released);
  EXPECT_TRUE(primary_release);
  EXPECT_TRUE(absent);
  if (released && absent) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(pump_state->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(pump_state->last_status.load(std::memory_order_acquire),
            STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             pump_state->last_status.load(std::memory_order_acquire));
  ASSERT_EQ(*set_label_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(*set_label_status);
  ASSERT_EQ(batch_samples->size(), cases.size());
  *samples_out = std::move(*batch_samples);
}

TEST(DokanEventResultSuite, QueryVolumeReplyShortSuccessRejected) {
  using fstest::nt::FsInfoClass;

  // Fixed classes and FileFsVolumeInformation (with Dcb->VolumeLabel set so a
  // 17-byte reply cannot bypass the kernel label override).
  const std::wstring kOverrideLabel = L"OVR_LABEL";
  std::vector<uint8_t> short_vol_17 =
      MakeVolumeInfoPayload(0x12345678u, 0u, nullptr, 0u);
  short_vol_17.resize(17u);

  const std::vector<ScriptedVolumeCase> writable_cases = {
      {"size_23_success", FsInfoClass::FileFsSizeInformation, 64u,
       STATUS_SUCCESS, std::vector<uint8_t>(23u, 0x5Au), 0u},
      {"size_0_success",
       FsInfoClass::FileFsSizeInformation,
       24u,
       STATUS_SUCCESS,
       {},
       0u},
      {"size_0_info_status",
       FsInfoClass::FileFsSizeInformation,
       24u,
       STATUS_OBJECT_NAME_EXISTS,
       {},
       0u},
      {"size_0_overflow",
       FsInfoClass::FileFsSizeInformation,
       24u,
       STATUS_BUFFER_OVERFLOW,
       {},
       0u},
      {"size_24_overflow", FsInfoClass::FileFsSizeInformation, 24u,
       STATUS_BUFFER_OVERFLOW, std::vector<uint8_t>(24u, 0x5Au), 0u},
      {"full_size_31_success", FsInfoClass::FileFsFullSizeInformation, 64u,
       STATUS_SUCCESS, std::vector<uint8_t>(31u, 0x5Au), 0u},
      {"full_size_0_overflow",
       FsInfoClass::FileFsFullSizeInformation,
       32u,
       STATUS_BUFFER_OVERFLOW,
       {},
       0u},
      {"full_size_32_overflow", FsInfoClass::FileFsFullSizeInformation, 32u,
       STATUS_BUFFER_OVERFLOW, std::vector<uint8_t>(32u, 0x5Au), 0u},
      {"vol_17_success_with_override", FsInfoClass::FileFsVolumeInformation,
       64u, STATUS_SUCCESS, short_vol_17, 0u},
      {"vol_17_overflow_with_override", FsInfoClass::FileFsVolumeInformation,
       64u, STATUS_BUFFER_OVERFLOW, short_vol_17, 0u},
      {"vol_0_overflow_at_min",
       FsInfoClass::FileFsVolumeInformation,
       24u,
       STATUS_BUFFER_OVERFLOW,
       {},
       0u},
      // Control: a valid 18-byte reply confirms Dcb->VolumeLabel is active.
      {"vol_18_control_with_override", FsInfoClass::FileFsVolumeInformation,
       64u, STATUS_SUCCESS, MakeVolumeInfoPayload(0x12345678u, 0u, nullptr, 0u),
       0u},
  };
  std::vector<VolumeQuerySample> writable_samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/false, kOverrideLabel, writable_cases,
      &writable_samples));
  for (size_t i = 0; i + 1u < writable_cases.size(); ++i) {
    ExpectRejectedVolumeSample(writable_cases[i], writable_samples[i],
                               STATUS_INVALID_PARAMETER);
  }
  EXPECT_EQ(writable_samples.back().matched_hits, 1u);
  EXPECT_EQ(writable_samples.back().extra_matches, 0u);
  ExpectVolumeLabelSample(writable_samples.back(), 64u, kOverrideLabel,
                          0x12345678u);

  // Read-only mount: an 11-byte FileFsAttributeInformation reply omitting
  // FILE_READ_ONLY_VOLUME must be rejected instead of skipping the flag.
  std::vector<uint8_t> short_attr_11 =
      MakeAttrInfoPayload(kBaseAttrFlags, 255, 0u, nullptr, 0u);
  short_attr_11.resize(11u);
  const std::vector<ScriptedVolumeCase> ro_cases = {
      {"attr_11_success_ro", FsInfoClass::FileFsAttributeInformation, 64u,
       STATUS_SUCCESS, short_attr_11, 0u},
      {"attr_11_overflow_ro", FsInfoClass::FileFsAttributeInformation, 64u,
       STATUS_BUFFER_OVERFLOW, short_attr_11, 0u},
      {"attr_0_success_ro",
       FsInfoClass::FileFsAttributeInformation,
       16u,
       STATUS_SUCCESS,
       {},
       0u},
      {"attr_0_overflow_at_min_ro",
       FsInfoClass::FileFsAttributeInformation,
       16u,
       STATUS_BUFFER_OVERFLOW,
       {},
       0u},
  };
  std::vector<VolumeQuerySample> ro_samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/true, std::nullopt, ro_cases, &ro_samples));
  for (size_t i = 0; i < ro_cases.size(); ++i) {
    ExpectRejectedVolumeSample(ro_cases[i], ro_samples[i],
                               STATUS_INVALID_PARAMETER);
  }
}

TEST(DokanEventResultSuite, QueryVolumeReplyOversizedFixedClassRejected) {
  using fstest::nt::FsInfoClass;

  struct RejectedCase {
    ScriptedVolumeCase spec;
    NTSTATUS expected_status;
  };
  const std::vector<RejectedCase> rejected = {
      {{"size_25_in_128_success", FsInfoClass::FileFsSizeInformation, 128u,
        STATUS_SUCCESS, std::vector<uint8_t>(25u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"size_28_in_128_success", FsInfoClass::FileFsSizeInformation, 128u,
        STATUS_SUCCESS, std::vector<uint8_t>(28u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"size_128_in_128_success", FsInfoClass::FileFsSizeInformation, 128u,
        STATUS_SUCCESS, std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"size_128_in_256_success", FsInfoClass::FileFsSizeInformation, 256u,
        STATUS_SUCCESS, std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"size_128_in_128_info_status", FsInfoClass::FileFsSizeInformation, 128u,
        STATUS_OBJECT_NAME_EXISTS, std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"size_128_in_24_past_caller", FsInfoClass::FileFsSizeInformation, 24u,
        STATUS_SUCCESS, std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INSUFFICIENT_RESOURCES},
      {{"full_size_33_in_128_success", FsInfoClass::FileFsFullSizeInformation,
        128u, STATUS_SUCCESS, std::vector<uint8_t>(33u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"full_size_36_in_128_success", FsInfoClass::FileFsFullSizeInformation,
        128u, STATUS_SUCCESS, std::vector<uint8_t>(36u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"full_size_128_in_128_success", FsInfoClass::FileFsFullSizeInformation,
        128u, STATUS_SUCCESS, std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"full_size_128_in_256_success", FsInfoClass::FileFsFullSizeInformation,
        256u, STATUS_SUCCESS, std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INVALID_PARAMETER},
      {{"full_size_128_in_32_past_caller",
        FsInfoClass::FileFsFullSizeInformation, 32u, STATUS_SUCCESS,
        std::vector<uint8_t>(128u, 0x5Au), 0u},
       STATUS_INSUFFICIENT_RESOURCES},
  };

  fstest::nt::FileFsSizeInfo size_info{};
  size_info.total_allocation_units.QuadPart = 1024;
  size_info.available_allocation_units.QuadPart = 512;
  size_info.sectors_per_allocation_unit = 8;
  size_info.bytes_per_sector = 512;

  fstest::nt::FileFsFullSizeInfo full_size_info{};
  full_size_info.total_allocation_units.QuadPart = 2048;
  full_size_info.caller_available_allocation_units.QuadPart = 768;
  full_size_info.actual_available_allocation_units.QuadPart = 1024;
  full_size_info.sectors_per_allocation_unit = 8;
  full_size_info.bytes_per_sector = 512;

  std::vector<ScriptedVolumeCase> cases;
  cases.reserve(rejected.size() + 2u);
  for (const RejectedCase &item : rejected) {
    cases.push_back(item.spec);
  }
  // Controls: exact-size fixed-class replies succeed in larger caller buffers
  // without modifying trailing caller bytes.
  cases.push_back({"size_24_in_128_exact", FsInfoClass::FileFsSizeInformation,
                   128u, STATUS_SUCCESS, ToBytes(size_info), 0u});
  cases.push_back({"full_size_32_in_128_exact",
                   FsInfoClass::FileFsFullSizeInformation, 128u, STATUS_SUCCESS,
                   ToBytes(full_size_info), 0u});

  std::vector<VolumeQuerySample> samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/false, std::nullopt, cases, &samples));
  for (size_t i = 0; i < rejected.size(); ++i) {
    ExpectRejectedVolumeSample(rejected[i].spec, samples[i],
                               rejected[i].expected_status);
  }

  const VolumeQuerySample &size_ok = samples[rejected.size()];
  EXPECT_EQ(size_ok.matched_hits, 1u);
  EXPECT_EQ(size_ok.extra_matches, 0u);
  ASSERT_EQ(size_ok.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(size_ok.status);
  EXPECT_EQ(size_ok.information, sizeof(size_info));
  EXPECT_EQ(std::memcmp(size_ok.bytes.data(), &size_info, sizeof(size_info)),
            0);
  ExpectVolPoisonTail(size_ok.bytes, sizeof(size_info));

  const VolumeQuerySample &full_ok = samples[rejected.size() + 1u];
  EXPECT_EQ(full_ok.matched_hits, 1u);
  EXPECT_EQ(full_ok.extra_matches, 0u);
  ASSERT_EQ(full_ok.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(full_ok.status);
  EXPECT_EQ(full_ok.information, sizeof(full_size_info));
  EXPECT_EQ(std::memcmp(full_ok.bytes.data(), &full_size_info,
                        sizeof(full_size_info)),
            0);
  ExpectVolPoisonTail(full_ok.bytes, sizeof(full_size_info));
}

TEST(DokanEventResultSuite, QueryVolumeReplyOversizedOrOddNameLengthRejected) {
  using fstest::nt::FsInfoClass;
  constexpr wchar_t kLabel[] = L"DOKAN";
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kOddAboveMax = static_cast<ULONG>(UINT16_MAX);
  constexpr ULONG kEvenAboveMax = static_cast<ULONG>(UINT16_MAX) + 1u;
  constexpr ULONG kStructWrapEven = UINT32_MAX - 19u;
  constexpr ULONG kHeaderWrapEven = UINT32_MAX - 17u;

  struct ExpectedCase {
    ScriptedVolumeCase spec;
    NTSTATUS expected_status;
  };
  const std::vector<ExpectedCase> expected = {
      {{"vol_success_len_past_written", FsInfoClass::FileFsVolumeInformation,
        64u, STATUS_SUCCESS, MakeVolumeInfoPayload(1u, 8u, kLabel, 6u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_success_odd_len_7", FsInfoClass::FileFsVolumeInformation, 25u,
        STATUS_SUCCESS, MakeVolumeInfoPayload(1u, 7u, kLabel, 7u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_success_odd_len_1", FsInfoClass::FileFsVolumeInformation, 64u,
        STATUS_SUCCESS, MakeVolumeInfoPayload(1u, 1u, kLabel, 6u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_overflow_odd_len_9", FsInfoClass::FileFsVolumeInformation, 25u,
        STATUS_BUFFER_OVERFLOW, MakeVolumeInfoPayload(1u, 9u, kLabel, 7u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_overflow_odd_above_u16_cap", FsInfoClass::FileFsVolumeInformation,
        24u, STATUS_BUFFER_OVERFLOW,
        MakeVolumeInfoPayload(1u, kOddAboveMax, kLabel, 6u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_overflow_even_above_u16_cap", FsInfoClass::FileFsVolumeInformation,
        24u, STATUS_BUFFER_OVERFLOW,
        MakeVolumeInfoPayload(1u, kEvenAboveMax, kLabel, 6u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_overflow_struct_u32_wrap", FsInfoClass::FileFsVolumeInformation,
        24u, STATUS_BUFFER_OVERFLOW,
        MakeVolumeInfoPayload(1u, kStructWrapEven, kLabel, 6u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_overflow_header_u32_wrap", FsInfoClass::FileFsVolumeInformation,
        24u, STATUS_BUFFER_OVERFLOW,
        MakeVolumeInfoPayload(1u, kHeaderWrapEven, kLabel, 6u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"vol_written_past_caller", FsInfoClass::FileFsVolumeInformation, 24u,
        STATUS_SUCCESS, MakeVolumeInfoPayload(1u, 6u, kLabel, 7u), 0u},
       STATUS_INSUFFICIENT_RESOURCES},
      {{"attr_success_len_past_written",
        FsInfoClass::FileFsAttributeInformation, 64u, STATUS_SUCCESS,
        MakeAttrInfoPayload(kBaseAttrFlags, 255, 6u, kFsName, 4u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"attr_success_odd_len_5", FsInfoClass::FileFsAttributeInformation, 17u,
        STATUS_SUCCESS,
        MakeAttrInfoPayload(kBaseAttrFlags, 255, 5u, kFsName, 5u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"attr_overflow_full_len_8_in_17",
        FsInfoClass::FileFsAttributeInformation, 17u, STATUS_BUFFER_OVERFLOW,
        MakeAttrInfoPayload(kBaseAttrFlags, 255, 8u, kFsName, 5u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"attr_overflow_len_6_in_16", FsInfoClass::FileFsAttributeInformation,
        16u, STATUS_BUFFER_OVERFLOW,
        MakeAttrInfoPayload(kBaseAttrFlags, 255, 6u, kFsName, 4u), 0u},
       STATUS_INVALID_PARAMETER},
      {{"attr_written_past_caller", FsInfoClass::FileFsAttributeInformation,
        16u, STATUS_BUFFER_OVERFLOW,
        MakeAttrInfoPayload(kBaseAttrFlags, 255, 4u, kFsName, 5u), 0u},
       STATUS_INSUFFICIENT_RESOURCES},
  };

  std::vector<ScriptedVolumeCase> cases;
  cases.reserve(expected.size());
  for (const ExpectedCase &item : expected) {
    cases.push_back(item.spec);
  }
  std::vector<VolumeQuerySample> samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/false, std::nullopt, cases, &samples));
  for (size_t i = 0; i < expected.size(); ++i) {
    ExpectRejectedVolumeSample(expected[i].spec, samples[i],
                               expected[i].expected_status);
  }

  // Invalid embedded VolumeLabelLength must also be rejected before applying a
  // cached Dcb->VolumeLabel override.
  const std::vector<ScriptedVolumeCase> override_cases = {
      {"vol_override_success_len_past_written",
       FsInfoClass::FileFsVolumeInformation, 64u, STATUS_SUCCESS,
       MakeVolumeInfoPayload(1u, 8u, kLabel, 6u), 0u},
      {"vol_override_overflow_odd_len", FsInfoClass::FileFsVolumeInformation,
       25u, STATUS_BUFFER_OVERFLOW, MakeVolumeInfoPayload(1u, 9u, kLabel, 7u),
       0u},
  };
  std::vector<VolumeQuerySample> override_samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/false, std::wstring(L"OVR_LABEL"), override_cases,
      &override_samples));
  for (size_t i = 0; i < override_cases.size(); ++i) {
    ExpectRejectedVolumeSample(override_cases[i], override_samples[i],
                               STATUS_INVALID_PARAMETER);
  }
}

TEST(DokanEventResultSuite, QueryVolumeReplyErrorAndWarningZeroInformation) {
  using fstest::nt::FsInfoClass;
  constexpr ULONG_PTR kIosbSentinel = 0xBEEFu;
  const std::vector<uint8_t> kNoise32(32u, 0x5Au);

  // For non-overflow NT_WARNING (!NT_ERROR), IopCompleteRequest writes
  // UserIosb and copies IoStatus.Information bytes back to user mode; seed
  // iosb.information with a non-zero sentinel to prove the kernel wrote 0.
  // For NT_ERROR, IopCompleteRequest may leave UserIosb untouched, so seed 0
  // and verify no non-zero Information or payload bytes leak back.
  const std::vector<ScriptedVolumeCase> cases = {
      {"vol_error_access_denied", FsInfoClass::FileFsVolumeInformation, 64u,
       STATUS_ACCESS_DENIED, kNoise32, 0u},
      {"size_error_unsuccessful", FsInfoClass::FileFsSizeInformation, 64u,
       STATUS_UNSUCCESSFUL, kNoise32, 0u},
      {"full_size_error_access_denied", FsInfoClass::FileFsFullSizeInformation,
       64u, STATUS_ACCESS_DENIED, kNoise32, 0u},
      {"vol_warn_no_more_files", FsInfoClass::FileFsVolumeInformation, 64u,
       STATUS_NO_MORE_FILES, kNoise32, kIosbSentinel},
      {"size_warn_device_busy", FsInfoClass::FileFsSizeInformation, 64u,
       STATUS_DEVICE_BUSY, kNoise32, kIosbSentinel},
      {"full_size_warn_no_more_files", FsInfoClass::FileFsFullSizeInformation,
       64u, STATUS_NO_MORE_FILES, kNoise32, kIosbSentinel},
      // Non-output replies whose inline BufferLength exceeds the caller buffer
      // still preserve EventInfo->Status with Information = 0.
      {"vol_error_payload_past_caller", FsInfoClass::FileFsVolumeInformation,
       24u, STATUS_ACCESS_DENIED, kNoise32, 0u},
      {"vol_warn_payload_past_caller", FsInfoClass::FileFsVolumeInformation,
       24u, STATUS_NO_MORE_FILES, kNoise32, kIosbSentinel},
  };
  std::vector<VolumeQuerySample> samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/false, std::wstring(L"OVR_LABEL"), cases, &samples));
  for (size_t i = 0; i < cases.size(); ++i) {
    ExpectRejectedVolumeSample(cases[i], samples[i], cases[i].reply_status);
    if (fstest::nt::NtWarning(cases[i].reply_status)) {
      EXPECT_EQ(samples[i].iosb_status, cases[i].reply_status) << cases[i].name;
    }
  }

  const std::vector<ScriptedVolumeCase> ro_cases = {
      {"attr_error_ro", FsInfoClass::FileFsAttributeInformation, 64u,
       STATUS_ACCESS_DENIED, kNoise32, 0u},
      {"attr_warn_ro", FsInfoClass::FileFsAttributeInformation, 64u,
       STATUS_DEVICE_BUSY, kNoise32, kIosbSentinel},
  };
  std::vector<VolumeQuerySample> ro_samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/true, std::nullopt, ro_cases, &ro_samples));
  ExpectRejectedVolumeSample(ro_cases[0], ro_samples[0], STATUS_ACCESS_DENIED);
  ExpectRejectedVolumeSample(ro_cases[1], ro_samples[1], STATUS_DEVICE_BUSY);
  EXPECT_EQ(ro_samples[1].iosb_status, STATUS_DEVICE_BUSY);
}

TEST(DokanEventResultSuite, QueryVolumeReplyOverflowValidAccepted) {
  using fstest::nt::FsInfoClass;
  // U+0102 encodes as UTF-16LE {0x02, 0x01}, so splitting at byte 24 (offset 6
  // inside VolumeLabel) verifies the low byte 0x02 is copied verbatim.
  static constexpr wchar_t kLabel[] = L"DOK\u0102N";
  constexpr std::wstring_view kLabelView(kLabel, std::size(kLabel) - 1u);
  constexpr ULONG kLabelBytes =
      static_cast<ULONG>(kLabelView.size() * sizeof(wchar_t));
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kSerial = 0x22334455u;
  constexpr ULONG kMaxPathLabelBytes =
      static_cast<ULONG>(MAX_PATH * sizeof(wchar_t));
  constexpr ULONG kMaxLabelBytes = static_cast<ULONG>(UINT16_MAX) - 1u;

  fstest::nt::FileFsSizeInfo size_info{};
  size_info.total_allocation_units.QuadPart = 1000;
  size_info.available_allocation_units.QuadPart = 400;
  size_info.sectors_per_allocation_unit = 8;
  size_info.bytes_per_sector = 512;

  fstest::nt::FileFsFullSizeInfo full_size_info{};
  full_size_info.total_allocation_units.QuadPart = 2000;
  full_size_info.caller_available_allocation_units.QuadPart = 700;
  full_size_info.actual_available_allocation_units.QuadPart = 900;
  full_size_info.sectors_per_allocation_unit = 8;
  full_size_info.bytes_per_sector = 512;

  const std::vector<ScriptedVolumeCase> ro_cases = {
      {"vol_24_overflow", FsInfoClass::FileFsVolumeInformation, 24u,
       STATUS_BUFFER_OVERFLOW,
       MakeVolumeInfoPayload(kSerial, kLabelBytes, kLabel, 6u), 0u},
      {"vol_25_overflow_odd", FsInfoClass::FileFsVolumeInformation, 25u,
       STATUS_BUFFER_OVERFLOW,
       MakeVolumeInfoPayload(kSerial, kLabelBytes, kLabel, 7u), 0u},
      {"vol_27_overflow_odd", FsInfoClass::FileFsVolumeInformation, 27u,
       STATUS_BUFFER_OVERFLOW,
       MakeVolumeInfoPayload(kSerial, kLabelBytes, kLabel, 9u), 0u},
      {"vol_28_exact", FsInfoClass::FileFsVolumeInformation, 28u,
       STATUS_SUCCESS, MakeVolumeInfoPayload(kSerial, kLabelBytes, kLabel, 10u),
       0u},
      {"vol_18_empty", FsInfoClass::FileFsVolumeInformation, 24u,
       STATUS_SUCCESS, MakeVolumeInfoPayload(kSerial, 0u, nullptr, 0u), 0u},
      {"vol_24_overflow_len_64", FsInfoClass::FileFsVolumeInformation, 24u,
       STATUS_BUFFER_OVERFLOW, MakeVolumeInfoPayload(kSerial, 64u, kLabel, 6u),
       0u},
      {"vol_24_overflow_len_520", FsInfoClass::FileFsVolumeInformation, 24u,
       STATUS_BUFFER_OVERFLOW,
       MakeVolumeInfoPayload(kSerial, kMaxPathLabelBytes, kLabel, 6u), 0u},
      {"vol_24_overflow_len_65534", FsInfoClass::FileFsVolumeInformation, 24u,
       STATUS_BUFFER_OVERFLOW,
       MakeVolumeInfoPayload(kSerial, kMaxLabelBytes, kLabel, 6u), 0u},
      {"attr_16_overflow", FsInfoClass::FileFsAttributeInformation, 16u,
       STATUS_BUFFER_OVERFLOW,
       MakeAttrInfoPayload(kBaseAttrFlags, 255, 4u, kFsName, 4u), 0u},
      {"attr_17_overflow_odd", FsInfoClass::FileFsAttributeInformation, 17u,
       STATUS_BUFFER_OVERFLOW,
       MakeAttrInfoPayload(kBaseAttrFlags, 255, 5u, kFsName, 5u), 0u},
      {"attr_18_overflow", FsInfoClass::FileFsAttributeInformation, 18u,
       STATUS_BUFFER_OVERFLOW,
       MakeAttrInfoPayload(kBaseAttrFlags, 255, 6u, kFsName, 6u), 0u},
      {"attr_19_overflow_odd", FsInfoClass::FileFsAttributeInformation, 19u,
       STATUS_BUFFER_OVERFLOW,
       MakeAttrInfoPayload(kBaseAttrFlags, 255, 7u, kFsName, 7u), 0u},
      {"attr_20_exact", FsInfoClass::FileFsAttributeInformation, 20u,
       STATUS_SUCCESS,
       MakeAttrInfoPayload(kBaseAttrFlags, 255, 8u, kFsName, 8u), 0u},
      {"attr_12_empty", FsInfoClass::FileFsAttributeInformation, 16u,
       STATUS_SUCCESS,
       MakeAttrInfoPayload(kBaseAttrFlags, 255, 0u, nullptr, 0u), 0u},
      {"size_24_exact", FsInfoClass::FileFsSizeInformation, 24u, STATUS_SUCCESS,
       ToBytes(size_info), 0u},
      {"full_size_32_exact", FsInfoClass::FileFsFullSizeInformation, 32u,
       STATUS_SUCCESS, ToBytes(full_size_info), 0u},
  };
  std::vector<VolumeQuerySample> samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/true, std::nullopt, ro_cases, &samples));
  for (size_t i = 0; i < ro_cases.size(); ++i) {
    EXPECT_EQ(samples[i].matched_hits, 1u) << ro_cases[i].name;
    EXPECT_EQ(samples[i].extra_matches, 0u) << ro_cases[i].name;
  }

  ExpectVolumeLabelSample(samples[0], 24u, kLabelView, kSerial);
  ExpectVolumeLabelSample(samples[1], 25u, kLabelView, kSerial);
  EXPECT_EQ(samples[1].bytes[24], 0x02u);
  ExpectVolumeLabelSample(samples[2], 27u, kLabelView, kSerial);
  ExpectVolumeLabelSample(samples[3], 28u, kLabelView, kSerial);
  ExpectVolumeLabelSample(samples[4], 24u, L"", kSerial);

  constexpr ULONG kDeclaredLens[] = {64u, kMaxPathLabelBytes, kMaxLabelBytes};
  for (size_t i = 0; i < std::size(kDeclaredLens); ++i) {
    SCOPED_TRACE(ro_cases[5u + i].name);
    const VolumeQuerySample &s = samples[5u + i];
    ASSERT_EQ(s.status, STATUS_BUFFER_OVERFLOW);
    EXPECT_EQ(s.information, 24u);
    fstest::nt::FileFsVolumeInfo hdr{};
    std::memcpy(&hdr, s.bytes.data(), kVolHeaderBytes);
    EXPECT_EQ(hdr.volume_serial_number, kSerial);
    EXPECT_EQ(hdr.supports_objects, BOOLEAN{FALSE});
    EXPECT_EQ(hdr.volume_label_length, kDeclaredLens[i]);
    EXPECT_EQ(s.bytes[17], 0u);
    EXPECT_EQ(std::memcmp(s.bytes.data() + kVolHeaderBytes, kLabel, 6u), 0);
    ExpectVolPoisonTail(s.bytes, 24u);
  }

  const ULONG kExpectedRoAttrs = kBaseAttrFlags | FILE_READ_ONLY_VOLUME;
  for (size_t i = 8u; i <= 13u; ++i) {
    SCOPED_TRACE(ro_cases[i].name);
    const VolumeQuerySample &s = samples[i];
    const size_t expected_info = ro_cases[i].payload.size();
    const size_t expected_copy = expected_info - kAttrHeaderBytes;
    ASSERT_EQ(s.status, ro_cases[i].reply_status)
        << fstest::core::FormatNtStatus(s.status);
    EXPECT_EQ(s.information, expected_info);
    fstest::nt::FileFsAttributeInfo hdr{};
    std::memcpy(&hdr, s.bytes.data(), kAttrHeaderBytes);
    EXPECT_EQ(hdr.file_system_attributes, kExpectedRoAttrs);
    EXPECT_EQ(hdr.maximum_component_name_length, 255);
    EXPECT_EQ(hdr.file_system_name_length, static_cast<ULONG>(expected_copy));
    if (expected_copy > 0u) {
      EXPECT_EQ(std::memcmp(s.bytes.data() + kAttrHeaderBytes, kFsName,
                            expected_copy),
                0);
    }
    ExpectVolPoisonTail(s.bytes, expected_info);
  }

  ASSERT_EQ(samples[14].status, STATUS_SUCCESS);
  EXPECT_EQ(samples[14].information, sizeof(size_info));
  EXPECT_EQ(
      std::memcmp(samples[14].bytes.data(), &size_info, sizeof(size_info)), 0);
  ExpectVolPoisonTail(samples[14].bytes, sizeof(size_info));

  ASSERT_EQ(samples[15].status, STATUS_SUCCESS);
  EXPECT_EQ(samples[15].information, sizeof(full_size_info));
  EXPECT_EQ(std::memcmp(samples[15].bytes.data(), &full_size_info,
                        sizeof(full_size_info)),
            0);
  ExpectVolPoisonTail(samples[15].bytes, sizeof(full_size_info));

  // Valid replies (both shorter STATUS_SUCCESS and STATUS_BUFFER_OVERFLOW)
  // overridden by a longer cached Dcb->VolumeLabel preserve NTFS overflow
  // semantics (full VolumeLabelLength and odd trailing byte).
  const std::wstring kOverride = L"OVR\u0102LBL";
  const std::vector<ScriptedVolumeCase> override_cases = {
      {"override_from_empty_25", FsInfoClass::FileFsVolumeInformation, 25u,
       STATUS_SUCCESS, MakeVolumeInfoPayload(kSerial, 0u, nullptr, 0u), 0u},
      {"override_from_overflow_24", FsInfoClass::FileFsVolumeInformation, 24u,
       STATUS_BUFFER_OVERFLOW,
       MakeVolumeInfoPayload(kSerial, kLabelBytes, kLabel, 6u), 0u},
  };
  std::vector<VolumeQuerySample> override_samples;
  ASSERT_NO_FATAL_FAILURE(RunScriptedVolumeQueries(
      /*write_protect=*/false, kOverride, override_cases, &override_samples));
  for (size_t i = 0; i < override_cases.size(); ++i) {
    EXPECT_EQ(override_samples[i].matched_hits, 1u) << override_cases[i].name;
    EXPECT_EQ(override_samples[i].extra_matches, 0u) << override_cases[i].name;
  }
  ExpectVolumeLabelSample(override_samples[0], 25u, kOverride, kSerial);
  EXPECT_EQ(override_samples[0].bytes[24], 0x02u);
  ExpectVolumeLabelSample(override_samples[1], 24u, kOverride, kSerial);
}

TEST(DokanEventResultSuite, DokanDllQueryVolumeTruncationMatchesNtfs) {
  using fstest::nt::FsInfoClass;
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtSetVolumeInformationFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring kInitialLabel = L"DOK\u0102N";
  auto fs = ControllableFs::Create(kInitialLabel);
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring root_p = mount.Path(L"");
  fstest::core::UniqueHandle dir_h(
      ::CreateFileW(root_p.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                    fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  const std::wstring vol_p = mount.VolumeDevicePath();
  fstest::core::UniqueHandle vol_h(::CreateFileW(
      vol_p.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      fstest::core::kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(dir_h.valid() && vol_h.valid());

  // Dcb->VolumeLabel == NULL path (dokan/volume.c DokanFsVolumeInformation),
  // including 4160 bytes to exercise the non-pool EventResult allocation path.
  for (const ULONG req_len : {ULONG{24}, ULONG{25}, ULONG{26}, ULONG{27},
                              ULONG{28}, ULONG{32}, ULONG{4160}}) {
    const VolumeQuerySample sample = QueryVolumeInfoPoisoned(
        dir_h.get(), FsInfoClass::FileFsVolumeInformation, req_len);
    ExpectVolumeLabelSample(sample, req_len, kInitialLabel);
  }

  // dokan/volume.c DokanFsAttributeInformation even and odd overflow lengths.
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr size_t kFsNameBytes = (std::size(kFsName) - 1u) * sizeof(wchar_t);
  for (const ULONG req_len :
       {ULONG{16}, ULONG{17}, ULONG{18}, ULONG{19}, ULONG{20}, ULONG{24}}) {
    SCOPED_TRACE("attr req_len=" + std::to_string(req_len));
    const VolumeQuerySample sample = QueryVolumeInfoPoisoned(
        dir_h.get(), FsInfoClass::FileFsAttributeInformation, req_len);
    const size_t avail = static_cast<size_t>(req_len) - kAttrHeaderBytes;
    const bool overflow = kFsNameBytes > avail;
    const size_t expected_copy = overflow ? avail : kFsNameBytes;
    const size_t expected_info = kAttrHeaderBytes + expected_copy;
    ASSERT_EQ(sample.status, overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(sample.status);
    EXPECT_EQ(sample.information, expected_info);
    fstest::nt::FileFsAttributeInfo hdr{};
    std::memcpy(&hdr, sample.bytes.data(), kAttrHeaderBytes);
    EXPECT_EQ(hdr.file_system_name_length, static_cast<ULONG>(expected_copy));
    EXPECT_EQ(std::memcmp(sample.bytes.data() + kAttrHeaderBytes, kFsName,
                          expected_copy),
              0);
    ExpectVolPoisonTail(sample.bytes, expected_info);
  }

  // Dcb->VolumeLabel != NULL path (sys/volume.c DokanApplyVolumeLabelOverride),
  // covering longer, shorter, and empty overrides over dokan3.dll replies.
  const std::wstring kOverrideLabel = L"OVR\u0102LBL";
  ASSERT_EQ(SetVolumeLabelNt(vol_h.get(), kOverrideLabel), STATUS_SUCCESS);
  for (const ULONG req_len :
       {ULONG{24}, ULONG{25}, ULONG{27}, ULONG{32}, ULONG{40}}) {
    const VolumeQuerySample sample = QueryVolumeInfoPoisoned(
        dir_h.get(), FsInfoClass::FileFsVolumeInformation, req_len);
    ExpectVolumeLabelSample(sample, req_len, kOverrideLabel);
  }

  for (const std::wstring_view short_label :
       {std::wstring_view(L"A"), std::wstring_view(L"")}) {
    ASSERT_EQ(SetVolumeLabelNt(vol_h.get(), short_label), STATUS_SUCCESS);
    const VolumeQuerySample sample = QueryVolumeInfoPoisoned(
        dir_h.get(), FsInfoClass::FileFsVolumeInformation, 24u);
    ExpectVolumeLabelSample(sample, 24u, short_label);
  }

  vol_h.reset();
  dir_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(DokanEventResultSuite, BuildEventStartFlagsMapsStandardAndPrivateBits) {
  EXPECT_EQ(DokanBuildEventStartFlags(0ULL, FALSE, FALSE), 0ULL);

  // DEBUG, STDERR, and NETWORK never map into EVENT_START.Flags; IPC batching
  // comes strictly from the resolved AllowIpcBatching argument; reserved
  // standard bits (such as SDK-only bit 18 and unassigned bit 20) are omitted.
  constexpr ULONG64 kUnmapped =
      DOKAN_OPTION_DEBUG | DOKAN_OPTION_STDERR | DOKAN_OPTION_NETWORK |
      DOKAN_OPTION_ALLOW_IPC_BATCHING | (1ULL << 18u) | (1ULL << 20u);
  EXPECT_EQ(DokanBuildEventStartFlags(kUnmapped, FALSE, FALSE), 0ULL);

  struct FlagCase {
    ULONG64 option_bit;
    ULONG64 event_bit;
  };
  constexpr FlagCase kCases[] = {
      {DOKAN_OPTION_ALT_STREAM, DOKAN_EVENT_ALTERNATIVE_STREAM_ON},
      {DOKAN_OPTION_REMOVABLE, DOKAN_EVENT_REMOVABLE},
      {DOKAN_OPTION_WRITE_PROTECT, DOKAN_EVENT_WRITE_PROTECT},
      {DOKAN_OPTION_MOUNT_MANAGER, DOKAN_EVENT_MOUNT_MANAGER},
      {DOKAN_OPTION_CURRENT_SESSION, DOKAN_EVENT_CURRENT_SESSION},
      {DOKAN_OPTION_FILELOCK_USER_MODE, DOKAN_EVENT_FILELOCK_USER_MODE},
      {DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE,
       DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT},
      {DOKAN_OPTION_CASE_SENSITIVE, DOKAN_EVENT_CASE_SENSITIVE},
      {DOKAN_OPTION_DISPATCH_DRIVER_LOGS, DOKAN_EVENT_DISPATCH_DRIVER_LOGS},
      {DOKAN_OPTION_POSIX_UNLINK_RENAME, DOKAN_EVENT_POSIX_UNLINK_RENAME},
  };
  ULONG64 all_opts = 0ULL;
  ULONG64 all_events = 0ULL;
  for (const FlagCase &tc : kCases) {
    SCOPED_TRACE(tc.option_bit);
    EXPECT_EQ(DokanBuildEventStartFlags(tc.option_bit, FALSE, FALSE),
              tc.event_bit);
    all_opts |= tc.option_bit;
    all_events |= tc.event_bit;
  }

  EXPECT_EQ(DokanBuildEventStartFlags(0ULL, TRUE, FALSE),
            DOKAN_EVENT_ALLOW_IPC_BATCHING);
  EXPECT_EQ(DokanBuildEventStartFlags(0ULL, FALSE, TRUE),
            DOKAN_EVENT_DRIVE_LETTER_IN_USE);

  // Private bits 56..63 are forwarded unchanged.
  constexpr ULONG64 kPriv56 = 1ULL << 56u;
  constexpr ULONG64 kPriv63 = 1ULL << 63u;
  EXPECT_EQ(DokanBuildEventStartFlags(kPriv56, FALSE, FALSE), kPriv56);
  EXPECT_EQ(DokanBuildEventStartFlags(kPriv63, FALSE, FALSE), kPriv63);
  EXPECT_EQ(DokanBuildEventStartFlags(DOKAN_OPTION_PRIVATE_MASK, FALSE, FALSE),
            DOKAN_EVENT_PRIVATE_MASK);
  EXPECT_EQ(DokanBuildEventStartFlags(all_opts | kUnmapped | kPriv56 | kPriv63,
                                      TRUE, TRUE),
            all_events | DOKAN_EVENT_ALLOW_IPC_BATCHING |
                DOKAN_EVENT_DRIVE_LETTER_IN_USE | kPriv56 | kPriv63);
}

struct MountPointArenaDeleter {
  void operator()(const DOKAN_MOUNT_POINT_INFO *ptr) const noexcept {
    // DokanDecodeMountPointList is linked statically from
    // dokan_event_result_obj and allocates via this module's CRT calloc.
    std::free(const_cast<DOKAN_MOUNT_POINT_INFO *>(ptr));
  }
};

using UniqueMountPointArena =
    std::unique_ptr<const DOKAN_MOUNT_POINT_INFO, MountPointArenaDeleter>;

struct SyntheticWireMountEntry {
  ULONG struct_size = DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE;
  ULONG type = DOKAN_DISK_FILE_SYSTEM;
  ULONG session_id = 0u;
  ULONG64 mount_options = 0ULL;
  std::wstring mount_point;
  std::wstring unc_name;
  std::wstring device_name;
  bool include_trailing_nul = true;
};

std::vector<uint8_t> PackSyntheticMountPointList(
    const std::vector<SyntheticWireMountEntry> &entries) {
  std::vector<uint8_t> out;
  size_t prev_offset = 0u;
  ULONG prev_stride = 0u;
  bool has_prev = false;
  for (const auto &spec : entries) {
    const ULONG nul_bytes =
        spec.include_trailing_nul ? static_cast<ULONG>(sizeof(WCHAR)) : 0u;
    ULONG cursor = spec.struct_size;
    auto alloc_slice = [&](const std::wstring &s, ULONG *off, ULONG *len) {
      if (s.empty()) {
        *off = 0u;
        *len = 0u;
        return;
      }
      *off = cursor;
      *len = static_cast<ULONG>(s.size() * sizeof(WCHAR));
      cursor += *len + nul_bytes;
    };
    EVENT_MOUNT_POINT_INFO hdr{};
    hdr.StructSize = spec.struct_size;
    hdr.NextEntryOffset = 0u;
    hdr.Type = spec.type;
    hdr.SessionId = spec.session_id;
    hdr.MountOptions = spec.mount_options;
    alloc_slice(spec.mount_point, &hdr.MountPointOffset, &hdr.MountPointLength);
    alloc_slice(spec.unc_name, &hdr.UNCNameOffset, &hdr.UNCNameLength);
    alloc_slice(spec.device_name, &hdr.DeviceNameOffset, &hdr.DeviceNameLength);
    const ULONG stride = (cursor + 7u) & ~7u;

    const size_t base = out.size();
    out.resize(base + stride, 0u);
    if (has_prev) {
      std::memcpy(out.data() + prev_offset +
                      offsetof(EVENT_MOUNT_POINT_INFO, NextEntryOffset),
                  &prev_stride, sizeof(prev_stride));
    }
    std::memcpy(out.data() + base, &hdr, sizeof(hdr));
    if (spec.struct_size > sizeof(hdr)) {
      // Fill unknown 3.x header tail bytes with non-zero data to ensure a 3.0
      // decoder ignores them.
      std::memset(out.data() + base + sizeof(hdr), 0xA5,
                  spec.struct_size - sizeof(hdr));
    }
    auto copy_slice = [&](const std::wstring &s, ULONG off, ULONG len) {
      if (len > 0u) {
        std::memcpy(out.data() + base + off, s.data(), len);
      }
    };
    copy_slice(spec.mount_point, hdr.MountPointOffset, hdr.MountPointLength);
    copy_slice(spec.unc_name, hdr.UNCNameOffset, hdr.UNCNameLength);
    copy_slice(spec.device_name, hdr.DeviceNameOffset, hdr.DeviceNameLength);
    prev_offset = base;
    prev_stride = stride;
    has_prev = true;
  }
  return out;
}

void ExpectArenaStringInBlock(LPCWSTR str, const DOKAN_MOUNT_POINT_INFO *entry,
                              size_t expected_stride,
                              std::wstring_view expected) {
  ASSERT_NE(str, nullptr);
  const auto str_addr = reinterpret_cast<uintptr_t>(str);
  const auto block_start =
      reinterpret_cast<uintptr_t>(entry) + sizeof(DOKAN_MOUNT_POINT_INFO);
  const auto block_end = reinterpret_cast<uintptr_t>(entry) + expected_stride;
  EXPECT_EQ(str_addr % sizeof(WCHAR), 0u);
  EXPECT_GE(str_addr, block_start);
  const size_t bytes_with_nul = (expected.size() + 1u) * sizeof(WCHAR);
  EXPECT_LE(str_addr + bytes_with_nul, block_end);
  EXPECT_EQ(std::wstring_view(str), expected);
}

TEST(DokanEventResultSuite,
     TranslateMountOptionsMapsWireBitsAndPreservesPrivateMask) {
  EXPECT_EQ(DokanTranslateMountOptions(0ULL, DOKAN_DISK_FILE_SYSTEM), 0ULL);
  EXPECT_EQ(DokanTranslateMountOptions(0ULL, DOKAN_NETWORK_FILE_SYSTEM),
            DOKAN_OPTION_NETWORK);
  EXPECT_EQ(DokanTranslateMountOptions(0ULL, 2u), 0ULL);

  struct FlagCase {
    ULONG64 event_bit;
    ULONG64 option_bit;
  };
  constexpr FlagCase kCases[] = {
      {DOKAN_EVENT_ALTERNATIVE_STREAM_ON, DOKAN_OPTION_ALT_STREAM},
      {DOKAN_EVENT_WRITE_PROTECT, DOKAN_OPTION_WRITE_PROTECT},
      {DOKAN_EVENT_REMOVABLE, DOKAN_OPTION_REMOVABLE},
      {DOKAN_EVENT_MOUNT_MANAGER, DOKAN_OPTION_MOUNT_MANAGER},
      {DOKAN_EVENT_CURRENT_SESSION, DOKAN_OPTION_CURRENT_SESSION},
      {DOKAN_EVENT_FILELOCK_USER_MODE, DOKAN_OPTION_FILELOCK_USER_MODE},
      {DOKAN_EVENT_CASE_SENSITIVE, DOKAN_OPTION_CASE_SENSITIVE},
      {DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT,
       DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE},
      {DOKAN_EVENT_DISPATCH_DRIVER_LOGS, DOKAN_OPTION_DISPATCH_DRIVER_LOGS},
      {DOKAN_EVENT_ALLOW_IPC_BATCHING, DOKAN_OPTION_ALLOW_IPC_BATCHING},
      {DOKAN_EVENT_POSIX_UNLINK_RENAME, DOKAN_OPTION_POSIX_UNLINK_RENAME},
  };
  ULONG64 expected_low = 0ULL;
  for (const FlagCase &tc : kCases) {
    SCOPED_TRACE(tc.event_bit);
    EXPECT_EQ(DokanTranslateMountOptions(tc.event_bit, DOKAN_DISK_FILE_SYSTEM),
              tc.option_bit);
    expected_low |= tc.option_bit;
  }
  // Explicitly verify DOKAN_EVENT_WRITE_PROTECT does not leak into STDERR and
  // DOKAN_EVENT_ALTERNATIVE_STREAM_ON does not leak into DEBUG.
  EXPECT_EQ(DokanTranslateMountOptions(DOKAN_EVENT_WRITE_PROTECT,
                                       DOKAN_DISK_FILE_SYSTEM) &
                DOKAN_OPTION_STDERR,
            0ULL);
  EXPECT_EQ(DokanTranslateMountOptions(DOKAN_EVENT_ALTERNATIVE_STREAM_ON,
                                       DOKAN_DISK_FILE_SYSTEM) &
                DOKAN_OPTION_DEBUG,
            0ULL);

  // Wire-only bits 10..12 are dropped.
  constexpr ULONG64 kWireOnly = DOKAN_EVENT_DRIVE_LETTER_IN_USE |
                                DOKAN_EVENT_DEBUG_LOCK |
                                DOKAN_EVENT_DEBUG_OPLOCKS;
  EXPECT_EQ(DokanTranslateMountOptions(kWireOnly, DOKAN_DISK_FILE_SYSTEM),
            0ULL);

  // Bits 13..55 map 1:1 except SDK-only bit 18 (reserved-zero on the wire).
  ULONG64 expected_1to1 = 0ULL;
  for (unsigned int bit = 13u; bit <= 55u; ++bit) {
    const ULONG64 mask = 1ULL << bit;
    const ULONG64 expected = (bit == 18u) ? 0ULL : mask;
    EXPECT_EQ(DokanTranslateMountOptions(mask, DOKAN_DISK_FILE_SYSTEM),
              expected)
        << "bit=" << bit;
    expected_1to1 |= expected;
  }

  // Private bits 56..63 are preserved unchanged.
  constexpr ULONG64 kPriv56 = 1ULL << 56u;
  constexpr ULONG64 kPriv63 = 1ULL << 63u;
  EXPECT_EQ(
      DokanTranslateMountOptions(kPriv56 | kPriv63, DOKAN_DISK_FILE_SYSTEM),
      kPriv56 | kPriv63);
  EXPECT_EQ(DokanTranslateMountOptions(DOKAN_EVENT_PRIVATE_MASK,
                                       DOKAN_DISK_FILE_SYSTEM),
            DOKAN_OPTION_PRIVATE_MASK);

  EXPECT_EQ(DokanTranslateMountOptions(~0ULL, DOKAN_NETWORK_FILE_SYSTEM),
            expected_low | expected_1to1 | DOKAN_OPTION_PRIVATE_MASK |
                DOKAN_OPTION_NETWORK);
}

TEST(DokanEventResultSuite,
     DecodeMountPointListBuildsArenaStripsPrefixAndHandlesLongEntries) {
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(DokanDecodeMountPointList(nullptr, 0u, FALSE, nullptr), nullptr);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));

  ULONG count = 99u;
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(DokanDecodeMountPointList(nullptr, 48u, FALSE, &count), nullptr);
  EXPECT_EQ(count, 0u);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));

  // Empty buffer returns a non-NULL sentinel with count == 0.
  count = 99u;
  UniqueMountPointArena empty_arena(
      DokanDecodeMountPointList(nullptr, 0u, FALSE, &count));
  ASSERT_NE(empty_arena, nullptr);
  EXPECT_EQ(count, 0u);

  const uint8_t dummy = 0u;
  count = 99u;
  UniqueMountPointArena empty_nonnull(
      DokanDecodeMountPointList(&dummy, 0u, TRUE, &count));
  ASSERT_NE(empty_nonnull, nullptr);
  EXPECT_EQ(count, 0u);

  const std::wstring long_unc =
      L"\\srv" + std::wstring(190u, L'u') + L"\\share";
  const std::wstring long_dev =
      L"\\Device\\DokanRedirector3" + std::wstring(80u, L'd');
  const std::wstring long_dir = L"C:\\" + std::wstring(500u, L'p') + L"\\mnt";
  const std::wstring max_dir = L"C:\\" + std::wstring(32751u, L'm');
  ASSERT_GT(long_unc.size(), 64u);
  ASSERT_GT(long_dev.size(), 64u);
  ASSERT_GT(long_dir.size(), size_t{MAX_PATH});
  ASSERT_EQ(max_dir.size(), 32754u);

  constexpr ULONG64 kPriv = (1ULL << 56u) | (1ULL << 63u);
  const std::vector<SyntheticWireMountEntry> specs = {
      {DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE, DOKAN_DISK_FILE_SYSTEM,
       static_cast<ULONG>(-1),
       DOKAN_EVENT_WRITE_PROTECT | DOKAN_EVENT_DRIVE_LETTER_IN_USE |
           DOKAN_EVENT_DEBUG_LOCK | DOKAN_EVENT_DEBUG_OPLOCKS |
           DOKAN_EVENT_POSIX_UNLINK_RENAME | kPriv,
       L"\\DosDevices\\M:", L"", L"\\Device\\Volume{1}", true},
      {DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE, DOKAN_NETWORK_FILE_SYSTEM, 7u,
       DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT | DOKAN_EVENT_CURRENT_SESSION |
           (1ULL << 14u) | (1ULL << 18u) | (1ULL << 55u) | (1ULL << 56u),
       L"\\dOsDeViCeS\\n:", long_unc, long_dev, true},
      {64u, DOKAN_DISK_FILE_SYSTEM, 3u, DOKAN_EVENT_ALLOW_IPC_BATCHING,
       L"\\DOSDEVICES\\" + long_dir, L"", L"\\Device\\Volume{3}", false},
      {DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE, DOKAN_DISK_FILE_SYSTEM, 4u, 0ULL,
       L"\\DosDevices\\" + max_dir, L"", L"", false},
  };
  const std::vector<uint8_t> packed = PackSyntheticMountPointList(specs);
  // Copy to an odd byte offset to prove decoding does not assume alignment.
  std::vector<uint8_t> unaligned(packed.size() + 1u, 0xCCu);
  std::memcpy(unaligned.data() + 1u, packed.data(), packed.size());

  const std::vector<std::wstring> expected_mps = {L"M:\\", L"n:\\", long_dir,
                                                  max_dir};
  const std::vector<ULONG64> expected_opts = {
      DOKAN_OPTION_WRITE_PROTECT | DOKAN_OPTION_POSIX_UNLINK_RENAME | kPriv,
      DOKAN_OPTION_NETWORK | DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE |
          DOKAN_OPTION_CURRENT_SESSION | (1ULL << 14u) | (1ULL << 55u) |
          (1ULL << 56u),
      DOKAN_OPTION_ALLOW_IPC_BATCHING,
      0ULL,
  };

  UniqueMountPointArena arena(DokanDecodeMountPointList(
      unaligned.data() + 1u, static_cast<ULONG>(packed.size()), FALSE, &count));
  ASSERT_NE(arena, nullptr) << ::GetLastError();
  ASSERT_EQ(count, static_cast<ULONG>(specs.size()));

  const DOKAN_MOUNT_POINT_INFO *entry = arena.get();
  for (size_t i = 0u; i < specs.size(); ++i) {
    SCOPED_TRACE(i);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(entry) % 8u, 0u);
    EXPECT_EQ(entry->StructSize,
              static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
    EXPECT_EQ(entry->Type, specs[i].type);
    EXPECT_EQ(entry->SessionId, specs[i].session_id);
    EXPECT_EQ(entry->MountOptions, expected_opts[i]);
    EXPECT_EQ(entry->ReservedPtr, nullptr);
    const size_t raw_bytes =
        sizeof(DOKAN_MOUNT_POINT_INFO) +
        (expected_mps[i].size() + 1u + specs[i].unc_name.size() + 1u +
         specs[i].device_name.size() + 1u) *
            sizeof(WCHAR);
    const size_t expected_stride = (raw_bytes + 7u) & ~size_t{7u};
    if (i + 1u < specs.size()) {
      EXPECT_EQ(entry->NextEntryOffset, static_cast<ULONG>(expected_stride));
      EXPECT_GT(entry->NextEntryOffset,
                static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
    } else {
      EXPECT_EQ(entry->NextEntryOffset, 0u);
    }
    ExpectArenaStringInBlock(entry->MountPoint, entry, expected_stride,
                             expected_mps[i]);
    ExpectArenaStringInBlock(entry->UNCName, entry, expected_stride,
                             specs[i].unc_name);
    ExpectArenaStringInBlock(entry->DeviceName, entry, expected_stride,
                             specs[i].device_name);
    entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry);
  }
  EXPECT_EQ(entry, nullptr);

  // uncOnly=TRUE keeps only entry 1.
  UniqueMountPointArena unc_arena(DokanDecodeMountPointList(
      unaligned.data() + 1u, static_cast<ULONG>(packed.size()), TRUE, &count));
  ASSERT_NE(unc_arena, nullptr);
  ASSERT_EQ(count, 1u);
  EXPECT_EQ(unc_arena->NextEntryOffset, 0u);
  EXPECT_EQ(DOKAN_NEXT_MOUNT_POINT_INFO(unc_arena.get()), nullptr);
  EXPECT_EQ(std::wstring_view(unc_arena->MountPoint), L"n:\\");
  EXPECT_EQ(std::wstring_view(unc_arena->UNCName), long_unc);
  EXPECT_EQ(std::wstring_view(unc_arena->DeviceName), long_dev);

  // Prefix-stripping edge cases (and uncOnly=TRUE returning empty sentinel).
  struct PrefixCase {
    const wchar_t *wire;
    const wchar_t *expected;
  };
  constexpr PrefixCase kPrefixCases[] = {
      {L"\\DosDevices\\P:\\", L"P:\\"},
      {L"\\DosDevices\\C:\\dir\\", L"C:\\dir\\"},
      {L"\\DosDevices\\", L""},
      {L"\\DosDevices\\1:", L"1:"},
      {L"Q:\\", L"Q:\\"},
      {L"Q:", L"Q:"},
      {L"C:\\plain", L"C:\\plain"},
      {L"\\DosDevicesX\\R:", L"\\DosDevicesX\\R:"},
      {L"\\??\\Volume{123}", L"\\??\\Volume{123}"},
      {L"", L""},
  };
  std::vector<SyntheticWireMountEntry> prefix_specs;
  for (const auto &tc : kPrefixCases) {
    SyntheticWireMountEntry s;
    s.mount_point = tc.wire;
    prefix_specs.push_back(std::move(s));
  }
  const std::vector<uint8_t> prefix_raw =
      PackSyntheticMountPointList(prefix_specs);
  UniqueMountPointArena prefix_arena(DokanDecodeMountPointList(
      prefix_raw.data(), static_cast<ULONG>(prefix_raw.size()), FALSE, &count));
  ASSERT_NE(prefix_arena, nullptr);
  ASSERT_EQ(count, static_cast<ULONG>(std::size(kPrefixCases)));
  entry = prefix_arena.get();
  for (const auto &tc : kPrefixCases) {
    ASSERT_NE(entry, nullptr);
    EXPECT_STREQ(entry->MountPoint, tc.expected) << tc.wire;
    entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry);
  }
  EXPECT_EQ(entry, nullptr);

  UniqueMountPointArena no_unc_arena(DokanDecodeMountPointList(
      prefix_raw.data(), static_cast<ULONG>(prefix_raw.size()), TRUE, &count));
  ASSERT_NE(no_unc_arena, nullptr);
  EXPECT_EQ(count, 0u);
}

TEST(DokanEventResultSuite, DecodeMountPointListRejectsMalformedWireBuffers) {
  auto expect_invalid = [](const char *label, const std::vector<uint8_t> &buf,
                           BOOL unc_only = FALSE) {
    SCOPED_TRACE(label);
    ULONG count = 77u;
    ::SetLastError(ERROR_SUCCESS);
    UniqueMountPointArena res(DokanDecodeMountPointList(
        buf.data(), static_cast<ULONG>(buf.size()), unc_only, &count));
    EXPECT_EQ(res, nullptr);
    EXPECT_EQ(count, 0u);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_DATA));
  };
  auto make_valid = []() {
    SyntheticWireMountEntry s;
    s.mount_point = L"\\DosDevices\\M:";
    s.device_name = L"\\Device\\Volume{1}";
    return PackSyntheticMountPointList({s});
  };
  auto patch_u32 = [](std::vector<uint8_t> buf, size_t off, ULONG val) {
    std::memcpy(buf.data() + off, &val, sizeof(val));
    return buf;
  };

  expect_invalid(
      "truncated_header",
      std::vector<uint8_t>(DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE - 1u, 0u));

  const std::vector<uint8_t> valid = make_valid();
  const ULONG valid_len = static_cast<ULONG>(valid.size());
  expect_invalid(
      "struct_size_small",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, StructSize), 40u));
  {
    // Empty-slice entry so StructSize misalignment is the sole failing rule
    // (not MountPointOffset < StructSize).
    std::vector<uint8_t> empty_56(56u, 0u);
    EVENT_MOUNT_POINT_INFO hdr{};
    hdr.StructSize = 52u;
    std::memcpy(empty_56.data(), &hdr, sizeof(hdr));
    expect_invalid("struct_size_misaligned", empty_56);

    // Empty-slice 48-byte buffer so StructSize > entryLimit is isolated.
    std::vector<uint8_t> empty_48(48u, 0u);
    hdr.StructSize = 56u;
    std::memcpy(empty_48.data(), &hdr, sizeof(hdr));
    expect_invalid("struct_size_oob", empty_48);
  }
  expect_invalid(
      "next_offset_small",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, NextEntryOffset), 40u));
  {
    // Two valid empty-slice 48-byte headers at offsets 0 and 52 so
    // NextEntryOffset 8-byte alignment is the sole failing rule.
    std::vector<uint8_t> misaligned(100u, 0u);
    EVENT_MOUNT_POINT_INFO first{};
    first.StructSize = 48u;
    first.NextEntryOffset = 52u;
    EVENT_MOUNT_POINT_INFO second{};
    second.StructSize = 48u;
    std::memcpy(misaligned.data(), &first, sizeof(first));
    std::memcpy(misaligned.data() + 52u, &second, sizeof(second));
    expect_invalid("next_offset_misaligned", misaligned);
  }
  expect_invalid(
      "next_offset_eof",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, NextEntryOffset),
                valid_len));
  expect_invalid(
      "next_offset_oob",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, NextEntryOffset),
                valid_len + 8u));

  // Two-entry buffers where NextEntryOffset is smaller than StructSize (with a
  // valid successor at offset 56 to isolate the check) or leaves fewer than 48
  // bytes for the successor.
  {
    std::vector<uint8_t> below_struct(128u, 0u);
    EVENT_MOUNT_POINT_INFO first{};
    first.StructSize = 64u;
    first.NextEntryOffset = 56u;
    EVENT_MOUNT_POINT_INFO second{};
    second.StructSize = 48u;
    std::memcpy(below_struct.data(), &first, sizeof(first));
    std::memcpy(below_struct.data() + 56u, &second, sizeof(second));
    expect_invalid("next_offset_below_struct_size", below_struct);

    std::vector<uint8_t> truncated_next(128u, 0u);
    first.StructSize = 48u;
    first.NextEntryOffset = 88u;  // 128 - 88 = 40 < 48
    std::memcpy(truncated_next.data(), &first, sizeof(first));
    expect_invalid("next_offset_truncated_successor", truncated_next);
  }

  expect_invalid(
      "empty_slice_nonzero_offset",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, UNCNameOffset), 48u));
  expect_invalid(
      "odd_slice_length",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, MountPointLength), 3u));
  expect_invalid(
      "slice_offset_inside_header",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, MountPointOffset),
                40u));
  expect_invalid(
      "slice_offset_oob",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, MountPointOffset),
                valid_len + 2u));
  expect_invalid(
      "slice_length_oob",
      patch_u32(valid, offsetof(EVENT_MOUNT_POINT_INFO, MountPointLength),
                valid_len));
  {
    auto wrap = patch_u32(
        valid, offsetof(EVENT_MOUNT_POINT_INFO, MountPointOffset), 0xFFFFFFF0u);
    wrap = patch_u32(wrap, offsetof(EVENT_MOUNT_POINT_INFO, MountPointLength),
                     0x20u);
    expect_invalid("slice_offset_plus_length_overflow", wrap);
  }
  {
    SyntheticWireMountEntry nul_entry;
    nul_entry.mount_point = std::wstring(L"C:\\a\0b", 6u);
    const auto nul_buf = PackSyntheticMountPointList({nul_entry});
    expect_invalid("embedded_nul_mount_point", nul_buf, FALSE);
    // Skipped empty-UNC entries are still validated when uncOnly=TRUE.
    expect_invalid("embedded_nul_skipped_unc_only", nul_buf, TRUE);
  }
  {
    SyntheticWireMountEntry nul_unc;
    nul_unc.unc_name = std::wstring(L"\\s\0h", 4u);
    expect_invalid("embedded_nul_unc_name",
                   PackSyntheticMountPointList({nul_unc}), TRUE);
  }
}

struct CreateSpyCall {
  std::wstring path;
  DOKAN_CREATE_PARAMS params{};
  bool has_sec = false;
  DOKAN_IO_SECURITY_CONTEXT sec{};
  DOKAN_CREATE_RESULT initial_result{};
  DOKAN_FILE_INFO initial_info{};
};

struct CreateSpyTeardown {
  bool is_cleanup = false;
  std::wstring path;
  DOKAN_FILE_INFO info{};
};

struct CreateSpyPlan {
  NTSTATUS probe_status = STATUS_SUCCESS;
  ULONG64 probe_ctx = 0xC001ULL;
  ULONG probe_flags =
      DOKAN_CREATE_RESULT_HAS_INFORMATION | DOKAN_CREATE_RESULT_HAS_SIZES;
  ULONG probe_info = FILE_OPENED;
  ACCESS_MASK probe_granted = 0u;
  LONGLONG probe_eof = 123;
  LONGLONG probe_alloc = 4096;

  NTSTATUS main_status = STATUS_SUCCESS;
  ULONG64 main_ctx = 0xA001ULL;
  UCHAR main_is_dir = FALSE;
  ULONG main_flags = 0u;
  ULONG main_info = 0u;
  ACCESS_MASK main_granted = 0u;
  LONGLONG main_eof = 0;
  LONGLONG main_alloc = 0;
  bool override_main_struct_size = false;
  ULONG main_struct_size = 0u;

  std::vector<CreateSpyCall> calls;
  std::vector<CreateSpyTeardown> teardowns;
};

CreateSpyPlan *SpyPlanFromInfo(const DOKAN_FILE_INFO *info) {
  return reinterpret_cast<CreateSpyPlan *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
}

NTSTATUS DOKAN_CALLBACK SpyCreate(LPCWSTR path,
                                  const DOKAN_CREATE_PARAMS *params,
                                  DOKAN_CREATE_RESULT *result,
                                  DOKAN_FILE_INFO *info) {
  CreateSpyPlan *plan = SpyPlanFromInfo(info);
  CreateSpyCall rec;
  rec.path = path != nullptr ? path : L"";
  rec.params = *params;
  if (params->SecurityContext != nullptr) {
    rec.has_sec = true;
    rec.sec = *params->SecurityContext;
  }
  rec.initial_result = *result;
  rec.initial_info = *info;
  plan->calls.push_back(std::move(rec));

  if ((info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) != 0u) {
    info->Context = plan->probe_ctx;
    result->Flags = plan->probe_flags;
    result->Information = plan->probe_info;
    result->GrantedAccess = plan->probe_granted;
    result->EndOfFile.QuadPart = plan->probe_eof;
    result->AllocationSize.QuadPart = plan->probe_alloc;
    return plan->probe_status;
  }
  info->Context = plan->main_ctx;
  info->IsDirectory = plan->main_is_dir;
  if (plan->override_main_struct_size) {
    result->StructSize = plan->main_struct_size;
  }
  result->Flags = plan->main_flags;
  result->Information = plan->main_info;
  result->GrantedAccess = plan->main_granted;
  result->EndOfFile.QuadPart = plan->main_eof;
  result->AllocationSize.QuadPart = plan->main_alloc;
  return plan->main_status;
}

VOID DOKAN_CALLBACK SpyCreateCleanup(LPCWSTR path,
                                     DOKAN_MUTATION_RESULT *result,
                                     const DOKAN_FILE_INFO *info) {
  if (result != nullptr) {
    EXPECT_EQ(result->StructSize, sizeof(*result));
    const auto *raw = reinterpret_cast<const UCHAR *>(result);
    EXPECT_NE(
        DokanIsZeroByteRange(raw, sizeof(result->StructSize), sizeof(*result)),
        FALSE);
    // Synthetic CHILD_PROBE / rejected-create cleanup must ignore Result.
    result->Flags = 0xFFu;
    result->Outcome = 99u;
  } else {
    ADD_FAILURE() << "SpyCreateCleanup received null DOKAN_MUTATION_RESULT";
  }
  SpyPlanFromInfo(info)->teardowns.push_back(
      CreateSpyTeardown{true, path != nullptr ? path : L"", *info});
}

VOID DOKAN_CALLBACK SpyCreateClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  SpyPlanFromInfo(info)->teardowns.push_back(
      CreateSpyTeardown{false, path != nullptr ? path : L"", *info});
}

NTSTATUS DOKAN_CALLBACK SpySetValidDataLength(LPCWSTR, LONGLONG,
                                              const DOKAN_FILE_INFO *) {
  return STATUS_SUCCESS;
}

class ScopedDispatchCreateHarness {
 public:
  ScopedDispatchCreateHarness(std::wstring_view path, CreateSpyPlan *plan,
                              bool include_sd = false) {
    DokanFilenameTableInit(&instance_.FileNameTable, /*CaseSensitive=*/FALSE,
                           /*UseAltStream=*/FALSE, nullptr);
    table_ok_ = DokanOpenTableInit(&instance_.OpenTable) != FALSE;

    options_.StructSize = sizeof(options_);
    options_.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(plan));
    ops_.StructSize = sizeof(ops_);
    ops_.ZwCreateFile = SpyCreate;
    ops_.Cleanup = SpyCreateCleanup;
    ops_.CloseFile = SpyCreateClose;

    instance_.DokanOptions = &options_;
    instance_.DokanOperations = &ops_;

    constexpr ULONG kHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    constexpr ULONG kSdLen =
        static_cast<ULONG>(sizeof(SECURITY_DESCRIPTOR_RELATIVE));
    const ULONG sd_off = include_sd ? kHdr : 0u;
    const ULONG name_off = include_sd ? ((kHdr + kSdLen + 7u) & ~7u) : kHdr;
    const ULONG name_bytes = static_cast<ULONG>(path.size() * sizeof(WCHAR));
    const ULONG total =
        (name_off + name_bytes + static_cast<ULONG>(sizeof(WCHAR)) + 7u) & ~7u;
    frame_words_.assign(total / sizeof(uint64_t), 0u);
    auto *raw = reinterpret_cast<uint8_t *>(frame_words_.data());
    auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);
    ctx->HeaderSize = static_cast<USHORT>(kHdr);
    ctx->Length = total;
    ctx->MajorFunction = IRP_MJ_CREATE;
    ctx->SerialNumber = 501u;
    ctx->ProcessId = 4242u;
    if (include_sd) {
      SECURITY_DESCRIPTOR_RELATIVE sd{};
      sd.Revision = SECURITY_DESCRIPTOR_REVISION;
      sd.Control = SE_SELF_RELATIVE;
      std::memcpy(raw + sd_off, &sd, sizeof(sd));
      ctx->Operation.Create.SecurityContext.AccessState
          .SecurityDescriptorOffset = sd_off;
      ctx->Operation.Create.SecurityDescriptorLength = kSdLen;
    }
    std::memcpy(raw + name_off, path.data(), name_bytes);
    ctx->Operation.Create.FileNameOffset = name_off;
    ctx->Operation.Create.FileNameLength = name_bytes;
    ctx->Operation.Create.FcbId = 99u;
    ctx->Operation.Create.ShareAccess =
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

    io_event_.DokanInstance = &instance_;
    io_event_.EventContext = ctx;
    io_event_.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    io_event_.DokanFileInfo.DokanContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&io_event_));
    io_event_.DokanFileInfo.ProcessId = ctx->ProcessId;
    io_event_.DokanFileInfo.DokanOptions = &options_;
  }

  ~ScopedDispatchCreateHarness() {
    if (io_event_.EventResult != nullptr &&
        io_event_.EventResult->Context != 0u && table_ok_) {
      static_cast<void>(DokanOpenTableTakeForClose(
          &instance_.OpenTable, io_event_.EventResult->Context, 4242u));
    }
    if (io_event_.DokanOpenInfo != nullptr) {
      DokanFilenameTableDetach(&instance_.FileNameTable,
                               &io_event_.DokanOpenInfo->NameSlot);
      io_event_.DokanOpenInfo = nullptr;
    }
    FreeResult(&io_event_);
    if (table_ok_) {
      DokanOpenTableDestroy(&instance_.OpenTable, nullptr);
    }
    DokanFilenameTableDestroy(&instance_.FileNameTable);
  }

  ScopedDispatchCreateHarness(const ScopedDispatchCreateHarness &) = delete;
  ScopedDispatchCreateHarness &operator=(const ScopedDispatchCreateHarness &) =
      delete;

  bool ok() const noexcept { return table_ok_; }
  EVENT_CONTEXT &ctx() noexcept {
    return *reinterpret_cast<EVENT_CONTEXT *>(frame_words_.data());
  }
  DOKAN_OPERATIONS &ops() noexcept { return ops_; }
  DOKAN_IO_EVENT &io_event() noexcept { return io_event_; }

 private:
  bool table_ok_ = false;
  DOKAN_OPTIONS options_{};
  DOKAN_OPERATIONS ops_{};
  DOKAN_INSTANCE instance_{};
  std::vector<uint64_t> frame_words_;
  DOKAN_IO_EVENT io_event_{};
};

void ExpectZeroCreateResultBody(const DOKAN_CREATE_RESULT &res) {
  EXPECT_EQ(res.StructSize, sizeof(DOKAN_CREATE_RESULT));
  EXPECT_EQ(res.Flags, 0u);
  EXPECT_EQ(res.Information, 0u);
  EXPECT_EQ(res.GrantedAccess, 0u);
  EXPECT_EQ(res.EndOfFile.QuadPart, 0);
  EXPECT_EQ(res.AllocationSize.QuadPart, 0);
}

void ExpectSpyTeardownPair(const std::vector<CreateSpyTeardown> &teardowns,
                           std::wstring_view expected_path,
                           ULONG64 expected_ctx, ULONG64 expected_fcb_id,
                           ULONG expected_flags) {
  ASSERT_EQ(teardowns.size(), 2u);
  EXPECT_TRUE(teardowns[0].is_cleanup);
  EXPECT_FALSE(teardowns[1].is_cleanup);
  for (const CreateSpyTeardown &td : teardowns) {
    EXPECT_EQ(td.path, expected_path);
    EXPECT_EQ(td.info.StructSize, sizeof(DOKAN_FILE_INFO));
    EXPECT_EQ(td.info.Context, expected_ctx);
    EXPECT_EQ(td.info.FcbId, expected_fcb_id);
    EXPECT_EQ(td.info.Flags, expected_flags);
    EXPECT_EQ(td.info.DokanContext, 0u);
    EXPECT_EQ(td.info.DeletePending, FALSE);
    EXPECT_EQ(td.info.CaseSensitive, FALSE);
    EXPECT_EQ(td.info.ProcessId, 4242u);
  }
}

void ConfigureTargetDirMaxAllowed(EVENT_CONTEXT *ctx) {
  ctx->Flags = SL_OPEN_TARGET_DIRECTORY;
  auto &cr = ctx->Operation.Create;
  cr.CreateOptions = (static_cast<ULONG>(FILE_OPEN_IF) << 24u) |
                     FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE |
                     FILE_OPEN_REPARSE_POINT;
  cr.FileAttributes = FILE_ATTRIBUTE_HIDDEN;
  cr.AllocationSize.QuadPart = 8192;
  cr.SecurityContext.DesiredAccess = MAXIMUM_ALLOWED | FILE_READ_DATA;
  cr.SecurityContext.AccessState.RemainingDesiredAccess =
      MAXIMUM_ALLOWED | FILE_READ_DATA;
  cr.SecurityContext.AccessState.PreviouslyGrantedAccess = SYNCHRONIZE;
  cr.SecurityContext.AccessState.OriginalDesiredAccess =
      MAXIMUM_ALLOWED | GENERIC_READ;
}

TEST(DokanEventResultSuite,
     DispatchCreateOpenTargetDirectoryWithMaximumAllowed) {
  // (1) Parent MAXIMUM_ALLOWED does not leak into the FILE_READ_ATTRIBUTES
  // child probe; probe succeeds without HAS_GRANTED_ACCESS and its HAS_SIZES
  // scratch result does not leak into the parent open or EVENT_INFORMATION.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_is_dir = TRUE;
    plan.main_flags = DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
    plan.main_granted = FILE_GENERIC_READ | FILE_ADD_FILE;
    ScopedDispatchCreateHarness h(L"\\parent\\child.bin", &plan);
    ASSERT_TRUE(h.ok());
    ConfigureTargetDirMaxAllowed(&h.ctx());
    h.ctx().Operation.Create.CreateFlags = DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED;
    h.ctx().Operation.Create.SdAssignStatus = STATUS_INVALID_OWNER;

    DispatchCreate(&h.io_event());

    ASSERT_EQ(plan.calls.size(), 2u);
    const CreateSpyCall &probe = plan.calls[0];
    EXPECT_EQ(probe.path, L"\\parent\\child.bin");
    EXPECT_EQ(probe.params.StructSize, sizeof(DOKAN_CREATE_PARAMS));
    EXPECT_EQ(probe.params.Flags, 0u);
    EXPECT_EQ(probe.params.SdAssignStatus, STATUS_SUCCESS);
    EXPECT_EQ(probe.params.DesiredAccess,
              static_cast<ACCESS_MASK>(FILE_READ_ATTRIBUTES));
    EXPECT_EQ(probe.params.FileAttributes, 0u);
    EXPECT_EQ(probe.params.CreateDisposition, static_cast<ULONG>(FILE_OPEN));
    EXPECT_EQ(probe.params.CreateOptions,
              static_cast<ULONG>(FILE_OPEN_REPARSE_POINT));
    EXPECT_EQ(probe.params.AllocationSize.QuadPart, 0);
    EXPECT_EQ(probe.params.ReservedPtr, nullptr);
    ASSERT_TRUE(probe.has_sec);
    EXPECT_EQ(probe.sec.DesiredAccess,
              static_cast<ACCESS_MASK>(FILE_READ_ATTRIBUTES));
    EXPECT_EQ(probe.sec.AccessState.RemainingDesiredAccess,
              static_cast<ACCESS_MASK>(FILE_READ_ATTRIBUTES));
    EXPECT_EQ(probe.sec.AccessState.PreviouslyGrantedAccess, 0u);
    EXPECT_EQ(probe.sec.AccessState.OriginalDesiredAccess,
              static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED | GENERIC_READ));
    EXPECT_EQ(probe.sec.AccessState.SecurityDescriptor, nullptr);
    EXPECT_EQ(probe.initial_info.Flags, DOKAN_FILE_INFO_FLAG_CHILD_PROBE);
    EXPECT_EQ(probe.initial_info.FcbId, 0u);
    ExpectZeroCreateResultBody(probe.initial_result);

    const CreateSpyCall &parent = plan.calls[1];
    EXPECT_EQ(parent.path, L"\\parent");
    EXPECT_EQ(parent.params.Flags, 0u);
    EXPECT_EQ(parent.params.SdAssignStatus, STATUS_SUCCESS);
    EXPECT_EQ(parent.params.FileAttributes, 0u);
    EXPECT_EQ(parent.params.AllocationSize.QuadPart, 0);
    EXPECT_EQ(parent.params.CreateDisposition, static_cast<ULONG>(FILE_OPEN));
    EXPECT_EQ(
        parent.params.CreateOptions,
        static_cast<ULONG>(FILE_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT));
    EXPECT_EQ(parent.params.DesiredAccess,
              static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED | FILE_READ_DATA));
    ASSERT_TRUE(parent.has_sec);
    EXPECT_EQ(parent.sec.AccessState.RemainingDesiredAccess,
              static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED | FILE_READ_DATA));
    EXPECT_EQ(parent.sec.AccessState.PreviouslyGrantedAccess,
              static_cast<ACCESS_MASK>(SYNCHRONIZE));
    EXPECT_EQ(parent.initial_info.Flags, 0u);
    EXPECT_EQ(parent.initial_info.FcbId, 99u);
    EXPECT_EQ(parent.initial_info.IsDirectory, TRUE);
    ExpectZeroCreateResultBody(parent.initial_result);

    ExpectSpyTeardownPair(plan.teardowns, L"\\parent\\child.bin", 0xC001ULL,
                          /*expected_fcb_id=*/0u,
                          DOKAN_FILE_INFO_FLAG_CHILD_PROBE);

    ASSERT_NE(h.io_event().EventResult, nullptr);
    const EVENT_INFORMATION &res = *h.io_event().EventResult;
    EXPECT_EQ(res.Status, STATUS_SUCCESS);
    EXPECT_NE(res.Context, 0u);
    EXPECT_EQ(res.Operation.Create.Information,
              static_cast<ULONG>(FILE_EXISTS));
    EXPECT_EQ(res.Operation.Create.Flags,
              static_cast<ULONG>(DOKAN_CREATE_REPLY_DIRECTORY |
                                 DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS));
    EXPECT_EQ(res.Operation.Create.GrantedAccess,
              static_cast<ACCESS_MASK>(FILE_GENERIC_READ | FILE_ADD_FILE));
    EXPECT_EQ(res.Operation.Create.EndOfFile.QuadPart, 0);
    EXPECT_EQ(res.Operation.Create.AllocationSize.QuadPart, 0);
    EXPECT_TRUE(g_stub.pushed_open_infos.empty());
  }

  // (2) Creator SD on the wire frame is stripped from the child probe.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.probe_status = STATUS_OBJECT_NAME_NOT_FOUND;
    plan.main_is_dir = TRUE;
    plan.main_flags = DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
    plan.main_granted = FILE_GENERIC_READ;
    ScopedDispatchCreateHarness h(L"\\parent\\new.bin", &plan,
                                  /*include_sd=*/true);
    ASSERT_TRUE(h.ok());
    ConfigureTargetDirMaxAllowed(&h.ctx());

    DispatchCreate(&h.io_event());

    ASSERT_EQ(plan.calls.size(), 2u);
    EXPECT_EQ(plan.calls[0].sec.AccessState.SecurityDescriptor, nullptr);
    EXPECT_NE(plan.calls[1].sec.AccessState.SecurityDescriptor, nullptr);
    EXPECT_TRUE(plan.teardowns.empty());
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_SUCCESS);
    EXPECT_EQ(h.io_event().EventResult->Operation.Create.Information,
              static_cast<ULONG>(FILE_DOES_NOT_EXIST));
  }

  // (3) Parent omitting HAS_GRANTED_ACCESS on MAXIMUM_ALLOWED is rejected and
  // retired locally without entering OpenTable.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.probe_status = STATUS_OBJECT_NAME_NOT_FOUND;
    plan.main_is_dir = TRUE;
    ScopedDispatchCreateHarness h(L"\\parent\\new.bin", &plan);
    ASSERT_TRUE(h.ok());
    ConfigureTargetDirMaxAllowed(&h.ctx());

    DispatchCreate(&h.io_event());

    ASSERT_EQ(plan.calls.size(), 2u);
    ExpectSpyTeardownPair(plan.teardowns, L"\\parent", 0xA001ULL, 99u,
                          DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
    EXPECT_EQ(h.io_event().EventResult->Operation.Create.Flags, 0u);
    EXPECT_EQ(g_stub.pushed_open_infos.size(), 1u);
  }

  // (4) Child probe setting HAS_GRANTED_ACCESS or returning STATUS_PENDING is
  // rejected before opening the parent.
  struct BadProbeCase {
    const char *label;
    NTSTATUS status;
    ULONG64 ctx;
    ULONG flags;
    ACCESS_MASK granted;
    bool expect_teardown;
  };
  const BadProbeCase kBadProbes[] = {
      {"probe_has_granted", STATUS_SUCCESS, 0xC002ULL,
       DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS, FILE_READ_ATTRIBUTES, true},
      {"probe_pending_ctx", STATUS_PENDING, 0xC003ULL, 0u, 0u, true},
      {"probe_pending_zero_ctx", STATUS_PENDING, 0u, 0u, 0u, false},
  };
  for (const BadProbeCase &tc : kBadProbes) {
    SCOPED_TRACE(tc.label);
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.probe_status = tc.status;
    plan.probe_ctx = tc.ctx;
    plan.probe_flags = tc.flags;
    plan.probe_info = 0u;
    plan.probe_granted = tc.granted;
    plan.probe_eof = 0;
    plan.probe_alloc = 0;
    ScopedDispatchCreateHarness h(L"\\parent\\child.bin", &plan);
    ASSERT_TRUE(h.ok());
    ConfigureTargetDirMaxAllowed(&h.ctx());

    DispatchCreate(&h.io_event());

    EXPECT_EQ(plan.calls.size(), 1u);
    if (tc.expect_teardown) {
      ExpectSpyTeardownPair(plan.teardowns, L"\\parent\\child.bin", tc.ctx, 0u,
                            DOKAN_FILE_INFO_FLAG_CHILD_PROBE |
                                DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    } else {
      EXPECT_TRUE(plan.teardowns.empty());
    }
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
    EXPECT_EQ(g_stub.pushed_open_infos.size(), 1u);
  }
}

TEST(DokanEventResultSuite,
     DispatchCreateAccessFallbackGenericMappingAndSizes) {
  // (1) Remaining == 0 && Prev == 0 falls back to DesiredAccess and maps
  // GENERIC_WRITE; missing FILE_WRITE_DATA fails STATUS_ACCESS_DENIED and
  // retires even when Context == 0.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_ctx = 0u;
    plan.main_flags = DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
    plan.main_granted = FILE_GENERIC_READ;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = FILE_OPEN << 24u;
    h.ctx().Operation.Create.SecurityContext.DesiredAccess =
        MAXIMUM_ALLOWED | GENERIC_WRITE;

    DispatchCreate(&h.io_event());

    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_ACCESS_DENIED);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
    ExpectSpyTeardownPair(plan.teardowns, L"\\file.bin", 0u, 99u,
                          DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  }

  // (2) Writable MAXIMUM_ALLOWED marshals HAS_SIZES and queries requestor token
  // for SetValidDataLength; read-only MAXIMUM_ALLOWED skips the token query.
  for (bool writable : {true, false}) {
    SCOPED_TRACE(writable ? "writable" : "readonly");
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_flags =
        DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS | DOKAN_CREATE_RESULT_HAS_SIZES;
    plan.main_granted = writable ? FILE_GENERIC_WRITE : FILE_GENERIC_READ;
    plan.main_eof = 500;
    plan.main_alloc = 4096;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ops().SetValidDataLength = SpySetValidDataLength;
    h.ctx().Operation.Create.CreateOptions = FILE_OPEN << 24u;
    h.ctx().Operation.Create.SecurityContext.DesiredAccess =
        writable ? (MAXIMUM_ALLOWED | GENERIC_WRITE) : MAXIMUM_ALLOWED;

    DispatchCreate(&h.io_event());

    ASSERT_NE(h.io_event().EventResult, nullptr);
    const EVENT_INFORMATION &res = *h.io_event().EventResult;
    EXPECT_EQ(res.Status, STATUS_SUCCESS);
    EXPECT_NE(res.Context, 0u);
    EXPECT_EQ(res.Operation.Create.Information,
              static_cast<ULONG>(FILE_OPENED));
    EXPECT_EQ(res.Operation.Create.Flags,
              static_cast<ULONG>(DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS |
                                 DOKAN_CREATE_REPLY_HAS_SIZES));
    EXPECT_EQ(res.Operation.Create.GrantedAccess, plan.main_granted);
    EXPECT_EQ(res.Operation.Create.EndOfFile.QuadPart, 500);
    EXPECT_EQ(res.Operation.Create.AllocationSize.QuadPart, 4096);
    EXPECT_EQ(g_stub.open_requestor_token_calls, writable ? 1 : 0);
  }

  // (3) Remaining == 0 && Prev != 0 does not fall back to DesiredAccess.
  for (bool set_granted : {false, true}) {
    SCOPED_TRACE(set_granted ? "set_granted" : "clear_granted");
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_flags = set_granted ? DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS : 0u;
    plan.main_granted = set_granted ? FILE_READ_DATA : 0u;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = FILE_OPEN << 24u;
    h.ctx().Operation.Create.SecurityContext.DesiredAccess = MAXIMUM_ALLOWED;
    h.ctx()
        .Operation.Create.SecurityContext.AccessState.PreviouslyGrantedAccess =
        FILE_READ_DATA;

    DispatchCreate(&h.io_event());

    ASSERT_EQ(plan.calls.size(), 1u);
    EXPECT_EQ(plan.calls[0].params.DesiredAccess & MAXIMUM_ALLOWED, 0u);
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status,
              set_granted ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS);
  }
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_flags = DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
    plan.main_granted = FILE_GENERIC_READ;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = static_cast<ULONG>(FILE_OPEN)
                                             << 24u;
    auto &sc = h.ctx().Operation.Create.SecurityContext;
    sc.DesiredAccess = FILE_READ_DATA;
    sc.AccessState.RemainingDesiredAccess = MAXIMUM_ALLOWED | FILE_READ_DATA;

    DispatchCreate(&h.io_event());

    ASSERT_EQ(plan.calls.size(), 1u);
    EXPECT_EQ(plan.calls[0].params.DesiredAccess,
              static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED | FILE_READ_DATA));
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_SUCCESS);
  }

  // (4) Explicit bit in RemainingDesiredAccess satisfied by
  // PreviouslyGrantedAccess succeeds.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_flags = DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
    plan.main_granted = FILE_READ_DATA;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ops().SetValidDataLength = SpySetValidDataLength;
    h.ctx().Operation.Create.CreateOptions = FILE_OPEN << 24u;
    auto &sc = h.ctx().Operation.Create.SecurityContext;
    sc.DesiredAccess = MAXIMUM_ALLOWED | FILE_WRITE_DATA;
    sc.AccessState.RemainingDesiredAccess = MAXIMUM_ALLOWED | FILE_WRITE_DATA;
    sc.AccessState.PreviouslyGrantedAccess = FILE_WRITE_DATA;

    DispatchCreate(&h.io_event());

    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_SUCCESS);
    EXPECT_EQ(g_stub.open_requestor_token_calls, 1);
  }

  // (5) Defensive FILE_CREATE + SD_ASSIGN_FAILED and negative AllocationSize
  // fail before invoking ZwCreateFile.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = FILE_CREATE << 24u;
    h.ctx().Operation.Create.CreateFlags = DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED;
    h.ctx().Operation.Create.SdAssignStatus = STATUS_INVALID_OWNER;

    DispatchCreate(&h.io_event());

    EXPECT_TRUE(plan.calls.empty());
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_INVALID_OWNER);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
  }
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = static_cast<ULONG>(FILE_OPEN)
                                             << 24u;
    h.ctx().Operation.Create.SecurityContext.DesiredAccess = FILE_READ_DATA;
    h.ctx().Operation.Create.AllocationSize.QuadPart = -1;

    DispatchCreate(&h.io_event());

    EXPECT_TRUE(plan.calls.empty());
    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
  }

  // (6) Non-zero NT_SUCCESS (STATUS_REPARSE) is rejected and retires non-zero
  // Context once with OPEN_CANCELLED.
  {
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_status = STATUS_REPARSE;
    plan.main_ctx = 0xBEEFULL;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = FILE_OPEN << 24u;
    h.ctx().Operation.Create.SecurityContext.DesiredAccess = FILE_READ_DATA;

    DispatchCreate(&h.io_event());

    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
    ExpectSpyTeardownPair(plan.teardowns, L"\\file.bin", 0xBEEFULL, 99u,
                          DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  }

  // (7) Overwriting Result->StructSize (for example via ZeroMemory) on
  // STATUS_SUCCESS is rejected with STATUS_INVALID_PARAMETER and retired once
  // with OPEN_CANCELLED.
  for (ULONG bad_size :
       {ULONG{0u}, static_cast<ULONG>(sizeof(DOKAN_CREATE_RESULT)) + 8u}) {
    SCOPED_TRACE(bad_size);
    ScopedStubState stub_guard;
    CreateSpyPlan plan;
    plan.main_ctx = 0x515EULL;
    plan.override_main_struct_size = true;
    plan.main_struct_size = bad_size;
    ScopedDispatchCreateHarness h(L"\\file.bin", &plan);
    ASSERT_TRUE(h.ok());
    h.ctx().Operation.Create.CreateOptions = static_cast<ULONG>(FILE_OPEN)
                                             << 24u;
    h.ctx().Operation.Create.SecurityContext.DesiredAccess = FILE_READ_DATA;

    DispatchCreate(&h.io_event());

    ASSERT_NE(h.io_event().EventResult, nullptr);
    EXPECT_EQ(h.io_event().EventResult->Status, STATUS_INVALID_PARAMETER);
    EXPECT_EQ(h.io_event().EventResult->Context, 0u);
    ExpectSpyTeardownPair(plan.teardowns, L"\\file.bin", 0x515EULL, 99u,
                          DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  }
}

struct MutationSpyPlan {
  int calls = 0;
  LONGLONG seen_alloc_size = 0;
  ULONG init_struct_size = 0u;
  bool init_body_zero = false;
  NTSTATUS return_status = STATUS_SUCCESS;
  bool override_struct_size = false;
  ULONG struct_size = sizeof(DOKAN_MUTATION_RESULT);
  ULONG flags = 0u;
  ULONG outcome = 0u;
  ULONG notify_filter = 0u;
  LONGLONG eof = 0;
  LONGLONG alloc = 0;
};

NTSTATUS DOKAN_CALLBACK SpySetAllocationSize(LPCWSTR, LONGLONG alloc_size,
                                             DOKAN_MUTATION_RESULT *result,
                                             const DOKAN_FILE_INFO *info) {
  auto *plan = reinterpret_cast<MutationSpyPlan *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
  ++plan->calls;
  plan->seen_alloc_size = alloc_size;
  plan->init_struct_size = result->StructSize;
  const auto *raw = reinterpret_cast<const UCHAR *>(result);
  plan->init_body_zero = DokanIsZeroByteRange(raw, sizeof(result->StructSize),
                                              sizeof(*result)) != FALSE;
  if (plan->override_struct_size) {
    result->StructSize = plan->struct_size;
  }
  result->Flags = plan->flags;
  result->Outcome = plan->outcome;
  result->NotifyFilter = plan->notify_filter;
  result->EndOfFile.QuadPart = plan->eof;
  result->AllocationSize.QuadPart = plan->alloc;
  return plan->return_status;
}

struct WriteSpyPlan {
  int calls = 0;
  bool seen_non_null_buffer = false;
  DWORD seen_len = 0u;
  LONGLONG seen_offset = 0;
  ULONG init_struct_size = 0u;
  bool init_body_zero = false;
  NTSTATUS return_status = STATUS_SUCCESS;
  bool override_struct_size = false;
  ULONG struct_size = sizeof(DOKAN_WRITE_RESULT);
  ULONG flags = 0u;
  ULONG bytes_written = 0u;
  ULONG reserved0 = 0u;
  LONGLONG end_offset = 0;
  LONGLONG eof = 0;
  LONGLONG alloc = 0;
};

NTSTATUS DOKAN_CALLBACK SpyWriteFile(LPCWSTR, LPCVOID buffer, DWORD len,
                                     LONGLONG offset,
                                     DOKAN_WRITE_RESULT *result,
                                     const DOKAN_FILE_INFO *info) {
  auto *plan = reinterpret_cast<WriteSpyPlan *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
  ++plan->calls;
  plan->seen_non_null_buffer = (buffer != nullptr);
  plan->seen_len = len;
  plan->seen_offset = offset;
  plan->init_struct_size = result->StructSize;
  const auto *raw = reinterpret_cast<const UCHAR *>(result);
  plan->init_body_zero = DokanIsZeroByteRange(raw, sizeof(result->StructSize),
                                              sizeof(*result)) != FALSE;
  if (plan->override_struct_size) {
    result->StructSize = plan->struct_size;
  }
  result->Flags = plan->flags;
  result->BytesWritten = plan->bytes_written;
  result->Reserved0 = plan->reserved0;
  result->EndOffset.QuadPart = plan->end_offset;
  result->EndOfFile.QuadPart = plan->eof;
  result->AllocationSize.QuadPart = plan->alloc;
  return plan->return_status;
}

TEST(DokanEventResultSuite, DispatchCleanupValidatesAndMarshalsOutcome) {
  constexpr ULONG kSize = static_cast<ULONG>(sizeof(DOKAN_MUTATION_RESULT));
  struct Case {
    const char *name;
    ULONG wire_flags;
    ULONG file_flags;
    ULONG struct_size;
    ULONG flags;
    ULONG outcome;
    ULONG notify_filter;
    LONGLONG eof;
    LONGLONG alloc;
    ULONG expected_outcome;
  };
  constexpr Case kCases[] = {
      {"unknown", 0u, 0u, kSize, 0u, DOKAN_CLEANUP_OUTCOME_UNKNOWN, 0u, 0, 0,
       DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"accepted_pending", DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE, 0u, kSize,
       0u, DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING, 0u, 0, 0,
       DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING},
      {"declined", DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE, 0u, kSize, 0u,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0, 0,
       DOKAN_CLEANUP_OUTCOME_DECLINED},
      {"removed", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 0u,
       DOKAN_CLEANUP_OUTCOME_REMOVED, 0u, 0, 0, DOKAN_CLEANUP_OUTCOME_REMOVED},
      {"real_open_cancelled_removed", DOKAN_CLEANUP_FLAG_OPEN_CANCELLED,
       DOKAN_DELETE_ON_CLOSE, kSize, 0u, DOKAN_CLEANUP_OUTCOME_REMOVED, 0u, 0,
       0, DOKAN_CLEANUP_OUTCOME_REMOVED},
      {"real_open_cancelled_declined",
       DOKAN_CLEANUP_FLAG_OPEN_CANCELLED |
           DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE,
       0u, kSize, 0u, DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0, 0,
       DOKAN_CLEANUP_OUTCOME_DECLINED},
      {"outcome_4", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 0u, 4u, 0u, 0, 0,
       DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"outcome_max", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 0u, UINT32_MAX, 0u, 0,
       0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"struct_size_zero", 0u, DOKAN_DELETE_ON_CLOSE, 0u, 0u,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0, 0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"struct_size_grown", 0u, DOKAN_DELETE_ON_CLOSE, kSize + 8u, 0u,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0, 0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"flags_has_sizes", 0u, DOKAN_DELETE_ON_CLOSE, kSize,
       DOKAN_MUTATION_RESULT_HAS_SIZES, DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0,
       0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"flags_reserved_bit1", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 1u << 1,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0, 0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"notify_filter_nonzero", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 0u,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 1u, 0, 0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"eof_nonzero", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 0u,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 1, 0, DOKAN_CLEANUP_OUTCOME_UNKNOWN},
      {"alloc_nonzero", 0u, DOKAN_DELETE_ON_CLOSE, kSize, 0u,
       DOKAN_CLEANUP_OUTCOME_DECLINED, 0u, 0, 4096,
       DOKAN_CLEANUP_OUTCOME_UNKNOWN},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\cleanup_outcome.bin");
    FileInfoDispatchSpy spy;
    spy.apply_cleanup_result = true;
    spy.cleanup_result_out.StructSize = tc.struct_size;
    spy.cleanup_result_out.Flags = tc.flags;
    spy.cleanup_result_out.Outcome = tc.outcome;
    spy.cleanup_result_out.NotifyFilter = tc.notify_filter;
    spy.cleanup_result_out.EndOfFile.QuadPart = tc.eof;
    spy.cleanup_result_out.AllocationSize.QuadPart = tc.alloc;

    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&spy));
    harness.instance().DokanOptions = &options;
    harness.ops().Cleanup = SpyDispatchCleanup;

    EVENT_CONTEXT ctx{};
    ctx.HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    ctx.Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    ctx.MajorFunction = IRP_MJ_CLEANUP;
    ctx.SerialNumber = 77u;
    ctx.FileFlags = tc.file_flags;
    ctx.Operation.Cleanup.Flags = tc.wire_flags;

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = &ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.DokanContext =
        static_cast<ULONG64>(reinterpret_cast<UINT_PTR>(&ev));
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchCleanup(&ev);

    EXPECT_EQ(spy.cleanup_calls, 1);
    EXPECT_EQ(spy.cleanup_result_struct_size, kSize);
    EXPECT_TRUE(spy.cleanup_result_body_zero);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(ev.EventResult, nullptr);
    EXPECT_EQ(ev.EventResult->Status, STATUS_SUCCESS);
    EXPECT_EQ(ev.EventResult->BufferLength, 0u);
    EXPECT_EQ(ev.EventResult->Operation.Cleanup.Flags, 0u);
    EXPECT_EQ(ev.EventResult->Operation.Cleanup.Outcome, tc.expected_outcome);
  }
}

TEST(DokanEventResultSuite,
     DispatchSetInformationValidatesAndMarshalsAllocationResult) {
  constexpr ULONG kHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr ULONG kSize = static_cast<ULONG>(sizeof(DOKAN_MUTATION_RESULT));
  constexpr ULONG kHasSizes = DOKAN_MUTATION_RESULT_HAS_SIZES;
  constexpr ULONG64 kZeroOp[4] = {0u, 0u, 0u, 0u};

  struct Case {
    const char *name;
    NTSTATUS cb_status;
    ULONG struct_size;
    ULONG flags;
    ULONG outcome;
    ULONG notify_filter;
    LONGLONG eof;
    LONGLONG alloc;
    NTSTATUS expected_status;
    ULONG expected_wire_flags;
    LONGLONG expected_eof;
    LONGLONG expected_alloc;
  };
  constexpr Case kCases[] = {
      {"no_sizes", STATUS_SUCCESS, kSize, 0u, 0u, 0u, 0, 0, STATUS_SUCCESS, 0u,
       0, 0},
      {"zero_sizes", STATUS_SUCCESS, kSize, kHasSizes, 0u, 0u, 0, 0,
       STATUS_SUCCESS, DOKAN_SETFILE_REPLY_HAS_SIZES, 0, 0},
      {"rounded_8k", STATUS_SUCCESS, kSize, kHasSizes, 0u, 0u, 8192, 8192,
       STATUS_SUCCESS, DOKAN_SETFILE_REPLY_HAS_SIZES, 8192, 8192},
      {"sparse_zero_alloc", STATUS_SUCCESS, kSize, kHasSizes, 0u, 0u, 4096, 0,
       STATUS_SUCCESS, DOKAN_SETFILE_REPLY_HAS_SIZES, 4096, 0},
      {"max_sizes", STATUS_SUCCESS, kSize, kHasSizes, 0u, 0u, MAXLONGLONG,
       MAXLONGLONG, STATUS_SUCCESS, DOKAN_SETFILE_REPLY_HAS_SIZES, MAXLONGLONG,
       MAXLONGLONG},
      {"neg_eof", STATUS_SUCCESS, kSize, kHasSizes, 0u, 0u, -1, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"sentinel_alloc_rejected", STATUS_SUCCESS, kSize, kHasSizes, 0u, 0u, 100,
       DOKAN_ALLOCATION_SIZE_ZERO, STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"unflagged_eof", STATUS_SUCCESS, kSize, 0u, 0u, 0u, 1, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"unflagged_alloc", STATUS_SUCCESS, kSize, 0u, 0u, 0u, 0, 1,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"reserved_bit1", STATUS_SUCCESS, kSize, 1u << 1, 0u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"reserved_bit2", STATUS_SUCCESS, kSize, 1u << 2, 0u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"unknown_bit31", STATUS_SUCCESS, kSize, 1u << 31, 0u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"nonzero_outcome", STATUS_SUCCESS, kSize, 0u, 1u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"nonzero_notify_filter", STATUS_SUCCESS, kSize, 0u, 0u, 1u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"struct_size_zero", STATUS_SUCCESS, 0u, 0u, 0u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"struct_size_grown", STATUS_SUCCESS, kSize + 8u, 0u, 0u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"status_pending", STATUS_PENDING, kSize, kHasSizes, 0u, 0u, 8192, 8192,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"nonzero_nt_success", static_cast<NTSTATUS>(1), kSize, 0u, 0u, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0},
      {"error_ignores_dirty_result", STATUS_DISK_FULL, 0u, 0xFFu, 9u, 9u, -1,
       -1, STATUS_DISK_FULL, 0u, 0, 0},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\alloc.bin");
    MutationSpyPlan plan;
    plan.return_status = tc.cb_status;
    plan.override_struct_size = (tc.struct_size != kSize);
    plan.struct_size = tc.struct_size;
    plan.flags = tc.flags;
    plan.outcome = tc.outcome;
    plan.notify_filter = tc.notify_filter;
    plan.eof = tc.eof;
    plan.alloc = tc.alloc;

    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&plan));
    harness.instance().DokanOptions = &options;
    harness.ops().SetAllocationSize = SpySetAllocationSize;

    FILE_ALLOCATION_INFORMATION payload{};
    payload.AllocationSize.QuadPart = 4097;
    const ULONG total = (kHdr + static_cast<ULONG>(sizeof(payload)) + 7u) & ~7u;
    std::vector<uint64_t> words(total / sizeof(uint64_t), 0u);
    auto *raw = reinterpret_cast<uint8_t *>(words.data());
    auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(raw);
    ctx->HeaderSize = static_cast<USHORT>(kHdr);
    ctx->Length = total;
    ctx->MajorFunction = IRP_MJ_SET_INFORMATION;
    ctx->SerialNumber = 88u;
    ctx->Operation.SetFile.FileInformationClass =
        static_cast<ULONG>(FileAllocationInformation);
    ctx->Operation.SetFile.BufferOffset = kHdr;
    ctx->Operation.SetFile.BufferLength = static_cast<ULONG>(sizeof(payload));
    std::memcpy(raw + kHdr, &payload, sizeof(payload));

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchSetInformation(&ev);

    EXPECT_EQ(plan.calls, 1);
    EXPECT_EQ(plan.seen_alloc_size, 4097);
    EXPECT_EQ(plan.init_struct_size, kSize);
    EXPECT_TRUE(plan.init_body_zero);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(ev.EventResult, nullptr);
    const EVENT_INFORMATION *res = ev.EventResult;
    EXPECT_EQ(res->Status, tc.expected_status);
    EXPECT_EQ(res->BufferLength, 0u);
    if (tc.expected_wire_flags == 0u) {
      EXPECT_EQ(std::memcmp(&res->Operation, kZeroOp, sizeof(kZeroOp)), 0);
    } else {
      EXPECT_EQ(res->Operation.SetFile.Flags, tc.expected_wire_flags);
      EXPECT_EQ(res->Operation.SetFile.Outcome, 0u);
      EXPECT_EQ(res->Operation.SetFile.NotifyFilter, 0u);
      EXPECT_EQ(res->Operation.SetFile.Reserved0, 0u);
      EXPECT_EQ(res->Operation.SetFile.EndOfFile.QuadPart, tc.expected_eof);
      EXPECT_EQ(res->Operation.SetFile.AllocationSize.QuadPart,
                tc.expected_alloc);
    }
  }
}

TEST(DokanEventResultSuite, DispatchWriteValidatesAndMarshalsWriteResult) {
  constexpr ULONG kHdr = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  constexpr ULONG kSize = static_cast<ULONG>(sizeof(DOKAN_WRITE_RESULT));
  constexpr ULONG kHasEnd = DOKAN_WRITE_RESULT_HAS_END_OFFSET;
  constexpr ULONG kHasSizes = DOKAN_WRITE_RESULT_HAS_SIZES;
  constexpr ULONG kGrowth = DOKAN_WRITE_RESULT_GROWTH_KNOWN;
  constexpr ULONG kExt = DOKAN_WRITE_RESULT_EOF_EXTENDED;
  constexpr ULONG64 kZeroOp[4] = {0u, 0u, 0u, 0u};

  struct Case {
    const char *name;
    ULONG file_flags;
    LONGLONG offset;
    ULONG req_len;
    NTSTATUS cb_status;
    ULONG struct_size;
    ULONG flags;
    ULONG written;
    ULONG reserved0;
    LONGLONG end_offset;
    LONGLONG eof;
    LONGLONG alloc;
    NTSTATUS expected_status;
    ULONG expected_wire_flags;
    LONGLONG expected_end;
    LONGLONG expected_eof;
    LONGLONG expected_alloc;
  };
  constexpr Case kCases[] = {
      {"non_append_default_end", 0u, 100, 16u, STATUS_SUCCESS, kSize, 0u, 16u,
       0u, 0, 0, 0, STATUS_SUCCESS, DOKAN_WRITE_REPLY_HAS_END_OFFSET, 116, 0,
       0},
      {"non_append_normalizes_end", 0u, 100, 16u, STATUS_SUCCESS, kSize,
       kHasEnd, 16u, 0u, 999, 0, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET, 116, 0, 0},
      {"non_append_all_flags", 0u, 0, 16u, STATUS_SUCCESS, kSize,
       kHasEnd | kHasSizes | kGrowth | kExt, 16u, 0u, 16, 16, 4096,
       STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET | DOKAN_WRITE_REPLY_HAS_SIZES |
           DOKAN_WRITE_REPLY_GROWTH_KNOWN | DOKAN_WRITE_REPLY_EOF_EXTENDED,
       16, 16, 4096},
      {"non_append_sparse_zero_alloc", 0u, 0, 16u, STATUS_SUCCESS, kSize,
       kHasSizes | kGrowth, 16u, 0u, 0, 100, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET | DOKAN_WRITE_REPLY_HAS_SIZES |
           DOKAN_WRITE_REPLY_GROWTH_KNOWN,
       16, 100, 0},
      {"zero_len_frame", 0u, 10, 0u, STATUS_SUCCESS, kSize, 0u, 0u, 0u, 0, 0, 0,
       STATUS_SUCCESS, 0u, 0, 0, 0},
      {"append_flag_valid", DOKAN_WRITE_TO_END_OF_FILE, -1, 16u, STATUS_SUCCESS,
       kSize, kHasEnd | kGrowth | kExt, 16u, 0u, 500, 0, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET | DOKAN_WRITE_REPLY_GROWTH_KNOWN |
           DOKAN_WRITE_REPLY_EOF_EXTENDED,
       500, 0, 0},
      {"append_flag_exact_boundary", DOKAN_WRITE_TO_END_OF_FILE, 0, 16u,
       STATUS_SUCCESS, kSize, kHasEnd, 16u, 0u, 16, 0, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET, 16, 0, 0},
      {"append_offset_minus1_valid", 0u, -1, 16u, STATUS_SUCCESS, kSize,
       kHasEnd, 8u, 0u, 42, 0, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET, 42, 0, 0},
      {"append_flag_missing_end", DOKAN_WRITE_TO_END_OF_FILE, -1, 16u,
       STATUS_SUCCESS, kSize, 0u, 1u, 0u, 0, 0, 0, STATUS_INVALID_PARAMETER, 0u,
       0, 0, 0},
      {"append_offset_minus1_missing_end", 0u, -1, 16u, STATUS_SUCCESS, kSize,
       0u, 16u, 0u, 0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"append_end_lt_written", DOKAN_WRITE_TO_END_OF_FILE, -1, 16u,
       STATUS_SUCCESS, kSize, kHasEnd, 16u, 0u, 15, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"append_unflagged_nonzero_end", DOKAN_WRITE_TO_END_OF_FILE, -1, 16u,
       STATUS_SUCCESS, kSize, 0u, 16u, 0u, 16, 0, 0, STATUS_INVALID_PARAMETER,
       0u, 0, 0, 0},
      {"append_zero_written_no_flag", DOKAN_WRITE_TO_END_OF_FILE, -1, 16u,
       STATUS_SUCCESS, kSize, 0u, 0u, 0u, 0, 0, 0, STATUS_SUCCESS, 0u, 0, 0, 0},
      {"append_zero_written_with_flag", DOKAN_WRITE_TO_END_OF_FILE, -1, 16u,
       STATUS_SUCCESS, kSize, kHasEnd, 0u, 0u, 500, 0, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET, 500, 0, 0},
      {"paging_non_append_ok", DOKAN_PAGING_IO, 4096, 16u, STATUS_SUCCESS,
       kSize, 0u, 16u, 0u, 0, 0, 0, STATUS_SUCCESS,
       DOKAN_WRITE_REPLY_HAS_END_OFFSET, 4112, 0, 0},
      {"paging_append_zero_ok", DOKAN_PAGING_IO | DOKAN_WRITE_TO_END_OF_FILE,
       -1, 16u, STATUS_SUCCESS, kSize, 0u, 0u, 0u, 0, 0, 0, STATUS_SUCCESS, 0u,
       0, 0, 0},
      {"paging_append_nonempty_rejected",
       DOKAN_PAGING_IO | DOKAN_WRITE_TO_END_OF_FILE, -1, 16u, STATUS_SUCCESS,
       kSize, kHasEnd, 4u, 0u, 4, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"neg_non_append_offset_zero_written", 0u, -2, 16u, STATUS_SUCCESS, kSize,
       0u, 0u, 0u, 0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"offset_overflow", 0u, MAXLONGLONG - 2, 16u, STATUS_SUCCESS, kSize, 0u,
       4u, 0u, 0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"written_gt_requested", 0u, 0, 16u, STATUS_SUCCESS, kSize, 0u, 17u, 0u,
       0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"reserved0_nonzero", 0u, 0, 16u, STATUS_SUCCESS, kSize, 0u, 4u, 1u, 0, 0,
       0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"struct_size_zero", 0u, 0, 16u, STATUS_SUCCESS, 0u, 0u, 4u, 0u, 0, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"struct_size_grown", 0u, 0, 16u, STATUS_SUCCESS, kSize + 8u, 0u, 4u, 0u,
       0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"unknown_bit4", 0u, 0, 16u, STATUS_SUCCESS, kSize, 1u << 4, 4u, 0u, 0, 0,
       0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"unknown_bit31", 0u, 0, 16u, STATUS_SUCCESS, kSize, 1u << 31, 4u, 0u, 0,
       0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"eof_ext_without_growth", 0u, 0, 16u, STATUS_SUCCESS, kSize, kExt, 4u,
       0u, 0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"has_sizes_neg_eof", 0u, 0, 16u, STATUS_SUCCESS, kSize, kHasSizes, 4u,
       0u, 0, -1, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"has_sizes_sentinel_alloc", 0u, 0, 16u, STATUS_SUCCESS, kSize, kHasSizes,
       4u, 0u, 0, 4, DOKAN_ALLOCATION_SIZE_ZERO, STATUS_INVALID_PARAMETER, 0u,
       0, 0, 0},
      {"unflagged_eof", 0u, 0, 16u, STATUS_SUCCESS, kSize, 0u, 4u, 0u, 0, 4, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"unflagged_alloc", 0u, 0, 16u, STATUS_SUCCESS, kSize, 0u, 4u, 0u, 0, 0,
       4096, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"status_pending", 0u, 0, 16u, STATUS_PENDING, kSize, 0u, 4u, 0u, 0, 0, 0,
       STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"nonzero_nt_success", 0u, 0, 16u, static_cast<NTSTATUS>(1), kSize, 0u,
       4u, 0u, 0, 0, 0, STATUS_INVALID_PARAMETER, 0u, 0, 0, 0},
      {"error_ignores_dirty_result", 0u, 0, 16u, STATUS_DISK_FULL, 0u, 0xFFu,
       99u, 7u, -1, -1, -1, STATUS_DISK_FULL, 0u, 0, 0, 0},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\write.bin");
    WriteSpyPlan plan;
    plan.return_status = tc.cb_status;
    plan.override_struct_size = (tc.struct_size != kSize);
    plan.struct_size = tc.struct_size;
    plan.flags = tc.flags;
    plan.bytes_written = tc.written;
    plan.reserved0 = tc.reserved0;
    plan.end_offset = tc.end_offset;
    plan.eof = tc.eof;
    plan.alloc = tc.alloc;

    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&plan));
    harness.instance().DokanOptions = &options;
    harness.ops().WriteFile = SpyWriteFile;

    const ULONG total = (kHdr + tc.req_len + 7u) & ~7u;
    std::vector<uint64_t> words(total / sizeof(uint64_t), 0u);
    auto *ctx = reinterpret_cast<EVENT_CONTEXT *>(words.data());
    ctx->HeaderSize = static_cast<USHORT>(kHdr);
    ctx->Length = total;
    ctx->MajorFunction = IRP_MJ_WRITE;
    ctx->SerialNumber = 91u;
    ctx->FileFlags = tc.file_flags;
    ctx->Operation.Write.ByteOffset.QuadPart = tc.offset;
    ctx->Operation.Write.BufferLength = tc.req_len;
    ctx->Operation.Write.BufferOffset = (tc.req_len > 0u) ? kHdr : 0u;
    ctx->Operation.Write.RequestLength = 0u;

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.PagingIo = (tc.file_flags & DOKAN_PAGING_IO) != 0u;
    ev.DokanFileInfo.WriteToEndOfFile =
        (tc.file_flags & DOKAN_WRITE_TO_END_OF_FILE) != 0u;
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchWrite(&ev);

    EXPECT_EQ(plan.calls, 1);
    EXPECT_TRUE(plan.seen_non_null_buffer);
    EXPECT_EQ(plan.seen_len, tc.req_len);
    EXPECT_EQ(plan.seen_offset, tc.offset);
    EXPECT_EQ(plan.init_struct_size, kSize);
    EXPECT_TRUE(plan.init_body_zero);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(ev.EventResult, nullptr);
    const EVENT_INFORMATION *res = ev.EventResult;
    EXPECT_EQ(res->Status, tc.expected_status);
    EXPECT_EQ(res->BufferLength, 0u);
    if (tc.expected_status != STATUS_SUCCESS) {
      EXPECT_EQ(std::memcmp(&res->Operation, kZeroOp, sizeof(kZeroOp)), 0);
    } else {
      EXPECT_EQ(res->Operation.Write.BytesWritten, tc.written);
      EXPECT_EQ(res->Operation.Write.Flags, tc.expected_wire_flags);
      EXPECT_EQ(res->Operation.Write.EndOffset.QuadPart, tc.expected_end);
      EXPECT_EQ(res->Operation.Write.EndOfFile.QuadPart, tc.expected_eof);
      EXPECT_EQ(res->Operation.Write.AllocationSize.QuadPart,
                tc.expected_alloc);
    }
  }
}

enum class VolSpyMutation {
  kNone,
  kReservedByte,
  kStructSize,
  kVolBufNull,
  kVolBufAlt,
  kVolSize,
  kFsBufNull,
  kFsBufAlt,
  kFsSize,
  kVolUnterminated,
  kFsUnterminated,
  kDirtyAll,
};

struct VolSpyPlan {
  int calls = 0;
  bool init_ok = false;
  NTSTATUS return_status = STATUS_SUCCESS;
  ULONG flags = 0u;
  ULONG64 serial = 0x1122334455667788ULL;
  LONGLONG creation_time = 0;
  ULONG max_component = 255u;
  ULONG fs_flags = FILE_UNICODE_ON_DISK | FILE_CASE_PRESERVED_NAMES;
  BOOLEAN supports_objects = FALSE;
  std::wstring vol_name = L"VolUnit";
  std::wstring fs_name = L"NTFS";
  VolSpyMutation mutation = VolSpyMutation::kNone;
  size_t reserved_index = 0u;
  ULONG override_u32 = 0u;
  WCHAR alt_buf[16] = L"ALT";
};

bool CheckInitialVolumeInfo(const DOKAN_VOLUME_INFORMATION *vi) noexcept {
  if (vi == nullptr || vi->StructSize != sizeof(DOKAN_VOLUME_INFORMATION) ||
      vi->Flags != 0u || vi->VolumeSerialNumber != 0ULL ||
      vi->VolumeCreationTime.QuadPart != 0 ||
      vi->MaximumComponentLength != 0u || vi->FileSystemFlags != 0u ||
      vi->SupportsObjects != FALSE || vi->VolumeNameBuffer == nullptr ||
      vi->VolumeNameSize != MAX_PATH || vi->FileSystemNameBuffer == nullptr ||
      vi->FileSystemNameSize != MAX_PATH) {
    return false;
  }
  if (DokanIsZeroByteRange(vi->Reserved0, 0u, sizeof(vi->Reserved0)) == FALSE) {
    return false;
  }
  const auto *vol_bytes = reinterpret_cast<const UCHAR *>(vi->VolumeNameBuffer);
  const auto *fs_bytes =
      reinterpret_cast<const UCHAR *>(vi->FileSystemNameBuffer);
  return DokanIsZeroByteRange(vol_bytes, 0u,
                              static_cast<size_t>(vi->VolumeNameSize) *
                                  sizeof(WCHAR)) != FALSE &&
         DokanIsZeroByteRange(fs_bytes, 0u,
                              static_cast<size_t>(vi->FileSystemNameSize) *
                                  sizeof(WCHAR)) != FALSE;
}

void ApplyVolSpyMutation(VolSpyPlan *plan, DOKAN_VOLUME_INFORMATION *vi) {
  switch (plan->mutation) {
    case VolSpyMutation::kNone:
      break;
    case VolSpyMutation::kReservedByte:
      vi->Reserved0[plan->reserved_index] = 1u;
      break;
    case VolSpyMutation::kStructSize:
      vi->StructSize = plan->override_u32;
      break;
    case VolSpyMutation::kVolBufNull:
      vi->VolumeNameBuffer = nullptr;
      break;
    case VolSpyMutation::kVolBufAlt:
      vi->VolumeNameBuffer = plan->alt_buf;
      break;
    case VolSpyMutation::kVolSize:
      vi->VolumeNameSize = plan->override_u32;
      break;
    case VolSpyMutation::kFsBufNull:
      vi->FileSystemNameBuffer = nullptr;
      break;
    case VolSpyMutation::kFsBufAlt:
      vi->FileSystemNameBuffer = plan->alt_buf;
      break;
    case VolSpyMutation::kFsSize:
      vi->FileSystemNameSize = plan->override_u32;
      break;
    case VolSpyMutation::kVolUnterminated:
      std::fill_n(vi->VolumeNameBuffer, vi->VolumeNameSize, L'A');
      break;
    case VolSpyMutation::kFsUnterminated:
      std::fill_n(vi->FileSystemNameBuffer, vi->FileSystemNameSize, L'B');
      break;
    case VolSpyMutation::kDirtyAll:
      vi->StructSize = 0u;
      vi->Flags = 0xFFFFFFFFu;
      vi->VolumeSerialNumber = 0xDEADBEEFCAFEBABEULL;
      vi->VolumeCreationTime.QuadPart = 0x01DB000000000001LL;
      vi->MaximumComponentLength = 999u;
      vi->FileSystemFlags = 0xFFFFFFFFu;
      vi->SupportsObjects = TRUE;
      std::memset(vi->Reserved0, 0x7E, sizeof(vi->Reserved0));
      std::fill_n(vi->VolumeNameBuffer, vi->VolumeNameSize, L'X');
      std::fill_n(vi->FileSystemNameBuffer, vi->FileSystemNameSize, L'Y');
      vi->VolumeNameBuffer = plan->alt_buf;
      vi->VolumeNameSize = 1u;
      vi->FileSystemNameBuffer = nullptr;
      vi->FileSystemNameSize = 0u;
      break;
  }
}

NTSTATUS DOKAN_CALLBACK SpyQueryVolumeInfo(DOKAN_VOLUME_INFORMATION *vi,
                                           const DOKAN_FILE_INFO *info) {
  auto *plan = reinterpret_cast<VolSpyPlan *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
  ++plan->calls;
  plan->init_ok = CheckInitialVolumeInfo(vi);
  vi->Flags = plan->flags;
  vi->VolumeSerialNumber = plan->serial;
  vi->VolumeCreationTime.QuadPart = plan->creation_time;
  vi->MaximumComponentLength = plan->max_component;
  vi->FileSystemFlags = plan->fs_flags;
  vi->SupportsObjects = plan->supports_objects;
  if (!plan->vol_name.empty()) {
    wcsncpy_s(vi->VolumeNameBuffer, vi->VolumeNameSize, plan->vol_name.c_str(),
              _TRUNCATE);
  }
  if (!plan->fs_name.empty()) {
    wcsncpy_s(vi->FileSystemNameBuffer, vi->FileSystemNameSize,
              plan->fs_name.c_str(), _TRUNCATE);
  }
  ApplyVolSpyMutation(plan, vi);
  return plan->return_status;
}

struct ScopedIoEventResult {
  DOKAN_IO_EVENT *ev;
  ~ScopedIoEventResult() { FreeResult(ev); }
};

void RunVolumeDispatch(DOKAN_INSTANCE *instance, DOKAN_OPTIONS *options,
                       fstest::nt::FsInfoClass info_class, ULONG out_len,
                       DOKAN_IO_EVENT *ev, EVENT_CONTEXT *ctx) {
  constexpr UCHAR kIrpMjQueryVolumeInfo = 0x0au;
  *ctx = {};
  ctx->HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  ctx->Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  ctx->MajorFunction = kIrpMjQueryVolumeInfo;
  ctx->SerialNumber = 101u;
  ctx->Operation.Volume.FsInformationClass = static_cast<ULONG>(info_class);
  ctx->Operation.Volume.BufferLength = out_len;

  *ev = {};
  ev->DokanInstance = instance;
  ev->EventContext = ctx;
  ev->DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
  ev->DokanFileInfo.DokanOptions = options;
  DispatchQueryVolumeInformation(ev);
}

TEST(DokanEventResultSuite,
     DispatchQueryVolumeInformationValidatesAndPropagates) {
  constexpr ULONG kOutLen = 1024u;
  constexpr ULONG kVolHdr =
      static_cast<ULONG>(offsetof(fstest::nt::FileFsVolumeInfo, volume_label));
  constexpr ULONG kAttrHdr = static_cast<ULONG>(
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name));
  constexpr ULONG64 kSerial64 = 0x1122334455667788ULL;
  constexpr ULONG64 kPoisonSerial = 0xAABBCCDDEEFF0011ULL;
  constexpr LONGLONG kCreationTime = 0x01DB123456789ABCLL;

  // (1) Valid 64-bit serial, creation time, SupportsObjects normalization,
  // zeroed padding byte 17, 259-WCHAR label, and >10-WCHAR filesystem name.
  for (BOOLEAN raw_supports :
       {static_cast<BOOLEAN>(FALSE), static_cast<BOOLEAN>(TRUE),
        static_cast<BOOLEAN>(2u)}) {
    SCOPED_TRACE(static_cast<unsigned>(raw_supports));
    ScopedStubState stub_guard;
    // Poison the pooled payload so the pad-byte check below directly exercises
    // DokanFsVolumeInformation's fixed-header RtlZeroMemory.
    g_stub.poison_default_pool_payload = true;
    VolSpyPlan plan;
    plan.flags = DOKAN_VOLUME_INFO_HAS_CREATION_TIME;
    plan.serial = kSerial64;
    plan.creation_time = kCreationTime;
    plan.supports_objects = raw_supports;
    plan.vol_name = std::wstring(MAX_PATH - 1u, L'V');
    plan.fs_name = L"DokanCustomFS123";

    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&plan));
    DOKAN_OPERATIONS ops{};
    ops.GetVolumeInformation = SpyQueryVolumeInfo;
    auto instance = std::make_unique<DOKAN_INSTANCE>();
    ASSERT_EQ(
        reinterpret_cast<uintptr_t>(&instance->CachedVolumeSerialNumber) % 8u,
        0u);
    instance->DokanOptions = &options;
    instance->DokanOperations = &ops;

    EVENT_CONTEXT ctx{};
    DOKAN_IO_EVENT ev{};
    ScopedIoEventResult free_ev{&ev};
    RunVolumeDispatch(instance.get(), &options,
                      fstest::nt::FsInfoClass::FileFsVolumeInformation, kOutLen,
                      &ev, &ctx);
    EXPECT_EQ(plan.calls, 1);
    EXPECT_TRUE(plan.init_ok);
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(ev.EventResult, nullptr);
    ASSERT_EQ(ev.EventResult->Status, STATUS_SUCCESS);
    const ULONG expected_label_bytes =
        static_cast<ULONG>(plan.vol_name.size() * sizeof(WCHAR));
    ASSERT_EQ(ev.EventResult->BufferLength, kVolHdr + expected_label_bytes);

    const auto *payload = reinterpret_cast<const UCHAR *>(ev.EventResult) +
                          offsetof(EVENT_INFORMATION, Buffer);
    fstest::nt::FileFsVolumeInfo vol{};
    std::memcpy(&vol, payload, kVolHdr);
    EXPECT_EQ(vol.volume_creation_time.QuadPart, kCreationTime);
    EXPECT_EQ(vol.volume_serial_number, 0x55667788u);
    EXPECT_EQ(vol.volume_label_length, expected_label_bytes);
    EXPECT_EQ(vol.supports_objects, raw_supports != FALSE
                                        ? static_cast<BOOLEAN>(TRUE)
                                        : static_cast<BOOLEAN>(FALSE));
    EXPECT_EQ(
        payload[offsetof(fstest::nt::FileFsVolumeInfo, supports_objects) + 1u],
        0u);
    EXPECT_EQ(payload[kVolHdr + expected_label_bytes], 0xA5u);
    EXPECT_EQ(std::memcmp(payload + kVolHdr, plan.vol_name.data(),
                          expected_label_bytes),
              0);

    ULONG64 cached = 0ULL;
    ASSERT_EQ(DokanGetCachedVolumeSerialNumber(&ev, &cached), STATUS_SUCCESS);
    EXPECT_EQ(cached, kSerial64);
    EXPECT_EQ(plan.calls, 1);

    FreeResult(&ev);
    RunVolumeDispatch(instance.get(), &options,
                      fstest::nt::FsInfoClass::FileFsAttributeInformation,
                      kOutLen, &ev, &ctx);
    ASSERT_NE(ev.EventResult, nullptr);
    ASSERT_EQ(ev.EventResult->Status, STATUS_SUCCESS);
    const ULONG expected_fs_bytes =
        static_cast<ULONG>(plan.fs_name.size() * sizeof(WCHAR));
    ASSERT_EQ(ev.EventResult->BufferLength, kAttrHdr + expected_fs_bytes);
    const auto *attr_payload = reinterpret_cast<const UCHAR *>(ev.EventResult) +
                               offsetof(EVENT_INFORMATION, Buffer);
    fstest::nt::FileFsAttributeInfo attr{};
    std::memcpy(&attr, attr_payload, kAttrHdr);
    EXPECT_EQ(attr.file_system_attributes, plan.fs_flags);
    EXPECT_EQ(attr.maximum_component_name_length, 255);
    EXPECT_EQ(attr.file_system_name_length, expected_fs_bytes);
    EXPECT_EQ(std::memcmp(attr_payload + kAttrHdr, plan.fs_name.data(),
                          expected_fs_bytes),
              0);
  }

  // (2) STATUS_NOT_IMPLEMENTED after dirtying every field (and nullptr
  // callback) resets cleanly to built-in defaults.
  for (bool use_null_cb : {false, true}) {
    SCOPED_TRACE(use_null_cb ? "null_cb" : "dirty_not_implemented");
    ScopedStubState stub_guard;
    VolSpyPlan plan;
    plan.return_status = STATUS_NOT_IMPLEMENTED;
    plan.mutation = VolSpyMutation::kDirtyAll;
    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&plan));
    DOKAN_OPERATIONS ops{};
    ops.GetVolumeInformation = use_null_cb ? nullptr : SpyQueryVolumeInfo;
    auto instance = std::make_unique<DOKAN_INSTANCE>();
    instance->DokanOptions = &options;
    instance->DokanOperations = &ops;

    EVENT_CONTEXT ctx{};
    DOKAN_IO_EVENT ev{};
    ScopedIoEventResult free_ev{&ev};
    RunVolumeDispatch(instance.get(), &options,
                      fstest::nt::FsInfoClass::FileFsVolumeInformation, kOutLen,
                      &ev, &ctx);
    ASSERT_NE(ev.EventResult, nullptr);
    ASSERT_EQ(ev.EventResult->Status, STATUS_SUCCESS);
    const auto *payload = reinterpret_cast<const UCHAR *>(ev.EventResult) +
                          offsetof(EVENT_INFORMATION, Buffer);
    fstest::nt::FileFsVolumeInfo vol{};
    std::memcpy(&vol, payload, kVolHdr);
    EXPECT_EQ(vol.volume_creation_time.QuadPart, 0);
    EXPECT_EQ(vol.volume_serial_number, 0x19831116u);
    EXPECT_EQ(vol.supports_objects, FALSE);
    ASSERT_EQ(vol.volume_label_length, 5u * sizeof(WCHAR));
    EXPECT_EQ(std::memcmp(payload + kVolHdr, L"DOKAN", 5u * sizeof(WCHAR)), 0);

    ULONG64 cached = 0ULL;
    ASSERT_EQ(DokanGetCachedVolumeSerialNumber(&ev, &cached), STATUS_SUCCESS);
    EXPECT_EQ(cached, 0x19831116ULL);

    FreeResult(&ev);
    RunVolumeDispatch(instance.get(), &options,
                      fstest::nt::FsInfoClass::FileFsAttributeInformation,
                      kOutLen, &ev, &ctx);
    ASSERT_NE(ev.EventResult, nullptr);
    ASSERT_EQ(ev.EventResult->Status, STATUS_SUCCESS);
    const auto *attr_payload = reinterpret_cast<const UCHAR *>(ev.EventResult) +
                               offsetof(EVENT_INFORMATION, Buffer);
    fstest::nt::FileFsAttributeInfo attr{};
    std::memcpy(&attr, attr_payload, kAttrHdr);
    EXPECT_EQ(attr.maximum_component_name_length, 256);
    ASSERT_EQ(attr.file_system_name_length, 4u * sizeof(WCHAR));
    EXPECT_EQ(std::memcmp(attr_payload + kAttrHdr, L"NTFS", 4u * sizeof(WCHAR)),
              0);
  }

  // (3) Invalid replies and non-zero NT_SUCCESS return
  // STATUS_INVALID_PARAMETER; failing NTSTATUS is propagated (not swallowed).
  // None poison the cache.
  struct RejectCase {
    const char *name;
    NTSTATUS cb_status;
    ULONG flags;
    LONGLONG creation_time;
    VolSpyMutation mutation;
    size_t reserved_index;
    ULONG override_u32;
    NTSTATUS expected_status;
  };
  constexpr ULONG kSize = static_cast<ULONG>(sizeof(DOKAN_VOLUME_INFORMATION));
  const RejectCase kRejects[] = {
      {"reserved0_0", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 0u,
       0u, STATUS_INVALID_PARAMETER},
      {"reserved0_1", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 1u,
       0u, STATUS_INVALID_PARAMETER},
      {"reserved0_2", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 2u,
       0u, STATUS_INVALID_PARAMETER},
      {"reserved0_3", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 3u,
       0u, STATUS_INVALID_PARAMETER},
      {"reserved0_4", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 4u,
       0u, STATUS_INVALID_PARAMETER},
      {"reserved0_5", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 5u,
       0u, STATUS_INVALID_PARAMETER},
      {"reserved0_6", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kReservedByte, 6u,
       0u, STATUS_INVALID_PARAMETER},
      {"unknown_flag_bit1", STATUS_SUCCESS, 1u << 1, 0, VolSpyMutation::kNone,
       0u, 0u, STATUS_INVALID_PARAMETER},
      {"unknown_flag_high", STATUS_SUCCESS, 0x80000000u, 0,
       VolSpyMutation::kNone, 0u, 0u, STATUS_INVALID_PARAMETER},
      {"creation_time_without_flag", STATUS_SUCCESS, 0u, kCreationTime,
       VolSpyMutation::kNone, 0u, 0u, STATUS_INVALID_PARAMETER},
      {"struct_size_zero", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kStructSize,
       0u, 0u, STATUS_INVALID_PARAMETER},
      {"struct_size_small", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kStructSize,
       0u, kSize - 8u, STATUS_INVALID_PARAMETER},
      {"struct_size_large", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kStructSize,
       0u, kSize + 8u, STATUS_INVALID_PARAMETER},
      {"vol_buf_null", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kVolBufNull, 0u,
       0u, STATUS_INVALID_PARAMETER},
      {"vol_buf_alt", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kVolBufAlt, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"vol_size_zero", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kVolSize, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"vol_size_shrunk", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kVolSize, 0u,
       MAX_PATH - 1u, STATUS_INVALID_PARAMETER},
      {"fs_buf_null", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kFsBufNull, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"fs_buf_alt", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kFsBufAlt, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"fs_size_zero", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kFsSize, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"fs_size_shrunk", STATUS_SUCCESS, 0u, 0, VolSpyMutation::kFsSize, 0u,
       MAX_PATH - 1u, STATUS_INVALID_PARAMETER},
      {"vol_unterminated", STATUS_SUCCESS, 0u, 0,
       VolSpyMutation::kVolUnterminated, 0u, 0u, STATUS_INVALID_PARAMETER},
      {"fs_unterminated", STATUS_SUCCESS, 0u, 0,
       VolSpyMutation::kFsUnterminated, 0u, 0u, STATUS_INVALID_PARAMETER},
      {"status_pending", STATUS_PENDING, 0u, 0, VolSpyMutation::kNone, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"nonzero_nt_success", static_cast<NTSTATUS>(0x00000001), 0u, 0,
       VolSpyMutation::kNone, 0u, 0u, STATUS_INVALID_PARAMETER},
      {"status_buffer_overflow", STATUS_BUFFER_OVERFLOW, 0u, 0,
       VolSpyMutation::kNone, 0u, 0u, STATUS_INVALID_PARAMETER},
      {"device_not_ready", STATUS_DEVICE_NOT_READY, 0u, 0,
       VolSpyMutation::kNone, 0u, 0u, STATUS_DEVICE_NOT_READY},
  };

  for (const auto &tc : kRejects) {
    for (auto info_class :
         {fstest::nt::FsInfoClass::FileFsVolumeInformation,
          fstest::nt::FsInfoClass::FileFsAttributeInformation}) {
      SCOPED_TRACE(tc.name);
      ScopedStubState stub_guard;
      VolSpyPlan plan;
      plan.return_status = tc.cb_status;
      plan.flags = tc.flags;
      plan.serial = kPoisonSerial;
      plan.creation_time = tc.creation_time;
      plan.mutation = tc.mutation;
      plan.reserved_index = tc.reserved_index;
      plan.override_u32 = tc.override_u32;

      DOKAN_OPTIONS options{};
      options.StructSize = sizeof(options);
      options.GlobalContext =
          static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&plan));
      DOKAN_OPERATIONS ops{};
      ops.GetVolumeInformation = SpyQueryVolumeInfo;
      auto instance = std::make_unique<DOKAN_INSTANCE>();
      instance->DokanOptions = &options;
      instance->DokanOperations = &ops;

      EVENT_CONTEXT ctx{};
      DOKAN_IO_EVENT ev{};
      ScopedIoEventResult free_ev{&ev};
      RunVolumeDispatch(instance.get(), &options, info_class, kOutLen, &ev,
                        &ctx);
      ASSERT_NE(ev.EventResult, nullptr);
      EXPECT_EQ(ev.EventResult->Status, tc.expected_status);
      EXPECT_EQ(ev.EventResult->BufferLength, 0u);
      EXPECT_EQ(instance->VolumeSerialCached, 0);

      // The lazy cached-serial path must propagate the same failure without
      // caching the poison serial.
      ULONG64 uncached = 0xDEADBEEFULL;
      EXPECT_EQ(DokanGetCachedVolumeSerialNumber(&ev, &uncached),
                tc.expected_status);
      EXPECT_EQ(uncached, 0ULL);
      EXPECT_EQ(instance->VolumeSerialCached, 0);

      // Also confirm a previously cached 64-bit serial is not overwritten.
      DokanCacheVolumeSerialNumber(instance.get(), kSerial64);
      FreeResult(&ev);
      RunVolumeDispatch(instance.get(), &options, info_class, kOutLen, &ev,
                        &ctx);
      ASSERT_NE(ev.EventResult, nullptr);
      EXPECT_EQ(ev.EventResult->Status, tc.expected_status);
      EXPECT_EQ(ev.EventResult->BufferLength, 0u);
      ULONG64 cached = 0ULL;
      ASSERT_EQ(DokanGetCachedVolumeSerialNumber(&ev, &cached), STATUS_SUCCESS);
      EXPECT_EQ(cached, kSerial64);
    }
  }
}

struct LockSpyPlan {
  int lock_calls = 0;
  int unlock_calls = 0;
  NTSTATUS return_status = STATUS_SUCCESS;
  std::wstring seen_name;
  ULONGLONG seen_offset = 0ULL;
  ULONGLONG seen_length = 0ULL;
  ULONG seen_key = 0u;
  ULONG seen_flags = 0u;
  ULONG seen_info_lock_key = 0u;
};

NTSTATUS DOKAN_CALLBACK SpyLockFile(LPCWSTR file_name, ULONGLONG byte_offset,
                                    ULONGLONG length, ULONG key,
                                    ULONG lock_flags,
                                    const DOKAN_FILE_INFO *info) {
  auto *plan = reinterpret_cast<LockSpyPlan *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
  ++plan->lock_calls;
  plan->seen_name = file_name != nullptr ? file_name : L"";
  plan->seen_offset = byte_offset;
  plan->seen_length = length;
  plan->seen_key = key;
  plan->seen_flags = lock_flags;
  plan->seen_info_lock_key = info->LockKey;
  return plan->return_status;
}

NTSTATUS DOKAN_CALLBACK SpyUnlockFile(LPCWSTR file_name, ULONGLONG byte_offset,
                                      ULONGLONG length, ULONG key,
                                      const DOKAN_FILE_INFO *info) {
  auto *plan = reinterpret_cast<LockSpyPlan *>(
      static_cast<uintptr_t>(info->DokanOptions->GlobalContext));
  ++plan->unlock_calls;
  plan->seen_name = file_name != nullptr ? file_name : L"";
  plan->seen_offset = byte_offset;
  plan->seen_length = length;
  plan->seen_key = key;
  plan->seen_info_lock_key = info->LockKey;
  return plan->return_status;
}

TEST(DokanEventResultSuite, DispatchLockTranslatesFlagsKeyAndRanges) {
  constexpr UCHAR kIrpMjLockControl = 0x11u;
  constexpr UCHAR kIrpMnLock = 0x01u;
  constexpr UCHAR kIrpMnUnlockSingle = 0x02u;
  constexpr UCHAR kIrpMnUnlockAll = 0x03u;
  constexpr UCHAR kIrpMnUnlockAllByKey = 0x04u;
  // WDK wdm.h values (opposite bit order from DOKAN_LOCK_*).
  constexpr UCHAR kSlFailImmediately = 0x01u;
  constexpr UCHAR kSlExclusiveLock = 0x02u;

  struct LockCase {
    const char *name;
    UCHAR minor;
    UCHAR irp_flags;
    ULONGLONG offset;
    ULONGLONG length;
    ULONG key;
    bool install_cb;
    NTSTATUS cb_status;
    int expected_lock_calls;
    int expected_unlock_calls;
    ULONG expected_flags;
    NTSTATUS expected_status;
  };
  const LockCase kCases[] = {
      {"lock_shared_blocking", kIrpMnLock, 0x00u, 0x8000000000000000ULL,
       0x1000ULL, 0u, true, STATUS_SUCCESS, 1, 0, 0u, STATUS_SUCCESS},
      {"lock_fail_immediately_only", kIrpMnLock, kSlFailImmediately, 0ULL,
       0x8000000000000000ULL, 0xCAFEBABEu, true, STATUS_SUCCESS, 1, 0,
       DOKAN_LOCK_FAIL_IMMEDIATELY, STATUS_SUCCESS},
      {"lock_exclusive_only", kIrpMnLock, kSlExclusiveLock,
       0xFFFFFFFFFFFFFFFFULL, 0ULL, 0x12345678u, true, STATUS_SUCCESS, 1, 0,
       DOKAN_LOCK_EXCLUSIVE, STATUS_SUCCESS},
      {"lock_both_flags", kIrpMnLock,
       static_cast<UCHAR>(kSlFailImmediately | kSlExclusiveLock),
       0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0x80000001u, true,
       STATUS_SUCCESS, 1, 0, DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY,
       STATUS_SUCCESS},
      {"lock_masks_unknown_sl_bits", kIrpMnLock, 0xFCu, 16ULL, 32ULL, 5u, true,
       STATUS_SUCCESS, 1, 0, 0u, STATUS_SUCCESS},
      {"lock_masks_unknown_with_known", kIrpMnLock, 0xFFu, 16ULL, 32ULL, 6u,
       true, STATUS_SUCCESS, 1, 0,
       DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY, STATUS_SUCCESS},
      {"lock_rejects_pending", kIrpMnLock, kSlExclusiveLock, 0ULL, 8ULL, 1u,
       true, STATUS_PENDING, 1, 0, DOKAN_LOCK_EXCLUSIVE,
       STATUS_INVALID_PARAMETER},
      {"lock_rejects_nonzero_success", kIrpMnLock, 0u, 0ULL, 8ULL, 1u, true,
       static_cast<NTSTATUS>(0x00000001), 1, 0, 0u, STATUS_INVALID_PARAMETER},
      {"lock_propagates_conflict", kIrpMnLock, kSlFailImmediately, 0ULL, 8ULL,
       2u, true, STATUS_LOCK_NOT_GRANTED, 1, 0, DOKAN_LOCK_FAIL_IMMEDIATELY,
       STATUS_LOCK_NOT_GRANTED},
      {"lock_null_cb", kIrpMnLock, kSlExclusiveLock, 0ULL, 8ULL, 3u, false,
       STATUS_SUCCESS, 0, 0, 0u, STATUS_NOT_IMPLEMENTED},
      {"unlock_single_u64_key", kIrpMnUnlockSingle, 0xFFu,
       0x8000000000000000ULL, 0x8000000000000001ULL, 0xDEADBEEFu, true,
       STATUS_SUCCESS, 0, 1, 0u, STATUS_SUCCESS},
      {"unlock_rejects_pending", kIrpMnUnlockSingle, 0u, 0ULL, 8ULL, 9u, true,
       STATUS_PENDING, 0, 1, 0u, STATUS_INVALID_PARAMETER},
      {"unlock_rejects_nonzero_success", kIrpMnUnlockSingle, 0u, 0ULL, 8ULL, 9u,
       true, static_cast<NTSTATUS>(0x00000001), 0, 1, 0u,
       STATUS_INVALID_PARAMETER},
      {"unlock_propagates_error", kIrpMnUnlockSingle, 0u, 0ULL, 8ULL, 9u, true,
       STATUS_RANGE_NOT_LOCKED, 0, 1, 0u, STATUS_RANGE_NOT_LOCKED},
      {"unlock_null_cb", kIrpMnUnlockSingle, 0u, 0ULL, 8ULL, 9u, false,
       STATUS_SUCCESS, 0, 0, 0u, STATUS_NOT_IMPLEMENTED},
      {"unlock_all_unimplemented", kIrpMnUnlockAll, 0u, 0ULL, 0ULL, 0u, true,
       STATUS_SUCCESS, 0, 0, 0u, STATUS_NOT_IMPLEMENTED},
      {"unlock_all_by_key_unimplemented", kIrpMnUnlockAllByKey, 0u, 0ULL, 0ULL,
       7u, true, STATUS_SUCCESS, 0, 0, 0u, STATUS_NOT_IMPLEMENTED},
      {"unknown_minor", 0x7Fu, 0u, 0ULL, 0ULL, 7u, true, STATUS_SUCCESS, 0, 0,
       0u, STATUS_NOT_IMPLEMENTED},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ScopedStubState stub_guard;
    ScopedSetFileHarness harness(L"\\lock.bin");
    LockSpyPlan plan;
    plan.return_status = tc.cb_status;

    DOKAN_OPTIONS options{};
    options.StructSize = sizeof(options);
    options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&plan));
    harness.instance().DokanOptions = &options;
    harness.ops().LockFile = tc.install_cb ? SpyLockFile : nullptr;
    harness.ops().UnlockFile = tc.install_cb ? SpyUnlockFile : nullptr;

    EVENT_CONTEXT ctx{};
    ctx.HeaderSize = static_cast<USHORT>(DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    ctx.Length = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    ctx.MajorFunction = kIrpMjLockControl;
    ctx.MinorFunction = tc.minor;
    ctx.Flags = tc.irp_flags;
    ctx.SerialNumber = 102u;
    ctx.Operation.Lock.ByteOffset = tc.offset;
    ctx.Operation.Lock.Length = tc.length;
    ctx.Operation.Lock.Key = tc.key;

    DOKAN_IO_EVENT &ev = harness.io_event();
    ev.EventContext = &ctx;
    ev.DokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    ev.DokanFileInfo.DokanOptions = &options;

    DispatchLock(&ev);

    EXPECT_EQ(plan.lock_calls, tc.expected_lock_calls);
    EXPECT_EQ(plan.unlock_calls, tc.expected_unlock_calls);
    if (tc.expected_lock_calls + tc.expected_unlock_calls > 0) {
      EXPECT_EQ(plan.seen_name, L"\\lock.bin");
      EXPECT_EQ(plan.seen_offset, tc.offset);
      EXPECT_EQ(plan.seen_length, tc.length);
      EXPECT_EQ(plan.seen_key, tc.key);
      EXPECT_EQ(plan.seen_info_lock_key, tc.key);
    }
    if (tc.expected_lock_calls > 0) {
      EXPECT_EQ(plan.seen_flags, tc.expected_flags);
    }
    EXPECT_EQ(g_stub.event_completion_calls, 1);
    ASSERT_NE(ev.EventResult, nullptr);
    EXPECT_EQ(ev.EventResult->Status, tc.expected_status);
    EXPECT_EQ(ev.EventResult->BufferLength, 0u);
  }
}

}  // namespace
}  // namespace dokan_driver_test
