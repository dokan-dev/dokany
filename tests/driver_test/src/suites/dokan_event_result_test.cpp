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

struct DispatchStubState {
  bool fail_default_pool = false;
  bool fail_extra_pool = false;
  bool fail_aligned_alloc = false;
  int default_pool_calls = 0;
  int extra_pool_calls = 0;
  int aligned_alloc_calls = 0;
  size_t last_alloc_size = 0;
  int event_completion_calls = 0;
  int release_open_info_calls = 0;
  int spy_get_security_calls = 0;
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
    DokanFilenameTableInit(&table_, /*CaseSensitive=*/FALSE, nullptr);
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

VOID ReleaseDokanOpenInfo(PDOKAN_IO_EVENT) { ++g_stub.release_open_info_calls; }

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

}  // namespace
}  // namespace dokan_driver_test
