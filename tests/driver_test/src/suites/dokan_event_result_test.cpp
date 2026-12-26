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
#include "harness/controllable_fs.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
#include "dokan/dokani.h"
#include "sys/core/wire_validate.h"
extern "C" {
#include "dokan/dokan_pool.h"
}

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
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
};

struct DispatchStubState {
  bool fail_default_pool = false;
  bool fail_extra_pool = false;
  bool fail_aligned_alloc = false;
  bool release_open_info_clears_ptr = false;
  bool poison_released_buffers = false;
  bool overwrite_output_prefix = false;
  DWORD ioctl_return_error = ERROR_SUCCESS;
  DWORD ioctl_bytes_returned = 0;
  int default_pool_calls = 0;
  int extra_pool_calls = 0;
  int aligned_alloc_calls = 0;
  size_t last_alloc_size = 0;
  int event_completion_calls = 0;
  int release_open_info_calls = 0;
  int spy_get_security_calls = 0;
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
  std::vector<PDOKAN_IO_EVENT> pushed_events;
  std::vector<StubStep> steps;
  NTSTATUS completed_status = STATUS_UNSUCCESSFUL;
  ULONG completed_buffer_length = 0;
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

NTSTATUS DOKAN_CALLBACK SpyGetFileSecurity(LPCWSTR, PSECURITY_INFORMATION,
                                           PSECURITY_DESCRIPTOR, ULONG, PULONG,
                                           PDOKAN_FILE_INFO) {
  ++g_stub.spy_get_security_calls;
  return STATUS_SUCCESS;
}

}  // namespace

