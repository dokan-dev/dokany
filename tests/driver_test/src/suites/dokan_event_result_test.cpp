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
#include "dokan/dokani.h"
#include "sys/core/wire_validate.h"
extern "C" {
#include "dokan/dokan_pool.h"
}

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <malloc.h>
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

}  // namespace
}  // namespace dokan_driver_test