extern "C" {

BOOL g_DebugMode = FALSE;
BOOL g_UseStdErr = FALSE;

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
  return AllocZeroedAligned(DOKAN_EVENT_INFO_DEFAULT_SIZE);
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

VOID EventCompletion(PDOKAN_IO_EVENT EventInfo) {
  ++g_stub.event_completion_calls;
  if (EventInfo != nullptr && EventInfo->EventResult != nullptr) {
    g_stub.completed_status = EventInfo->EventResult->Status;
    g_stub.completed_buffer_length = EventInfo->EventResult->BufferLength;
  }
}

VOID ReleaseDokanOpenInfo(PDOKAN_IO_EVENT IoEvent) {
  ++g_stub.release_open_info_calls;
  if (g_stub.release_open_info_clears_ptr && IoEvent != nullptr) {
    IoEvent->DokanOpenInfo = nullptr;
  }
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

VOID PushIoBatchBuffer(PDOKAN_IO_BATCH IoBatch) {
  g_stub.steps.push_back(StubStep::kPushBatch);
  g_stub.pushed_batches.push_back(IoBatch);
  if (g_stub.poison_released_buffers && IoBatch != nullptr) {
    std::memset(IoBatch, 0xDD, sizeof(DOKAN_IO_BATCH));
  }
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
  if (BytesReturned != nullptr) {
    *BytesReturned =
        (g_stub.ioctl_return_error == static_cast<DWORD>(ERROR_SUCCESS))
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
    EXPECT_EQ(io_event.FallbackContext, 0u);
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
    context.SerialNumber = 7u;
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
    EXPECT_EQ(io_event.EventResult->SerialNumber, 7u);
    EXPECT_EQ(io_event.EventResult->Context, 99u);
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
    EXPECT_EQ(harness.io_event().FallbackContext, 0x1234u);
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
    EXPECT_EQ(harness.io_event().FallbackContext, 0x1234u);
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
  EXPECT_TRUE(
      IsValidSecurityDescriptor(harness.io_event().EventResult->Buffer));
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
    EXPECT_EQ(harness.io_event().FallbackContext, 0x1234u);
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
    EXPECT_EQ(io_event.FallbackContext, 0x2222u);
  }

  // Dropping the last DOKAN_OPEN_INFO reference clears FallbackContext so a
  // freed open-info pointer is never echoed back to the kernel.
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
    EXPECT_EQ(io_event.FallbackContext, 0u);
  }

  // Failed IRP_MJ_CREATE always clears FallbackContext.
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
    EXPECT_EQ(io_event.FallbackContext, 0u);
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
    EXPECT_EQ(io_event.FallbackContext, 0x5555u);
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
    EXPECT_EQ(io_event.FallbackContext, 0x5555u);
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
    EXPECT_EQ(io_event.FallbackContext, 0x6666u);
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
    prev_batch.EventContext[0].SerialNumber = 42u;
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
    expected.StructSize = static_cast<ULONG>(sizeof(EVENT_INFORMATION));
    expected.SerialNumber = 42u;
    expected.Status = STATUS_INVALID_PARAMETER;
    expected.Context = 0x123456789ABCDEF0ULL;
    expected.BufferLength = 0u;
    expected.PullEventTimeoutMs = DOKAN_PULL_EVENT_TIMEOUT_MS;
    EXPECT_EQ(std::memcmp(&g_stub.captured_reply, &expected, sizeof(expected)),
              0);

    uint32_t advance = 0;
    const uint32_t min_header =
        static_cast<uint32_t>(offsetof(EVENT_INFORMATION, Buffer));
    EXPECT_TRUE(DokanCoreValidateReplyFrame(
        g_stub.captured_reply.StructSize, min_header,
        g_stub.last_ioctl_input_length, &advance));
    EXPECT_EQ(advance, static_cast<uint32_t>(sizeof(EVENT_INFORMATION)));
    EXPECT_TRUE(DokanCoreValidateReplyPayload(
        g_stub.captured_reply.StructSize, min_header,
        g_stub.captured_reply.BufferLength, /*reads_inline_buffer=*/true));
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
  EXPECT_EQ(g_stub.captured_reply.StructSize,
            static_cast<ULONG>(sizeof(EVENT_INFORMATION)));
  EXPECT_EQ(g_stub.captured_reply.SerialNumber, 99u);
  EXPECT_EQ(g_stub.captured_reply.Status, STATUS_INSUFFICIENT_RESOURCES);
  EXPECT_EQ(g_stub.captured_reply.Context, 0x5678u);
  EXPECT_EQ(g_stub.captured_reply.BufferLength, 0u);
  EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs, 0u);
  EXPECT_EQ(io_batch.NumberOfBytesTransferred,
            static_cast<DWORD>(sizeof(EVENT_CONTEXT)));

  // Reply fields are cleared while batch ownership pointers remain intact.
  EXPECT_FALSE(DokanHasPendingEventReply(&io_event));
  EXPECT_FALSE(io_event.HasFallbackStatus);
  EXPECT_EQ(io_event.FallbackStatus, STATUS_SUCCESS);
  EXPECT_EQ(io_event.FallbackContext, 0u);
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
    EXPECT_EQ(g_stub.captured_reply.Context, 0xAAu);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs,
              static_cast<ULONG>(DOKAN_PULL_EVENT_TIMEOUT_MS));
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
    DWORD expected_input_length;
    DWORD ioctl_error;
  };
  const Case kCases[] = {
      {IRP_MJ_READ, STATUS_SUCCESS, 32u,
       static_cast<DWORD>(offsetof(EVENT_INFORMATION, Buffer) + 32u),
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_WRITE, STATUS_SUCCESS, 1024u,
       static_cast<DWORD>(sizeof(EVENT_INFORMATION)),
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_QUERY_SECURITY, STATUS_BUFFER_OVERFLOW, 512u,
       static_cast<DWORD>(sizeof(EVENT_INFORMATION)),
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_READ, STATUS_SUCCESS, 0xFFFFFFFFu,
       static_cast<DWORD>(sizeof(EVENT_INFORMATION)),
       static_cast<DWORD>(ERROR_SUCCESS)},
      {IRP_MJ_READ, STATUS_SUCCESS, 32u,
       static_cast<DWORD>(offsetof(EVENT_INFORMATION, Buffer) + 32u),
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
    EXPECT_EQ(g_stub.captured_reply.StructSize, tc.expected_input_length);
    EXPECT_EQ(g_stub.captured_reply.PullEventTimeoutMs,
              static_cast<ULONG>(DOKAN_PULL_EVENT_TIMEOUT_MS));
    EXPECT_EQ(g_stub.last_freed_result, expected_ptr);
    EXPECT_EQ(g_stub.last_freed_size, expected_size);
    EXPECT_TRUE(g_stub.last_freed_pool_allocated);
  }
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
    auto *info = reinterpret_cast<EVENT_INFORMATION *>(words.data());
    info->StructSize = byte_size;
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
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_NOT_IMPLEMENTED;
    return;
  }
  const ULONG caller_len = ev->Operation.Volume.BufferLength;
  if (caller_len < sizeof(fstest::nt::FileFsAttributeInfo)) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_BUFFER_OVERFLOW;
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
      ev->SerialNumber, ev->Context, static_cast<ULONG>(payload.size()));
  std::memcpy(reply_buf->payload(), payload.data(), payload.size());
  reply->Status = overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

void FillRawVolumePumpReply(RawVolumePumpState *state, const EVENT_CONTEXT *ev,
                            RawVolumeReplyBuffer *reply_buf) {
  if (ev->MajorFunction == IRP_MJ_CREATE) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_OBJECT_NAME_NOT_FOUND;
    return;
  }
  if (ev->MajorFunction == IRP_MJ_CLEANUP) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status = STATUS_SUCCESS;
    return;
  }
  if (ev->MajorFunction != IRP_MJ_QUERY_VOLUME_INFORMATION) {
    reply_buf->Reset(ev->SerialNumber, ev->Context)->Status =
        STATUS_NOT_IMPLEMENTED;
    return;
  }

  NTSTATUS scripted_status = STATUS_SUCCESS;
  std::vector<uint8_t> scripted_payload;
  if (!TryConsumeScriptedReply(state, ev, &scripted_status,
                               &scripted_payload)) {
    FillDefaultVolumeReply(ev, reply_buf);
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, ev->Context,
                       static_cast<ULONG>(scripted_payload.size()));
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

}  // namespace
}  // namespace dokan_driver_test
