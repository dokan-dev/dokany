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
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;
constexpr DWORD kBlockSize = 4096;
constexpr DWORD kLargeWriteSize = 64u * 1024u;
static_assert(kLargeWriteSize > EVENT_CONTEXT_MAX_SIZE);
// Exceeds BATCH_EVENT_CONTEXT_SIZE (EVENT_CONTEXT_MAX_SIZE * 4 == 128 KiB in
// dokan/dokan_pool.h) so dokan/write.c takes the heap-allocated
// (PoolAllocated == FALSE) FSCTL_EVENT_WRITE path.
constexpr DWORD kLargeHeapWriteSize = 256u * 1024u;
static_assert(kLargeHeapWriteSize > EVENT_CONTEXT_MAX_SIZE * 4u);
constexpr DWORD kOplockRh = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE;
constexpr DWORD kOplockRw = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;
constexpr DWORD kOplockRwh = kOplockRh | OPLOCK_LEVEL_CACHE_WRITE;
// Published IRP timeout clamp bounds from dokan/dokan.h (matching
// DOKAN_IRP_PENDING_TIMEOUT and DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX in
// sys/dokan.h; dcb->IrpTimeout clamps into this range).
constexpr DWORD kMinIrpTimeoutMs = DOKAN_IRP_TIMEOUT_MIN_MS;
constexpr DWORD kMaxIrpTimeoutMs = DOKAN_IRP_TIMEOUT_MAX_MS;

MountConfig MakeLongIrpTimeoutConfig(DWORD wait_ms) noexcept {
  MountConfig cfg;
  const uint64_t scaled = static_cast<uint64_t>(wait_ms) * 3u;
  cfg.timeout_ms = static_cast<ULONG>(
      std::min<uint64_t>(scaled, static_cast<uint64_t>(kMaxIrpTimeoutMs)));
  return cfg;
}

bool AllBytesEqual(const void *buf, size_t len, uint8_t value) noexcept {
  const auto *bytes = static_cast<const uint8_t *>(buf);
  return std::all_of(bytes, bytes + len,
                     [value](uint8_t b) { return b == value; });
}

bool HasExpectedDirectOverlappedFlags(const OpContext &ctx, int64_t offset,
                                      uint32_t length) noexcept {
  return ctx.file_info != nullptr && ctx.file_info->Nocache != FALSE &&
         ctx.file_info->SynchronousIo == FALSE &&
         ctx.file_info->PagingIo == FALSE && ctx.file_info->Context != 0 &&
         ctx.offset == offset && ctx.length == length;
}

// Coordinates a background worker thread that fires CancelIoEx on a target
// OVERLAPPED synchronized by start/done barriers, stopping cleanly on unwind.
class BarrierCancelDriver {
 public:
  BarrierCancelDriver(HANDLE handle, DWORD timeout_ms)
      : shared_(std::make_shared<Shared>()), worker_(timeout_ms) {
    shared_->handle = handle;
  }
  ~BarrierCancelDriver() { Stop(); }

  BarrierCancelDriver(const BarrierCancelDriver &) = delete;
  BarrierCancelDriver &operator=(const BarrierCancelDriver &) = delete;

  bool Start() {
    auto st = shared_;
    return worker_.Start([st] {
      for (;;) {
        if (!st->start_barrier.ArriveAndWait() ||
            st->stop.load(std::memory_order_acquire)) {
          return;
        }
        LPOVERLAPPED ov = st->target_ov.load(std::memory_order_acquire);
        ::SetLastError(ERROR_SUCCESS);
        if (::CancelIoEx(st->handle, ov) == FALSE) {
          const DWORD err = ::GetLastError();
          if (err != ERROR_NOT_FOUND) {
            DWORD expected = ERROR_SUCCESS;
            const DWORD recorded =
                (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
            st->unexpected_cancel_err.compare_exchange_strong(
                expected, recorded, std::memory_order_acq_rel);
          }
        }
        if (!st->done_barrier.ArriveAndWait()) {
          return;
        }
      }
    });
  }

  void RaceCancel(LPOVERLAPPED ov,
                  const std::function<void()> &between_barriers = nullptr) {
    shared_->target_ov.store(ov, std::memory_order_release);
    if (!shared_->start_barrier.ArriveAndWait()) {
      return;
    }
    if (between_barriers) {
      between_barriers();
    }
    shared_->done_barrier.ArriveAndWait();
  }

  void Stop() noexcept {
    if (!stopped_) {
      stopped_ = true;
      shared_->stop.store(true, std::memory_order_release);
      shared_->start_barrier.Abort();
      shared_->done_barrier.Abort();
    }
  }

  bool Join(DWORD timeout_ms) noexcept {
    Stop();
    return worker_.Join(timeout_ms);
  }

  DWORD unexpected_cancel_error() const noexcept {
    return shared_->unexpected_cancel_err.load(std::memory_order_acquire);
  }

 private:
  struct Shared {
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::atomic<LPOVERLAPPED> target_ov{nullptr};
    std::atomic<bool> stop{false};
    std::atomic<DWORD> unexpected_cancel_err{ERROR_SUCCESS};
    SyncBarrier start_barrier{2};
    SyncBarrier done_barrier{2};
  };

  std::shared_ptr<Shared> shared_;
  ScopedWorker worker_;
  bool stopped_ = false;
};

::testing::AssertionResult StartPendingRead(HANDLE handle, AsyncRequest *req,
                                            DWORD length) {
  DWORD immediate = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok =
      ::ReadFile(handle, req->buf.ptr, length, &immediate, &req->ov);
  if (ok != FALSE) {
    return ::testing::AssertionFailure()
           << "ReadFile completed synchronously (bytes=" << immediate << ")";
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_IO_PENDING) {
    return ::testing::AssertionFailure()
           << "ReadFile expected ERROR_IO_PENDING, got "
           << fstest::core::FormatWin32Error(err);
  }
  req->pending = true;
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult StartPendingWrite(HANDLE handle, AsyncRequest *req,
                                             DWORD length) {
  DWORD immediate = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok =
      ::WriteFile(handle, req->buf.ptr, length, &immediate, &req->ov);
  if (ok != FALSE) {
    return ::testing::AssertionFailure()
           << "WriteFile completed synchronously (bytes=" << immediate << ")";
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_IO_PENDING) {
    return ::testing::AssertionFailure()
           << "WriteFile expected ERROR_IO_PENDING, got "
           << fstest::core::FormatWin32Error(err);
  }
  req->pending = true;
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CancelSyncUntilDone(HANDLE thread, HANDLE done_event,
                                               DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool issued = false;
  while (::GetTickCount64() < deadline) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelSynchronousIo(thread) != FALSE) {
      issued = true;
    } else {
      const DWORD cancel_err = ::GetLastError();
      if (cancel_err != ERROR_NOT_FOUND) {
        return ::testing::AssertionFailure()
               << "CancelSynchronousIo failed unexpectedly: "
               << fstest::core::FormatWin32Error(cancel_err);
      }
    }
    const DWORD wait_rc =
        ::WaitForSingleObject(done_event, /*dwMilliseconds=*/10);
    if (wait_rc == WAIT_OBJECT_0) {
      if (!issued) {
        return ::testing::AssertionFailure()
               << "Synchronous thread completed before CancelSynchronousIo "
                  "returned TRUE";
      }
      return ::testing::AssertionSuccess();
    }
    if (wait_rc != WAIT_TIMEOUT) {
      return ::testing::AssertionFailure()
             << "WaitForSingleObject failed: "
             << fstest::core::FormatWin32Error(::GetLastError());
    }
  }
  return ::testing::AssertionFailure()
         << "Timed out cancelling synchronous thread (issued="
         << (issued ? "true" : "false") << ")";
}

void AssertHealthyVolume(const ScopedMount &mount, const wchar_t *name) {
  const std::wstring path = mount.Path(name);
  const std::string payload = "healthy_after_cancel";
  fstest::core::UniqueHandle w(::CreateFileW(path.c_str(), GENERIC_WRITE,
                                             kShareAll, nullptr, CREATE_ALWAYS,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(w.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  DWORD written = 0;
  ASSERT_NE(::WriteFile(w.get(), payload.data(),
                        static_cast<DWORD>(payload.size()), &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, payload.size());
  w.reset();

  fstest::core::UniqueHandle r(::CreateFileW(path.c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(r.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  std::string actual(payload.size(), '\0');
  DWORD read_bytes = 0;
  ASSERT_NE(::ReadFile(r.get(), actual.data(),
                       static_cast<DWORD>(actual.size()), &read_bytes, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(read_bytes, payload.size());
  EXPECT_EQ(actual, payload);
}

void AssertHealthyDirectRead(HANDLE handle, uint8_t expected_fill,
                             DWORD timeout_ms) {
  AsyncRequestGuard guard{handle, std::make_unique<AsyncRequest>(kBlockSize)};
  ASSERT_TRUE(guard.req->valid());
  DWORD transferred = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::ReadFile(handle, guard.req->buf.ptr, kBlockSize,
                             &transferred, &guard.req->ov);
  DWORD err = ERROR_SUCCESS;
  if (ok == FALSE) {
    err = ::GetLastError();
    if (err == ERROR_IO_PENDING) {
      guard.req->pending = true;
      ASSERT_TRUE(WaitOverlappedError(handle, guard.req.get(), timeout_ms, &err,
                                      &transferred));
    }
  }
  ASSERT_EQ(err, ERROR_SUCCESS) << fstest::core::FormatWin32Error(err);
  ASSERT_EQ(transferred, kBlockSize);
  EXPECT_TRUE(AllBytesEqual(guard.req->buf.ptr, kBlockSize, expected_fill));
}

struct BlockingReadParams {
  std::wstring path;
  HANDLE open_event = nullptr;
  HANDLE start_event = nullptr;
  DWORD timeout_ms = 15000;
};

DWORD WINAPI BlockingReadThreadProc(LPVOID param) {
  const auto *cfg = static_cast<const BlockingReadParams *>(param);
  fstest::core::UniqueHandle h(::CreateFileW(cfg->path.c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_FLAG_NO_BUFFERING, nullptr));
  if (!h.valid()) {
    return 20;
  }
  VirtualBuffer buf(kBlockSize);
  if (buf.ptr == nullptr) {
    return 21;
  }
  if (cfg->open_event != nullptr && ::SetEvent(cfg->open_event) == FALSE) {
    return 22;
  }
  if (cfg->start_event != nullptr &&
      ::WaitForSingleObject(cfg->start_event, cfg->timeout_ms) !=
          WAIT_OBJECT_0) {
    return 23;
  }
  DWORD read_bytes = 0;
  ::ReadFile(h.get(), buf.ptr, kBlockSize, &read_bytes, nullptr);
  return 0;
}

DWORD WINAPI BlockingSetEofThreadProc(LPVOID param) {
  const auto *cfg = static_cast<const BlockingReadParams *>(param);
  fstest::core::UniqueHandle h(
      ::CreateFileW(cfg->path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    return 20;
  }
  LARGE_INTEGER pos{};
  pos.QuadPart = static_cast<LONGLONG>(kBlockSize) * 2;
  if (::SetFilePointerEx(h.get(), pos, nullptr, FILE_BEGIN) == FALSE) {
    return 24;
  }
  if (cfg->open_event != nullptr && ::SetEvent(cfg->open_event) == FALSE) {
    return 22;
  }
  if (cfg->start_event != nullptr &&
      ::WaitForSingleObject(cfg->start_event, cfg->timeout_ms) !=
          WAIT_OBJECT_0) {
    return 23;
  }
  (void)::SetEndOfFile(h.get());
  return 0;
}

int RunTerminateThreadClient(const std::vector<std::wstring> &args) {
  std::wstring file_path;
  std::wstring kill_event_name;
  std::wstring open_event_name;
  std::wstring start_event_name;
  if (!GetHelperArgValue(args, L"file", &file_path) ||
      !GetHelperArgValue(args, L"kill-event", &kill_event_name) ||
      !GetHelperArgValue(args, L"open-event", &open_event_name) ||
      !GetHelperArgValue(args, L"start-event", &start_event_name)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  const DWORD wait_ms = std::max(timeout_ms, DWORD{30000});
  fstest::core::UniqueHandle kill_event(::OpenEventW(
      SYNCHRONIZE, /*bInheritHandle=*/FALSE, kill_event_name.c_str()));
  if (!kill_event.valid()) {
    return 11;
  }
  fstest::core::UniqueHandle open_event(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, open_event_name.c_str()));
  if (!open_event.valid()) {
    return 16;
  }
  fstest::core::UniqueHandle start_event(::OpenEventW(
      SYNCHRONIZE, /*bInheritHandle=*/FALSE, start_event_name.c_str()));
  if (!start_event.valid()) {
    return 17;
  }
  std::wstring op;
  if (!GetHelperArgValue(args, L"op", &op)) {
    op = L"read";
  }
  LPTHREAD_START_ROUTINE thread_proc = nullptr;
  if (op == L"read") {
    thread_proc = &BlockingReadThreadProc;
  } else if (op == L"set-eof") {
    thread_proc = &BlockingSetEofThreadProc;
  } else {
    return 19;
  }
  // Intentionally leaked: the worker may be terminated via TerminateThread
  // while still reading from the parameter struct.
  auto *params = new BlockingReadParams{file_path, open_event.get(),
                                        start_event.get(), wait_ms};
  fstest::core::UniqueHandle worker(
      ::CreateThread(nullptr, 0, thread_proc, params, 0, nullptr));
  if (!worker.valid()) {
    delete params;
    return 12;
  }
  const HANDLE wait_handles[2] = {kill_event.get(), worker.get()};
  const DWORD wait_event_rc =
      ::WaitForMultipleObjects(2, wait_handles, /*bWaitAll=*/FALSE, wait_ms);
  if (wait_event_rc == WAIT_OBJECT_0 + 1) {
    DWORD worker_exit = 18u;
    ::GetExitCodeThread(worker.get(), &worker_exit);
    return static_cast<int>(worker_exit != 0u ? worker_exit : 18u);
  }
  if (wait_event_rc != WAIT_OBJECT_0) {
    return 13;
  }
  if (::TerminateThread(worker.get(), 0xDEADu) == FALSE) {
    return 14;
  }
  const DWORD wait_rc = ::WaitForSingleObject(worker.get(), timeout_ms);
  // Exit via ExitProcess so CRT teardown cannot deadlock on any lock held by
  // the terminated thread.
  ::ExitProcess(wait_rc == WAIT_OBJECT_0 ? 0u : 15u);
}

int RunAbruptClient(const std::vector<std::wstring> &args) {
  std::wstring file_path;
  std::wstring open_event_name;
  std::wstring start_event_name;
  if (!GetHelperArgValue(args, L"file", &file_path) ||
      !GetHelperArgValue(args, L"open-event", &open_event_name) ||
      !GetHelperArgValue(args, L"start-event", &start_event_name)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  fstest::core::UniqueHandle open_event(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, open_event_name.c_str()));
  if (!open_event.valid()) {
    return 16;
  }
  fstest::core::UniqueHandle start_event(::OpenEventW(
      SYNCHRONIZE, /*bInheritHandle=*/FALSE, start_event_name.c_str()));
  if (!start_event.valid()) {
    return 17;
  }
  BlockingReadParams params{file_path, open_event.get(), start_event.get(),
                            std::max(timeout_ms, DWORD{30000})};
  return static_cast<int>(BlockingReadThreadProc(&params));
}

const ScopedHelperRegistration kRegisterTerminateThread(
    L"terminate-thread-client", &RunTerminateThreadClient);
const ScopedHelperRegistration kRegisterAbruptClient(L"abrupt-client",
                                                     &RunAbruptClient);

void RunGatedSyncCancelCase(const char *label, FsOp op,
                            const std::wstring &target_key,
                            const std::shared_ptr<ControllableFs> &fs,
                            DWORD timeout_ms,
                            std::function<DWORD()> invoke_op) {
  SCOPED_TRACE(label);
  const DWORD self_pid = ::GetCurrentProcessId();
  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(
      op, [gate, target_key, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == target_key) {
          gate->Enter();
        }
        return false;
      });

  struct SyncState {
    fstest::core::UniqueHandle done;
    std::function<DWORD()> fn;
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto state = std::make_shared<SyncState>();
  state->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                   /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(state->done.valid());
  state->fn = std::move(invoke_op);

  ScopedWorker worker(timeout_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(worker.Start([state] {
    state->err.store(state->fn(), std::memory_order_release);
    ::SetEvent(state->done.get());
  })) << fstest::core::FormatWin32Error(worker.last_error());

  const bool entered = gate->WaitForEntries(1, timeout_ms);
  if (!entered) {
    gate->ReleaseAll();
    fs->SetHook(op, nullptr);
    ASSERT_TRUE(worker.Join(timeout_ms));
    FAIL() << "Callback gate was never entered for " << label;
  }

  EXPECT_EQ(::WaitForSingleObject(state->done.get(), 0), WAIT_TIMEOUT);
  const auto cancel_res = CancelSyncUntilDone(worker.native_handle(),
                                              state->done.get(), timeout_ms);
  const bool joined =
      static_cast<bool>(cancel_res) ? worker.Join(timeout_ms) : false;

  // Release only after observing caller unblocking while parked in user mode.
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  fs->SetHook(op, nullptr);
  const bool final_joined = joined || worker.Join(timeout_ms);

  ASSERT_TRUE(cancel_res);
  ASSERT_TRUE(final_joined)
      << fstest::core::FormatWin32Error(worker.last_error());
  EXPECT_EQ(state->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_OPERATION_ABORTED));
}

FsctlOutcome AckOplockToNone(HANDLE handle, DWORD timeout_ms,
                             bool *out_untouched) {
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = 0;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_ACK;
  uint8_t out_buf[sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)];
  std::memset(out_buf, 0xA5, sizeof(out_buf));
  const FsctlOutcome outcome = SendFsctlBounded(
      handle, FSCTL_REQUEST_OPLOCK, &in_buf, static_cast<ULONG>(sizeof(in_buf)),
      out_buf, static_cast<ULONG>(sizeof(out_buf)), timeout_ms);
  if (out_untouched != nullptr) {
    *out_untouched = AllBytesEqual(out_buf, sizeof(out_buf), 0xA5u);
  }
  return outcome;
}

void AssertOplockBreakOutput(const void *buf, DWORD bytes_out,
                             DWORD expected_orig = kOplockRwh,
                             DWORD expected_new = kOplockRh) {
  ASSERT_GE(bytes_out, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER out{};
  std::memcpy(&out, buf, sizeof(out));
  EXPECT_EQ(out.StructureVersion,
            static_cast<WORD>(REQUEST_OPLOCK_CURRENT_VERSION));
  EXPECT_GE(out.StructureLength,
            static_cast<WORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)));
  EXPECT_EQ(out.OriginalOplockLevel, expected_orig);
  EXPECT_EQ(out.NewOplockLevel, expected_new);
  EXPECT_NE(out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);
}

void AssertOplockAckToNoneOutput(const FsctlOutcome &ack, bool out_untouched) {
  ASSERT_TRUE(ack.succeeded_strict())
      << "ack failed (timed_out=" << ack.timed_out
      << "): " << fstest::core::FormatNtStatus(ack.status);
  // Acknowledging an oplock break down to level 0 (none) completes immediately
  // in FsRtlOplockFsctrl with STATUS_SUCCESS and 0 output bytes (no
  // REQUEST_OPLOCK_OUTPUT_BUFFER payload is returned).
  EXPECT_EQ(ack.information, 0u);
  EXPECT_TRUE(out_untouched)
      << "FSCTL_REQUEST_OPLOCK level-0 ack modified output buffer bytes "
         "(information="
      << ack.information << ")";
}

TEST(CancelSuite, CancelSynchronousCreateAtGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring create_path = mount.Path(L"gated_create.bin");
  ASSERT_NO_FATAL_FAILURE(RunGatedSyncCancelCase(
      "ZwCreateFile", FsOp::kCreate, L"\\GATED_CREATE.BIN", fs, timeout_ms,
      [create_path]() -> DWORD {
        ::SetLastError(ERROR_SUCCESS);
        fstest::core::UniqueHandle h(
            ::CreateFileW(create_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        return h.valid() ? ERROR_SUCCESS : ::GetLastError();
      }));

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_sync_create_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// CreateFileW with FILE_FLAG_OVERLAPPED still issues a synchronous
// IRP_MJ_CREATE (IRP_SYNCHRONOUS_API) and must cancel promptly while parked in
// user mode.
TEST(CancelSuite, CancelOverlappedFlagCreateAtGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring create_path = mount.Path(L"gated_ov_create.bin");
  ASSERT_NO_FATAL_FAILURE(RunGatedSyncCancelCase(
      "ZwCreateFile(FILE_FLAG_OVERLAPPED)", FsOp::kCreate,
      L"\\GATED_OV_CREATE.BIN", fs, timeout_ms, [create_path]() -> DWORD {
        ::SetLastError(ERROR_SUCCESS);
        fstest::core::UniqueHandle h(::CreateFileW(
            create_path.c_str(), GENERIC_READ, kShareAll, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
            nullptr));
        return h.valid() ? ERROR_SUCCESS : ::GetLastError();
      }));

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_ov_create_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, CancelSynchronousSetEndOfFileAtGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\sync_target.bin", std::vector<uint8_t>(kBlockSize, 0x2Au));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring target_path = mount.Path(L"sync_target.bin");
  fstest::core::UniqueHandle target(::CreateFileW(
      target_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(target.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const HANDLE raw_target = target.get();
  ASSERT_NO_FATAL_FAILURE(RunGatedSyncCancelCase(
      "SetEndOfFile", FsOp::kSetEndOfFile, L"\\SYNC_TARGET.BIN", fs, timeout_ms,
      [raw_target]() -> DWORD {
        LARGE_INTEGER pos{};
        pos.QuadPart = kBlockSize * 2;
        if (::SetFilePointerEx(raw_target, pos, nullptr, FILE_BEGIN) == FALSE) {
          return ::GetLastError();
        }
        ::SetLastError(ERROR_SUCCESS);
        return (::SetEndOfFile(raw_target) != FALSE) ? ERROR_SUCCESS
                                                     : ::GetLastError();
      }));

  target.reset();
  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_sync_eof_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, CancelSynchronousOperationsAtGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\sync_target.bin", std::vector<uint8_t>(kBlockSize, 0x2Au));
  fs->SeedDirectory(L"\\enum_dir");
  fs->SeedFile(L"\\enum_dir\\child.txt", {'x'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring target_path = mount.Path(L"sync_target.bin");
  fstest::core::UniqueHandle target(::CreateFileW(
      target_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(target.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const HANDLE raw_target = target.get();
  ASSERT_NO_FATAL_FAILURE(RunGatedSyncCancelCase(
      "GetFileInformationByHandle", FsOp::kGetFileInfo, L"\\SYNC_TARGET.BIN",
      fs, timeout_ms, [raw_target]() -> DWORD {
        BY_HANDLE_FILE_INFORMATION info{};
        ::SetLastError(ERROR_SUCCESS);
        return (::GetFileInformationByHandle(raw_target, &info) != FALSE)
                   ? ERROR_SUCCESS
                   : ::GetLastError();
      }));

  const std::wstring pattern = mount.Path(L"enum_dir\\*");
  ASSERT_NO_FATAL_FAILURE(RunGatedSyncCancelCase(
      "FindFirstFileW", FsOp::kFindFiles, L"\\ENUM_DIR", fs, timeout_ms,
      [pattern]() -> DWORD {
        WIN32_FIND_DATAW fd{};
        ::SetLastError(ERROR_SUCCESS);
        HANDLE find = ::FindFirstFileW(pattern.c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
          ::FindClose(find);
          return ERROR_SUCCESS;
        }
        return ::GetLastError();
      }));

  // Dirty the cached stream so FlushFileBuffers reaches IRP_MJ_FLUSH_BUFFERS.
  const uint8_t byte = 0x55u;
  DWORD written = 0;
  ASSERT_NE(::WriteFile(raw_target, &byte, 1, &written, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, 1u);
  ASSERT_NO_FATAL_FAILURE(RunGatedSyncCancelCase(
      "FlushFileBuffers", FsOp::kFlush, L"\\SYNC_TARGET.BIN", fs, timeout_ms,
      [raw_target]() -> DWORD {
        ::SetLastError(ERROR_SUCCESS);
        return (::FlushFileBuffers(raw_target) != FALSE) ? ERROR_SUCCESS
                                                         : ::GetLastError();
      }));

  target.reset();
  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(mount, L"post_sync_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, CancelIoAndCancelIoExOnOverlappedReadAndWrite) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  std::vector<uint8_t> seed(kBlockSize * 2, 0x3Cu);
  std::fill(seed.begin() + kBlockSize, seed.end(), 0x5Au);
  fs->SeedFile(L"\\ov.bin", seed);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"ov.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  auto run_cancel_pair = [&](const char *label,
                             const std::function<void()> &cancel_fn) {
    SCOPED_TRACE(label);
    auto read_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
    auto write_gate =
        CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
    ASSERT_TRUE(read_gate->valid() && write_gate->valid());
    fs->TrackGate(read_gate);
    fs->TrackGate(write_gate);
    auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kRead, [read_gate, flag_mismatch, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OV.BIN") {
        if (!HasExpectedDirectOverlappedFlags(ctx, /*offset=*/0, kBlockSize)) {
          flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
        }
        read_gate->Enter();
      }
      return false;
    });
    fs->SetHook(FsOp::kWrite, [write_gate, flag_mismatch, self_pid](
                                  const OpContext &ctx, NTSTATUS *status_out) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OV.BIN") {
        if (!HasExpectedDirectOverlappedFlags(ctx, kBlockSize, kBlockSize)) {
          flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
        }
        write_gate->Enter();
        *status_out = STATUS_CANCELLED;
        return true;
      }
      return false;
    });

    AsyncRequestGuard rd{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    AsyncRequestGuard wr{
        h.get(), std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
    GateReleaseGuard rd_guard{read_gate};
    GateReleaseGuard wr_guard{write_gate};
    ASSERT_TRUE(rd.req->valid() && wr.req->valid());
    std::memset(rd.req->buf.ptr, 0xA5u, kBlockSize);
    std::memset(wr.req->buf.ptr, 0x5Au, kBlockSize);

    ASSERT_TRUE(StartPendingRead(h.get(), rd.req.get(), kBlockSize));
    ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kBlockSize));
    ASSERT_TRUE(read_gate->WaitForEntries(1, timeout_ms));
    ASSERT_TRUE(write_gate->WaitForEntries(1, timeout_ms));

    ASSERT_NO_FATAL_FAILURE(cancel_fn());
    DWORD rd_err = ERROR_SUCCESS;
    DWORD wr_err = ERROR_SUCCESS;
    DWORD rd_bytes = kBlockSize;
    DWORD wr_bytes = kBlockSize;
    const auto rd_wait = WaitOverlappedError(h.get(), rd.req.get(), timeout_ms,
                                             &rd_err, &rd_bytes);
    const auto wr_wait = WaitOverlappedError(h.get(), wr.req.get(), timeout_ms,
                                             &wr_err, &wr_bytes);
    EXPECT_TRUE(rd_wait);
    EXPECT_TRUE(wr_wait);
    if (rd_wait) {
      EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
      EXPECT_EQ(rd_bytes, 0u);
      EXPECT_EQ(rd.req->ov.InternalHigh, 0u);
    }
    if (wr_wait) {
      EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
      EXPECT_EQ(wr_bytes, 0u);
      EXPECT_EQ(wr.req->ov.InternalHigh, 0u);
    }

    read_gate->ReleaseAll();
    write_gate->ReleaseAll();
    EXPECT_TRUE(read_gate->WaitForDrain(timeout_ms));
    EXPECT_TRUE(write_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(read_gate->SafetyTimeoutCount(), 0);
    EXPECT_EQ(write_gate->SafetyTimeoutCount(), 0);
    EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
    if (rd_wait) {
      EXPECT_TRUE(AllBytesEqual(rd.req->buf.ptr, kBlockSize, 0xA5u));
    }
    fs->ClearHooks();
  };

  // 1. CancelIo on the issuing thread cancels both overlapped read and write.
  ASSERT_NO_FATAL_FAILURE(run_cancel_pair("CancelIo", [&] {
    ASSERT_NE(::CancelIo(h.get()), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }));

  // 2. CancelIoEx targeting a single OVERLAPPED leaves the sibling intact.
  {
    auto gate1 = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
    auto gate2 = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
    ASSERT_TRUE(gate1->valid() && gate2->valid());
    fs->TrackGate(gate1);
    fs->TrackGate(gate2);
    auto seq = std::make_shared<std::atomic<int>>(0);
    auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kRead, [gate1, gate2, seq, flag_mismatch, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OV.BIN") {
        const int idx = seq->fetch_add(1, std::memory_order_acq_rel);
        if (idx == 0) {
          if (!HasExpectedDirectOverlappedFlags(ctx, /*offset=*/0,
                                                kBlockSize)) {
            flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
          }
          gate1->Enter();
        } else if (idx == 1) {
          if (!HasExpectedDirectOverlappedFlags(ctx, kBlockSize, kBlockSize)) {
            flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
          }
          gate2->Enter();
        }
      }
      return false;
    });

    AsyncRequestGuard r1{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    AsyncRequestGuard r2{
        h.get(), std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
    GateReleaseGuard guard1{gate1};
    GateReleaseGuard guard2{gate2};
    ASSERT_TRUE(r1.req->valid() && r2.req->valid());
    std::memset(r1.req->buf.ptr, 0xA5u, kBlockSize);

    // Wait for r1 to claim gate1 before issuing r2 so mapping is deterministic.
    ASSERT_TRUE(StartPendingRead(h.get(), r1.req.get(), kBlockSize));
    ASSERT_TRUE(gate1->WaitForEntries(1, timeout_ms));
    ASSERT_TRUE(StartPendingRead(h.get(), r2.req.get(), kBlockSize));
    ASSERT_TRUE(gate2->WaitForEntries(1, timeout_ms));

    ASSERT_NE(::CancelIoEx(h.get(), &r1.req->ov), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    DWORD r1_err = ERROR_SUCCESS;
    DWORD r1_bytes = kBlockSize;
    const auto r1_wait = WaitOverlappedError(h.get(), r1.req.get(), timeout_ms,
                                             &r1_err, &r1_bytes);
    EXPECT_TRUE(r1_wait);
    if (r1_wait) {
      EXPECT_EQ(r1_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
      EXPECT_EQ(r1_bytes, 0u);
      EXPECT_EQ(r1.req->ov.InternalHigh, 0u);
    }
    EXPECT_EQ(::WaitForSingleObject(r2.req->event.get(), neg_ms), WAIT_TIMEOUT);

    gate2->ReleaseAll();
    DWORD r2_err = ERROR_SUCCESS;
    DWORD r2_bytes = 0;
    const auto r2_wait = WaitOverlappedError(h.get(), r2.req.get(), timeout_ms,
                                             &r2_err, &r2_bytes);
    EXPECT_TRUE(r2_wait);
    if (r2_wait) {
      EXPECT_EQ(r2_err, ERROR_SUCCESS)
          << fstest::core::FormatWin32Error(r2_err);
      EXPECT_EQ(r2_bytes, kBlockSize);
      EXPECT_TRUE(AllBytesEqual(r2.req->buf.ptr, kBlockSize, 0x5Au));
    }

    gate1->ReleaseAll();
    EXPECT_TRUE(gate1->WaitForDrain(timeout_ms));
    EXPECT_TRUE(gate2->WaitForDrain(timeout_ms));
    EXPECT_EQ(gate1->SafetyTimeoutCount(), 0);
    EXPECT_EQ(gate2->SafetyTimeoutCount(), 0);
    EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
    if (r1_wait) {
      EXPECT_TRUE(AllBytesEqual(r1.req->buf.ptr, kBlockSize, 0xA5u));
    }
    fs->ClearHooks();
  }

  // 3. Cross-thread CancelIoEx(handle, nullptr) aborts all pending requests.
  ASSERT_NO_FATAL_FAILURE(run_cancel_pair("CrossThreadCancelIoEx", [&] {
    const HANDLE raw_h = h.get();
    auto cancel_ok = std::make_shared<std::atomic<bool>>(false);
    ScopedWorker canceler(timeout_ms);
    ASSERT_TRUE(canceler.Start([raw_h, cancel_ok] {
      cancel_ok->store(::CancelIoEx(raw_h, nullptr) != FALSE,
                       std::memory_order_release);
    }));
    ASSERT_TRUE(canceler.Join(timeout_ms));
    EXPECT_TRUE(cancel_ok->load(std::memory_order_acquire));
  }));

  ASSERT_NO_FATAL_FAILURE(AssertHealthyDirectRead(h.get(), 0x3Cu, timeout_ms));
  h.reset();
  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(mount, L"post_ov_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, CancelIoExVsCompletionBarrierRace) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int iterations = GetTestConfig().iterations;
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\race.bin", std::vector<uint8_t>(kBlockSize, 0x5Au));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"race.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kRead, [gate, flag_mismatch, self_pid](const OpContext &ctx,
                                                           NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\RACE.BIN") {
      if (!HasExpectedDirectOverlappedFlags(ctx, /*offset=*/0, kBlockSize)) {
        flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
      }
      gate->Enter();
    }
    return false;
  });

  BarrierCancelDriver canceler(h.get(), timeout_ms);
  ASSERT_TRUE(canceler.Start());

  AsyncRequestGuard req_guard{h.get(),
                              std::make_unique<AsyncRequest>(kBlockSize)};
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(req_guard.req->valid());

  int ok_count = 0;
  int abort_count = 0;
  for (int i = 0; i < iterations; ++i) {
    ASSERT_TRUE(gate->Reset()) << "iter=" << i;
    req_guard.req->Reset(0);
    std::memset(req_guard.req->buf.ptr, 0, kBlockSize);
    ASSERT_TRUE(StartPendingRead(h.get(), req_guard.req.get(), kBlockSize))
        << "iter=" << i;
    ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms)) << "iter=" << i;

    canceler.RaceCancel(&req_guard.req->ov, [&gate] { gate->ReleaseAll(); });

    DWORD err = ERROR_SUCCESS;
    DWORD bytes = kBlockSize;
    ASSERT_TRUE(WaitOverlappedError(h.get(), req_guard.req.get(), timeout_ms,
                                    &err, &bytes))
        << "iter=" << i;
    EXPECT_TRUE(HasOverlappedIoCompleted(&req_guard.req->ov)) << "iter=" << i;
    if (err == ERROR_SUCCESS) {
      ++ok_count;
      ASSERT_EQ(bytes, kBlockSize) << "iter=" << i;
      EXPECT_TRUE(AllBytesEqual(req_guard.req->buf.ptr, kBlockSize, 0x5Au))
          << "iter=" << i;
    } else {
      ++abort_count;
      EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
          << "iter=" << i << ": " << fstest::core::FormatWin32Error(err);
      EXPECT_EQ(bytes, 0u) << "iter=" << i;
      EXPECT_EQ(req_guard.req->ov.InternalHigh, 0u) << "iter=" << i;
    }
    ASSERT_TRUE(gate->WaitForDrain(timeout_ms)) << "iter=" << i;
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0) << "iter=" << i;
  }

  ASSERT_TRUE(canceler.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_EQ(canceler.unexpected_cancel_error(),
            static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(canceler.unexpected_cancel_error());
  EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
  std::printf(
      "[CancelIoExVsCompletionBarrierRace] iterations=%d ok=%d "
      "aborted=%d\n",
      iterations, ok_count, abort_count);

  ASSERT_NO_FATAL_FAILURE(AssertHealthyDirectRead(h.get(), 0x5Au, timeout_ms));
  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct ChildTrackState {
  std::atomic<ULONG64> child_ctx{0};
  std::atomic<bool> closing{false};
  std::atomic<int> flag_mismatch{0};
  std::atomic<int> seq{0};
  std::atomic<int> cleanup_seq{0};
  std::atomic<int> close_seq{0};
  std::atomic<int> cleanup_count{0};
  std::atomic<int> close_count{0};
  fstest::core::UniqueHandle cleanup_ev;
  fstest::core::UniqueHandle close_ev;
};

enum class ParkedChildTerminationMode {
  kReadTerminateThread,
  kReadTerminateProcess,
  kSetEndOfFileTerminateThread,
};

void InstallParkedSetEofHook(const std::shared_ptr<ControllableFs> &fs,
                             const std::shared_ptr<CallbackGate> &gate,
                             const std::shared_ptr<ChildTrackState> &st,
                             DWORD child_pid, const std::wstring &target_key) {
  fs->SetHook(FsOp::kSetEndOfFile, [gate, st, child_pid, target_key](
                                       const OpContext &ctx,
                                       NTSTATUS *status_out) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != child_pid ||
        ctx.file_info->PagingIo != FALSE || ctx.normalized_path != target_key) {
      return false;
    }
    if (ctx.file_info->Context == 0 ||
        ctx.offset != static_cast<LONGLONG>(kBlockSize) * 2) {
      st->flag_mismatch.fetch_add(1, std::memory_order_acq_rel);
    }
    if (ctx.file_info->Context != 0) {
      ULONG64 expected = 0;
      st->child_ctx.compare_exchange_strong(expected, ctx.file_info->Context,
                                            std::memory_order_acq_rel);
    }
    gate->Enter();
    *status_out = STATUS_ACCESS_DENIED;
    return true;
  });
}

void InstallParkedReadHook(const std::shared_ptr<ControllableFs> &fs,
                           const std::shared_ptr<CallbackGate> &gate,
                           const std::shared_ptr<ChildTrackState> &st,
                           DWORD child_pid, const std::wstring &target_key) {
  fs->SetHook(FsOp::kRead, [gate, st, child_pid, target_key](
                               const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != child_pid ||
        ctx.file_info->PagingIo != FALSE || ctx.file_info->Nocache == FALSE ||
        ctx.normalized_path != target_key) {
      return false;
    }
    if (ctx.file_info->SynchronousIo == FALSE || ctx.file_info->Context == 0 ||
        ctx.offset != 0 || ctx.length != kBlockSize) {
      st->flag_mismatch.fetch_add(1, std::memory_order_acq_rel);
    }
    if (ctx.file_info->Context != 0) {
      ULONG64 expected = 0;
      st->child_ctx.compare_exchange_strong(expected, ctx.file_info->Context,
                                            std::memory_order_acq_rel);
    }
    gate->Enter();
    return false;
  });
}

void RunParkedChildTerminationCase(const char *label,
                                   const std::shared_ptr<ControllableFs> &fs,
                                   const ScopedMount &mount,
                                   const wchar_t *rel_name,
                                   const wchar_t *post_probe_name,
                                   ParkedChildTerminationMode termination_mode,
                                   DWORD timeout_ms) {
  SCOPED_TRACE(label);
  const bool terminate_process =
      (termination_mode == ParkedChildTerminationMode::kReadTerminateProcess);
  const bool park_set_eof =
      (termination_mode ==
       ParkedChildTerminationMode::kSetEndOfFileTerminateThread);
  const std::wstring file_path = mount.Path(rel_name);
  const std::wstring target_key =
      ControllableFs::NormalizeKey(std::wstring(L"\\") + rel_name);

  // Hold a metadata-only handle across child exit and reopen so fcb->OpenCount
  // stays >= 1 and DokanCheckShareAccess validates share-access release.
  fstest::core::UniqueHandle pin_h(::CreateFileW(
      file_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(pin_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const std::wstring open_name = MakeUniqueKernelObjectName(L"child_open");
  const std::wstring start_name = MakeUniqueKernelObjectName(L"child_start");
  fstest::core::UniqueHandle open_event(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     open_name.c_str()));
  fstest::core::UniqueHandle start_event(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     start_name.c_str()));
  ASSERT_TRUE(open_event.valid() && start_event.valid());

  std::vector<std::wstring> helper_args = {
      L"--file=" + file_path,
      L"--open-event=" + open_name,
      L"--start-event=" + start_name,
      L"--timeout-ms=" + std::to_wstring(timeout_ms),
  };
  fstest::core::UniqueHandle kill_event;
  if (!terminate_process) {
    const std::wstring kill_name = MakeUniqueKernelObjectName(L"term_thread");
    kill_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE,
                                    kill_name.c_str()));
    ASSERT_TRUE(kill_event.valid());
    helper_args.push_back(L"--kill-event=" + kill_name);
    if (park_set_eof) {
      helper_args.push_back(L"--op=set-eof");
    }
  }

  ChildHelperProcess child;
  std::string error;
  const wchar_t *mode =
      terminate_process ? L"abrupt-client" : L"terminate-thread-client";
  ASSERT_TRUE(child.Launch(mode, helper_args, &error)) << error;

  const HANDLE open_wait_handles[2] = {open_event.get(),
                                       child.process_handle()};
  const DWORD open_rc = ::WaitForMultipleObjects(
      2, open_wait_handles, /*bWaitAll=*/FALSE, timeout_ms);
  if (open_rc != WAIT_OBJECT_0) {
    DWORD early_code = 0;
    const BOOL got_code =
        ::GetExitCodeProcess(child.process_handle(), &early_code);
    FAIL() << "Child did not finish CreateFileW (wait_rc=" << open_rc
           << ", exit_code="
           << (got_code != FALSE ? std::to_string(early_code) : "unknown")
           << ")";
  }

  auto st = std::make_shared<ChildTrackState>();
  st->cleanup_ev.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->close_ev.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(st->cleanup_ev.valid() && st->close_ev.valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  GateReleaseGuard gate_guard{gate};
  const DWORD child_pid = child.pid();
  if (park_set_eof) {
    InstallParkedSetEofHook(fs, gate, st, child_pid, target_key);
  } else {
    InstallParkedReadHook(fs, gate, st, child_pid, target_key);
  }
  fs->SetHook(FsOp::kCleanup, [st, child_pid, target_key](const OpContext &ctx,
                                                          NTSTATUS *) {
    const ULONG64 tracked = st->child_ctx.load(std::memory_order_acquire);
    if (tracked != 0 && ctx.file_info != nullptr &&
        ctx.file_info->ProcessId == child_pid &&
        ctx.file_info->Context == tracked &&
        ctx.normalized_path == target_key) {
      const int order = st->seq.fetch_add(1, std::memory_order_acq_rel) + 1;
      int expected = 0;
      st->cleanup_seq.compare_exchange_strong(expected, order,
                                              std::memory_order_acq_rel);
      st->cleanup_count.fetch_add(1, std::memory_order_acq_rel);
      ::SetEvent(st->cleanup_ev.get());
    }
    return false;
  });
  // ControllableFs stores the per-node ID (not a per-handle ID) in Context,
  // shared by all opens of this file. Omit ProcessId because IRP_MJ_CLOSE can
  // arrive asynchronously off the child thread; exact close_count == 1 relies
  // on pin_h and excl_h closing only after fs->ClearHooks() and no unrelated
  // background handle closing target_key after closing becomes true.
  fs->SetHook(FsOp::kClose, [st, target_key](const OpContext &ctx, NTSTATUS *) {
    const ULONG64 tracked = st->child_ctx.load(std::memory_order_acquire);
    if (tracked != 0 && st->closing.load(std::memory_order_acquire) &&
        ctx.file_info != nullptr && ctx.file_info->Context == tracked &&
        ctx.normalized_path == target_key) {
      const int order = st->seq.fetch_add(1, std::memory_order_acq_rel) + 1;
      int expected = 0;
      st->close_seq.compare_exchange_strong(expected, order,
                                            std::memory_order_acq_rel);
      st->close_count.fetch_add(1, std::memory_order_acq_rel);
      ::SetEvent(st->close_ev.get());
    }
    return false;
  });

  ASSERT_NE(::SetEvent(start_event.get()), FALSE);
  if (!gate->WaitForEntries(1, timeout_ms)) {
    DWORD early_code = 0;
    const BOOL got_code =
        ::GetExitCodeProcess(child.process_handle(), &early_code);
    FAIL() << (park_set_eof ? "Child SetEndOfFile" : "Child read")
           << " did not reach gate (exit_code="
           << (got_code != FALSE ? std::to_string(early_code) : "unknown")
           << ")";
  }
  st->closing.store(true, std::memory_order_release);

  DWORD exit_code = terminate_process ? 0u : 1u;
  BOOL got_exit_code = TRUE;
  bool exited = false;
  if (terminate_process) {
    exited = child.Terminate(1u, timeout_ms);
    got_exit_code = ::GetExitCodeProcess(child.process_handle(), &exit_code);
  } else {
    ASSERT_NE(::SetEvent(kill_event.get()), FALSE);
    exited = child.Wait(timeout_ms, &exit_code);
  }
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);

  const HANDLE done_events[2] = {st->cleanup_ev.get(), st->close_ev.get()};
  const DWORD teardown_wait =
      ::WaitForMultipleObjects(2, done_events, /*bWaitAll=*/TRUE, timeout_ms);
  fs->ClearHooks();

  ASSERT_TRUE(exited)
      << (terminate_process
              ? "Child process did not exit after TerminateProcess"
              : "Child blocked waiting for terminated thread while callback "
                "parked");
  EXPECT_NE(got_exit_code, FALSE);
  EXPECT_EQ(exit_code, terminate_process ? 1u : 0u);
  EXPECT_EQ(st->flag_mismatch.load(std::memory_order_acquire), 0);
  EXPECT_EQ(teardown_wait, WAIT_OBJECT_0)
      << "Timed out waiting for Cleanup/CloseFile (cleanup="
      << st->cleanup_count.load(std::memory_order_acquire)
      << ", close=" << st->close_count.load(std::memory_order_acquire) << ")";
  EXPECT_EQ(st->cleanup_count.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->close_count.load(std::memory_order_acquire), 1);
  const int c_seq = st->cleanup_seq.load(std::memory_order_acquire);
  const int x_seq = st->close_seq.load(std::memory_order_acquire);
  EXPECT_GT(c_seq, 0);
  EXPECT_GT(x_seq, 0);
  EXPECT_LT(c_seq, x_seq);

  fstest::core::UniqueHandle excl_h(
      ::CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    /*dwShareMode=*/0, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_TRUE(excl_h.valid())
      << "Share access was not released after child exit: "
      << fstest::core::FormatWin32Error(::GetLastError());
  excl_h.reset();
  pin_h.reset();
  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(mount, post_probe_name));
}

TEST(CancelSuite, TerminateThreadAndAbruptProcessExitWithParkedCallbacks) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\proc_cancel_1.bin", std::vector<uint8_t>(kBlockSize, 0x77u));
  fs->SeedFile(L"\\proc_cancel_2.bin", std::vector<uint8_t>(kBlockSize, 0x77u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(RunParkedChildTerminationCase(
      "TerminateThread", fs, mount, L"proc_cancel_1.bin",
      L"post_terminate_thread.txt",
      ParkedChildTerminationMode::kReadTerminateThread, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunParkedChildTerminationCase(
      "TerminateProcess", fs, mount, L"proc_cancel_2.bin",
      L"post_terminate_process.txt",
      ParkedChildTerminationMode::kReadTerminateProcess, timeout_ms));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Exercises the STATUS_THREAD_IS_TERMINATING wakeup (Irp->Cancel initially 0)
// on a synchronous SetEndOfFile with IrpTimeout set above the child wait so
// exit cannot be masked by the default 15 s IRP timeout.
TEST(CancelSuite, TerminateThreadWithParkedSetEndOfFile) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD kill_wait_ms =
      std::min(std::max(timeout_ms, DWORD{15000}), DWORD{60000});
  MountConfig cfg;
  cfg.timeout_ms =
      std::min(ClampGateSafetyTimeoutMs(kill_wait_ms), DWORD{300000});

  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\proc_cancel_eof.bin",
               std::vector<uint8_t>(kBlockSize, 0x77u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(RunParkedChildTerminationCase(
      "TerminateThread(SetEndOfFile)", fs, mount, L"proc_cancel_eof.bin",
      L"post_terminate_thread_eof.txt",
      ParkedChildTerminationMode::kSetEndOfFileTerminateThread, kill_wait_ms));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, OpenRequiringOplockReturnsCannotBreakOplock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock.bin", std::vector<uint8_t>(kBlockSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring nt_path =
      fstest::core::VerbatimToNtPath(mount.Path(L"oplock.bin"));
  auto h1 = OpenNtObject(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
  ASSERT_TRUE(h1.ok()) << fstest::core::FormatNtStatus(h1.status);

  auto h2 = OpenNtObject(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      /*share_access=*/0,
      FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
  EXPECT_EQ(h2.status, fstest::nt::kStatusCannotBreakOplock)
      << fstest::core::FormatNtStatus(h2.status);
  if (h2.ok()) {
    h2.value->reset();
  }
  // Claim h1's atomic oplock before issuing ReadFile; the NtCreateFile
  // FILE_OPEN_REQUIRING_OPLOCK contract only allows requesting the oplock or
  // closing the handle until the reservation is fulfilled.
  {
    AsyncRequestGuard oplock_guard;
    ASSERT_TRUE(
        StartPendingOplockRequest(h1.value->get(), kOplockRh, &oplock_guard));
    ASSERT_NO_FATAL_FAILURE(
        AssertHealthyDirectRead(h1.value->get(), 0x11u, timeout_ms));
    oplock_guard.CancelAndDrain();
  }
  h1.value->reset();

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_cannot_break.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunCancelCreateBlockedInOplockBreak(bool verify_share_access_unwind) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock.bin", std::vector<uint8_t>(kBlockSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring nt_path =
      fstest::core::VerbatimToNtPath(mount.Path(L"oplock.bin"));
  auto h1 = OpenNtObject(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
  ASSERT_TRUE(h1.ok()) << fstest::core::FormatNtStatus(h1.status);

  struct NtOpenState {
    std::wstring target;
    fstest::core::UniqueHandle done;
    std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  };
  auto st = std::make_shared<NtOpenState>();
  st->target = nt_path;
  st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(st->done.valid());

  ScopedWorker opener(timeout_ms);
  ASSERT_TRUE(opener.Start([st] {
    auto res =
        OpenNtObject(st->target, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                     /*share_access=*/0,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    st->status.store(res.status, std::memory_order_release);
    ::SetEvent(st->done.get());
  }));
  EXPECT_EQ(::WaitForSingleObject(st->done.get(), neg_ms), WAIT_TIMEOUT);
  const auto cancel_res =
      CancelSyncUntilDone(opener.native_handle(), st->done.get(), timeout_ms);
  const bool joined =
      static_cast<bool>(cancel_res) ? opener.Join(timeout_ms) : false;
  if (!joined) {
    h1.value->reset();
  }
  const bool final_joined = joined || opener.Join(timeout_ms);
  ASSERT_TRUE(cancel_res);
  ASSERT_TRUE(final_joined);
  ASSERT_TRUE(joined) << "opener only unblocked after closing h1";
  EXPECT_EQ(st->status.load(std::memory_order_acquire), STATUS_CANCELLED);

  // Claim h1's atomic oplock before reading through it or opening pin_h so we
  // satisfy the NtCreateFile FILE_OPEN_REQUIRING_OPLOCK reservation contract.
  {
    AsyncRequestGuard oplock_guard;
    ASSERT_TRUE(
        StartPendingOplockRequest(h1.value->get(), kOplockRh, &oplock_guard));
    if (!verify_share_access_unwind) {
      ASSERT_NO_FATAL_FAILURE(
          AssertHealthyDirectRead(h1.value->get(), 0x11u, timeout_ms));
    }
    oplock_guard.CancelAndDrain();
  }
  if (verify_share_access_unwind) {
    // Open a metadata-only handle right before closing h1 so fcb->OpenCount
    // stays >= 1 and DokanCheckShareAccess validates fcb->ShareAccess on h3.
    auto pin_h =
        OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    if (!pin_h.ok()) {
      RecordFatalSetupFailure();
      FAIL() << "Failed to open metadata pin handle: "
             << fstest::core::FormatNtStatus(pin_h.status);
    }
    h1.value->reset();

    auto h3 =
        OpenNtObject(nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                     /*share_access=*/0,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(h3.status, STATUS_SUCCESS)
        << "Exclusive reopen after canceled oplock-blocked create failed: "
        << fstest::core::FormatNtStatus(h3.status);
    if (h3.ok()) {
      h3.value->reset();
    }
    pin_h.value->reset();
  } else {
    h1.value->reset();
  }

  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(
      mount, verify_share_access_unwind ? L"post_oplock_blocked_share.txt"
                                        : L"post_oplock_blocked_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// The pinned-FCB share-access unwind check is isolated in the test below.
TEST(CancelSuite, CancelSynchronousCreateBlockedInOplockBreak) {
  RunCancelCreateBlockedInOplockBreak(/*verify_share_access_unwind=*/false);
}

// Verifies canceling a synchronous create parked in FsRtlOplockBreakH (before
// share access is committed) leaves fcb->ShareAccess intact while a
// metadata-only handle keeps the FCB alive.
TEST(CancelSuite,
     CancelSynchronousCreateBlockedInOplockBreakPreservesShareAccess) {
  RunCancelCreateBlockedInOplockBreak(/*verify_share_access_unwind=*/true);
}

void AssertPinnedExclusiveReopenSucceeds(const std::wstring &nt_path,
                                         fstest::core::UniqueHandle *holder,
                                         fstest::core::UniqueHandle *second) {
  auto pin_h =
      OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  if (!pin_h.ok()) {
    RecordFatalSetupFailure();
    FAIL() << "Failed to open metadata pin handle: "
           << fstest::core::FormatNtStatus(pin_h.status);
  }
  if (second != nullptr) {
    second->reset();
  }
  holder->reset();

  auto excl_h =
      OpenNtObject(nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                   /*share_access=*/0,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_EQ(excl_h.status, STATUS_SUCCESS)
      << "Exclusive reopen while metadata handle pins FCB failed: "
      << fstest::core::FormatNtStatus(excl_h.status);
  if (excl_h.ok()) {
    excl_h.value->reset();
  }
  pin_h.value->reset();
}

void RunOplockBreakRetryShareAccessCase(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_name,
    bool fail_retried_create, DWORD timeout_ms) {
  const std::wstring path = mount.Path(rel_name);
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  // Declare opener before holder/break_guard so early-ASSERT unwind releases
  // the oplock before ~ScopedWorker() issues CancelSynchronousIo.
  ScopedWorker opener(timeout_ms);
  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

  auto failed_once = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  if (fail_retried_create) {
    const DWORD self_pid = ::GetCurrentProcessId();
    const std::wstring target_norm(normalized_name);
    fs->SetHook(FsOp::kCreate, [failed_once, self_pid, target_norm](
                                   const OpContext &ctx, NTSTATUS *status_out) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == target_norm &&
          failed_once->fetch_add(1, std::memory_order_acq_rel) == 0) {
        *status_out = STATUS_ACCESS_DENIED;
        return true;
      }
      return false;
    });
  }

  struct OpenerState {
    std::wstring target;
    fstest::core::UniqueHandle done;
    fstest::core::UniqueHandle handle;
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto opener_st = std::make_shared<OpenerState>();
  opener_st->target = path;
  opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(opener_st->done.valid());

  ASSERT_TRUE(opener.Start([opener_st] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(::CreateFileW(
        opener_st->target.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      opener_st->err.store(::GetLastError(), std::memory_order_release);
    } else {
      opener_st->handle = std::move(h);
      opener_st->err.store(ERROR_SUCCESS, std::memory_order_release);
    }
    ::SetEvent(opener_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertOplockBreakOutput(break_guard.req->buf.ptr, break_bytes));

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(holder.get(), timeout_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));

  ASSERT_EQ(::WaitForSingleObject(opener_st->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(opener.Join(timeout_ms));
  fs->ClearHooks();

  const DWORD err = opener_st->err.load(std::memory_order_acquire);
  if (fail_retried_create) {
    EXPECT_EQ(failed_once->load(std::memory_order_acquire), 1);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_ACCESS_DENIED))
        << fstest::core::FormatWin32Error(err);
    EXPECT_FALSE(opener_st->handle.valid());
  } else {
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(err);
    ASSERT_TRUE(opener_st->handle.valid());
  }

  ASSERT_NO_FATAL_FAILURE(AssertPinnedExclusiveReopenSucceeds(
      nt_path, &holder, &opener_st->handle));
}

// Verifies share access is committed only after FsRtlCheckOplock completes
// synchronously: an acknowledged RWH->RH break where the retried create
// succeeds (or fails in user mode) must neither double-count nor underflow
// fcb->ShareAccess while a metadata-only handle pins the FCB.
TEST(CancelSuite, RetriedCreateAfterOplockBreakPreservesShareAccess) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\share_ctrl.bin", std::vector<uint8_t>(kBlockSize, 0x21u));
  fs->SeedFile(L"\\share_retry_ok.bin",
               std::vector<uint8_t>(kBlockSize, 0x22u));
  fs->SeedFile(L"\\share_retry_fail.bin",
               std::vector<uint8_t>(kBlockSize, 0x23u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Control: no oplock held; two data handles open and close while pinned.
  {
    SCOPED_TRACE("no_oplock_control");
    const std::wstring path = mount.Path(L"share_ctrl.bin");
    const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
    fstest::core::UniqueHandle h1(
        ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueHandle h2(
        ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h2.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(
        AssertPinnedExclusiveReopenSucceeds(nt_path, &h1, &h2));
  }

  {
    SCOPED_TRACE("acknowledged_rwh_break_retry_succeeds");
    ASSERT_NO_FATAL_FAILURE(RunOplockBreakRetryShareAccessCase(
        fs, mount, L"share_retry_ok.bin", L"\\SHARE_RETRY_OK.BIN",
        /*fail_retried_create=*/false, timeout_ms));
  }

  {
    SCOPED_TRACE("acknowledged_rwh_break_retry_fails");
    ASSERT_NO_FATAL_FAILURE(RunOplockBreakRetryShareAccessCase(
        fs, mount, L"share_retry_fail.bin", L"\\SHARE_RETRY_FAIL.BIN",
        /*fail_retried_create=*/true, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_retry_share.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

class CreatePathRecorder {
 public:
  void Record(const std::wstring &path) {
    std::lock_guard<std::mutex> lock(mu_);
    paths_.push_back(path);
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mu_);
    paths_.clear();
  }

  std::vector<std::wstring> Snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return paths_;
  }

  static bool Contains(const std::vector<std::wstring> &paths,
                       const std::wstring &target) {
    return std::find(paths.begin(), paths.end(), target) != paths.end();
  }

 private:
  mutable std::mutex mu_;
  std::vector<std::wstring> paths_;
};

void AssertRhBreakOutput(const void *buf, DWORD bytes_out) {
  ASSERT_GE(bytes_out, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER out{};
  std::memcpy(&out, buf, sizeof(out));
  EXPECT_EQ(out.StructureVersion,
            static_cast<WORD>(REQUEST_OPLOCK_CURRENT_VERSION));
  EXPECT_GE(out.StructureLength,
            static_cast<WORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)));
  EXPECT_EQ(out.OriginalOplockLevel, kOplockRh);
  EXPECT_EQ(out.NewOplockLevel & OPLOCK_LEVEL_CACHE_HANDLE, 0u);
  EXPECT_NE(out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);
}

void RunRenamedFcbRetryCase(const std::shared_ptr<ControllableFs> &fs,
                            const ScopedMount &mount, const wchar_t *src_rel,
                            const wchar_t *dst_rel, const wchar_t *src_norm,
                            const wchar_t *dst_norm, ULONG disposition,
                            DWORD timeout_ms) {
  const std::wstring src_path = mount.Path(src_rel);
  const std::wstring dst_path = mount.Path(dst_rel);
  const std::wstring src_nt = fstest::core::VerbatimToNtPath(src_path);
  const std::wstring dst_nt = fstest::core::VerbatimToNtPath(dst_path);

  auto recorder = std::make_shared<CreatePathRecorder>();
  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [recorder, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
          recorder->Record(ctx.normalized_path);
        }
        return false;
      });

  // Declare opener before holder/break_guard so early-ASSERT unwind releases
  // the oplock before ~ScopedWorker() issues CancelSynchronousIo.
  ScopedWorker opener(timeout_ms);
  fstest::core::UniqueHandle holder(
      ::CreateFileW(src_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
                    kShareAll, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

  struct NtCreateOutcome {
    fstest::core::UniqueHandle done;
    fstest::core::UniqueHandle handle;
    std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
    std::atomic<ULONG_PTR> info{0u};
  };
  auto outcome = std::make_shared<NtCreateOutcome>();
  outcome->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                     /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(outcome->done.valid());

  ASSERT_TRUE(opener.Start([src_nt, disposition, outcome] {
    auto res = fstest::core::NtCreateFilePath(
        src_nt, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, disposition,
        fstest::nt::kFileNonDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert);
    outcome->status.store(res.status, std::memory_order_release);
    outcome->info.store(res.information, std::memory_order_release);
    if (res.value.has_value()) {
      outcome->handle = std::move(*res.value);
    }
    ::SetEvent(outcome->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertOplockBreakOutput(break_guard.req->buf.ptr, break_bytes));

  // Rename the parked FCB from src -> dst before acknowledging the break.
  auto rename_res = fstest::core::SetRenameInfo(holder.get(), dst_nt, nullptr,
                                                /*replace_if_exists=*/false);
  ASSERT_EQ(rename_res.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rename_res.status);

  // Clear recordings from H1's open and rename so only H2's retried create is
  // inspected.
  recorder->Clear();

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(holder.get(), timeout_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));

  ASSERT_EQ(::WaitForSingleObject(outcome->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(opener.Join(timeout_ms));
  fs->ClearHooks();

  const std::vector<std::wstring> seen = recorder->Snapshot();
  EXPECT_TRUE(CreatePathRecorder::Contains(seen, src_norm))
      << "Retried create did not dispatch requested path";
  EXPECT_FALSE(CreatePathRecorder::Contains(seen, dst_norm))
      << "Retried create misdirected to renamed FCB path";

  const NTSTATUS final_status = outcome->status.load(std::memory_order_acquire);
  if (disposition == fstest::nt::kFileOpen) {
    EXPECT_EQ(final_status, STATUS_OBJECT_NAME_NOT_FOUND)
        << fstest::core::FormatNtStatus(final_status);
    EXPECT_FALSE(outcome->handle.valid());
  } else {
    ASSERT_EQ(final_status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(final_status);
    EXPECT_EQ(outcome->info.load(std::memory_order_acquire),
              fstest::nt::kFileCreated);
    ASSERT_TRUE(outcome->handle.valid());
    const std::string fresh = "new-src-data";
    auto wr = fstest::core::WriteAllBytes(outcome->handle.get(), fresh.data(),
                                          fresh.size());
    ASSERT_TRUE(wr.ok()) << fstest::core::FormatWin32Error(wr.error);
    outcome->handle.reset();
    auto read_src = fstest::core::ReadFileContents(src_path);
    ASSERT_TRUE(read_src.ok())
        << fstest::core::FormatWin32Error(read_src.error);
    EXPECT_EQ(*read_src.value, fresh);
  }

  holder.reset();
  auto read_dst = fstest::core::ReadFileContents(dst_path);
  ASSERT_TRUE(read_dst.ok()) << fstest::core::FormatWin32Error(read_dst.error);
  EXPECT_EQ(*read_dst.value, "orig-data");
  if (disposition == fstest::nt::kFileOpen) {
    auto attr_src = fstest::core::QueryWin32Attributes(src_path);
    EXPECT_FALSE(attr_src.ok());
    EXPECT_EQ(attr_src.error, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
  }
}

void RunDisplacedByRenameRetryCase(const ScopedMount &mount, DWORD timeout_ms) {
  const std::wstring target_path = mount.Path(L"disp_target.bin");
  const std::wstring src_path = mount.Path(L"disp_src.bin");
  const std::wstring target_nt = fstest::core::VerbatimToNtPath(target_path);
  const std::wstring src_nt = fstest::core::VerbatimToNtPath(src_path);

  ScopedWorker opener(timeout_ms);
  fstest::core::UniqueHandle holder(::CreateFileW(
      target_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  // Use RW (not RWH) so opener parks on an un-acknowledged RW -> R break while
  // the synchronous POSIX rename below proceeds without waiting on a target
  // handle-level oplock break (matching NTFS).
  AsyncRequestGuard break_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRw, &break_guard));

  struct OpenerState {
    fstest::core::UniqueHandle done;
    fstest::core::UniqueHandle handle;
    std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  };
  auto opener_st = std::make_shared<OpenerState>();
  opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(opener_st->done.valid());

  ASSERT_TRUE(opener.Start([target_nt, opener_st] {
    auto res = fstest::core::NtCreateFilePath(
        target_nt, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, fstest::nt::kFileOpen,
        fstest::nt::kFileNonDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert);
    opener_st->status.store(res.status, std::memory_order_release);
    if (res.value.has_value()) {
      opener_st->handle = std::move(*res.value);
    }
    ::SetEvent(opener_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(AssertOplockBreakOutput(break_guard.req->buf.ptr,
                                                  break_bytes, kOplockRw,
                                                  OPLOCK_LEVEL_CACHE_READ));

  // Displace holder's FCB from Vcb->FcbTable via POSIX rename while keeping
  // its stored FileName equal to \disp_target.bin.
  {
    auto repl_h = fstest::core::NtCreateFilePath(
        src_nt, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileOpen,
        fstest::nt::kFileNonDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert);
    ASSERT_EQ(repl_h.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(repl_h.status);
    ASSERT_TRUE(repl_h.value.has_value());
    const ULONG posix_replace = fstest::nt::kFileRenameReplaceIfExists |
                                fstest::nt::kFileRenamePosixSemantics;
    auto ren = fstest::core::SetRenameInfoEx(repl_h.value->get(), target_nt,
                                             nullptr, posix_replace);
    ASSERT_EQ(ren.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ren.status);
  }

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(holder.get(), timeout_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));

  ASSERT_EQ(::WaitForSingleObject(opener_st->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(opener.Join(timeout_ms));

  ASSERT_EQ(opener_st->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             opener_st->status.load(std::memory_order_acquire));
  ASSERT_TRUE(opener_st->handle.valid());

  auto body = fstest::core::ReadAllBytes(opener_st->handle.get());
  ASSERT_TRUE(body.ok()) << fstest::core::FormatWin32Error(body.error);
  EXPECT_EQ(*body.value, "replacement");

  // Close the displaced holder so only opener_st->handle holds the replacement
  // node, then verify an exclusive open conflicts on the shared live FCB.
  holder.reset();
  auto excl = fstest::core::NtCreateFilePath(
      target_nt, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, /*share_access=*/0, fstest::nt::kFileOpen,
      fstest::nt::kFileNonDirectoryFile |
          fstest::nt::kFileSynchronousIoNonalert);
  EXPECT_EQ(excl.status, STATUS_SHARING_VIOLATION)
      << "Retried open stayed on displaced FCB instead of live table FCB: "
      << fstest::core::FormatNtStatus(excl.status);
  if (excl.value.has_value()) {
    excl.value->reset();
  }
  opener_st->handle.reset();
}

// Verifies that an oplock-retried create whose parked FCB was renamed or
// displaced from Vcb->FcbTable unwinds to a fresh DokanGetFCB lookup for the
// originally requested path instead of opening the renamed/stale FCB.
TEST(CancelSuite, RetriedCreateAfterRenamedFcbUsesRequestedPath) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  const std::string orig = "orig-data";
  const std::vector<uint8_t> orig_bytes(orig.begin(), orig.end());
  const std::string repl = "replacement";
  const std::vector<uint8_t> repl_bytes(repl.begin(), repl.end());
  fs->SeedFile(L"\\rename_open_a.bin", orig_bytes);
  fs->SeedFile(L"\\rename_openif_a.bin", orig_bytes);
  fs->SeedFile(L"\\disp_target.bin", orig_bytes);
  fs->SeedFile(L"\\disp_src.bin", repl_bytes);

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    SCOPED_TRACE("file_open_after_rename");
    ASSERT_NO_FATAL_FAILURE(RunRenamedFcbRetryCase(
        fs, mount, L"rename_open_a.bin", L"rename_open_b.bin",
        L"\\RENAME_OPEN_A.BIN", L"\\RENAME_OPEN_B.BIN", fstest::nt::kFileOpen,
        timeout_ms));
  }

  {
    SCOPED_TRACE("file_open_if_after_rename");
    ASSERT_NO_FATAL_FAILURE(RunRenamedFcbRetryCase(
        fs, mount, L"rename_openif_a.bin", L"rename_openif_b.bin",
        L"\\RENAME_OPENIF_A.BIN", L"\\RENAME_OPENIF_B.BIN",
        fstest::nt::kFileOpenIf, timeout_ms));
  }

  {
    SCOPED_TRACE("displaced_by_posix_rename");
    ASSERT_NO_FATAL_FAILURE(RunDisplacedByRenameRetryCase(mount, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_retry_rename.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunDeleteDuringOplockBreakCase(const ScopedMount &mount,
                                    const wchar_t *rel_name, bool is_dir,
                                    DWORD timeout_ms) {
  const std::wstring path = mount.Path(rel_name);
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  ScopedWorker opener(timeout_ms);
  const DWORD holder_access =
      is_dir ? (FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES)
             : (GENERIC_READ | DELETE);
  const DWORD holder_flags =
      FILE_FLAG_OVERLAPPED |
      (is_dir ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL);
  fstest::core::UniqueHandle holder(
      ::CreateFileW(path.c_str(), holder_access, kShareAll, nullptr,
                    OPEN_EXISTING, holder_flags, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRh, &break_guard));

  struct OpenerState {
    fstest::core::UniqueHandle done;
    fstest::core::UniqueHandle handle;
    std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
    std::atomic<ULONG_PTR> info{0u};
  };
  auto opener_st = std::make_shared<OpenerState>();
  opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(opener_st->done.valid());

  // ShareAccess=0 conflicts with holder and parks on FsRtlOplockBreakH.
  ASSERT_TRUE(opener.Start([nt_path, opener_st] {
    auto res = fstest::core::NtCreateFilePath(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, /*share_access=*/0, fstest::nt::kFileOpenIf,
        fstest::nt::kFileNonDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert);
    opener_st->status.store(res.status, std::memory_order_release);
    opener_st->info.store(res.information, std::memory_order_release);
    if (res.value.has_value()) {
      opener_st->handle = std::move(*res.value);
    }
    ::SetEvent(opener_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertRhBreakOutput(break_guard.req->buf.ptr, break_bytes));

  // Mark for deletion and close holder so Cleanup(DeletePending=TRUE) deletes
  // the original object and wakes the parked create.
  auto disp = fstest::core::SetDisposition(holder.get(), /*delete_file=*/true);
  ASSERT_EQ(disp.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(disp.status);
  holder.reset();

  ASSERT_EQ(::WaitForSingleObject(opener_st->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(opener.Join(timeout_ms));

  ASSERT_EQ(opener_st->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             opener_st->status.load(std::memory_order_acquire));
  EXPECT_EQ(opener_st->info.load(std::memory_order_acquire),
            fstest::nt::kFileCreated);
  ASSERT_TRUE(opener_st->handle.valid());

  const std::string fresh = is_dir ? "file-after-dir" : "recreated-after-del";
  auto wr = fstest::core::WriteAllBytes(opener_st->handle.get(), fresh.data(),
                                        fresh.size());
  ASSERT_TRUE(wr.ok()) << fstest::core::FormatWin32Error(wr.error);
  opener_st->handle.reset();

  // The recreated file must survive close without stale
  // DOKAN_FCB_STATE_DELETE_PENDING or DOKAN_FILE_DIRECTORY flags.
  auto attrs = fstest::core::QueryWin32Attributes(path);
  ASSERT_TRUE(attrs.ok())
      << "Recreated file missing after close (stale delete-pending FCB): "
      << fstest::core::FormatWin32Error(attrs.error);
  EXPECT_EQ(*attrs.value & FILE_ATTRIBUTE_DIRECTORY, 0u);
  auto body = fstest::core::ReadFileContents(path);
  ASSERT_TRUE(body.ok()) << fstest::core::FormatWin32Error(body.error);
  EXPECT_EQ(*body.value, fresh);
}

// Verifies that deleting a file or directory while a create is parked on
// FsRtlOplockBreakH marks the old FCB Unlinked so the retried create gets a
// fresh FCB without stale DOKAN_FCB_STATE_DELETE_PENDING or
// DOKAN_FILE_DIRECTORY flags.
TEST(CancelSuite,
     RetriedCreateAfterDeleteDuringOplockBreakPreservesRecreatedFile) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  const std::string old_data = "old-data";
  fs->SeedFile(L"\\del_retry_file.bin",
               std::vector<uint8_t>(old_data.begin(), old_data.end()));
  fs->SeedDirectory(L"\\del_retry_dir_to_file");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    SCOPED_TRACE("file_deleted_then_recreated");
    ASSERT_NO_FATAL_FAILURE(RunDeleteDuringOplockBreakCase(
        mount, L"del_retry_file.bin", /*is_dir=*/false, timeout_ms));
  }

  {
    SCOPED_TRACE("directory_deleted_then_file_recreated");
    ASSERT_NO_FATAL_FAILURE(RunDeleteDuringOplockBreakCase(
        mount, L"del_retry_dir_to_file", /*is_dir=*/true, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_retry_delete.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunTargetDirRetryMoveCase(const std::shared_ptr<ControllableFs> &fs,
                               const ScopedMount &mount,
                               const std::wstring &holder_dir_path,
                               const wchar_t *src_rel, const wchar_t *dst_rel,
                               const wchar_t *expected_probe_norm,
                               const wchar_t *expected_parent_norm,
                               const wchar_t *forbidden_norm,
                               DWORD timeout_ms) {
  const std::wstring src_path = mount.Path(src_rel);
  const std::wstring dst_path = mount.Path(dst_rel);

  auto recorder = std::make_shared<CreatePathRecorder>();
  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [recorder, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
          recorder->Record(ctx.normalized_path);
        }
        return false;
      });

  ScopedWorker mover(timeout_ms);
  // Hold FILE_SHARE_READ (omitting FILE_SHARE_WRITE) with an RH directory
  // oplock so IopOpenLinkOrRenameTarget's SL_OPEN_TARGET_DIRECTORY open
  // (DesiredAccess=FILE_WRITE_DATA) hits STATUS_SHARING_VIOLATION and parks in
  // FsRtlOplockBreakH.
  fstest::core::UniqueHandle holder(::CreateFileW(
      holder_dir_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRh, &break_guard));

  struct MoveState {
    fstest::core::UniqueHandle done;
    std::atomic<BOOL> ok{FALSE};
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto move_st = std::make_shared<MoveState>();
  move_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                     /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(move_st->done.valid());

  ASSERT_TRUE(mover.Start([src_path, dst_path, move_st] {
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::MoveFileExW(src_path.c_str(), dst_path.c_str(), 0);
    move_st->ok.store(ok, std::memory_order_release);
    move_st->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                       std::memory_order_release);
    ::SetEvent(move_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertRhBreakOutput(break_guard.req->buf.ptr, break_bytes));

  // Clear recordings from source open so only the retried
  // SL_OPEN_TARGET_DIRECTORY probe + parent open are captured.
  recorder->Clear();
  holder.reset();

  ASSERT_EQ(::WaitForSingleObject(move_st->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(mover.Join(timeout_ms));
  fs->ClearHooks();

  EXPECT_NE(move_st->ok.load(std::memory_order_acquire), FALSE)
      << "MoveFileExW failed after SL_OPEN_TARGET_DIRECTORY retry: "
      << fstest::core::FormatWin32Error(
             move_st->err.load(std::memory_order_acquire));

  const std::vector<std::wstring> seen = recorder->Snapshot();
  EXPECT_TRUE(CreatePathRecorder::Contains(seen, expected_probe_norm))
      << "Retried SL_OPEN_TARGET_DIRECTORY did not forward full target path";
  EXPECT_TRUE(CreatePathRecorder::Contains(seen, expected_parent_norm))
      << "Retried SL_OPEN_TARGET_DIRECTORY did not open target parent dir";
  if (forbidden_norm != nullptr) {
    EXPECT_FALSE(CreatePathRecorder::Contains(seen, forbidden_norm))
        << "Retried SL_OPEN_TARGET_DIRECTORY double-stripped parent directory";
  }

  auto body = fstest::core::ReadFileContents(dst_path);
  ASSERT_TRUE(body.ok()) << fstest::core::FormatWin32Error(body.error);
  EXPECT_EQ(*body.value, "target-dir-payload");
  auto src_attr = fstest::core::QueryWin32Attributes(src_path);
  EXPECT_FALSE(src_attr.ok());
  EXPECT_EQ(src_attr.error, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
}

void RunTargetDirRenamedParentRetryCase(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    DWORD timeout_ms) {
  const std::wstring dir_path = mount.Path(L"tdir_rename_old");
  const std::wstring new_dir_path = mount.Path(L"tdir_rename_new");
  const std::wstring new_dir_nt = fstest::core::VerbatimToNtPath(new_dir_path);
  const std::wstring src_path = mount.Path(L"tdir_rename_src.bin");
  const std::wstring dst_path = mount.Path(L"tdir_rename_old\\moved.bin");

  auto recorder = std::make_shared<CreatePathRecorder>();
  auto move_calls = std::make_shared<std::atomic<int>>(0);
  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [recorder, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
          recorder->Record(ctx.normalized_path);
        }
        return false;
      });
  fs->SetHook(FsOp::kMoveFile, [move_calls, self_pid](const OpContext &ctx,
                                                      NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      move_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  ScopedWorker mover(timeout_ms);
  fstest::core::UniqueHandle holder(::CreateFileW(
      dir_path.c_str(), FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRh, &break_guard));

  struct MoveState {
    fstest::core::UniqueHandle done;
    std::atomic<BOOL> ok{FALSE};
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto move_st = std::make_shared<MoveState>();
  move_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                     /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(move_st->done.valid());

  ASSERT_TRUE(mover.Start([src_path, dst_path, move_st] {
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::MoveFileExW(src_path.c_str(), dst_path.c_str(), 0);
    move_st->ok.store(ok, std::memory_order_release);
    move_st->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                       std::memory_order_release);
    ::SetEvent(move_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertRhBreakOutput(break_guard.req->buf.ptr, break_bytes));

  // Rename the parked parent directory before closing holder.
  auto ren = fstest::core::SetRenameInfo(holder.get(), new_dir_nt, nullptr,
                                         /*replace_if_exists=*/false);
  ASSERT_EQ(ren.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ren.status);

  // Clear setup callbacks so only the retried SL_OPEN_TARGET_DIRECTORY
  // callbacks are observed.
  recorder->Clear();
  move_calls->store(0, std::memory_order_release);
  holder.reset();

  ASSERT_EQ(::WaitForSingleObject(move_st->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(mover.Join(timeout_ms));
  fs->ClearHooks();

  EXPECT_EQ(move_st->ok.load(std::memory_order_acquire), FALSE);
  EXPECT_EQ(move_st->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_PATH_NOT_FOUND))
      << fstest::core::FormatWin32Error(
             move_st->err.load(std::memory_order_acquire));
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0)
      << "Retried SL_OPEN_TARGET_DIRECTORY must fail before MoveFile dispatch";

  const std::vector<std::wstring> seen = recorder->Snapshot();
  EXPECT_TRUE(
      CreatePathRecorder::Contains(seen, L"\\TDIR_RENAME_OLD\\MOVED.BIN"))
      << "Retried SL_OPEN_TARGET_DIRECTORY did not probe original full target";
  EXPECT_TRUE(CreatePathRecorder::Contains(seen, L"\\TDIR_RENAME_OLD"))
      << "Retried SL_OPEN_TARGET_DIRECTORY did not attempt original parent dir";
  EXPECT_FALSE(CreatePathRecorder::Contains(seen, L"\\TDIR_RENAME_NEW"))
      << "Retried SL_OPEN_TARGET_DIRECTORY leaked renamed FCB path";
  EXPECT_FALSE(CreatePathRecorder::Contains(seen, L"\\"))
      << "Retried SL_OPEN_TARGET_DIRECTORY double-stripped renamed parent to "
         "root";

  auto src_body = fstest::core::ReadFileContents(src_path);
  ASSERT_TRUE(src_body.ok()) << fstest::core::FormatWin32Error(src_body.error);
  EXPECT_EQ(*src_body.value, "target-dir-payload");
  auto wrong_dst = fstest::core::QueryWin32Attributes(
      mount.Path(L"tdir_rename_new\\moved.bin"));
  EXPECT_FALSE(wrong_dst.ok());
}

// Independently verifies stale parent-FCB unwind on SL_OPEN_TARGET_DIRECTORY
// retry: while parked on \tdir_recreate_old, the directory is renamed away,
// recreated at the original name, and opened with ShareMode=0. Reusing the
// stale renamed FCB would bypass the new FCB's share conflict and succeed.
void RunTargetDirRecreatedParentShareConflictCase(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    DWORD timeout_ms) {
  const std::wstring dir_path = mount.Path(L"tdir_recreate_old");
  const std::wstring new_dir_path = mount.Path(L"tdir_recreate_new");
  const std::wstring new_dir_nt = fstest::core::VerbatimToNtPath(new_dir_path);
  const std::wstring src_path = mount.Path(L"tdir_recreate_src.bin");
  const std::wstring dst_path = mount.Path(L"tdir_recreate_old\\moved.bin");

  auto move_calls = std::make_shared<std::atomic<int>>(0);
  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kMoveFile, [move_calls, self_pid](const OpContext &ctx,
                                                      NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      move_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  ScopedWorker mover(timeout_ms);
  fstest::core::UniqueHandle holder(::CreateFileW(
      dir_path.c_str(), FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRh, &break_guard));

  struct MoveState {
    fstest::core::UniqueHandle done;
    std::atomic<BOOL> ok{FALSE};
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto move_st = std::make_shared<MoveState>();
  move_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                     /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(move_st->done.valid());

  ASSERT_TRUE(mover.Start([src_path, dst_path, move_st] {
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::MoveFileExW(src_path.c_str(), dst_path.c_str(), 0);
    move_st->ok.store(ok, std::memory_order_release);
    move_st->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                       std::memory_order_release);
    ::SetEvent(move_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertRhBreakOutput(break_guard.req->buf.ptr, break_bytes));

  // Rename parked parent away, recreate the original directory path, and hold
  // an exclusive share-denying handle on the recreated directory before
  // releasing the oplock break.
  auto ren = fstest::core::SetRenameInfo(holder.get(), new_dir_nt, nullptr,
                                         /*replace_if_exists=*/false);
  ASSERT_EQ(ren.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ren.status);
  ASSERT_NE(::CreateDirectoryW(dir_path.c_str(), nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle blocker(
      ::CreateFileW(dir_path.c_str(), FILE_LIST_DIRECTORY | FILE_ADD_FILE,
                    /*dwShareMode=*/0, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(blocker.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  move_calls->store(0, std::memory_order_release);
  holder.reset();

  ASSERT_EQ(::WaitForSingleObject(move_st->done.get(), timeout_ms),
            WAIT_OBJECT_0);
  ASSERT_TRUE(mover.Join(timeout_ms));
  blocker.reset();
  fs->ClearHooks();

  EXPECT_EQ(move_st->ok.load(std::memory_order_acquire), FALSE);
  EXPECT_EQ(move_st->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SHARING_VIOLATION))
      << fstest::core::FormatWin32Error(
             move_st->err.load(std::memory_order_acquire));
  EXPECT_EQ(move_calls->load(std::memory_order_acquire), 0)
      << "Retried SL_OPEN_TARGET_DIRECTORY bypassed recreated parent FCB share "
         "check";

  auto src_body = fstest::core::ReadFileContents(src_path);
  ASSERT_TRUE(src_body.ok()) << fstest::core::FormatWin32Error(src_body.error);
  EXPECT_EQ(*src_body.value, "target-dir-payload");
  EXPECT_FALSE(fstest::core::QueryWin32Attributes(dst_path).ok());
  EXPECT_FALSE(fstest::core::QueryWin32Attributes(
                   mount.Path(L"tdir_recreate_new\\moved.bin"))
                   .ok());
}

// Verifies that SL_OPEN_TARGET_DIRECTORY opens retried after a parent-directory
// oplock break preserve the full target path (preventing double-stripping of
// \dir\target to \ and root-child \target failures), and unwind cleanly if the
// parked parent directory FCB was renamed while parked.
TEST(CancelSuite, RetriedOpenTargetDirectoryPreservesFullTargetPath) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  const std::string payload = "target-dir-payload";
  const std::vector<uint8_t> payload_bytes(payload.begin(), payload.end());
  fs->SeedDirectory(L"\\tdir");
  fs->SeedFile(L"\\tdir_src.bin", payload_bytes);
  fs->SeedFile(L"\\root_src.bin", payload_bytes);
  fs->SeedDirectory(L"\\tdir_rename_old");
  fs->SeedFile(L"\\tdir_rename_src.bin", payload_bytes);
  fs->SeedDirectory(L"\\tdir_recreate_old");
  fs->SeedFile(L"\\tdir_recreate_src.bin", payload_bytes);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    SCOPED_TRACE("subdir_target_retry");
    ASSERT_NO_FATAL_FAILURE(RunTargetDirRetryMoveCase(
        fs, mount, mount.Path(L"tdir"), L"tdir_src.bin", L"tdir\\target.bin",
        L"\\TDIR\\TARGET.BIN", L"\\TDIR", L"\\", timeout_ms));
  }

  {
    SCOPED_TRACE("root_child_target_retry");
    ASSERT_NO_FATAL_FAILURE(RunTargetDirRetryMoveCase(
        fs, mount, mount.mount_point(), L"root_src.bin", L"root_target.bin",
        L"\\ROOT_TARGET.BIN", L"\\", /*forbidden_norm=*/nullptr, timeout_ms));
  }

  {
    SCOPED_TRACE("renamed_parent_dir_target_retry");
    ASSERT_NO_FATAL_FAILURE(
        RunTargetDirRenamedParentRetryCase(fs, mount, timeout_ms));
  }

  {
    SCOPED_TRACE("recreated_parent_dir_share_conflict_retry");
    ASSERT_NO_FATAL_FAILURE(
        RunTargetDirRecreatedParentShareConflictCase(fs, mount, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_retry_target_dir.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, CancelSynchronousCreateRacesOplockBreakAck) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock.bin", std::vector<uint8_t>(kBlockSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"oplock.bin");
  const int race_iters = std::min(GetTestConfig().iterations, 25);
  int opened_count = 0;
  int cancelled_count = 0;
  for (int i = 0; i < race_iters; ++i) {
    SCOPED_TRACE("iter=" + std::to_string(i));
    // Declare opener before holder/break_guard so early-ASSERT unwind releases
    // the oplock before ~ScopedWorker() issues CancelSynchronousIo.
    ScopedWorker opener(timeout_ms);
    fstest::core::UniqueHandle holder(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid());

    AsyncRequestGuard break_guard;
    ASSERT_TRUE(
        StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

    struct OpenerState {
      std::wstring target;
      fstest::core::UniqueHandle done;
      fstest::core::UniqueHandle handle;
      std::atomic<DWORD> err{ERROR_SUCCESS};
    };
    auto opener_st = std::make_shared<OpenerState>();
    opener_st->target = path;
    opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                         /*bInitialState=*/FALSE, nullptr));
    ASSERT_TRUE(opener_st->done.valid());

    ASSERT_TRUE(opener.Start([opener_st] {
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle h(::CreateFileW(
          opener_st->target.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        opener_st->err.store(::GetLastError(), std::memory_order_release);
      } else {
        opener_st->handle = std::move(h);
        opener_st->err.store(ERROR_SUCCESS, std::memory_order_release);
      }
      ::SetEvent(opener_st->done.get());
    }));

    DWORD break_err = ERROR_SUCCESS;
    DWORD break_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                    timeout_ms, &break_err, &break_bytes));
    ASSERT_EQ(break_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(break_err);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockBreakOutput(break_guard.req->buf.ptr, break_bytes));

    auto gate_barrier = std::make_shared<SyncBarrier>(2);
    auto cancel_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
    const HANDLE opener_thread = opener.native_handle();
    ScopedWorker canceler(timeout_ms);
    BarrierAbortGuard abort_guard{gate_barrier};
    ASSERT_TRUE(canceler.Start([gate_barrier, opener_thread, cancel_err] {
      if (gate_barrier->ArriveAndWait()) {
        ::SetLastError(ERROR_SUCCESS);
        if (::CancelSynchronousIo(opener_thread) == FALSE) {
          const DWORD err = ::GetLastError();
          if (err != ERROR_NOT_FOUND) {
            cancel_err->store((err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE,
                              std::memory_order_release);
          }
        }
      }
    }));
    ASSERT_TRUE(gate_barrier->ArriveAndWait());
    bool ack_out_untouched = false;
    const FsctlOutcome ack =
        AckOplockToNone(holder.get(), timeout_ms, &ack_out_untouched);
    ASSERT_TRUE(canceler.Join(timeout_ms));
    EXPECT_EQ(cancel_err->load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(
               cancel_err->load(std::memory_order_acquire));
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockAckToNoneOutput(ack, ack_out_untouched));

    ASSERT_EQ(::WaitForSingleObject(opener_st->done.get(), timeout_ms),
              WAIT_OBJECT_0);
    ASSERT_TRUE(opener.Join(timeout_ms));
    const DWORD err = opener_st->err.load(std::memory_order_acquire);
    if (err == ERROR_SUCCESS) {
      ++opened_count;
      ASSERT_TRUE(opener_st->handle.valid());
      std::vector<uint8_t> buf(kBlockSize, 0u);
      DWORD read_bytes = 0;
      ::SetLastError(ERROR_SUCCESS);
      EXPECT_NE(::ReadFile(opener_st->handle.get(), buf.data(), kBlockSize,
                           &read_bytes, nullptr),
                FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      EXPECT_EQ(read_bytes, kBlockSize);
      EXPECT_TRUE(AllBytesEqual(buf.data(), kBlockSize, 0x11u));
      opener_st->handle.reset();
    } else {
      ++cancelled_count;
      EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
          << fstest::core::FormatWin32Error(err);
    }
  }
  EXPECT_EQ(opened_count + cancelled_count, race_iters);
  std::printf(
      "[CancelSynchronousCreateRacesOplockBreakAck] iters=%d opened=%d "
      "aborted=%d\n",
      race_iters, opened_count, cancelled_count);

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_race_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, RetriedCreateAfterOplockBreakTimesOut) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock.bin", std::vector<uint8_t>(kBlockSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"oplock.bin");
  // Declare opener before holder/break_guard so early-ASSERT unwind releases
  // the oplock before ~ScopedWorker() issues CancelSynchronousIo.
  ScopedWorker opener(wait_ms);
  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid());
  AsyncRequestGuard break_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

  auto retry_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(retry_gate->valid());
  fs->TrackGate(retry_gate);
  auto reset_ok = std::make_shared<std::atomic<int>>(0);
  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kCreate, [retry_gate, reset_ok, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\OPLOCK.BIN") {
      if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
        reset_ok->fetch_add(1, std::memory_order_acq_rel);
      }
      retry_gate->Enter();
    }
    return false;
  });

  struct RetryState {
    std::wstring target;
    fstest::core::UniqueHandle done;
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto retry_st = std::make_shared<RetryState>();
  retry_st->target = path;
  retry_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(retry_st->done.valid());
  GateReleaseGuard gate_guard{retry_gate};
  ASSERT_TRUE(opener.Start([retry_st] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(::CreateFileW(
        retry_st->target.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    retry_st->err.store(h.valid() ? ERROR_SUCCESS : ::GetLastError(),
                        std::memory_order_release);
    ::SetEvent(retry_st->done.get());
  }));

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(), wait_ms,
                                  &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(
      AssertOplockBreakOutput(break_guard.req->buf.ptr, break_bytes));
  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(holder.get(), wait_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));

  const bool entered = retry_gate->WaitForEntries(1, wait_ms);
  const DWORD done_wait =
      entered ? ::WaitForSingleObject(retry_st->done.get(), wait_ms)
              : WAIT_TIMEOUT;
  retry_gate->ReleaseAll();
  EXPECT_TRUE(retry_gate->WaitForDrain(wait_ms));
  EXPECT_EQ(retry_gate->SafetyTimeoutCount(), 0);
  fs->ClearHooks();
  holder.reset();
  ASSERT_TRUE(opener.Join(wait_ms));
  ASSERT_TRUE(entered)
      << "Retried ZwCreateFile never entered the gated Create callback";
  EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 1);
  ASSERT_EQ(done_wait, WAIT_OBJECT_0);
  const DWORD err = retry_st->err.load(std::memory_order_acquire);
  EXPECT_EQ(err, static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES))
      << fstest::core::FormatWin32Error(err);

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_retry_timeout.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, IrpTimeoutRacesLateUserModeCompletion) {
  // Deterministically delays the user-mode read/write completions until after
  // the kernel timeout sweep expires both IRPs, exercising late completion
  // handling on already-timed-out IRPs. The timeout sweep runs every
  // DOKAN_CHECK_INTERVAL (5000 ms). Allow generous headroom even if the user
  // passed a tighter --timeout-ms; when wait_ms is below the 300 s driver cap,
  // MakeLongIrpTimeoutConfig keeps the mount's base IRP timeout strictly above
  // wait_ms so expiration proves DokanResetTimeout(1) shortened the deadline.
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\timeout.bin", std::vector<uint8_t>(kBlockSize * 2, 0x66u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"timeout.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  {
    auto read_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
    auto write_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
    ASSERT_TRUE(read_gate->valid() && write_gate->valid());
    fs->TrackGate(read_gate);
    fs->TrackGate(write_gate);
    auto reset_ok = std::make_shared<std::atomic<int>>(0);
    auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kRead, [read_gate, reset_ok, flag_mismatch, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\TIMEOUT.BIN") {
        if (!HasExpectedDirectOverlappedFlags(ctx, /*offset=*/0, kBlockSize)) {
          flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
        }
        if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        read_gate->Enter();
      }
      return false;
    });
    fs->SetHook(FsOp::kWrite, [write_gate, reset_ok, flag_mismatch, self_pid](
                                  const OpContext &ctx, NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\TIMEOUT.BIN") {
        if (!HasExpectedDirectOverlappedFlags(ctx, kBlockSize, kBlockSize)) {
          flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
        }
        if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        write_gate->Enter();
      }
      return false;
    });

    // Issue both read and write together so both expire on the same 5 s sweep
    // (within DOKAN_MAIN_PULL_THREAD_COUNT_MIN == 2).
    AsyncRequestGuard rd{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    AsyncRequestGuard wr{
        h.get(), std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
    GateReleaseGuard rd_guard{read_gate};
    GateReleaseGuard wr_guard{write_gate};
    ASSERT_TRUE(rd.req->valid() && wr.req->valid());
    std::memset(rd.req->buf.ptr, 0xA5u, kBlockSize);
    std::memset(wr.req->buf.ptr, 0x66u, kBlockSize);

    ASSERT_TRUE(StartPendingRead(h.get(), rd.req.get(), kBlockSize));
    ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kBlockSize));
    ASSERT_TRUE(read_gate->WaitForEntries(1, wait_ms));
    ASSERT_TRUE(write_gate->WaitForEntries(1, wait_ms));
    EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 2);

    DWORD rd_err = ERROR_SUCCESS;
    DWORD wr_err = ERROR_SUCCESS;
    DWORD rd_bytes = kBlockSize;
    DWORD wr_bytes = kBlockSize;
    const auto rd_wait =
        WaitOverlappedError(h.get(), rd.req.get(), wait_ms, &rd_err, &rd_bytes);
    const auto wr_wait =
        WaitOverlappedError(h.get(), wr.req.get(), wait_ms, &wr_err, &wr_bytes);

    // Deliver the late user-mode completions only after both timed out.
    read_gate->ReleaseAll();
    write_gate->ReleaseAll();
    EXPECT_TRUE(read_gate->WaitForDrain(wait_ms));
    EXPECT_TRUE(write_gate->WaitForDrain(wait_ms));
    EXPECT_EQ(read_gate->SafetyTimeoutCount(), 0);
    EXPECT_EQ(write_gate->SafetyTimeoutCount(), 0);
    EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
    fs->ClearHooks();

    ASSERT_TRUE(rd_wait);
    ASSERT_TRUE(wr_wait);
    EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES))
        << fstest::core::FormatWin32Error(rd_err);
    EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES))
        << fstest::core::FormatWin32Error(wr_err);
    EXPECT_EQ(rd_bytes, 0u);
    EXPECT_EQ(rd.req->ov.InternalHigh, 0u);
    EXPECT_EQ(wr_bytes, 0u);
    EXPECT_EQ(wr.req->ov.InternalHigh, 0u);
    EXPECT_TRUE(AllBytesEqual(rd.req->buf.ptr, kBlockSize, 0xA5u));
  }

  // Keepalive remains active across DokanCreateFileSystem, so the mount must
  // stay running and subsequent I/O must succeed on both the handle and the
  // volume.
  EXPECT_NE(GetDokanApi().IsFileSystemRunning(mount.dokan_handle()), FALSE);
  ASSERT_NO_FATAL_FAILURE(AssertHealthyDirectRead(h.get(), 0x66u, wait_ms));
  h.reset();
  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(mount, L"post_timeout.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

TEST(CancelSuite, ResetTimeoutExtendsPendingIrpDeadline) {
  constexpr DWORD kExtendTimeoutMs = 45000u;
  // Exceeds the minimum 15 s base timeout plus two 5 s DOKAN_CHECK_INTERVAL
  // sweeps (covering one wake-from-sleep skipped sweep on a stalled guest) plus
  // 1 s margin so remaining pending proves DokanResetTimeout extended the
  // deadline while staying well below kExtendTimeoutMs.
  constexpr DWORD kHoldPastBaseMs = kMinIrpTimeoutMs + 11000u;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\extend.bin", std::vector<uint8_t>(kBlockSize, 0x66u));

  MountConfig cfg;
  cfg.timeout_ms = kMinIrpTimeoutMs;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"extend.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  {
    auto gate = CallbackGate::Create(
        ClampGateSafetyTimeoutMs(std::max(wait_ms, kHoldPastBaseMs)));
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    auto reset_ok = std::make_shared<std::atomic<int>>(0);
    auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kRead, [gate, reset_ok, flag_mismatch, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\EXTEND.BIN") {
        if (!HasExpectedDirectOverlappedFlags(ctx, /*offset=*/0, kBlockSize)) {
          flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
        }
        if (GetDokanApi().ResetTimeout(kExtendTimeoutMs, ctx.file_info) !=
            FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        gate->Enter();
      }
      return false;
    });

    AsyncRequestGuard rd{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    GateReleaseGuard gate_guard{gate};
    ASSERT_TRUE(rd.req->valid());
    ASSERT_TRUE(StartPendingRead(h.get(), rd.req.get(), kBlockSize));
    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
    EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 1);

    EXPECT_EQ(::WaitForSingleObject(rd.req->event.get(), kHoldPastBaseMs),
              WAIT_TIMEOUT);
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
    EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
    fs->ClearHooks();

    DWORD rd_err = ERROR_SUCCESS;
    DWORD rd_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(h.get(), rd.req.get(), wait_ms, &rd_err,
                                    &rd_bytes));
    EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(rd_err);
    EXPECT_EQ(rd_bytes, kBlockSize);
    EXPECT_TRUE(AllBytesEqual(rd.req->buf.ptr, kBlockSize, 0x66u));
  }

  h.reset();
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

struct CreateOrphanSpec {
  const char *label = "";
  ULONG64 tracked_ctx = 0;
  DWORD desired_access = 0;
  DWORD share_access = kShareAll;
  DWORD flags_and_attrs = 0;
  ACCESS_MASK required_access_mask = 0;
  ULONG required_create_options = 0;
  bool use_cancel = false;
  bool check_orphan = true;
  bool pin_fcb = false;
};

struct OrphanHookState {
  std::atomic<bool> parked_once{false};
  std::atomic<int> reset_ok{0};
  std::atomic<int> seq{0};
  std::atomic<int> cleanup_seq{0};
  std::atomic<int> close_seq{0};
  std::atomic<int> cleanup_count{0};
  std::atomic<bool> cleanup_delete_pending{false};
  std::atomic<bool> cleanup_is_dir{true};
  std::atomic<bool> close_is_dir{true};
  std::atomic<ULONG64> cleanup_dokan_ctx{UINT64_MAX};
  std::atomic<ULONG64> close_dokan_ctx{UINT64_MAX};
  std::atomic<ULONG> cleanup_pid{0};
  std::atomic<ULONG> close_pid{0};
  std::atomic<ULONG64> create_fcb_id{0};
  std::atomic<int> set_disp_count{0};
  std::atomic<int> close_count{0};
  std::mutex meta_mu;
  std::wstring cleanup_path;
  std::wstring close_path;
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO close_info{};
  fstest::core::UniqueHandle cleanup_ev;
  fstest::core::UniqueHandle close_ev;
};

void ExpectCleanFileInfoFields(const DOKAN_FILE_INFO &info,
                               ULONG64 expected_fcb_id, ULONG expected_flags) {
  EXPECT_EQ(info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(info.Flags, expected_flags);
  EXPECT_EQ(info.FcbId, expected_fcb_id);
  EXPECT_EQ(info.LockKey, 0u);
  EXPECT_EQ(info.CaseSensitive, FALSE);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.ReservedPtr, nullptr);
  EXPECT_NE(info.DokanOptions, nullptr);
}

void InstallCreateOrphanHooks(const CreateOrphanSpec &spec,
                              const std::shared_ptr<ControllableFs> &fs,
                              const std::shared_ptr<CallbackGate> &gate,
                              const std::shared_ptr<OrphanHookState> &hs) {
  const DWORD self_pid = ::GetCurrentProcessId();
  const ULONG64 tracked_ctx = spec.tracked_ctx;
  const ACCESS_MASK required_access_mask = spec.required_access_mask;
  const ULONG required_create_options = spec.required_create_options;
  const bool use_cancel = spec.use_cancel;
  // Filter by desired_access and create_options so PreCreate minifilter probes
  // do not steal the gate. If a minifilter reissues the matching create after
  // the timed-out/canceled IRP completes (observed with
  // FILE_FLAG_DELETE_ON_CLOSE under WdFilter on Windows 11), fail the reissue
  // instead of falling through to ControllableFs and opening/deleting the file.
  fs->SetHook(FsOp::kCreate, [gate, hs, self_pid, tracked_ctx,
                              required_access_mask, required_create_options,
                              use_cancel](const OpContext &ctx,
                                          NTSTATUS *status_out) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        ctx.normalized_path != L"\\ORPHAN_CREATE.BIN" ||
        (ctx.desired_access & required_access_mask) != required_access_mask ||
        (ctx.create_options & required_create_options) !=
            required_create_options) {
      return false;
    }
    if (!hs->parked_once.exchange(true, std::memory_order_acq_rel)) {
      hs->create_fcb_id.store(ctx.file_info->FcbId, std::memory_order_release);
      ctx.mutable_file_info->Context = tracked_ctx;
      if (!use_cancel &&
          GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
        hs->reset_ok.fetch_add(1, std::memory_order_acq_rel);
      }
      gate->Enter();
      *status_out = STATUS_SUCCESS;
      return true;
    }
    *status_out = STATUS_INSUFFICIENT_RESOURCES;
    return true;
  });
  fs->SetHook(FsOp::kCleanup, [tracked_ctx, hs](const OpContext &ctx,
                                                NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->Context == tracked_ctx &&
        ctx.normalized_path == L"\\ORPHAN_CREATE.BIN") {
      hs->cleanup_seq.store(hs->seq.fetch_add(1, std::memory_order_acq_rel) + 1,
                            std::memory_order_release);
      if (ctx.file_info->DeletePending != FALSE) {
        hs->cleanup_delete_pending.store(true, std::memory_order_release);
      }
      hs->cleanup_is_dir.store(ctx.file_info->IsDirectory != FALSE,
                               std::memory_order_release);
      hs->cleanup_dokan_ctx.store(ctx.file_info->DokanContext,
                                  std::memory_order_release);
      hs->cleanup_pid.store(ctx.file_info->ProcessId,
                            std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(hs->meta_mu);
        hs->cleanup_path = ctx.normalized_path;
        hs->cleanup_info = *ctx.file_info;
      }
      hs->cleanup_count.fetch_add(1, std::memory_order_acq_rel);
      ::SetEvent(hs->cleanup_ev.get());
    }
    return false;
  });
  fs->SetHook(FsOp::kClose, [tracked_ctx, hs](const OpContext &ctx,
                                              NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->Context == tracked_ctx &&
        ctx.normalized_path == L"\\ORPHAN_CREATE.BIN") {
      hs->close_seq.store(hs->seq.fetch_add(1, std::memory_order_acq_rel) + 1,
                          std::memory_order_release);
      hs->close_is_dir.store(ctx.file_info->IsDirectory != FALSE,
                             std::memory_order_release);
      hs->close_dokan_ctx.store(ctx.file_info->DokanContext,
                                std::memory_order_release);
      hs->close_pid.store(ctx.file_info->ProcessId, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(hs->meta_mu);
        hs->close_path = ctx.normalized_path;
        hs->close_info = *ctx.file_info;
      }
      hs->close_count.fetch_add(1, std::memory_order_acq_rel);
      ::SetEvent(hs->close_ev.get());
    }
    return false;
  });
  fs->SetHook(FsOp::kSetDisposition, [tracked_ctx, hs](const OpContext &ctx,
                                                       NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->Context == tracked_ctx) {
      hs->set_disp_count.fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });
}

void AssertOrphanCleanupAndClose(const std::shared_ptr<ControllableFs> &fs,
                                 const std::shared_ptr<OrphanHookState> &hs,
                                 DWORD orphan_wait_ms) {
  const HANDLE orphan_events[2] = {hs->cleanup_ev.get(), hs->close_ev.get()};
  const DWORD orphan_wait = ::WaitForMultipleObjects(
      2, orphan_events, /*bWaitAll=*/TRUE, orphan_wait_ms);
  fs->ClearHooks();

  EXPECT_EQ(orphan_wait, WAIT_OBJECT_0)
      << "Timed out waiting for synthetic orphan Cleanup/CloseFile (cleanup="
      << hs->cleanup_count.load(std::memory_order_acquire)
      << ", close=" << hs->close_count.load(std::memory_order_acquire) << ")";
  EXPECT_EQ(hs->cleanup_count.load(std::memory_order_acquire), 1);
  EXPECT_FALSE(hs->cleanup_delete_pending.load(std::memory_order_acquire));
  EXPECT_EQ(hs->close_count.load(std::memory_order_acquire), 1);
  const int c_seq = hs->cleanup_seq.load(std::memory_order_acquire);
  const int x_seq = hs->close_seq.load(std::memory_order_acquire);
  EXPECT_GT(c_seq, 0);
  EXPECT_GT(x_seq, 0);
  EXPECT_LT(c_seq, x_seq);
  EXPECT_FALSE(hs->cleanup_is_dir.load(std::memory_order_acquire));
  EXPECT_FALSE(hs->close_is_dir.load(std::memory_order_acquire));
  EXPECT_EQ(hs->cleanup_dokan_ctx.load(std::memory_order_acquire), 0u);
  EXPECT_EQ(hs->close_dokan_ctx.load(std::memory_order_acquire), 0u);
  const ULONG self_pid = ::GetCurrentProcessId();
  EXPECT_EQ(hs->cleanup_pid.load(std::memory_order_acquire), self_pid);
  EXPECT_EQ(hs->close_pid.load(std::memory_order_acquire), self_pid);
  EXPECT_EQ(hs->set_disp_count.load(std::memory_order_acquire), 0);
  const ULONG64 create_fcb_id =
      hs->create_fcb_id.load(std::memory_order_acquire);
  EXPECT_NE(create_fcb_id, 0u);
  std::lock_guard<std::mutex> lock(hs->meta_mu);
  EXPECT_EQ(hs->cleanup_path, L"\\ORPHAN_CREATE.BIN");
  EXPECT_EQ(hs->close_path, L"\\ORPHAN_CREATE.BIN");
  ExpectCleanFileInfoFields(hs->cleanup_info, create_fcb_id,
                            DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  ExpectCleanFileInfoFields(hs->close_info, create_fcb_id,
                            DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
}

void RunCreateOrphanSubcase(const CreateOrphanSpec &spec,
                            const std::shared_ptr<ControllableFs> &fs,
                            const ScopedMount &mount, DWORD orphan_wait_ms,
                            DWORD sweep_wait_ms) {
  SCOPED_TRACE(spec.label);
  const std::wstring target_path = mount.Path(L"orphan_create.bin");
  fstest::core::UniqueHandle pin_h;
  if (spec.pin_fcb) {
    pin_h.reset(::CreateFileW(
        target_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(pin_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(sweep_wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);

  auto hs = std::make_shared<OrphanHookState>();
  hs->cleanup_ev.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  hs->close_ev.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(hs->cleanup_ev.valid() && hs->close_ev.valid());

  const bool use_cancel = spec.use_cancel;
  ScopedClearHooks clear_hooks{fs};
  InstallCreateOrphanHooks(spec, fs, gate, hs);

  struct OpenerState {
    std::wstring path;
    DWORD access = 0;
    DWORD share = kShareAll;
    DWORD flags = 0;
    fstest::core::UniqueHandle done;
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto opener_st = std::make_shared<OpenerState>();
  opener_st->path = target_path;
  opener_st->access = spec.desired_access;
  opener_st->share = spec.share_access;
  opener_st->flags = spec.flags_and_attrs;
  opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(opener_st->done.valid());

  ScopedWorker opener(sweep_wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(opener.Start([opener_st] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(::CreateFileW(
        opener_st->path.c_str(), opener_st->access, opener_st->share, nullptr,
        OPEN_EXISTING, opener_st->flags, nullptr));
    opener_st->err.store(h.valid() ? ERROR_SUCCESS : ::GetLastError(),
                         std::memory_order_release);
    ::SetEvent(opener_st->done.get());
  }));

  const bool entered = gate->WaitForEntries(1, sweep_wait_ms);
  ::testing::AssertionResult cancel_res = ::testing::AssertionSuccess();
  DWORD done_wait = WAIT_TIMEOUT;
  if (entered) {
    if (use_cancel) {
      EXPECT_EQ(::WaitForSingleObject(opener_st->done.get(), 0), WAIT_TIMEOUT);
      cancel_res = CancelSyncUntilDone(opener.native_handle(),
                                       opener_st->done.get(), sweep_wait_ms);
      done_wait = static_cast<bool>(cancel_res) ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    } else {
      done_wait = ::WaitForSingleObject(opener_st->done.get(), sweep_wait_ms);
    }
  }
  // Release user mode only after the caller's CreateFileW unblocks so the
  // STATUS_SUCCESS + non-zero Context reply arrives after PendingIrp removal.
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(sweep_wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(opener.Join(sweep_wait_ms));

  ASSERT_TRUE(entered) << "Gated ZwCreateFile never entered callback";
  if (use_cancel) {
    ASSERT_TRUE(cancel_res);
  } else {
    EXPECT_EQ(hs->reset_ok.load(std::memory_order_acquire), 1);
  }
  ASSERT_EQ(done_wait, WAIT_OBJECT_0);
  const DWORD err = opener_st->err.load(std::memory_order_acquire);
  const DWORD expected_err =
      use_cancel ? static_cast<DWORD>(ERROR_OPERATION_ABORTED)
                 : static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES);
  EXPECT_EQ(err, expected_err) << fstest::core::FormatWin32Error(err);

  if (spec.check_orphan) {
    AssertOrphanCleanupAndClose(fs, hs, orphan_wait_ms);
  } else {
    fs->ClearHooks();
  }

  if (pin_h.valid()) {
    const auto std_info = fstest::core::QueryStandardInfo(pin_h.get());
    EXPECT_EQ(std_info.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(std_info.status);
    if (std_info.ok()) {
      EXPECT_EQ(std_info.value->delete_pending, FALSE);
    }
  }
}

TEST(CancelSuite, TimedOutCreateUnwindsShareAccessAndDeletePending) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD sweep_wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  const std::vector<uint8_t> seeded(kBlockSize, 0x4Du);
  fs->SeedFile(L"\\orphan_create.bin", seeded);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(sweep_wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Keep a metadata-only handle open across the timed-out exclusive create and
  // reopen so fcb->OpenCount stays >= 1 and DokanDispatchCreate runs
  // DokanCheckShareAccess instead of overwriting fcb->ShareAccess via
  // IoSetShareAccess on a zero-count FCB.
  const std::wstring target = mount.Path(L"orphan_create.bin");
  fstest::core::UniqueHandle excl_pin(::CreateFileW(
      target.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(excl_pin.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  CreateOrphanSpec excl;
  excl.label = "exclusive_share";
  excl.tracked_ctx = 0x0000D0CA14610011ULL;
  excl.desired_access = GENERIC_READ | GENERIC_WRITE;
  excl.share_access = 0;
  excl.flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
  excl.required_access_mask = FILE_READ_DATA | FILE_WRITE_DATA;
  excl.check_orphan = false;
  ASSERT_NO_FATAL_FAILURE(
      RunCreateOrphanSubcase(excl, fs, mount, timeout_ms, sweep_wait_ms));

  fstest::core::UniqueHandle excl_reopen(
      ::CreateFileW(target.c_str(), GENERIC_READ | GENERIC_WRITE,
                    /*dwShareMode=*/0, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_TRUE(excl_reopen.valid())
      << "Share access was not released after timed-out create: "
      << fstest::core::FormatWin32Error(::GetLastError());
  excl_reopen.reset();
  excl_pin.reset();

  CreateOrphanSpec doc;
  doc.label = "delete_on_close_pinned";
  doc.tracked_ctx = 0x0000D0CA14610012ULL;
  doc.desired_access = DELETE | FILE_READ_ATTRIBUTES;
  doc.flags_and_attrs = FILE_FLAG_DELETE_ON_CLOSE;
  doc.required_access_mask = DELETE;
  doc.required_create_options = FILE_DELETE_ON_CLOSE;
  doc.check_orphan = false;
  doc.pin_fcb = true;
  ASSERT_NO_FATAL_FAILURE(
      RunCreateOrphanSubcase(doc, fs, mount, timeout_ms, sweep_wait_ms));

  fstest::core::UniqueHandle verify_h(
      ::CreateFileW(target.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(verify_h.valid())
      << "orphan_create.bin did not survive timed-out DELETE_ON_CLOSE: "
      << fstest::core::FormatWin32Error(::GetLastError());
  std::vector<uint8_t> read_back(kBlockSize, 0);
  DWORD bytes_read = 0;
  ASSERT_NE(::ReadFile(verify_h.get(), read_back.data(), kBlockSize,
                       &bytes_read, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(bytes_read, kBlockSize);
  EXPECT_EQ(read_back, seeded);
  verify_h.reset();

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\orphan_create.bin", &stored));
  EXPECT_EQ(stored, seeded);
  ASSERT_TRUE(mount.Unmount(sweep_wait_ms, &error)) << error;
}

// Regression test for #1461 (formerly GAP-06): when a pending IRP_MJ_CREATE
// times out before user mode returns STATUS_SUCCESS, DokanCompleteIrp emits an
// inline DOKAN_IRP_ORPHAN_CREATE (0x21) frame and dokan3.dll delivers exactly
// one Cleanup(DeletePending=FALSE) followed by CloseFile.
TEST(CancelSuite, TimedOutCreateDeliversOrphanCleanupAndClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD sweep_wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  const std::vector<uint8_t> seeded(kBlockSize, 0x4Du);
  fs->SeedFile(L"\\orphan_create.bin", seeded);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(sweep_wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const DWORD orphan_wait_ms = timeout_ms;
  CreateOrphanSpec normal;
  normal.label = "normal_open";
  normal.tracked_ctx = 0x0000D0CA14610001ULL;
  normal.desired_access = GENERIC_READ | FILE_WRITE_ATTRIBUTES;
  normal.flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
  normal.required_access_mask = FILE_READ_DATA | FILE_WRITE_ATTRIBUTES;
  ASSERT_NO_FATAL_FAILURE(
      RunCreateOrphanSubcase(normal, fs, mount, orphan_wait_ms, sweep_wait_ms));

  CreateOrphanSpec doc;
  doc.label = "delete_on_close";
  doc.tracked_ctx = 0x0000D0CA14610002ULL;
  doc.desired_access = DELETE | FILE_READ_ATTRIBUTES;
  doc.flags_and_attrs = FILE_FLAG_DELETE_ON_CLOSE;
  doc.required_access_mask = DELETE;
  doc.required_create_options = FILE_DELETE_ON_CLOSE;
  doc.pin_fcb = true;
  ASSERT_NO_FATAL_FAILURE(
      RunCreateOrphanSubcase(doc, fs, mount, orphan_wait_ms, sweep_wait_ms));

  ASSERT_TRUE(mount.Unmount(sweep_wait_ms, &error)) << error;
}

// Companion to TimedOutCreateDeliversOrphanCleanupAndClose (#1461): canceling a
// gated IRP_MJ_CREATE via CancelSynchronousIo before user mode replies
// STATUS_SUCCESS must emit Cleanup then CloseFile for both non-zero and zero
// user Context (the latter routed via a non-zero OpenTable OpenId).
TEST(CancelSuite, CanceledCreateDeliversOrphanCleanupAndClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD sweep_wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD orphan_wait_ms = timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\orphan_create.bin", std::vector<uint8_t>(kBlockSize, 0x4Du));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  CreateOrphanSpec canceled;
  canceled.label = "canceled_open";
  canceled.tracked_ctx = 0x0000D0CA14610003ULL;
  canceled.desired_access = GENERIC_READ | FILE_WRITE_ATTRIBUTES;
  canceled.flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
  canceled.required_access_mask = FILE_READ_DATA | FILE_WRITE_ATTRIBUTES;
  canceled.use_cancel = true;
  ASSERT_NO_FATAL_FAILURE(RunCreateOrphanSubcase(
      canceled, fs, mount, orphan_wait_ms, sweep_wait_ms));

  CreateOrphanSpec zero_ctx;
  zero_ctx.label = "canceled_zero_user_context";
  zero_ctx.tracked_ctx = 0u;
  zero_ctx.desired_access = GENERIC_READ | FILE_WRITE_ATTRIBUTES;
  zero_ctx.flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
  zero_ctx.required_access_mask = FILE_READ_DATA | FILE_WRITE_ATTRIBUTES;
  zero_ctx.use_cancel = true;
  ASSERT_NO_FATAL_FAILURE(RunCreateOrphanSubcase(
      zero_ctx, fs, mount, orphan_wait_ms, sweep_wait_ms));

  ASSERT_TRUE(mount.Unmount(sweep_wait_ms, &error)) << error;
}

struct DirOrphanRaceState {
  DWORD self_pid = 0;
  DWORD gate_wait_ms = 0;
  std::mutex mu;
  std::wstring active_key;
  ULONG64 active_ctx = 0;
  bool parked_once = false;

  fstest::core::UniqueHandle entered_ev;
  fstest::core::UniqueHandle release_ev;
  fstest::core::UniqueHandle cleanup_ev;
  fstest::core::UniqueHandle close_ev;
  fstest::core::UniqueHandle start_ev;
  fstest::core::UniqueHandle done_ev;

  std::atomic<bool> stop{false};
  std::wstring opener_path;
  fstest::core::UniqueHandle opened_handle;
  std::atomic<DWORD> opener_err{ERROR_SUCCESS};

  std::atomic<int> seq{0};
  std::atomic<int> cleanup_seq{0};
  std::atomic<int> close_seq{0};
  std::atomic<int> cleanup_count{0};
  std::atomic<int> close_count{0};
  std::atomic<bool> cleanup_delete_pending{false};
  std::atomic<bool> cleanup_is_dir{false};
  std::atomic<bool> close_is_dir{false};
  std::atomic<ULONG64> cleanup_dokan_ctx{UINT64_MAX};
  std::atomic<ULONG64> close_dokan_ctx{UINT64_MAX};
  std::atomic<ULONG> cleanup_pid{0};
  std::atomic<ULONG> close_pid{0};
  std::atomic<ULONG64> create_fcb_id{0};
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO close_info{};

  bool Init(DWORD wait_ms) {
    self_pid = ::GetCurrentProcessId();
    gate_wait_ms = ClampGateSafetyTimeoutMs(wait_ms);
    entered_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    release_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    cleanup_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    close_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    start_ev.reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    done_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return entered_ev.valid() && release_ev.valid() && cleanup_ev.valid() &&
           close_ev.valid() && start_ev.valid() && done_ev.valid();
  }

  void PrepareIteration(std::wstring key, ULONG64 ctx, std::wstring path) {
    {
      std::lock_guard<std::mutex> lock(mu);
      active_key = std::move(key);
      active_ctx = ctx;
      parked_once = false;
      cleanup_info = {};
      close_info = {};
    }
    opener_path = std::move(path);
    opened_handle.reset();
    opener_err.store(ERROR_SUCCESS, std::memory_order_release);
    seq.store(0, std::memory_order_release);
    cleanup_seq.store(0, std::memory_order_release);
    close_seq.store(0, std::memory_order_release);
    cleanup_count.store(0, std::memory_order_release);
    close_count.store(0, std::memory_order_release);
    cleanup_delete_pending.store(false, std::memory_order_release);
    cleanup_is_dir.store(false, std::memory_order_release);
    close_is_dir.store(false, std::memory_order_release);
    cleanup_dokan_ctx.store(UINT64_MAX, std::memory_order_release);
    close_dokan_ctx.store(UINT64_MAX, std::memory_order_release);
    cleanup_pid.store(0, std::memory_order_release);
    close_pid.store(0, std::memory_order_release);
    create_fcb_id.store(0, std::memory_order_release);
    ::ResetEvent(entered_ev.get());
    ::ResetEvent(release_ev.get());
    ::ResetEvent(cleanup_ev.get());
    ::ResetEvent(close_ev.get());
    ::ResetEvent(done_ev.get());
  }
};

struct DirOrphanRaceStopGuard {
  std::shared_ptr<DirOrphanRaceState> st;
  ~DirOrphanRaceStopGuard() {
    if (st != nullptr) {
      st->stop.store(true, std::memory_order_release);
      ::SetEvent(st->release_ev.get());
      ::SetEvent(st->start_ev.get());
    }
  }
};

void InstallDirOrphanRaceHooks(const std::shared_ptr<ControllableFs> &fs,
                               const std::shared_ptr<DirOrphanRaceState> &st) {
  fs->SetHook(FsOp::kCreate, [st](const OpContext &ctx, NTSTATUS *status_out) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != st->self_pid ||
        (ctx.desired_access & DELETE) == 0u ||
        (ctx.create_options & FILE_DELETE_ON_CLOSE) == 0u) {
      return false;
    }
    ULONG64 tracked_ctx = 0;
    bool is_first = false;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      if (ctx.normalized_path != st->active_key) {
        return false;
      }
      tracked_ctx = st->active_ctx;
      is_first = !st->parked_once;
      st->parked_once = true;
    }
    if (!is_first) {
      // Reject minifilter reissues of a canceled FILE_DELETE_ON_CLOSE open.
      *status_out = STATUS_CANCELLED;
      return true;
    }
    st->create_fcb_id.store(ctx.file_info->FcbId, std::memory_order_release);
    ctx.mutable_file_info->Context = tracked_ctx;
    ctx.mutable_file_info->IsDirectory = TRUE;
    ::SetEvent(st->entered_ev.get());
    static_cast<void>(
        ::WaitForSingleObject(st->release_ev.get(), st->gate_wait_ms));
    *status_out = STATUS_SUCCESS;
    return true;
  });
  fs->SetHook(FsOp::kCleanup, [st](const OpContext &ctx, NTSTATUS *) {
    ULONG64 want_ctx = 0;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      want_ctx = st->active_ctx;
    }
    if (ctx.file_info == nullptr || ctx.file_info->Context != want_ctx) {
      return false;
    }
    st->cleanup_seq.store(st->seq.fetch_add(1, std::memory_order_acq_rel) + 1,
                          std::memory_order_release);
    if (ctx.file_info->DeletePending != FALSE) {
      st->cleanup_delete_pending.store(true, std::memory_order_release);
    }
    st->cleanup_is_dir.store(ctx.file_info->IsDirectory != FALSE,
                             std::memory_order_release);
    st->cleanup_dokan_ctx.store(ctx.file_info->DokanContext,
                                std::memory_order_release);
    st->cleanup_pid.store(ctx.file_info->ProcessId, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->cleanup_info = *ctx.file_info;
    }
    st->cleanup_count.fetch_add(1, std::memory_order_acq_rel);
    ::SetEvent(st->cleanup_ev.get());
    return false;
  });
  fs->SetHook(FsOp::kClose, [st](const OpContext &ctx, NTSTATUS *) {
    ULONG64 want_ctx = 0;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      want_ctx = st->active_ctx;
    }
    if (ctx.file_info == nullptr || ctx.file_info->Context != want_ctx) {
      return false;
    }
    st->close_seq.store(st->seq.fetch_add(1, std::memory_order_acq_rel) + 1,
                        std::memory_order_release);
    st->close_is_dir.store(ctx.file_info->IsDirectory != FALSE,
                           std::memory_order_release);
    st->close_dokan_ctx.store(ctx.file_info->DokanContext,
                              std::memory_order_release);
    st->close_pid.store(ctx.file_info->ProcessId, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->close_info = *ctx.file_info;
    }
    st->close_count.fetch_add(1, std::memory_order_acq_rel);
    ::SetEvent(st->close_ev.get());
    return false;
  });
}

void RunDirOrphanRaceIteration(int iter, const ScopedMount &mount,
                               const std::shared_ptr<DirOrphanRaceState> &st,
                               HANDLE opener_thread, DWORD wait_ms,
                               int *canceled_count) {
  SCOPED_TRACE(iter);
  const std::wstring rel = L"orphan_race_dir_" + std::to_wstring(iter);
  const std::wstring dir_path = mount.Path(rel);
  fstest::core::UniqueHandle pin_h(::CreateFileW(
      dir_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(pin_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  st->PrepareIteration(ControllableFs::NormalizeKey(L"\\" + rel),
                       0x0000D0CA16390000ULL + static_cast<ULONG64>(iter),
                       dir_path);
  ::SetEvent(st->start_ev.get());

  const HANDLE enter_waits[2] = {st->entered_ev.get(), st->done_ev.get()};
  const DWORD enter_res =
      ::WaitForMultipleObjects(2, enter_waits, FALSE, wait_ms);
  ASSERT_EQ(enter_res, WAIT_OBJECT_0)
      << "Directory ZwCreateFile did not enter gate";

  const int mode = iter % 3;
  if (mode == 0) {
    ::SetEvent(st->release_ev.get());
    const int spins = ((iter / 3) % 4) * 64;
    for (int s = 0; s < spins; ++s) {
      YieldProcessor();
    }
    static_cast<void>(::CancelSynchronousIo(opener_thread));
    ASSERT_EQ(::WaitForSingleObject(st->done_ev.get(), wait_ms), WAIT_OBJECT_0);
  } else if (mode == 1) {
    // Cancel immediately before releasing the reply to race DokanCompleteIrp
    // against DokanTimeoutThread while ForcedCanceled == TRUE (#1639).
    static_cast<void>(::CancelSynchronousIo(opener_thread));
    ::SetEvent(st->release_ev.get());
    ASSERT_EQ(::WaitForSingleObject(st->done_ev.get(), wait_ms), WAIT_OBJECT_0);
  } else {
    const auto cancel_res =
        CancelSyncUntilDone(opener_thread, st->done_ev.get(), wait_ms);
    ::SetEvent(st->release_ev.get());
    ASSERT_TRUE(cancel_res);
  }

  const bool opened = st->opened_handle.valid();
  const DWORD err = st->opener_err.load(std::memory_order_acquire);
  if (opened) {
    // Close on the main thread after CancelSynchronousIo has returned so the
    // cancel cannot target CloseHandle.
    st->opened_handle.reset();
  }

  const HANDLE retire_waits[2] = {st->cleanup_ev.get(), st->close_ev.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, retire_waits, TRUE, wait_ms),
            WAIT_OBJECT_0)
      << "opened=" << opened << " err=" << err
      << " cleanup=" << st->cleanup_count.load(std::memory_order_acquire)
      << " close=" << st->close_count.load(std::memory_order_acquire);
  EXPECT_EQ(st->cleanup_count.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->close_count.load(std::memory_order_acquire), 1);
  EXPECT_LT(st->cleanup_seq.load(std::memory_order_acquire),
            st->close_seq.load(std::memory_order_acquire));
  EXPECT_TRUE(st->cleanup_is_dir.load(std::memory_order_acquire));
  EXPECT_TRUE(st->close_is_dir.load(std::memory_order_acquire));
  const ULONG64 create_fcb_id =
      st->create_fcb_id.load(std::memory_order_acquire);
  EXPECT_NE(create_fcb_id, 0u);
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO close_info{};
  {
    std::lock_guard<std::mutex> lock(st->mu);
    cleanup_info = st->cleanup_info;
    close_info = st->close_info;
  }

  if (!opened) {
    ++(*canceled_count);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
        << fstest::core::FormatWin32Error(err);
    EXPECT_FALSE(st->cleanup_delete_pending.load(std::memory_order_acquire));
    EXPECT_EQ(st->cleanup_dokan_ctx.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(st->close_dokan_ctx.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(st->cleanup_pid.load(std::memory_order_acquire), st->self_pid);
    EXPECT_EQ(st->close_pid.load(std::memory_order_acquire), st->self_pid);
    ExpectCleanFileInfoFields(cleanup_info, create_fcb_id,
                              DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    ExpectCleanFileInfoFields(close_info, create_fcb_id,
                              DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);

    const auto std_info = fstest::core::QueryStandardInfo(pin_h.get());
    ASSERT_EQ(std_info.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(std_info.status);
    EXPECT_EQ(std_info.value->delete_pending, FALSE);

    fstest::core::UniqueHandle reopen_h(::CreateFileW(
        dir_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    EXPECT_TRUE(reopen_h.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  } else {
    // pin_h is still open, so closing the FILE_DELETE_ON_CLOSE directory handle
    // is a non-final cleanup carrying HANDLE_DELETE_ON_CLOSE.
    EXPECT_FALSE(st->cleanup_delete_pending.load(std::memory_order_acquire));
    EXPECT_EQ(st->close_dokan_ctx.load(std::memory_order_acquire), 0u);
    ExpectCleanFileInfoFields(cleanup_info, create_fcb_id,
                              DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE);
    ExpectCleanFileInfoFields(close_info, create_fcb_id, 0u);
  }
  pin_h.reset();
}

// Tight cancel-vs-reply race on FILE_FLAG_DELETE_ON_CLOSE directory opens
// (related to #1639): exercises ForcedCanceled / ForceCancelList and unmatched
// late STATUS_SUCCESS replies without a test-only kernel hook, verifying every
// canceled open receives Cleanup(DeletePending=FALSE) + CloseFile and leaves no
// STATUS_DELETE_PENDING directory state.
TEST(CancelSuite, CanceledDirectoryCreateRaceRetiresAllOrphans) {
  constexpr int kIterations = 36;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{15000});

  auto fs = ControllableFs::Create();
  for (int i = 0; i < kIterations; ++i) {
    fs->SeedDirectory(L"\\orphan_race_dir_" + std::to_wstring(i));
  }

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto st = std::make_shared<DirOrphanRaceState>();
  ASSERT_TRUE(st->Init(wait_ms));

  int canceled_count = 0;
  {
    ScopedClearHooks clear_hooks{fs};
    InstallDirOrphanRaceHooks(fs, st);
    ScopedWorker opener(wait_ms);
    DirOrphanRaceStopGuard stop_guard{st};
    ASSERT_TRUE(opener.Start([st] {
      while (true) {
        if (::WaitForSingleObject(st->start_ev.get(), INFINITE) !=
                WAIT_OBJECT_0 ||
            st->stop.load(std::memory_order_acquire)) {
          return;
        }
        ::SetLastError(ERROR_SUCCESS);
        fstest::core::UniqueHandle h(::CreateFileW(
            st->opener_path.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll,
            nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
        const DWORD err = h.valid() ? ERROR_SUCCESS : ::GetLastError();
        st->opened_handle = std::move(h);
        st->opener_err.store(err, std::memory_order_release);
        ::SetEvent(st->done_ev.get());
      }
    }));

    for (int i = 0; i < kIterations; ++i) {
      ASSERT_NO_FATAL_FAILURE(RunDirOrphanRaceIteration(
          i, mount, st, opener.native_handle(), wait_ms, &canceled_count));
    }
    st->stop.store(true, std::memory_order_release);
    ::SetEvent(st->release_ev.get());
    ::SetEvent(st->start_ev.get());
    ASSERT_TRUE(opener.Join(wait_ms));
  }

  EXPECT_GE(canceled_count, kIterations / 3);
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

void FillLargePattern(void *buf, DWORD bytes, uint8_t seed) noexcept {
  auto *out = static_cast<uint8_t *>(buf);
  for (DWORD i = 0; i < bytes; ++i) {
    out[i] = static_cast<uint8_t>((i * 37u + seed) & 0xFFu);
  }
}

void AssertLargeOverlappedWrite(HANDLE handle, uint64_t offset,
                                DWORD write_size, uint8_t seed,
                                DWORD timeout_ms) {
  AsyncRequestGuard wr{handle,
                       std::make_unique<AsyncRequest>(write_size, offset)};
  ASSERT_TRUE(wr.req->valid());
  FillLargePattern(wr.req->buf.ptr, write_size, seed);

  DWORD transferred = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::WriteFile(handle, wr.req->buf.ptr, write_size, &transferred,
                              &wr.req->ov);
  DWORD err = ERROR_SUCCESS;
  if (ok == FALSE) {
    err = ::GetLastError();
    if (err == ERROR_IO_PENDING) {
      wr.req->pending = true;
      ASSERT_TRUE(WaitOverlappedError(handle, wr.req.get(), timeout_ms, &err,
                                      &transferred));
    }
  }
  ASSERT_EQ(err, ERROR_SUCCESS) << fstest::core::FormatWin32Error(err);
  EXPECT_EQ(transferred, write_size);
}

void RunLargeWriteCancelRaceLoop(HANDLE handle, int iterations,
                                 DWORD timeout_ms) {
  ASSERT_LE(iterations, 100);
  BarrierCancelDriver canceler(handle, timeout_ms);
  ASSERT_TRUE(canceler.Start());

  AsyncRequestGuard wr{handle, std::make_unique<AsyncRequest>(kLargeWriteSize)};
  ASSERT_TRUE(wr.req->valid());

  int sync_ok_count = 0;
  int pending_count = 0;
  int ok_count = 0;
  int abort_count = 0;
  for (int i = 0; i < iterations; ++i) {
    wr.req->Reset(0);
    FillLargePattern(wr.req->buf.ptr, kLargeWriteSize,
                     static_cast<uint8_t>(0x51u + i));
    DWORD immediate = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::WriteFile(handle, wr.req->buf.ptr, kLargeWriteSize,
                                &immediate, &wr.req->ov);
    if (ok != FALSE) {
      ++sync_ok_count;
      EXPECT_EQ(immediate, kLargeWriteSize) << "iter=" << i;
      continue;
    }
    const DWORD start_err = ::GetLastError();
    ASSERT_EQ(start_err, static_cast<DWORD>(ERROR_IO_PENDING))
        << "iter=" << i << ": " << fstest::core::FormatWin32Error(start_err);
    ++pending_count;
    wr.req->pending = true;

    canceler.RaceCancel(&wr.req->ov);

    DWORD err = ERROR_SUCCESS;
    DWORD bytes = kLargeWriteSize;
    ASSERT_TRUE(
        WaitOverlappedError(handle, wr.req.get(), timeout_ms, &err, &bytes))
        << "iter=" << i;
    if (err == ERROR_SUCCESS) {
      ++ok_count;
      EXPECT_EQ(bytes, kLargeWriteSize) << "iter=" << i;
    } else {
      ++abort_count;
      EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
          << "iter=" << i << ": " << fstest::core::FormatWin32Error(err);
      EXPECT_EQ(bytes, 0u) << "iter=" << i;
      EXPECT_EQ(wr.req->ov.InternalHigh, 0u) << "iter=" << i;
    }
  }
  ASSERT_TRUE(canceler.Join(timeout_ms));
  EXPECT_EQ(canceler.unexpected_cancel_error(),
            static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(canceler.unexpected_cancel_error());
  if (iterations > 0) {
    EXPECT_GT(pending_count, 0);
  }
  EXPECT_EQ(sync_ok_count + ok_count + abort_count, iterations);
  EXPECT_EQ(sync_ok_count + pending_count, iterations);
  std::printf(
      "[LargeNonBufferedWriteCancelRacesEventWrite] iters=%d sync_ok=%d "
      "pending=%d ok=%d aborted=%d\n",
      iterations, sync_ok_count, pending_count, ok_count, abort_count);
}

void RunLargeNonBufferedOverlappedWriteCancelAndUnmount(
    DWORD write_size, const wchar_t *write_name, const wchar_t *unmount_name) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring seed_write_path = std::wstring(L"\\") + write_name;
  const std::wstring seed_unmount_path = std::wstring(L"\\") + unmount_name;
  const std::wstring write_key_str =
      ControllableFs::NormalizeKey(seed_write_path);
  const std::wstring unmount_key_str =
      ControllableFs::NormalizeKey(seed_unmount_path);
  {
    auto fs = ControllableFs::Create();
    fs->SeedFile(seed_write_path, std::vector<uint8_t>(write_size * 2, 0u));

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(write_name);
    fstest::core::UniqueHandle h(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

    // 1. Full non-buffered overlapped write round-trip.
    ASSERT_NO_FATAL_FAILURE(AssertLargeOverlappedWrite(
        h.get(), /*offset=*/0, write_size, 0x13u, timeout_ms));
    std::vector<uint8_t> expected_first(write_size, 0u);
    FillLargePattern(expected_first.data(), write_size, 0x13u);
    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(seed_write_path, &stored));
    ASSERT_EQ(stored.size(), static_cast<size_t>(write_size) * 2u);
    EXPECT_EQ(std::memcmp(stored.data(), expected_first.data(), write_size), 0);
    EXPECT_TRUE(AllBytesEqual(stored.data() + write_size, write_size, 0u));

    // 2. Gated write cancelled via CancelIoEx while parked in WriteFile.
    {
      const DWORD self_pid = ::GetCurrentProcessId();
      auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
      ASSERT_TRUE(gate->valid());
      fs->TrackGate(gate);
      auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
      ScopedClearHooks clear_hooks{fs};
      fs->SetHook(FsOp::kWrite, [gate, flag_mismatch, self_pid, write_size,
                                 write_key_str](const OpContext &ctx,
                                                NTSTATUS *status_out) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == write_key_str) {
          if (!HasExpectedDirectOverlappedFlags(ctx, write_size, write_size)) {
            flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
          }
          gate->Enter();
          // Return STATUS_CANCELLED so the late callback does not
          // race the follow-up write to the same offset in
          // ControllableFs after WaitForDrain returns.
          *status_out = STATUS_CANCELLED;
          return true;
        }
        return false;
      });
      // Declare wr before gate_guard so scope unwind releases the gate before
      // AsyncRequestGuard::CancelAndDrain waits for the overlapped write.
      AsyncRequestGuard wr{
          h.get(), std::make_unique<AsyncRequest>(write_size, write_size)};
      GateReleaseGuard gate_guard{gate};
      ASSERT_TRUE(wr.req->valid());
      FillLargePattern(wr.req->buf.ptr, write_size, 0x29u);

      ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), write_size));
      ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
      ASSERT_NE(::CancelIoEx(h.get(), &wr.req->ov), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());

      DWORD wr_err = ERROR_SUCCESS;
      DWORD wr_bytes = write_size;
      const auto wr_wait = WaitOverlappedError(h.get(), wr.req.get(),
                                               timeout_ms, &wr_err, &wr_bytes);
      EXPECT_TRUE(wr_wait);
      if (wr_wait) {
        EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
            << fstest::core::FormatWin32Error(wr_err);
        EXPECT_EQ(wr_bytes, 0u);
        EXPECT_EQ(wr.req->ov.InternalHigh, 0u);
      }

      gate->ReleaseAll();
      EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
      EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
      EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
      fs->ClearHooks();
    }

    stored.clear();
    ASSERT_TRUE(fs->ReadNodeBytes(seed_write_path, &stored));
    ASSERT_EQ(stored.size(), static_cast<size_t>(write_size) * 2u);
    EXPECT_EQ(std::memcmp(stored.data(), expected_first.data(), write_size), 0);
    EXPECT_TRUE(AllBytesEqual(stored.data() + write_size, write_size, 0u));

    // Verify follow-up large write commits cleanly after gated cancellation.
    ASSERT_NO_FATAL_FAILURE(AssertLargeOverlappedWrite(
        h.get(), write_size, write_size, 0x7Bu, timeout_ms));
    std::vector<uint8_t> expected_second(write_size, 0u);
    FillLargePattern(expected_second.data(), write_size, 0x7Bu);
    stored.clear();
    ASSERT_TRUE(fs->ReadNodeBytes(seed_write_path, &stored));
    ASSERT_EQ(stored.size(), static_cast<size_t>(write_size) * 2u);
    EXPECT_EQ(std::memcmp(stored.data(), expected_first.data(), write_size), 0);
    EXPECT_EQ(std::memcmp(stored.data() + write_size, expected_second.data(),
                          write_size),
              0);

    h.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }

  // 3. Unmount while a large non-buffered overlapped write is parked in
  // user mode must unblock the caller promptly and tear down cleanly.
  {
    auto fs = ControllableFs::Create();
    fs->SeedFile(seed_unmount_path, std::vector<uint8_t>(write_size, 0u));

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(unmount_name);
    fstest::core::UniqueHandle h(::CreateFileW(
        path.c_str(), GENERIC_WRITE, kShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

    DWORD wr_err = ERROR_SUCCESS;
    DWORD wr_bytes = write_size;
    ULONG_PTR wr_internal_high = write_size;
    ::testing::AssertionResult wait_res = ::testing::AssertionFailure();
    {
      const DWORD self_pid = ::GetCurrentProcessId();
      auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
      ASSERT_TRUE(gate->valid());
      fs->TrackGate(gate);
      auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
      ScopedClearHooks clear_hooks{fs};
      fs->SetHook(FsOp::kWrite, [gate, flag_mismatch, self_pid, write_size,
                                 unmount_key_str](const OpContext &ctx,
                                                  NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == unmount_key_str) {
          if (!HasExpectedDirectOverlappedFlags(ctx, /*offset=*/0,
                                                write_size)) {
            flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
          }
          gate->Enter();
        }
        return false;
      });
      // Declare wr before gate_guard inside a scope that ends before h.reset()
      // so scope unwind releases the gate and drains overlapped I/O while h is
      // still open.
      AsyncRequestGuard wr{h.get(),
                           std::make_unique<AsyncRequest>(write_size, 0)};
      GateReleaseGuard gate_guard{gate};
      ASSERT_TRUE(wr.req->valid());
      FillLargePattern(wr.req->buf.ptr, write_size, 0x99u);

      ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), write_size));
      ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));

      EXPECT_NE(GetDokanApi().RemoveMountPoint(mount.mount_point().c_str()),
                FALSE);
      wait_res = WaitOverlappedError(h.get(), wr.req.get(), timeout_ms, &wr_err,
                                     &wr_bytes);
      if (wait_res) {
        wr_internal_high = wr.req->ov.InternalHigh;
      }
      gate->ReleaseAll();
      EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
      EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
      EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
    }
    h.reset();

    ASSERT_TRUE(wait_res);
    EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
        << fstest::core::FormatWin32Error(wr_err);
    EXPECT_EQ(wr_bytes, 0u);
    EXPECT_EQ(wr_internal_high, 0u);
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

// Regression guard (#1403): exercises the > EVENT_CONTEXT_MAX_SIZE (32 KiB)
// pooled FSCTL_EVENT_WRITE large-write path across round-trip data integrity,
// gated CancelIoEx after FSCTL_EVENT_WRITE completion, and gated unmount under
// Driver Verifier.
TEST(CancelSuite, LargeNonBufferedOverlappedWriteCancelAndUnmount) {
  RunLargeNonBufferedOverlappedWriteCancelAndUnmount(
      kLargeWriteSize, L"large_write.bin", L"large_unmount.bin");
}

// Exercises the > BATCH_EVENT_CONTEXT_SIZE (128 KiB) heap-allocated
// (PoolAllocated == FALSE) FSCTL_EVENT_WRITE fallback path in dokan/write.c
// across round-trip data integrity, gated CancelIoEx, and gated unmount.
TEST(CancelSuite, LargeNonBufferedOverlappedWriteHeapFallbackCancelAndUnmount) {
  RunLargeNonBufferedOverlappedWriteCancelAndUnmount(
      kLargeHeapWriteSize, L"large_heap_write.bin", L"large_heap_unmount.bin");
}

// Regression guard (#1403): verifies CancelIoEx racing FSCTL_EVENT_WRITE on
// > 32 KiB non-buffered writes never re-installs DokanIrpCancelRoutine after
// IoCancelIrp clears it (Driver Verifier 0xC9/0x7) and leaves subsequent large
// writes functional.
TEST(CancelSuite, LargeNonBufferedWriteCancelRacesEventWrite) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\large_write_race.bin",
               std::vector<uint8_t>(kLargeWriteSize * 2, 0u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"large_write_race.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  const int race_iters = std::min(GetTestConfig().iterations, 50);
  ASSERT_NO_FATAL_FAILURE(
      RunLargeWriteCancelRaceLoop(h.get(), race_iters, timeout_ms));

  // Verify a follow-up 64 KiB write commits cleanly after cancel races.
  ASSERT_NO_FATAL_FAILURE(AssertLargeOverlappedWrite(
      h.get(), kLargeWriteSize, kLargeWriteSize, 0x7Bu, timeout_ms));
  std::vector<uint8_t> expected_second(kLargeWriteSize, 0u);
  FillLargePattern(expected_second.data(), kLargeWriteSize, 0x7Bu);
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\large_write_race.bin", &stored));
  ASSERT_EQ(stored.size(), kLargeWriteSize * 2);
  const uint8_t first_seed = stored[0];
  if (first_seed == 0u) {
    EXPECT_TRUE(AllBytesEqual(stored.data(), kLargeWriteSize, 0u));
  } else {
    EXPECT_GE(first_seed, static_cast<uint8_t>(0x51u));
    EXPECT_LT(first_seed, static_cast<uint8_t>(0x51u + race_iters));
    std::vector<uint8_t> expected_first(kLargeWriteSize, 0u);
    FillLargePattern(expected_first.data(), kLargeWriteSize, first_seed);
    EXPECT_EQ(
        std::memcmp(stored.data(), expected_first.data(), kLargeWriteSize), 0);
  }
  EXPECT_EQ(std::memcmp(stored.data() + kLargeWriteSize, expected_second.data(),
                        kLargeWriteSize),
            0);

  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

bool ParkInfiniteOverlappedPullUntilPending(HANDLE handle,
                                            EVENT_INFORMATION *pull_in,
                                            AsyncRequestGuard *guard) {
  guard->handle = handle;
  guard->req = std::make_unique<AsyncRequest>(EVENT_CONTEXT_MAX_SIZE);
  if (!guard->req->valid()) {
    ADD_FAILURE() << "Failed to allocate AsyncRequest";
    return false;
  }
  for (int attempt = 0; attempt < 16; ++attempt) {
    guard->req->Reset();
    if (::DeviceIoControl(handle, FSCTL_EVENT_PROCESS_N_PULL, pull_in,
                          sizeof(*pull_in), guard->req->bytes(),
                          EVENT_CONTEXT_MAX_SIZE, nullptr, &guard->req->ov)) {
      DWORD sync_bytes = 0;
      if (!::GetOverlappedResult(handle, &guard->req->ov, &sync_bytes,
                                 /*bWait=*/TRUE) ||
          sync_bytes < sizeof(EVENT_CONTEXT)) {
        ADD_FAILURE() << "Infinite pull completed synchronously without an "
                         "event (bytes="
                      << sync_bytes << ")";
        return false;
      }
      continue;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_IO_PENDING) {
      guard->req->pending = true;
      return true;
    }
    ADD_FAILURE() << "Unexpected error parking overlapped pull: "
                  << fstest::core::FormatWin32Error(err);
    return false;
  }
  ADD_FAILURE() << "Overlapped pull did not pend within 16 attempts";
  return false;
}

void VerifyCancelIoExOnPull(HANDLE overlapped_handle,
                            EVENT_INFORMATION *pull_in,
                            bool specific_overlapped) {
  for (int attempt = 0; attempt < 16; ++attempt) {
    AsyncRequestGuard guard;
    ASSERT_TRUE(ParkInfiniteOverlappedPullUntilPending(overlapped_handle,
                                                       pull_in, &guard));
    const BOOL canceled = ::CancelIoEx(
        overlapped_handle, specific_overlapped ? &guard.req->ov : nullptr);
    const DWORD cancel_err = canceled ? ERROR_SUCCESS : ::GetLastError();
    ASSERT_TRUE(canceled || cancel_err == static_cast<DWORD>(ERROR_NOT_FOUND))
        << fstest::core::FormatWin32Error(cancel_err);
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(overlapped_handle, guard.req.get(), 2000,
                                    &err, &bytes));
    if (canceled && err == static_cast<DWORD>(ERROR_OPERATION_ABORTED)) {
      EXPECT_EQ(bytes, 0u);
      return;
    }
    // Retry only when an incidental OS probe legitimately delivered an event
    // ahead of cancellation; fail immediately on a spurious 0-byte wake.
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << "canceled=" << canceled
        << " cancel_err=" << fstest::core::FormatWin32Error(cancel_err);
    ASSERT_GE(bytes, sizeof(EVENT_CONTEXT))
        << "Infinite pull woke with 0/truncated payload (bytes=" << bytes
        << ")";
  }
  FAIL() << "Did not observe ERROR_OPERATION_ABORTED within 16 attempts";
}

void VerifyCloseHandleCancelsPull(const std::wstring &disk_win32,
                                  EVENT_INFORMATION *pull_in) {
  constexpr ULONG kStatusSuccess = 0u;
  constexpr ULONG kStatusCancelled = 0xC0000120u;
  for (int attempt = 0; attempt < 8; ++attempt) {
    fstest::core::UniqueHandle close_handle(
        ::CreateFileW(disk_win32.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(close_handle.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    AsyncRequestGuard guard;
    ASSERT_TRUE(ParkInfiniteOverlappedPullUntilPending(close_handle.get(),
                                                       pull_in, &guard));
    std::unique_ptr<AsyncRequest> req = std::move(guard.req);
    guard.handle = nullptr;
    close_handle.reset();
    const DWORD wait_rc = ::WaitForSingleObject(req->event.get(), 2000);
    if (wait_rc != WAIT_OBJECT_0) {
      // Abandon heap-owned OVERLAPPED rather than freeing while still pending.
      static_cast<void>(req.release());
      FAIL() << "CloseHandle did not cancel pended pull IRP (wait_rc="
             << wait_rc << ")";
    }
    const ULONG status = static_cast<ULONG>(req->ov.Internal);
    if (status == kStatusCancelled) {
      EXPECT_EQ(req->ov.InternalHigh, 0u);
      return;
    }
    ASSERT_EQ(status, kStatusSuccess)
        << fstest::core::FormatNtStatus(static_cast<NTSTATUS>(status));
    ASSERT_GE(req->ov.InternalHigh, sizeof(EVENT_CONTEXT));
  }
  FAIL() << "Did not observe STATUS_CANCELLED on CloseHandle within 8 attempts";
}

TEST(CancelSuite, CancelIoExAndCancelSynchronousIoOnBlockingPull) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  const std::wstring disk_win32 =
      L"\\\\?\\GLOBALROOT" + KernelDeviceToNtPath(session.info().device_name);

  // Subcase A: CancelIoEx (specific OVERLAPPED and handle-wide nullptr) wakes a
  // pended overlapped FSCTL_EVENT_PROCESS_N_PULL with ERROR_OPERATION_ABORTED.
  fstest::core::UniqueHandle overlapped_handle(
      ::CreateFileW(disk_win32.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(overlapped_handle.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 0;

  for (int mode = 0; mode < 2; ++mode) {
    SCOPED_TRACE(mode == 0 ? "CancelIoEx_overlapped" : "CancelIoEx_handle");
    VerifyCancelIoExOnPull(overlapped_handle.get(), &pull_in,
                           /*specific_overlapped=*/mode == 0);
    if (HasFatalFailure()) {
      return;
    }
  }
  {
    SCOPED_TRACE("CloseHandle_IRP_MJ_CLEANUP");
    VerifyCloseHandleCancelsPull(disk_win32, &pull_in);
    if (HasFatalFailure()) {
      return;
    }
  }

  // Subcase B: CancelSynchronousIo interrupts a synchronous blocking pull.
  struct SyncPullState {
    fstest::core::UniqueHandle handle;
    fstest::core::UniqueHandle entering;
    std::atomic<bool> stop{false};
    std::atomic<DWORD> last_error{ERROR_SUCCESS};
    std::vector<uint8_t> out{std::vector<uint8_t>(EVENT_CONTEXT_MAX_SIZE, 0)};
  };
  auto sync_state = std::make_shared<SyncPullState>();
  sync_state->handle.reset(::CreateFileW(disk_win32.c_str(), 0,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr, OPEN_EXISTING, 0, nullptr));
  ASSERT_TRUE(sync_state->handle.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  sync_state->entering.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                            /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(sync_state->entering.valid());

  {
    ScopedWorker worker(timeout_ms);
    RawSessionStopGuard stop_guard(
        &session,
        std::shared_ptr<std::atomic<bool>>(sync_state, &sync_state->stop),
        timeout_ms);
    ASSERT_TRUE(worker.Start([sync_state, pull_in]() mutable {
      ::SetEvent(sync_state->entering.get());
      while (!sync_state->stop.load(std::memory_order_acquire)) {
        DWORD bytes = 0;
        if (!::DeviceIoControl(
                sync_state->handle.get(), FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
                sizeof(pull_in), sync_state->out.data(),
                static_cast<DWORD>(sync_state->out.size()), &bytes, nullptr)) {
          sync_state->last_error.store(::GetLastError(),
                                       std::memory_order_release);
          return;
        }
      }
    }));

    ASSERT_EQ(::WaitForSingleObject(sync_state->entering.get(), timeout_ms),
              WAIT_OBJECT_0);
    bool joined = false;
    const ULONGLONG deadline = ::GetTickCount64() + 2000;
    while (::GetTickCount64() < deadline) {
      static_cast<void>(worker.CancelSyncIo());
      if (worker.Join(/*timeout_ms=*/20)) {
        joined = true;
        break;
      }
    }
    EXPECT_TRUE(joined) << "CancelSynchronousIo did not unblock blocking pull";
    if (joined) {
      EXPECT_EQ(sync_state->last_error.load(std::memory_order_acquire),
                static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    }
    sync_state->stop.store(true, std::memory_order_release);
    stop_guard.ReleaseNow();
    if (!joined) {
      ASSERT_TRUE(worker.Join(timeout_ms));
    }
  }
  overlapped_handle.reset();
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void CancelSyncWorkerAndWait(ScopedWorker *worker, DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    static_cast<void>(worker->CancelSyncIo());
    if (worker->Join(/*timeout_ms=*/25)) {
      return;
    }
  }
  EXPECT_TRUE(worker->Join(/*timeout_ms=*/0));
}

void VerifyCancelPendingDirectory(const std::wstring &dir_path,
                                  const std::shared_ptr<CallbackGate> &gate,
                                  DWORD wait_ms) {
  auto status_out = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  ScopedWorker worker(wait_ms);
  GateReleaseGuard guard{gate};
  ASSERT_TRUE(worker.Start([dir_path, status_out] {
    const auto &ntdll = fstest::core::Ntdll();
    fstest::core::UniqueHandle dir(::CreateFileW(
        dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!dir.valid()) {
      status_out->store(STATUS_UNSUCCESSFUL, std::memory_order_release);
      return;
    }
    fstest::nt::IoStatusBlock iosb{};
    alignas(uint64_t) uint8_t buf[512] = {};
    const NTSTATUS st = ntdll.NtQueryDirectoryFile(
        dir.get(), nullptr, nullptr, nullptr, &iosb, buf,
        static_cast<ULONG>(sizeof(buf)),
        fstest::nt::FileInfoClass::FileBothDirectoryInformation, TRUE, nullptr,
        TRUE);
    status_out->store(st, std::memory_order_release);
  }));

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  CancelSyncWorkerAndWait(&worker, wait_ms);
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(status_out->load(std::memory_order_acquire), STATUS_CANCELLED);
}

void VerifyTimeoutPendingSecurity(const std::wstring &file_path,
                                  const std::shared_ptr<CallbackGate> &gate,
                                  DWORD wait_ms) {
  // CancelSynchronousIo does not cancel NtQuerySecurityObject (it waits until
  // IRP timeout). Trigger timeout cancellation via ResetTimeout(1) in the
  // kGetFileSecurity hook instead to exercise ReleaseTimeoutPendingIrp ->
  // DokanCancelPendingIrp -> DokanFreeAllocatedMdl on the driver-allocated MDL.
  auto status_out = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  ScopedWorker worker(wait_ms);
  GateReleaseGuard guard{gate};
  ASSERT_TRUE(worker.Start([file_path, status_out] {
    fstest::core::UniqueHandle file(
        ::CreateFileW(file_path.c_str(), READ_CONTROL | SYNCHRONIZE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) {
      status_out->store(STATUS_UNSUCCESSFUL, std::memory_order_release);
      return;
    }
    alignas(uint64_t) uint8_t buf[512] = {};
    ULONG needed = 0;
    const NTSTATUS st = fstest::core::Ntdll().NtQuerySecurityObject(
        file.get(), OWNER_SECURITY_INFORMATION, buf,
        static_cast<ULONG>(sizeof(buf)), &needed);
    status_out->store(st, std::memory_order_release);
  }));

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  ASSERT_TRUE(worker.Join(wait_ms));
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(status_out->load(std::memory_order_acquire),
            STATUS_INSUFFICIENT_RESOURCES);
}

void RunForceUnmountReadAndDirBatch(DWORD timeout_ms, DWORD wait_ms) {
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\mdl_read.bin", std::vector<uint8_t>(kBlockSize, 0x33u));
  fs->SeedDirectory(L"\\mdl_dir");
  fs->SeedFile(L"\\mdl_dir\\child.txt", std::vector<uint8_t>(16u, 0x44u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Pre-open handles before hooking so CreateFileW cannot compete with parked
  // callbacks on 2-pull-thread (1-2 vCPU) hosts.
  auto read_handle = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      mount.Path(L"mdl_read.bin").c_str(), GENERIC_READ, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(read_handle->valid());
  auto dir_handle = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      mount.Path(L"mdl_dir").c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(dir_handle->valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  const DWORD self_pid = ::GetCurrentProcessId();
  auto gate_hook = [gate, self_pid](const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        (ctx.normalized_path == L"\\MDL_READ.BIN" ||
         ctx.normalized_path == L"\\MDL_DIR")) {
      gate->Enter();
    }
    return false;
  };
  fs->SetHook(FsOp::kRead, gate_hook);
  fs->SetHook(FsOp::kFindFiles, gate_hook);

  auto unmount_read_ok = std::make_shared<std::atomic<bool>>(true);
  auto unmount_dir_st = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  ScopedWorker read_worker(wait_ms);
  ScopedWorker dir_worker(wait_ms);
  {
    GateReleaseGuard guard{gate};
    ASSERT_TRUE(read_worker.Start([read_handle, unmount_read_ok] {
      VirtualBuffer buf(kBlockSize);
      DWORD bytes = 0;
      const bool ok = buf.ptr != nullptr &&
                      ::ReadFile(read_handle->get(), buf.ptr, kBlockSize,
                                 &bytes, nullptr) != FALSE;
      unmount_read_ok->store(ok, std::memory_order_release);
    }));
    ASSERT_TRUE(dir_worker.Start([dir_handle, unmount_dir_st] {
      fstest::nt::IoStatusBlock iosb{};
      alignas(uint64_t) uint8_t buf[512] = {};
      unmount_dir_st->store(
          fstest::core::Ntdll().NtQueryDirectoryFile(
              dir_handle->get(), nullptr, nullptr, nullptr, &iosb, buf,
              static_cast<ULONG>(sizeof(buf)),
              fstest::nt::FileInfoClass::FileBothDirectoryInformation, TRUE,
              nullptr, TRUE),
          std::memory_order_release);
    }));

    ASSERT_TRUE(gate->WaitForEntries(2, wait_ms));
    ASSERT_NE(GetDokanApi().RemoveMountPoint(mount.mount_point().c_str()),
              FALSE);
    ASSERT_TRUE(read_worker.Join(wait_ms));
    ASSERT_TRUE(dir_worker.Join(wait_ms));
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  }

  read_handle->reset();
  dir_handle->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_FALSE(unmount_read_ok->load(std::memory_order_acquire));
  EXPECT_FALSE(
      fstest::nt::NtSuccess(unmount_dir_st->load(std::memory_order_acquire)));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
}

void RunForceUnmountSecurityBatch(DWORD timeout_ms, DWORD wait_ms) {
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\mdl_sec.bin", std::vector<uint8_t>(kBlockSize, 0x55u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto sec_handle = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      mount.Path(L"mdl_sec.bin").c_str(), READ_CONTROL | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(sec_handle->valid());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  const DWORD self_pid = ::GetCurrentProcessId();
  fs->SetHook(FsOp::kGetFileSecurity, [gate, self_pid](const OpContext &ctx,
                                                       NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\MDL_SEC.BIN") {
      gate->Enter();
    }
    return false;
  });

  auto unmount_sec_st = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  ScopedWorker sec_worker(wait_ms);
  {
    GateReleaseGuard guard{gate};
    ASSERT_TRUE(sec_worker.Start([sec_handle, unmount_sec_st] {
      alignas(uint64_t) uint8_t buf[512] = {};
      ULONG needed = 0;
      unmount_sec_st->store(fstest::core::Ntdll().NtQuerySecurityObject(
                                sec_handle->get(), OWNER_SECURITY_INFORMATION,
                                buf, static_cast<ULONG>(sizeof(buf)), &needed),
                            std::memory_order_release);
    }));

    ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
    ASSERT_NE(GetDokanApi().RemoveMountPoint(mount.mount_point().c_str()),
              FALSE);
    ASSERT_TRUE(sec_worker.Join(wait_ms));
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  }

  sec_handle->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_FALSE(
      fstest::nt::NtSuccess(unmount_sec_st->load(std::memory_order_acquire)));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
}

TEST(CancelSuite, PendingMdlOperationsCancelAndForceUnmountCleanly) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\mdl_read.bin", std::vector<uint8_t>(kBlockSize, 0x33u));
  fs->SeedDirectory(L"\\mdl_dir");
  fs->SeedFile(L"\\mdl_dir\\child.txt", std::vector<uint8_t>(16u, 0x44u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_path = mount.Path(L"mdl_read.bin");
  const std::wstring dir_path = mount.Path(L"mdl_dir");
  const DWORD self_pid = ::GetCurrentProcessId();

  // Subcase A: Cancel pending ReadFile and NtQueryDirectoryFile (I/O-manager-
  // owned MDLs on DO_DIRECT_IO volumes, verifying Dokan leaves non-driver MDLs
  // intact under Driver Verifier), then time out a pending
  // NtQuerySecurityObject (driver-allocated MDL via DokanAllocateMdl /
  // DOKAN_MDL_ALLOCATED), which CancelSynchronousIo does not cancel.
  auto cancel_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(cancel_gate->valid());
  fs->TrackGate(cancel_gate);
  ScopedClearHooks clear_hooks{fs};
  auto gate_hook = [cancel_gate, self_pid](const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        (ctx.normalized_path == L"\\MDL_READ.BIN" ||
         ctx.normalized_path == L"\\MDL_DIR")) {
      cancel_gate->Enter();
    }
    return false;
  };
  fs->SetHook(FsOp::kRead, gate_hook);
  fs->SetHook(FsOp::kFindFiles, gate_hook);
  auto sec_reset_ok = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kGetFileSecurity, [cancel_gate, sec_reset_ok, self_pid](
                                          const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\MDL_READ.BIN") {
      if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
        sec_reset_ok->fetch_add(1, std::memory_order_acq_rel);
      }
      cancel_gate->Enter();
    }
    return false;
  });

  {
    fstest::core::UniqueHandle read_handle(::CreateFileW(
        file_path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(read_handle.valid());
    AsyncRequestGuard read_guard;
    read_guard.handle = read_handle.get();
    read_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
    ASSERT_TRUE(read_guard.req->valid());
    GateReleaseGuard guard{cancel_gate};
    DWORD bytes = 0;
    const BOOL ok = ::ReadFile(read_handle.get(), read_guard.req->buf.ptr,
                               kBlockSize, &bytes, &read_guard.req->ov);
    ASSERT_FALSE(ok);
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    read_guard.req->pending = true;
    ASSERT_TRUE(cancel_gate->WaitForEntries(1, wait_ms));
    ASSERT_NE(::CancelIoEx(read_handle.get(), &read_guard.req->ov), FALSE);
    DWORD err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(read_handle.get(), read_guard.req.get(),
                                    wait_ms, &err, &bytes));
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    cancel_gate->ReleaseAll();
    EXPECT_TRUE(cancel_gate->WaitForDrain(wait_ms));
  }

  EXPECT_EQ(cancel_gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(cancel_gate->Reset());
  ASSERT_NO_FATAL_FAILURE(
      VerifyCancelPendingDirectory(dir_path, cancel_gate, wait_ms));

  EXPECT_EQ(cancel_gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(cancel_gate->Reset());
  ASSERT_NO_FATAL_FAILURE(
      VerifyTimeoutPendingSecurity(file_path, cancel_gate, wait_ms));
  EXPECT_EQ(sec_reset_ok->load(std::memory_order_acquire), 1);
  EXPECT_EQ(cancel_gate->SafetyTimeoutCount(), 0);

  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // Subcase B: Force-unmount while pending MDL operations are in flight,
  // capped at <= 2 concurrent parked callbacks per mount so 1-2 vCPU hosts
  // (DOKAN_MAIN_PULL_THREAD_COUNT_MIN == 2) never starve pull threads.
  ASSERT_NO_FATAL_FAILURE(RunForceUnmountReadAndDirBatch(timeout_ms, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunForceUnmountSecurityBatch(timeout_ms, wait_ms));
}

struct RwOplockBreakFixture {
  fstest::core::UniqueHandle holder;
  AsyncRequestGuard break_guard;
  fstest::core::UniqueHandle peer;
};

void SetupRwOplockBreakToRead(
    const std::wstring &path, bool lock_holder_range, DWORD wait_ms,
    RwOplockBreakFixture *out,
    ULONG peer_create_options = FILE_NON_DIRECTORY_FILE |
                                FILE_NO_INTERMEDIATE_BUFFERING |
                                fstest::nt::kFileCompleteIfOplocked) {
  out->holder.reset(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(out->holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_TRUE(StartPendingOplockRequest(out->holder.get(), kOplockRw,
                                        &out->break_guard));
  if (lock_holder_range) {
    ASSERT_TRUE(RunByteRangeLockOverlappedSync(out->holder.get(), /*lock=*/true,
                                               0, kBlockSize, wait_ms));
  }

  // Opening a second handle with FILE_COMPLETE_IF_OPLOCKED initiates the
  // R|W -> R oplock break and lets the open proceed without waiting for ACK;
  // subsequent I/O on peer parks in FsRtlCheckOplock until holder acknowledges,
  // closes, or the IRP cancels.
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
  const ACCESS_MASK peer_access =
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
      ((peer_create_options & FILE_SYNCHRONOUS_IO_NONALERT) != 0 ? SYNCHRONIZE
                                                                 : 0);
  auto peer =
      OpenNtObject(nt_path, peer_access, kShareAll, peer_create_options);
  ASSERT_TRUE(peer.ok()) << fstest::core::FormatNtStatus(peer.status);
  out->peer = std::move(*peer.value);

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(out->holder.get(), out->break_guard.req.get(),
                                  wait_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_NO_FATAL_FAILURE(AssertOplockBreakOutput(out->break_guard.req->buf.ptr,
                                                  break_bytes, kOplockRw,
                                                  OPLOCK_LEVEL_CACHE_READ));
}

TEST(CancelSuite, CancelOplockParkedReadAndWrite) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock_cancel_rw.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x44u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  RwOplockBreakFixture fx;
  ASSERT_NO_FATAL_FAILURE(
      SetupRwOplockBreakToRead(mount.Path(L"oplock_cancel_rw.bin"),
                               /*lock_holder_range=*/false, wait_ms, &fx));

  // Arm counters after setup opens/break so post-create filter reads are
  // excluded.
  auto read_calls = std::make_shared<std::atomic<int>>(0);
  auto write_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kRead, [read_calls, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\OPLOCK_CANCEL_RW.BIN") {
          read_calls->fetch_add(1, std::memory_order_acq_rel);
        }
        return false;
      });
  fs->SetHook(
      FsOp::kWrite, [write_calls, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\OPLOCK_CANCEL_RW.BIN") {
          write_calls->fetch_add(1, std::memory_order_acq_rel);
        }
        return false;
      });

  AsyncRequestGuard read_guard;
  read_guard.handle = fx.peer.get();
  read_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(read_guard.req->valid());
  DWORD bytes = 0;
  ASSERT_FALSE(::ReadFile(fx.peer.get(), read_guard.req->buf.ptr, kBlockSize,
                          &bytes, &read_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  read_guard.req->pending = true;

  AsyncRequestGuard write_guard;
  write_guard.handle = fx.peer.get();
  write_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(write_guard.req->valid());
  std::memset(write_guard.req->buf.ptr, 0x55, kBlockSize);
  ASSERT_FALSE(::WriteFile(fx.peer.get(), write_guard.req->buf.ptr, kBlockSize,
                           &bytes, &write_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  write_guard.req->pending = true;

  // Confirm both IRPs stay parked in FsRtlCheckOplock without dispatching to
  // user mode before canceling.
  EXPECT_EQ(::WaitForSingleObject(read_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(write_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(read_calls->load(std::memory_order_acquire), 0);
  EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

  ASSERT_NE(::CancelIoEx(fx.peer.get(), &read_guard.req->ov), FALSE);
  ASSERT_NE(::CancelIoEx(fx.peer.get(), &write_guard.req->ov), FALSE);

  DWORD read_err = ERROR_SUCCESS;
  DWORD write_err = ERROR_SUCCESS;
  ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), read_guard.req.get(), wait_ms,
                                  &read_err, &bytes));
  EXPECT_EQ(read_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
  ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), write_guard.req.get(), wait_ms,
                                  &write_err, &bytes));
  EXPECT_EQ(write_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(fx.holder.get(), wait_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));
  EXPECT_EQ(read_calls->load(std::memory_order_acquire), 0);
  EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

  fx.peer.reset();
  fx.holder.reset();
  fs->ClearHooks();
  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_cancel_rw.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, ResumedReadAfterOplockBreakHonorsExclusiveByteRangeLock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock_read_lock.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x7Au));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"oplock_read_lock.bin");

  // Subcase A: Holder holds R|W + exclusive byte-range lock and ACKs break to
  // none -> resumed non-paging read must fail with ERROR_LOCK_VIOLATION and
  // zero FsOp::kRead dispatches; unlocking allows a subsequent read to succeed.
  {
    RwOplockBreakFixture fx;
    ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
        path, /*lock_holder_range=*/true, wait_ms, &fx));

    auto read_calls = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kRead, [read_calls, self_pid](const OpContext &ctx,
                                                    NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OPLOCK_READ_LOCK.BIN") {
        read_calls->fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    });

    AsyncRequestGuard read_guard;
    read_guard.handle = fx.peer.get();
    read_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
    ASSERT_TRUE(read_guard.req->valid());
    DWORD bytes = 0;
    ASSERT_FALSE(::ReadFile(fx.peer.get(), read_guard.req->buf.ptr, kBlockSize,
                            &bytes, &read_guard.req->ov));
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    read_guard.req->pending = true;
    EXPECT_EQ(::WaitForSingleObject(read_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT);
    EXPECT_EQ(read_calls->load(std::memory_order_acquire), 0);

    bool ack_out_untouched = false;
    const FsctlOutcome ack =
        AckOplockToNone(fx.holder.get(), wait_ms, &ack_out_untouched);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockAckToNoneOutput(ack, ack_out_untouched));

    DWORD read_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), read_guard.req.get(),
                                    wait_ms, &read_err, &bytes));
    EXPECT_EQ(read_err, static_cast<DWORD>(ERROR_LOCK_VIOLATION))
        << fstest::core::FormatWin32Error(read_err);
    EXPECT_EQ(bytes, 0u);
    EXPECT_EQ(read_calls->load(std::memory_order_acquire), 0);

    // Positive control: once unlocked, a non-paging read on peer succeeds.
    ASSERT_TRUE(RunByteRangeLockOverlappedSync(fx.holder.get(), /*lock=*/false,
                                               0, kBlockSize, wait_ms));
    AsyncRequestGuard control_guard;
    control_guard.handle = fx.peer.get();
    control_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
    ASSERT_TRUE(control_guard.req->valid());
    DWORD control_bytes = 0;
    const BOOL ok =
        ::ReadFile(fx.peer.get(), control_guard.req->buf.ptr, kBlockSize,
                   &control_bytes, &control_guard.req->ov);
    if (!ok) {
      ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
      control_guard.req->pending = true;
      DWORD control_err = ERROR_SUCCESS;
      ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), control_guard.req.get(),
                                      wait_ms, &control_err, &control_bytes));
      ASSERT_EQ(control_err, ERROR_SUCCESS)
          << fstest::core::FormatWin32Error(control_err);
    }
    EXPECT_EQ(control_bytes, kBlockSize);
    EXPECT_EQ(control_guard.req->bytes()[0], 0x7Au);
    EXPECT_GE(read_calls->load(std::memory_order_acquire), 1);
  }

  // Subcase B: Holder holds R|W + exclusive byte-range lock and closes its
  // handle instead of ACKing -> cleanup releases locks before resuming oplock
  // waiters, so the parked non-paging read succeeds and dispatches FsOp::kRead.
  {
    RwOplockBreakFixture fx;
    ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
        path, /*lock_holder_range=*/true, wait_ms, &fx));

    auto read_calls = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kRead, [read_calls, self_pid](const OpContext &ctx,
                                                    NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OPLOCK_READ_LOCK.BIN") {
        read_calls->fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    });

    AsyncRequestGuard read_guard;
    read_guard.handle = fx.peer.get();
    read_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
    ASSERT_TRUE(read_guard.req->valid());
    DWORD bytes = 0;
    ASSERT_FALSE(::ReadFile(fx.peer.get(), read_guard.req->buf.ptr, kBlockSize,
                            &bytes, &read_guard.req->ov));
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    read_guard.req->pending = true;
    EXPECT_EQ(::WaitForSingleObject(read_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT);
    EXPECT_EQ(read_calls->load(std::memory_order_acquire), 0);

    // Closing holder releases both its byte-range lock and its oplock.
    fx.holder.reset();

    DWORD read_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), read_guard.req.get(),
                                    wait_ms, &read_err, &bytes));
    EXPECT_EQ(read_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(read_err);
    EXPECT_EQ(bytes, kBlockSize);
    EXPECT_EQ(read_guard.req->bytes()[0], 0x7Au);
    EXPECT_GE(read_calls->load(std::memory_order_acquire), 1);
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_read_lock.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunResumedWriteAckConflictCase(const std::shared_ptr<ControllableFs> &fs,
                                    const ScopedMount &mount,
                                    const wchar_t *file_name,
                                    const wchar_t *normalized_path,
                                    DWORD write_len, uint8_t fill, DWORD neg_ms,
                                    DWORD wait_ms) {
  SCOPED_TRACE("write_len=" + std::to_string(write_len));
  constexpr uint8_t kSeedByte = 0x33u;
  const std::wstring fs_path = std::wstring(L"\\") + file_name;
  const std::wstring path = mount.Path(file_name);
  fs->SeedFile(fs_path, std::vector<uint8_t>(kBlockSize * 2, kSeedByte));

  const DWORD self_pid = ::GetCurrentProcessId();
  RwOplockBreakFixture fx;
  ASSERT_NO_FATAL_FAILURE(
      SetupRwOplockBreakToRead(path, /*lock_holder_range=*/true, wait_ms, &fx));

  auto write_calls = std::make_shared<std::atomic<int>>(0);
  const std::wstring expected_norm(normalized_path);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kWrite, [write_calls, self_pid, expected_norm](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == expected_norm) {
      write_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  AsyncRequestGuard write_guard;
  write_guard.handle = fx.peer.get();
  write_guard.req = std::make_unique<AsyncRequest>(write_len);
  ASSERT_TRUE(write_guard.req->valid());
  std::memset(write_guard.req->buf.ptr, fill, write_len);
  DWORD bytes = 0;
  ASSERT_FALSE(::WriteFile(fx.peer.get(), write_guard.req->buf.ptr, write_len,
                           &bytes, &write_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  write_guard.req->pending = true;
  EXPECT_EQ(::WaitForSingleObject(write_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(fx.holder.get(), wait_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));

  DWORD write_err = ERROR_SUCCESS;
  ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), write_guard.req.get(), wait_ms,
                                  &write_err, &bytes));
  EXPECT_EQ(write_err, static_cast<DWORD>(ERROR_LOCK_VIOLATION))
      << fstest::core::FormatWin32Error(write_err);
  EXPECT_EQ(bytes, 0u);
  EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(fs_path, &stored));
  ASSERT_EQ(stored.size(), kBlockSize * 2);
  EXPECT_TRUE(AllBytesEqual(stored.data(), stored.size(), kSeedByte));

  // Positive control: once unlocked, a non-paging write on peer succeeds.
  ASSERT_TRUE(RunByteRangeLockOverlappedSync(fx.holder.get(), /*lock=*/false, 0,
                                             kBlockSize, wait_ms));
  AsyncRequestGuard control_guard;
  control_guard.handle = fx.peer.get();
  control_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(control_guard.req->valid());
  std::memset(control_guard.req->buf.ptr, fill, kBlockSize);
  DWORD control_bytes = 0;
  const BOOL ok =
      ::WriteFile(fx.peer.get(), control_guard.req->buf.ptr, kBlockSize,
                  &control_bytes, &control_guard.req->ov);
  if (!ok) {
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    control_guard.req->pending = true;
    DWORD control_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), control_guard.req.get(),
                                    wait_ms, &control_err, &control_bytes));
    ASSERT_EQ(control_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(control_err);
  }
  EXPECT_EQ(control_bytes, kBlockSize);
  EXPECT_GE(write_calls->load(std::memory_order_acquire), 1);
}

TEST(CancelSuite, ResumedWriteAfterOplockBreakHonorsExclusiveByteRangeLock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock_write_lock_close.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x33u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Exercise both inline writes (resumed via DokanOplockComplete and checked by
  // DokanCheckResumedOplockIoLock) and MDL-backed staged large writes
  // (> EVENT_CONTEXT_MAX_SIZE with header, parked before staging, re-dispatched
  // via DokanRetryIrpAfterOplockBreak, and checked in DokanSubmitNonPagingWrite
  // where the local staged payload and budget charge are freed on conflict).
  ASSERT_NO_FATAL_FAILURE(RunResumedWriteAckConflictCase(
      fs, mount, L"oplock_write_lock_inline.bin",
      L"\\OPLOCK_WRITE_LOCK_INLINE.BIN", kBlockSize, 0x61u, neg_ms, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunResumedWriteAckConflictCase(
      fs, mount, L"oplock_write_lock_large.bin",
      L"\\OPLOCK_WRITE_LOCK_LARGE.BIN", DWORD{EVENT_CONTEXT_MAX_SIZE}, 0x62u,
      neg_ms, wait_ms));

  // Closing the holder releases byte-range locks before resuming oplock
  // waiters, so the parked non-paging write succeeds.
  {
    const std::wstring path = mount.Path(L"oplock_write_lock_close.bin");
    RwOplockBreakFixture fx;
    ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
        path, /*lock_holder_range=*/true, wait_ms, &fx));

    auto write_calls = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kWrite, [write_calls, self_pid](const OpContext &ctx,
                                                      NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OPLOCK_WRITE_LOCK_CLOSE.BIN") {
        write_calls->fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    });

    AsyncRequestGuard write_guard;
    write_guard.handle = fx.peer.get();
    write_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
    ASSERT_TRUE(write_guard.req->valid());
    std::memset(write_guard.req->buf.ptr, 0x63u, kBlockSize);
    DWORD bytes = 0;
    ASSERT_FALSE(::WriteFile(fx.peer.get(), write_guard.req->buf.ptr,
                             kBlockSize, &bytes, &write_guard.req->ov));
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    write_guard.req->pending = true;
    EXPECT_EQ(::WaitForSingleObject(write_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT);
    EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

    fx.holder.reset();

    DWORD write_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), write_guard.req.get(),
                                    wait_ms, &write_err, &bytes));
    EXPECT_EQ(write_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(write_err);
    EXPECT_EQ(bytes, kBlockSize);
    EXPECT_GE(write_calls->load(std::memory_order_acquire), 1);
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_write_lock.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct SyncLockWorkerState {
  fstest::core::UniqueHandle handle;
  DWORD offset = 0;
  DWORD length = 0;
  fstest::core::UniqueHandle entering;
  fstest::core::UniqueHandle done;
  std::atomic<bool> ok{false};
  std::atomic<DWORD> err{ERROR_SUCCESS};
};

void StartSyncLockWorker(fstest::core::UniqueHandle handle, DWORD offset,
                         DWORD length, DWORD wait_ms, ScopedWorker *worker,
                         std::shared_ptr<SyncLockWorkerState> *state_out) {
  auto state = std::make_shared<SyncLockWorkerState>();
  state->handle = std::move(handle);
  state->offset = offset;
  state->length = length;
  state->entering.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  state->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                   /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(state->entering.valid() && state->done.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_TRUE(worker->Start([state] {
    OVERLAPPED ov{};
    ov.Offset = state->offset;
    ::SetLastError(ERROR_SUCCESS);
    ::SetEvent(state->entering.get());
    const BOOL locked =
        ::LockFileEx(state->handle.get(),
                     LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                     /*dwReserved=*/0, state->length,
                     /*nNumberOfBytesToLockHigh=*/0, &ov);
    const DWORD err = locked ? ERROR_SUCCESS : ::GetLastError();
    state->ok.store(locked != FALSE, std::memory_order_release);
    state->err.store(err, std::memory_order_release);
    ::SetEvent(state->done.get());
  })) << fstest::core::FormatWin32Error(worker->last_error());
  ASSERT_EQ(::WaitForSingleObject(state->entering.get(), wait_ms),
            WAIT_OBJECT_0);
  *state_out = std::move(state);
}

// RAII guard for an overlapped request whose originating handle is closed
// before completion (so CancelIoEx can no longer be issued). Declare before
// the owning fixture so unwind closes the oplock holder first, then drains or
// safely abandons the heap OVERLAPPED without UAF.
struct ClosedHandleOverlappedGuard {
  std::unique_ptr<AsyncRequest> req;
  DWORD drain_timeout_ms = 0;

  ClosedHandleOverlappedGuard(std::unique_ptr<AsyncRequest> request,
                              DWORD timeout_ms) noexcept
      : req(std::move(request)), drain_timeout_ms(timeout_ms) {}
  ~ClosedHandleOverlappedGuard() { DrainOrAbandon(); }

  ClosedHandleOverlappedGuard(const ClosedHandleOverlappedGuard &) = delete;
  ClosedHandleOverlappedGuard &operator=(const ClosedHandleOverlappedGuard &) =
      delete;

  bool WaitAndDisarm(DWORD timeout_ms, NTSTATUS *status_out) noexcept {
    if (req == nullptr || !req->pending || !req->event.valid()) {
      return false;
    }
    if (::WaitForSingleObject(req->event.get(), timeout_ms) != WAIT_OBJECT_0) {
      return false;
    }
    const NTSTATUS status = static_cast<NTSTATUS>(req->ov.Internal);
    if (status == STATUS_PENDING) {
      return false;
    }
    req->pending = false;
    if (status_out != nullptr) {
      *status_out = status;
    }
    return true;
  }

  void DrainOrAbandon() noexcept {
    if (req == nullptr || !req->pending) {
      return;
    }
    if (req->event.valid() &&
        ::WaitForSingleObject(req->event.get(), drain_timeout_ms) ==
            WAIT_OBJECT_0 &&
        static_cast<NTSTATUS>(req->ov.Internal) != STATUS_PENDING) {
      req->pending = false;
      return;
    }
    MarkHarnessLeaked();
    RecordFatalTeardownFailure();
    static_cast<void>(req.release());
  }
};

void RunLevel1AckWithParkedWorkerLock(
    const std::wstring &path, bool user_mode_locks,
    const std::shared_ptr<std::atomic<int>> &lock_calls, DWORD neg_ms,
    DWORD wait_ms) {
  SCOPED_TRACE("Level1AckWithParkedWorkerLock");
  lock_calls->store(0, std::memory_order_release);

  // Declare lock_state and worker before holder so early unwind closes holder
  // first (releasing the oplock), joins/cancels worker second, and keeps peer
  // alive inside lock_state until the worker finishes.
  std::shared_ptr<SyncLockWorkerState> lock_state;
  ScopedWorker worker(wait_ms);
  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard l1_guard;
  l1_guard.handle = holder.get();
  l1_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(l1_guard.req->valid());
  DWORD bytes = 0;
  ASSERT_FALSE(::DeviceIoControl(holder.get(), FSCTL_REQUEST_OPLOCK_LEVEL_1,
                                 nullptr, 0, nullptr, 0, &bytes,
                                 &l1_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  l1_guard.req->pending = true;

  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
  auto peer = OpenNtObject(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
          fstest::nt::kFileCompleteIfOplocked);
  ASSERT_TRUE(peer.ok()) << fstest::core::FormatNtStatus(peer.status);

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), l1_guard.req.get(), wait_ms,
                                  &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);

  ASSERT_NO_FATAL_FAILURE(StartSyncLockWorker(std::move(*peer.value),
                                              /*offset=*/0, kBlockSize, wait_ms,
                                              &worker, &lock_state));

  // Verify the worker stays parked in FsRtlCheckOplock without deadlocking A.
  EXPECT_EQ(::WaitForSingleObject(lock_state->done.get(), neg_ms),
            WAIT_TIMEOUT);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }

  // Previously deadlocked: B held Fcb->MainResource exclusively inside
  // synchronous DokanCheckOplock while A's ACK needed Fcb->MainResource shared.
  const FsctlOutcome ack =
      SendFsctlBounded(holder.get(), FSCTL_OPLOCK_BREAK_ACKNOWLEDGE, nullptr, 0,
                       nullptr, 0, wait_ms);
  ASSERT_TRUE(ack.succeeded_strict())
      << "FSCTL_OPLOCK_BREAK_ACKNOWLEDGE failed (timed_out=" << ack.timed_out
      << "): " << fstest::core::FormatNtStatus(ack.status);

  ASSERT_TRUE(worker.Join(wait_ms))
      << fstest::core::FormatWin32Error(worker.last_error());
  EXPECT_TRUE(lock_state->ok.load(std::memory_order_acquire))
      << fstest::core::FormatWin32Error(
             lock_state->err.load(std::memory_order_acquire));
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 1);
  }

  OVERLAPPED unlock_ov{};
  ASSERT_NE(::UnlockFileEx(lock_state->handle.get(), /*dwReserved=*/0,
                           kBlockSize, 0, &unlock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
}

void RunRwCloseWithParkedWorkerLock(
    const std::wstring &path, bool user_mode_locks,
    const std::shared_ptr<std::atomic<int>> &lock_calls, DWORD neg_ms,
    DWORD wait_ms) {
  SCOPED_TRACE("RwCloseWithParkedWorkerLock");
  lock_calls->store(0, std::memory_order_release);

  // Declare lock_state and worker before fx so early unwind closes fx.holder
  // first (peer is moved into lock_state) and joins worker while peer stays
  // valid.
  std::shared_ptr<SyncLockWorkerState> lock_state;
  ScopedWorker worker(wait_ms);
  RwOplockBreakFixture fx;
  ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
      path, /*lock_holder_range=*/false, wait_ms, &fx,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
          fstest::nt::kFileCompleteIfOplocked));

  // On user-mode lock mounts, test offset >= 4096 (initial AllocationSize) to
  // prove DokanDispatchLock breaks oplocks regardless of AllocationSize.
  const DWORD lock_offset = user_mode_locks ? kBlockSize : 0u;
  ASSERT_NO_FATAL_FAILURE(StartSyncLockWorker(std::move(fx.peer), lock_offset,
                                              kBlockSize, wait_ms, &worker,
                                              &lock_state));

  EXPECT_EQ(::WaitForSingleObject(lock_state->done.get(), neg_ms),
            WAIT_TIMEOUT);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }

  // Closing holder invokes DokanExecuteCleanup (Fcb->MainResource exclusive),
  // which must not deadlock against the parked lock IRP.
  fx.holder.reset();

  ASSERT_TRUE(worker.Join(wait_ms))
      << fstest::core::FormatWin32Error(worker.last_error());
  EXPECT_TRUE(lock_state->ok.load(std::memory_order_acquire))
      << fstest::core::FormatWin32Error(
             lock_state->err.load(std::memory_order_acquire));
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 1);
  }

  OVERLAPPED unlock_ov{};
  unlock_ov.Offset = lock_offset;
  ASSERT_NE(::UnlockFileEx(lock_state->handle.get(), /*dwReserved=*/0,
                           kBlockSize, 0, &unlock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
}

void RunOverlappedLockResumesAfterOplockBreak(
    const std::wstring &path, bool user_mode_locks, bool close_holder,
    const std::shared_ptr<std::atomic<int>> &lock_calls, DWORD neg_ms,
    DWORD wait_ms) {
  SCOPED_TRACE(close_holder ? "OverlappedLockResumeAfterClose"
                            : "OverlappedLockResumeAfterAck");
  lock_calls->store(0, std::memory_order_release);

  RwOplockBreakFixture fx;
  ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
      path, /*lock_holder_range=*/false, wait_ms, &fx));

  const DWORD lock_offset = user_mode_locks ? kBlockSize : 0u;
  AsyncRequestGuard lock_guard;
  lock_guard.handle = fx.peer.get();
  lock_guard.req = std::make_unique<AsyncRequest>(64, lock_offset);
  ASSERT_TRUE(lock_guard.req->valid());
  ASSERT_FALSE(::LockFileEx(
      fx.peer.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
      /*dwReserved=*/0, kBlockSize, /*nNumberOfBytesToLockHigh=*/0,
      &lock_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  lock_guard.req->pending = true;

  // Deterministic submission proof: LockFileEx returned ERROR_IO_PENDING and
  // its completion event remains unsignaled while holder's break is un-acked.
  EXPECT_EQ(::WaitForSingleObject(lock_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }

  if (close_holder) {
    fx.holder.reset();
  } else {
    bool ack_out_untouched = false;
    const FsctlOutcome ack =
        AckOplockToNone(fx.holder.get(), wait_ms, &ack_out_untouched);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockAckToNoneOutput(ack, ack_out_untouched));
  }

  DWORD lock_err = ERROR_SUCCESS;
  DWORD bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), lock_guard.req.get(), wait_ms,
                                  &lock_err, &bytes));
  EXPECT_EQ(lock_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(lock_err);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 1);
  }
  ASSERT_TRUE(RunByteRangeLockOverlappedSync(fx.peer.get(), /*lock=*/false,
                                             lock_offset, kBlockSize, wait_ms));
}

void RunCancelParkedOverlappedLock(
    const std::wstring &path, bool user_mode_locks,
    const std::shared_ptr<std::atomic<int>> &lock_calls, DWORD neg_ms,
    DWORD wait_ms) {
  SCOPED_TRACE("CancelParkedOverlappedLock");
  lock_calls->store(0, std::memory_order_release);

  RwOplockBreakFixture fx;
  ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
      path, /*lock_holder_range=*/false, wait_ms, &fx));

  AsyncRequestGuard lock_guard;
  lock_guard.handle = fx.peer.get();
  lock_guard.req = std::make_unique<AsyncRequest>(64);
  ASSERT_TRUE(lock_guard.req->valid());
  ASSERT_FALSE(::LockFileEx(
      fx.peer.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
      /*dwReserved=*/0, kBlockSize, /*nNumberOfBytesToLockHigh=*/0,
      &lock_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  lock_guard.req->pending = true;

  EXPECT_EQ(::WaitForSingleObject(lock_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }

  ASSERT_NE(::CancelIoEx(fx.peer.get(), &lock_guard.req->ov), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  DWORD lock_err = ERROR_SUCCESS;
  DWORD bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(fx.peer.get(), lock_guard.req.get(), wait_ms,
                                  &lock_err, &bytes));
  EXPECT_EQ(lock_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
      << fstest::core::FormatWin32Error(lock_err);

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(fx.holder.get(), wait_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }
}

void RunClosePeerWhileLockParkedRejectsPostCleanup(
    const std::wstring &path, bool user_mode_locks,
    const std::shared_ptr<std::atomic<int>> &lock_calls, DWORD neg_ms,
    DWORD wait_ms) {
  SCOPED_TRACE("ClosePeerWhileLockParkedRejectsPostCleanup");
  lock_calls->store(0, std::memory_order_release);

  ClosedHandleOverlappedGuard lock_guard(std::make_unique<AsyncRequest>(64),
                                         wait_ms);
  ASSERT_TRUE(lock_guard.req->valid());

  RwOplockBreakFixture fx;
  ASSERT_NO_FATAL_FAILURE(SetupRwOplockBreakToRead(
      path, /*lock_holder_range=*/false, wait_ms, &fx));

  ASSERT_FALSE(::LockFileEx(
      fx.peer.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
      /*dwReserved=*/0, kBlockSize, /*nNumberOfBytesToLockHigh=*/0,
      &lock_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  lock_guard.req->pending = true;

  EXPECT_EQ(::WaitForSingleObject(lock_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }

  // Closing peer sends IRP_MJ_CLEANUP (setting FO_CLEANUP_COMPLETE on peer's
  // FILE_OBJECT) while the overlapped lock IRP remains parked in FsRtl.
  fx.peer.reset();

  bool ack_out_untouched = false;
  const FsctlOutcome ack =
      AckOplockToNone(fx.holder.get(), wait_ms, &ack_out_untouched);
  ASSERT_NO_FATAL_FAILURE(AssertOplockAckToNoneOutput(ack, ack_out_untouched));

  NTSTATUS lock_status = STATUS_PENDING;
  ASSERT_TRUE(lock_guard.WaitAndDisarm(wait_ms, &lock_status))
      << "Parked lock IRP did not complete after peer close + ACK";
  EXPECT_EQ(lock_status, STATUS_FILE_CLOSED)
      << fstest::core::FormatNtStatus(lock_status);
  if (user_mode_locks) {
    EXPECT_EQ(lock_calls->load(std::memory_order_acquire), 0);
  }
}

TEST(CancelSuite, LockControlWaitsAsynchronouslyForOplockBreak) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();

  for (bool user_mode_locks : {false, true}) {
    SCOPED_TRACE(user_mode_locks ? "user_mode_locks" : "kernel_locks");
    auto fs = ControllableFs::Create(L"AsyncLockOplockVol");
    fs->SeedFile(L"\\oplock_lock.bin",
                 std::vector<uint8_t>(kBlockSize * 2, 0x6Cu));

    auto lock_calls = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    if (user_mode_locks) {
      fs->SetHook(FsOp::kLockFile, [lock_calls, self_pid](const OpContext &ctx,
                                                          NTSTATUS *st) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\OPLOCK_LOCK.BIN") {
          lock_calls->fetch_add(1, std::memory_order_acq_rel);
        }
        *st = STATUS_SUCCESS;
        return true;
      });
      fs->SetHook(FsOp::kUnlockFile, [](const OpContext &, NTSTATUS *st) {
        *st = STATUS_SUCCESS;
        return true;
      });
    }

    MountConfig cfg = MakeLongIrpTimeoutConfig(wait_ms);
    cfg.extra_options = user_mode_locks ? DOKAN_OPTION_FILELOCK_USER_MODE : 0;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(L"oplock_lock.bin");
    ASSERT_NO_FATAL_FAILURE(RunLevel1AckWithParkedWorkerLock(
        path, user_mode_locks, lock_calls, neg_ms, wait_ms));
    ASSERT_NO_FATAL_FAILURE(RunRwCloseWithParkedWorkerLock(
        path, user_mode_locks, lock_calls, neg_ms, wait_ms));
    ASSERT_NO_FATAL_FAILURE(RunOverlappedLockResumesAfterOplockBreak(
        path, user_mode_locks, /*close_holder=*/false, lock_calls, neg_ms,
        wait_ms));
    ASSERT_NO_FATAL_FAILURE(RunOverlappedLockResumesAfterOplockBreak(
        path, user_mode_locks, /*close_holder=*/true, lock_calls, neg_ms,
        wait_ms));
    ASSERT_NO_FATAL_FAILURE(RunCancelParkedOverlappedLock(
        path, user_mode_locks, lock_calls, neg_ms, wait_ms));
    ASSERT_NO_FATAL_FAILURE(RunClosePeerWhileLockParkedRejectsPostCleanup(
        path, user_mode_locks, lock_calls, neg_ms, wait_ms));

    fs->ClearHooks();
    ASSERT_NO_FATAL_FAILURE(
        AssertHealthyVolume(mount, L"post_async_lock_oplock.txt"));
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

constexpr UCHAR kRawIrpMjCreate = 0x00u;
constexpr UCHAR kRawIrpMjClose = 0x02u;
constexpr UCHAR kRawIrpMjCleanup = 0x12u;
constexpr ULONG kRawFileOpened = 1u;

bool ExtractCreateEventFileName(const EVENT_CONTEXT *ev,
                                std::wstring *name_out) {
  const ULONG ev_len = ev->Length;
  const ULONG hdr_size = ev->HeaderSize;
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > ev_len ||
      (name_len % sizeof(WCHAR)) != 0) {
    return false;
  }
  if (name_len == 0) {
    if (name_off != 0) {
      return false;
    }
    name_out->clear();
    return true;
  }
  if (name_off < hdr_size || name_off > ev_len ||
      name_len > ev_len - name_off) {
    return false;
  }
  name_out->assign(name_len / sizeof(WCHAR), L'\0');
  const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
  std::memcpy(name_out->data(), src, name_len);
  return true;
}

bool EqualsIgnoreCaseWide(std::wstring_view actual,
                          std::wstring_view expected) {
  if (actual.size() != expected.size()) {
    return false;
  }
  for (size_t i = 0; i < actual.size(); ++i) {
    WCHAR a = actual[i];
    WCHAR b = expected[i];
    if (a >= L'a' && a <= L'z') {
      a = static_cast<WCHAR>(a - L'a' + L'A');
    }
    if (b >= L'a' && b <= L'z') {
      b = static_cast<WCHAR>(b - L'a' + L'A');
    }
    if (a != b) {
      return false;
    }
  }
  return true;
}

void HandleRawEventNoKeepalive(HANDLE disk, const EVENT_CONTEXT *ev,
                               HANDLE create_entered, DWORD timeout_ms) {
  if (ev->SerialNumber == 0u || ev->MajorFunction == kRawIrpMjClose ||
      ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return;
  }
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = ev->SerialNumber;
  reply.Status = STATUS_NOT_IMPLEMENTED;

  EVENT_CONTEXT orphan_out{};
  void *out_ptr = nullptr;
  ULONG out_len = 0u;
  if (ev->MajorFunction == kRawIrpMjCreate) {
    std::wstring name;
    if (ExtractCreateEventFileName(ev, &name) &&
        EqualsIgnoreCaseWide(name, L"\\CANCEL_NO_KEEPALIVE.BIN")) {
      ::SetEvent(create_entered);
      return;
    }
    reply.Flags = DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
    reply.Status = STATUS_SUCCESS;
    reply.Context = 1;
    reply.Operation.Create.Information = kRawFileOpened;
    out_ptr = &orphan_out;
    out_len = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  } else if (ev->MajorFunction == kRawIrpMjCleanup) {
    reply.Status = STATUS_SUCCESS;
  }
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                                     sizeof(reply), out_ptr, out_len,
                                     timeout_ms));
}

struct RawNoKeepaliveState {
  fstest::core::UniqueHandle pump_disk;
  fstest::core::UniqueHandle create_entered;
  fstest::core::UniqueHandle create_done;
  std::atomic<bool> stop{false};
  std::atomic<DWORD> create_err{ERROR_SUCCESS};
};

void RunRawNoKeepalivePullLoop(
    const std::shared_ptr<RawNoKeepaliveState> &state, DWORD timeout_ms) {
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 200;
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 4u, 0);

  while (!state->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome pull =
        SendFsctlBounded(state->pump_disk.get(), FSCTL_EVENT_PROCESS_N_PULL,
                         &pull_in, sizeof(pull_in), out_buf.data(),
                         static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (!pull.ok()) {
      break;
    }
    if (!pull.succeeded_strict() || pull.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    size_t offset = 0;
    while (offset + sizeof(EVENT_CONTEXT) <= pull.information) {
      const auto *ev =
          reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data() + offset);
      if (ev->Length < sizeof(EVENT_CONTEXT) ||
          ev->Length > pull.information - offset) {
        break;
      }
      HandleRawEventNoKeepalive(state->pump_disk.get(), ev,
                                state->create_entered.get(), timeout_ms);
      offset += ev->Length;
    }
  }
}

TEST(CancelSuite, CancelSynchronousCreateWithoutKeepaliveDoesNotUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  // Start a raw volume without calling FSCTL_ACTIVATE_KEEPALIVE so
  // Dcb->KeepAliveFileObject remains NULL.
  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  // Arm Vcb->HasEventWait synchronously before opening any file so
  // DokanDispatchCreate never takes the pre-start dummy-handle path.
  EVENT_INFORMATION arm_probe{};
  arm_probe.Length = sizeof(arm_probe);
  arm_probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  const FsctlOutcome armed =
      SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                       &arm_probe, sizeof(arm_probe), nullptr, 0, timeout_ms);
  ASSERT_TRUE(armed.succeeded_strict())
      << "Failed to arm HasEventWait: "
      << fstest::core::FormatNtStatus(armed.status);

  auto state = std::make_shared<RawNoKeepaliveState>();
  auto pump_open = OpenNtObject(
      KernelDeviceToNtPath(session.info().device_name),
      FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      /*create_options=*/0);
  ASSERT_TRUE(pump_open.ok()) << fstest::core::FormatNtStatus(pump_open.status);
  state->pump_disk = std::move(*pump_open.value);
  state->create_entered.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                             /*bInitialState=*/FALSE, nullptr));
  state->create_done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                          /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(state->create_entered.valid() && state->create_done.valid());

  const std::wstring cancel_path =
      slot.mount_point() + L"\\cancel_no_keepalive.bin";
  const std::wstring probe_path =
      slot.mount_point() + L"\\post_cancel_open.bin";

  {
    ScopedWorker pull_worker(timeout_ms);
    ScopedWorker create_worker(timeout_ms);
    RawSessionStopGuard stop_guard(
        &session, std::shared_ptr<std::atomic<bool>>(state, &state->stop),
        timeout_ms);

    ASSERT_TRUE(pull_worker.Start(
        [state, timeout_ms] { RunRawNoKeepalivePullLoop(state, timeout_ms); }));

    ASSERT_TRUE(create_worker.Start([cancel_path, state] {
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle h(
          ::CreateFileW(cancel_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      state->create_err.store(h.valid() ? ERROR_SUCCESS : ::GetLastError(),
                              std::memory_order_release);
      ::SetEvent(state->create_done.get());
    }));

    ASSERT_EQ(::WaitForSingleObject(state->create_entered.get(), timeout_ms),
              WAIT_OBJECT_0);
    const auto cancel_res = CancelSyncUntilDone(
        create_worker.native_handle(), state->create_done.get(), timeout_ms);
    ASSERT_TRUE(cancel_res);
    ASSERT_TRUE(create_worker.Join(timeout_ms));
    EXPECT_EQ(state->create_err.load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_OPERATION_ABORTED));

    // Wait across a negative-wait window so any regressed asynchronous
    // DokanDeferredReleaseWorkItem unmount would be observed before probing.
    EXPECT_FALSE(WaitUntilMountAbsent(slot.mount_point(),
                                      GetTestConfig().negative_wait_ms))
        << "Volume unmounted asynchronously after canceled Create without "
           "keepalive";
    EXPECT_TRUE(FindActiveMountPoint(slot.mount_point(), nullptr, &error))
        << error;
    fstest::core::UniqueHandle probe(
        ::CreateFileW(probe_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(probe.valid())
        << "Volume failed subsequent open after canceled Create without "
           "keepalive: "
        << fstest::core::FormatWin32Error(::GetLastError());
    probe.reset();

    state->stop.store(true, std::memory_order_release);
    stop_guard.ReleaseNow();
    ASSERT_TRUE(pull_worker.Join(timeout_ms));
  }

  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

struct CancelResetRaceState {
  fstest::core::UniqueHandle entered;
  fstest::core::UniqueHandle done;
  fstest::core::UniqueHandle hook_exited;
  std::atomic<bool> stop_reset{false};
  std::atomic<bool> hook_entered{false};
  std::atomic<bool> safety_timeout_hit{false};
  std::atomic<int> reset_calls{0};
  std::atomic<NTSTATUS> result_status{STATUS_SUCCESS};
  std::atomic<ULONG_PTR> result_info{99u};
};

struct AtomicBoolSetGuard {
  std::shared_ptr<CancelResetRaceState> state;
  ~AtomicBoolSetGuard() {
    if (state) {
      state->stop_reset.store(true, std::memory_order_release);
    }
  }
};

struct EventSignalGuard {
  HANDLE event = nullptr;
  ~EventSignalGuard() {
    if (event != nullptr) {
      ::SetEvent(event);
    }
  }
};

void RunCancelResetTimeoutRaceIteration(
    const ScopedMount &mount, const std::shared_ptr<ControllableFs> &fs,
    int iteration, DWORD timeout_ms) {
  SCOPED_TRACE(iteration);
  const DWORD self_pid = ::GetCurrentProcessId();
  const DWORD safety_ms = ClampGateSafetyTimeoutMs(timeout_ms);
  const std::wstring leaf =
      L"cancel_reset_race_" + std::to_wstring(iteration) + L".bin";
  const std::wstring key =
      L"\\CANCEL_RESET_RACE_" + std::to_wstring(iteration) + L".BIN";
  const std::wstring nt_path =
      fstest::core::VerbatimToNtPath(mount.Path(leaf.c_str()));

  auto state = std::make_shared<CancelResetRaceState>();
  state->entered.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  state->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                   /*bInitialState=*/FALSE, nullptr));
  state->hook_exited.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                          /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(state->entered.valid() && state->done.valid() &&
              state->hook_exited.valid());

  ScopedClearHooks clear_hooks{fs};
  AtomicBoolSetGuard stop_guard{state};
  fs->SetHook(FsOp::kCreate, [key, self_pid, safety_ms, state](
                                 const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        ctx.normalized_path != key) {
      return false;
    }
    EventSignalGuard exit_guard{state->hook_exited.get()};
    state->hook_entered.store(true, std::memory_order_release);
    if (GetDokanApi().ResetTimeout(/*timeout=*/60000u, ctx.file_info) !=
        FALSE) {
      state->reset_calls.fetch_add(1, std::memory_order_acq_rel);
    }
    ::SetEvent(state->entered.get());
    const ULONGLONG deadline = ::GetTickCount64() + safety_ms;
    while (!state->stop_reset.load(std::memory_order_acquire)) {
      if (::GetTickCount64() >= deadline) {
        state->safety_timeout_hit.store(true, std::memory_order_release);
        break;
      }
      if (GetDokanApi().ResetTimeout(/*timeout=*/60000u, ctx.file_info) !=
          FALSE) {
        state->reset_calls.fetch_add(1, std::memory_order_acq_rel);
      }
      ::SwitchToThread();
    }
    return false;
  });

  ScopedWorker opener(timeout_ms);
  ASSERT_TRUE(opener.Start([nt_path, state] {
    auto res =
        OpenNtObject(nt_path, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    state->result_status.store(res.status, std::memory_order_release);
    state->result_info.store(res.information, std::memory_order_release);
    ::SetEvent(state->done.get());
  }));

  const DWORD entered_rc =
      ::WaitForSingleObject(state->entered.get(), timeout_ms);
  ::testing::AssertionResult cancel_res = ::testing::AssertionFailure()
                                          << "Create callback was never "
                                             "entered";
  if (entered_rc == WAIT_OBJECT_0) {
    cancel_res = CancelSyncUntilDone(opener.native_handle(), state->done.get(),
                                     timeout_ms);
  }
  state->stop_reset.store(true, std::memory_order_release);
  const bool joined = opener.Join(timeout_ms);
  if (state->hook_entered.load(std::memory_order_acquire)) {
    EXPECT_EQ(::WaitForSingleObject(state->hook_exited.get(), timeout_ms),
              WAIT_OBJECT_0);
  }
  fs->ClearHooks();

  ASSERT_TRUE(cancel_res);
  ASSERT_TRUE(joined);
  EXPECT_FALSE(state->safety_timeout_hit.load(std::memory_order_acquire));
  EXPECT_GT(state->reset_calls.load(std::memory_order_acquire), 0);
  EXPECT_EQ(state->result_status.load(std::memory_order_acquire),
            STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(
             state->result_status.load(std::memory_order_acquire));
  EXPECT_EQ(state->result_info.load(std::memory_order_acquire), 0u);
}

TEST(CancelSuite, ResetTimeoutDoesNotMaskCanceledCreate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Control: ordinary non-canceled Create timeout returns
  // STATUS_INSUFFICIENT_RESOURCES with information 0.
  {
    auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    auto reset_ok = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kCreate, [gate, reset_ok, self_pid](const OpContext &ctx,
                                                          NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\CREATE_TIMEOUT_CONTROL.BIN") {
        if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        gate->Enter();
      }
      return false;
    });

    const std::wstring control_nt = fstest::core::VerbatimToNtPath(
        mount.Path(L"create_timeout_control.bin"));
    auto status_out = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
    auto info_out = std::make_shared<std::atomic<ULONG_PTR>>(99u);
    ScopedWorker opener(wait_ms);
    GateReleaseGuard gate_guard{gate};
    ASSERT_TRUE(opener.Start([control_nt, status_out, info_out] {
      auto res =
          OpenNtObject(control_nt, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                       FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      status_out->store(res.status, std::memory_order_release);
      info_out->store(res.information, std::memory_order_release);
    }));

    const bool entered = gate->WaitForEntries(1, wait_ms);
    const bool joined = entered && opener.Join(wait_ms);
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(wait_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
    fs->ClearHooks();
    if (!joined) {
      ASSERT_TRUE(opener.Join(wait_ms));
    }
    ASSERT_TRUE(entered);
    EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 1);
    EXPECT_EQ(status_out->load(std::memory_order_acquire),
              STATUS_INSUFFICIENT_RESOURCES)
        << fstest::core::FormatNtStatus(
               status_out->load(std::memory_order_acquire));
    EXPECT_EQ(info_out->load(std::memory_order_acquire), 0u);
  }

  // Cap at 8 iterations so large --iterations stress runs stay bounded while
  // still honoring smaller --iterations values (including --iterations=1).
  const int race_iters = std::min(GetTestConfig().iterations, 8);
  for (int i = 0; i < race_iters; ++i) {
    ASSERT_NO_FATAL_FAILURE(
        RunCancelResetTimeoutRaceIteration(mount, fs, i, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_reset_cancel_race.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

void AssertLegacyExclusiveOplocksDenied(HANDLE handle, DWORD wait_ms) {
  const struct {
    ULONG code;
    const char *name;
  } kLegacyCodes[] = {
      {fstest::nt::kFsctlRequestBatchOplock, "FSCTL_REQUEST_BATCH_OPLOCK"},
      {fstest::nt::kFsctlRequestOplockLevel1, "FSCTL_REQUEST_OPLOCK_LEVEL_1"},
      {fstest::nt::kFsctlRequestFilterOplock, "FSCTL_REQUEST_FILTER_OPLOCK"},
  };
  for (const auto &entry : kLegacyCodes) {
    const FsctlOutcome res =
        SendFsctlBounded(handle, entry.code, nullptr, 0, nullptr, 0, wait_ms);
    EXPECT_FALSE(res.timed_out) << entry.name << " was granted";
    EXPECT_EQ(res.status, fstest::nt::kStatusOplockNotGranted)
        << entry.name << ": " << fstest::core::FormatNtStatus(res.status);
  }
}

void AssertExclusiveOplockDenied(HANDLE handle, DWORD wait_ms) {
  AssertLegacyExclusiveOplocksDenied(handle, wait_ms);

  const DWORD kExclusiveLevels[] = {kOplockRw, kOplockRwh};
  for (DWORD level : kExclusiveLevels) {
    REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
    in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
    in_buf.StructureLength = sizeof(in_buf);
    in_buf.RequestedOplockLevel = level;
    in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
    REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
    const FsctlOutcome res =
        SendFsctlBounded(handle, fstest::nt::kFsctlRequestOplock, &in_buf,
                         static_cast<ULONG>(sizeof(in_buf)), &out_buf,
                         static_cast<ULONG>(sizeof(out_buf)), wait_ms);
    EXPECT_FALSE(res.timed_out) << "FSCTL_REQUEST_OPLOCK level=0x" << std::hex
                                << level << " was unexpectedly granted";
    EXPECT_EQ(res.status, fstest::nt::kStatusOplockNotGranted)
        << "level=0x" << std::hex << level << ": "
        << fstest::core::FormatNtStatus(res.status);
  }
}

void AssertExclusiveRwhOplockGranted(HANDLE handle) {
  AsyncRequestGuard guard;
  ASSERT_TRUE(StartPendingOplockRequest(handle, kOplockRwh, &guard));
  guard.CancelAndDrain();
}

struct SyncOpenerResult {
  fstest::core::UniqueHandle handle;
  std::atomic<DWORD> err{ERROR_SUCCESS};
};

void StartReadOpenWorker(const std::wstring &path, ScopedWorker *opener,
                         const std::shared_ptr<SyncOpenerResult> &result) {
  ASSERT_TRUE(opener->Start([path, result] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(
        ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (h.valid()) {
      result->handle = std::move(h);
      result->err.store(ERROR_SUCCESS, std::memory_order_release);
    } else {
      result->err.store(::GetLastError(), std::memory_order_release);
    }
  })) << fstest::core::FormatWin32Error(opener->last_error());
}

void RunInFlightCreateCompletionVsExclusiveOplock(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key, bool fail_create,
    DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring path = mount.Path(rel_name);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto gated_once = std::make_shared<std::atomic<int>>(0);
  const std::wstring target_key(normalized_key);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [gate, gated_once, self_pid, target_key, fail_create](
                         const OpContext &ctx, NTSTATUS *status_out) {
        if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
            ctx.normalized_path != target_key ||
            (ctx.desired_access & FILE_READ_DATA) == 0 ||
            gated_once->fetch_add(1, std::memory_order_acq_rel) != 0) {
          return false;
        }
        gate->Enter();
        if (fail_create) {
          *status_out = STATUS_ACCESS_DENIED;
          return true;
        }
        return false;
      });

  auto opener_res = std::make_shared<SyncOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_NO_FATAL_FAILURE(StartReadOpenWorker(path, &opener, opener_res));

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveOplockDenied(holder.get(), wait_ms));

  gate->ReleaseAll();
  ASSERT_TRUE(opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(opener.last_error());
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  fs->ClearHooks();

  if (fail_create) {
    EXPECT_FALSE(opener_res->handle.valid());
    EXPECT_EQ(opener_res->err.load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_ACCESS_DENIED));
    ASSERT_NO_FATAL_FAILURE(AssertExclusiveRwhOplockGranted(holder.get()));
    return;
  }

  ASSERT_TRUE(opener_res->handle.valid()) << fstest::core::FormatWin32Error(
      opener_res->err.load(std::memory_order_acquire));
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveOplockDenied(holder.get(), wait_ms));
  opener_res->handle.reset();
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveRwhOplockGranted(holder.get()));
}

void RunInFlightCreateTimeoutVsExclusiveOplock(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring path = mount.Path(rel_name);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto deny_check_gate =
      CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  auto timeout_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(deny_check_gate->valid() && timeout_gate->valid());
  fs->TrackGate(deny_check_gate);
  fs->TrackGate(timeout_gate);
  auto gated_once = std::make_shared<std::atomic<int>>(0);
  auto reset_ok = std::make_shared<std::atomic<int>>(0);
  const std::wstring target_key(normalized_key);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [deny_check_gate, timeout_gate, gated_once, reset_ok,
                      self_pid, target_key](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
            ctx.normalized_path != target_key ||
            (ctx.desired_access & FILE_READ_DATA) == 0 ||
            gated_once->fetch_add(1, std::memory_order_acq_rel) != 0) {
          return false;
        }
        // Hold before shortening the IRP timeout so AssertExclusiveOplockDenied
        // cannot race a periodic DokanTimeoutThread sweep.
        deny_check_gate->Enter();
        if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        timeout_gate->Enter();
        return false;
      });

  auto opener_res = std::make_shared<SyncOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard timeout_guard{timeout_gate};
  GateReleaseGuard deny_check_guard{deny_check_gate};
  ASSERT_NO_FATAL_FAILURE(StartReadOpenWorker(path, &opener, opener_res));

  ASSERT_TRUE(deny_check_gate->WaitForEntries(1, wait_ms));
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveOplockDenied(holder.get(), wait_ms));
  deny_check_gate->ReleaseAll();
  EXPECT_TRUE(deny_check_gate->WaitForDrain(wait_ms));
  EXPECT_EQ(deny_check_gate->SafetyTimeoutCount(), 0);

  ASSERT_TRUE(timeout_gate->WaitForEntries(1, wait_ms));
  const bool joined = opener.Join(wait_ms);
  timeout_gate->ReleaseAll();
  EXPECT_TRUE(timeout_gate->WaitForDrain(wait_ms));
  EXPECT_EQ(timeout_gate->SafetyTimeoutCount(), 0);
  fs->ClearHooks();

  ASSERT_TRUE(joined) << "Timed-out in-flight create did not finish";
  EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 1);
  EXPECT_FALSE(opener_res->handle.valid());
  EXPECT_EQ(opener_res->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES));
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveRwhOplockGranted(holder.get()));
}

// Runs NtCreateFilePath on a bounded ScopedWorker so a regression that parks
// the create on the caller's own oplock holder or callback gate fails cleanly
// instead of deadlocking the test thread. On timeout, invokes
// release_on_timeout before joining the worker for clean teardown.
::testing::AssertionResult RunBoundedNtOpen(
    const std::wstring &nt_path, ACCESS_MASK desired_access, ULONG share_access,
    ULONG create_disposition, ULONG create_options, DWORD wait_ms,
    const std::function<void()> &release_on_timeout,
    fstest::core::NtResult<fstest::core::UniqueHandle> *result_out) {
  auto state =
      std::make_shared<fstest::core::NtResult<fstest::core::UniqueHandle>>();
  ScopedWorker worker(wait_ms);
  if (!worker.Start([nt_path, desired_access, share_access, create_disposition,
                     create_options, state] {
        *state = fstest::core::NtCreateFilePath(
            nt_path, desired_access, FILE_ATTRIBUTE_NORMAL, share_access,
            create_disposition, create_options);
      })) {
    return ::testing::AssertionFailure()
           << "Failed to start NtCreateFilePath worker: "
           << fstest::core::FormatWin32Error(worker.last_error());
  }
  if (!worker.Join(wait_ms)) {
    if (release_on_timeout) {
      release_on_timeout();
    }
    static_cast<void>(worker.Join(wait_ms));
    return ::testing::AssertionFailure()
           << "NtCreateFile unexpectedly blocked for " << wait_ms << " ms";
  }
  *result_out = std::move(*state);
  return ::testing::AssertionSuccess();
}

void RunInFlightAtomicOplockBlocksConcurrentCreate(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring nt_path =
      fstest::core::VerbatimToNtPath(mount.Path(rel_name));

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto create_calls = std::make_shared<std::atomic<int>>(0);
  const std::wstring target_key(normalized_key);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kCreate, [gate, create_calls, self_pid, target_key](
                                 const OpContext &ctx, NTSTATUS *status_out) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        ctx.normalized_path != target_key ||
        (ctx.create_options & fstest::nt::kFileOpenRequiringOplock) == 0) {
      return false;
    }
    if (create_calls->fetch_add(1, std::memory_order_acq_rel) == 0) {
      gate->Enter();
      *status_out = STATUS_ACCESS_DENIED;
      return true;
    }
    return false;
  });

  auto first_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(opener.Start([nt_path, first_status] {
    auto res = OpenNtObject(
        nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
    first_status->store(res.status, std::memory_order_release);
  })) << fstest::core::FormatWin32Error(opener.last_error());

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));

  // UncleanCount is still 0, but PendingCreateCount == 1. Use compatible
  // kShareAll so DokanCheckShareAccess succeeds (bypassing FsRtlOplockBreakH),
  // and pass FILE_OVERWRITE with FILE_OPEN_REQUIRING_OPLOCK so FsRtlCheckOplock
  // must run against first's in-flight atomic reservation and fail with
  // STATUS_CANNOT_BREAK_OPLOCK without reaching user mode.
  fstest::core::NtResult<fstest::core::UniqueHandle> second;
  ASSERT_TRUE(RunBoundedNtOpen(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      fstest::nt::kFileOverwrite,
      FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock, wait_ms,
      [&gate] { gate->ReleaseAll(); }, &second));
  EXPECT_EQ(second.status, fstest::nt::kStatusCannotBreakOplock)
      << fstest::core::FormatNtStatus(second.status);
  if (second.ok()) {
    second.value->reset();
  }
  EXPECT_EQ(create_calls->load(std::memory_order_acquire), 1);

  gate->ReleaseAll();
  ASSERT_TRUE(opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(opener.last_error());
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  fs->ClearHooks();
  EXPECT_EQ(first_status->load(std::memory_order_acquire),
            STATUS_ACCESS_DENIED);

  // After the gated atomic open fails, PendingCreateCount and the atomic
  // oplock reservation unwind so a fresh atomic open can claim an exclusive
  // RWH oplock.
  auto third = OpenNtObject(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
  ASSERT_TRUE(third.ok()) << fstest::core::FormatNtStatus(third.status);
  EXPECT_EQ(third.status, STATUS_SUCCESS);
  AsyncRequestGuard oplock_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(third.value->get(), kOplockRwh, &oplock_guard));
  oplock_guard.CancelAndDrain();
}

// Verifies DokanFCB::PendingCreateCount prevents exclusive oplock grants while
// a second create is pending in user mode, enforces FsRtlCheckOplock against
// in-flight FILE_OPEN_REQUIRING_OPLOCK creates when UncleanCount == 0, and
// unwinds accurately across success, failure, and timeout completions.
TEST(CancelSuite, InFlightCreateBlocksExclusiveOplockAndUnwinds) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\inflight_fail.bin", std::vector<uint8_t>(kBlockSize, 0x31u));
  fs->SeedFile(L"\\inflight_ok.bin", std::vector<uint8_t>(kBlockSize, 0x32u));
  fs->SeedFile(L"\\inflight_to.bin", std::vector<uint8_t>(kBlockSize, 0x33u));
  fs->SeedFile(L"\\inflight_atom.bin", std::vector<uint8_t>(kBlockSize, 0x34u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(RunInFlightCreateCompletionVsExclusiveOplock(
      fs, mount, L"inflight_fail.bin", L"\\INFLIGHT_FAIL.BIN",
      /*fail_create=*/true, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightCreateCompletionVsExclusiveOplock(
      fs, mount, L"inflight_ok.bin", L"\\INFLIGHT_OK.BIN",
      /*fail_create=*/false, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightCreateTimeoutVsExclusiveOplock(
      fs, mount, L"inflight_to.bin", L"\\INFLIGHT_TO.BIN", wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightAtomicOplockBlocksConcurrentCreate(
      fs, mount, L"inflight_atom.bin", L"\\INFLIGHT_ATOM.BIN", wait_ms));

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_inflight_oplock.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

void RunSharedOpenRequiringOplockFailsWithoutClobber(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &path,
    const std::wstring &normalized_key, DWORD wait_ms, DWORD neg_ms) {
  SCOPED_TRACE("SharedOpenRequiringOplockPreservesCannotBreakOplock");
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard break_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

  auto create_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kCreate, [create_calls, self_pid, normalized_key](
                                 const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == normalized_key &&
        (ctx.create_options & fstest::nt::kFileOpenRequiringOplock) != 0) {
      create_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  // Compatible kShareAll passes DokanCheckShareAccess and reaches
  // FsRtlCheckOplock, which returns STATUS_CANNOT_BREAK_OPLOCK. That status
  // must be preserved rather than overwritten by OPLOCK_KEY_CHECK_ONLY.
  fstest::core::NtResult<fstest::core::UniqueHandle> h2;
  ASSERT_TRUE(RunBoundedNtOpen(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      fstest::nt::kFileOpen,
      FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock, wait_ms,
      [&break_guard, &holder] {
        break_guard.CancelAndDrain();
        holder.reset();
      },
      &h2));
  EXPECT_EQ(h2.status, fstest::nt::kStatusCannotBreakOplock)
      << fstest::core::FormatNtStatus(h2.status);
  EXPECT_FALSE(h2.ok());
  EXPECT_EQ(create_calls->load(std::memory_order_acquire), 0);
  EXPECT_EQ(::WaitForSingleObject(break_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT)
      << "Rejected FILE_OPEN_REQUIRING_OPLOCK unexpectedly broke RWH oplock";
}

void RunCompleteIfOplockedPreservesBreakStatus(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &path,
    const std::wstring &normalized_key, DWORD wait_ms) {
  SCOPED_TRACE("CompleteIfOplockedPreservesBreakInProgress");
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  // Subcase 1: Held RWH oplock -> FILE_COMPLETE_IF_OPLOCKED returns exact
  // STATUS_OPLOCK_BREAK_IN_PROGRESS with a valid handle and initiates break
  // without waiting for ACK.
  {
    fstest::core::UniqueHandle holder(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    AsyncRequestGuard break_guard;
    ASSERT_TRUE(
        StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

    fstest::core::NtResult<fstest::core::UniqueHandle> h2;
    ASSERT_TRUE(RunBoundedNtOpen(
        nt_path, FILE_READ_DATA | SYNCHRONIZE, kShareAll, fstest::nt::kFileOpen,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
            fstest::nt::kFileCompleteIfOplocked,
        wait_ms,
        [&break_guard, &holder] {
          break_guard.CancelAndDrain();
          holder.reset();
        },
        &h2));
    ASSERT_TRUE(h2.ok()) << fstest::core::FormatNtStatus(h2.status);
    EXPECT_EQ(h2.status, fstest::nt::kStatusOplockBreakInProgress)
        << fstest::core::FormatNtStatus(h2.status);
    EXPECT_EQ(h2.information, fstest::nt::kFileOpened);

    DWORD break_err = ERROR_SUCCESS;
    DWORD break_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                    wait_ms, &break_err, &break_bytes));
    ASSERT_EQ(break_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(break_err);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockBreakOutput(break_guard.req->buf.ptr, break_bytes));

    bool ack_out_untouched = false;
    const FsctlOutcome ack =
        AckOplockToNone(holder.get(), wait_ms, &ack_out_untouched);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockAckToNoneOutput(ack, ack_out_untouched));

    std::vector<uint8_t> read_buf(kBlockSize, 0);
    DWORD read_bytes = 0;
    ASSERT_NE(::ReadFile(h2.value->get(), read_buf.data(), kBlockSize,
                         &read_bytes, nullptr),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(read_bytes, kBlockSize);
    EXPECT_TRUE(AllBytesEqual(read_buf.data(), kBlockSize, 0x41u));
  }

  // Subcase 2: User-mode create failure with FILE_COMPLETE_IF_OPLOCKED must
  // return the error status (not STATUS_OPLOCK_BREAK_IN_PROGRESS) and unwind
  // PendingCreateCount so the holder can acquire an exclusive oplock again.
  {
    fstest::core::UniqueHandle holder(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    AsyncRequestGuard break_guard;
    ASSERT_TRUE(
        StartPendingOplockRequest(holder.get(), kOplockRwh, &break_guard));

    auto failed_once = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kCreate, [failed_once, self_pid, normalized_key](
                                   const OpContext &ctx, NTSTATUS *status_out) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == normalized_key &&
          (ctx.create_options & fstest::nt::kFileCompleteIfOplocked) != 0 &&
          failed_once->fetch_add(1, std::memory_order_acq_rel) == 0) {
        *status_out = STATUS_ACCESS_DENIED;
        return true;
      }
      return false;
    });

    fstest::core::NtResult<fstest::core::UniqueHandle> h2;
    ASSERT_TRUE(RunBoundedNtOpen(
        nt_path, FILE_READ_DATA | SYNCHRONIZE, kShareAll, fstest::nt::kFileOpen,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
            fstest::nt::kFileCompleteIfOplocked,
        wait_ms,
        [&break_guard, &holder] {
          break_guard.CancelAndDrain();
          holder.reset();
        },
        &h2));
    EXPECT_EQ(h2.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(h2.status);
    EXPECT_FALSE(h2.ok());
    EXPECT_EQ(failed_once->load(std::memory_order_acquire), 1);

    DWORD break_err = ERROR_SUCCESS;
    DWORD break_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                    wait_ms, &break_err, &break_bytes));
    ASSERT_EQ(break_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(break_err);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockBreakOutput(break_guard.req->buf.ptr, break_bytes));

    bool ack_out_untouched = false;
    const FsctlOutcome ack =
        AckOplockToNone(holder.get(), wait_ms, &ack_out_untouched);
    ASSERT_NO_FATAL_FAILURE(
        AssertOplockAckToNoneOutput(ack, ack_out_untouched));

    ASSERT_NO_FATAL_FAILURE(AssertExclusiveRwhOplockGranted(holder.get()));
  }

  // Subcase 3: Negative control -- no oplock held -> STATUS_SUCCESS.
  {
    fstest::core::UniqueHandle holder(
        ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(holder.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    auto h2 =
        OpenNtObject(nt_path, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
                         fstest::nt::kFileCompleteIfOplocked);
    ASSERT_TRUE(h2.ok()) << fstest::core::FormatNtStatus(h2.status);
    EXPECT_EQ(h2.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(h2.status);
  }
}

// Verifies FsRtlCheckOplock statuses (STATUS_CANNOT_BREAK_OPLOCK and
// STATUS_OPLOCK_BREAK_IN_PROGRESS) are preserved across DokanDispatchCreate
// and DokanCompleteCreate without being overwritten by OPLOCK_KEY_CHECK_ONLY.
TEST(CancelSuite, CreatePreservesOplockCheckStatusAndCompleteIfOplocked) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock_status.bin", std::vector<uint8_t>(kBlockSize, 0x41u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"oplock_status.bin");
  ASSERT_NO_FATAL_FAILURE(RunSharedOpenRequiringOplockFailsWithoutClobber(
      fs, path, L"\\OPLOCK_STATUS.BIN", wait_ms, neg_ms));
  ASSERT_NO_FATAL_FAILURE(RunCompleteIfOplockedPreservesBreakStatus(
      fs, path, L"\\OPLOCK_STATUS.BIN", wait_ms));

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_status.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

DWORD TryStartPendingOplockFsctl(HANDLE handle, DWORD fsctl_code,
                                 DWORD modern_level, AsyncRequestGuard *guard) {
  guard->CancelAndDrain();
  const bool modern = (fsctl_code == FSCTL_REQUEST_OPLOCK);
  const DWORD out_size =
      modern ? static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)) : 64u;
  auto req = std::make_unique<AsyncRequest>(out_size);
  if (!req->valid()) {
    return ERROR_OUTOFMEMORY;
  }
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = modern_level;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  void *in_ptr = modern ? &in_buf : nullptr;
  const DWORD in_size = modern ? static_cast<DWORD>(sizeof(in_buf)) : 0u;
  void *out_ptr = modern ? req->buf.ptr : nullptr;
  const DWORD out_len = modern ? req->size() : 0u;
  DWORD returned = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::DeviceIoControl(handle, fsctl_code, in_ptr, in_size,
                                    out_ptr, out_len, &returned, &req->ov);
  if (ok != FALSE) {
    return ERROR_SUCCESS;
  }
  const DWORD err = ::GetLastError();
  if (err == ERROR_IO_PENDING) {
    req->pending = true;
    guard->handle = handle;
    guard->req = std::move(req);
  }
  return err;
}

void AssertModernExclusiveOplocksGranted(HANDLE handle) {
  for (DWORD level : {kOplockRw, kOplockRwh}) {
    SCOPED_TRACE(::testing::Message() << "level=0x" << std::hex << level);
    AsyncRequestGuard guard;
    ASSERT_TRUE(StartPendingOplockRequest(handle, level, &guard));
    guard.CancelAndDrain();
  }
}

void AssertLegacyLevel1OplockGranted(HANDLE handle) {
  AsyncRequestGuard guard;
  const DWORD err = TryStartPendingOplockFsctl(
      handle, fstest::nt::kFsctlRequestOplockLevel1, 0u, &guard);
  ASSERT_EQ(err, static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(err);
  guard.CancelAndDrain();
}

// Confirms both UncleanCount/PendingCreateCount (via Level 1 grant) and
// AttributeOnlyOpenCount (via a second GENERIC_READ handle blocking RW/RWH on
// Release builds where DBG ASSERTs are compiled out) returned to baseline.
void AssertAttrOnlyCountUnwound(HANDLE holder, const std::wstring &path,
                                DWORD wait_ms) {
  ASSERT_NO_FATAL_FAILURE(AssertLegacyLevel1OplockGranted(holder));
  ASSERT_NO_FATAL_FAILURE(AssertModernExclusiveOplocksGranted(holder));
  fstest::core::UniqueHandle data_peer(
      ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(data_peer.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveOplockDenied(holder, wait_ms));
}

struct NtOpenerResult {
  fstest::core::UniqueHandle handle;
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
};

void StartNtOpenWorker(const std::wstring &nt_path, ACCESS_MASK access,
                       ULONG extra_options, ScopedWorker *opener,
                       const std::shared_ptr<NtOpenerResult> &result) {
  ASSERT_TRUE(opener->Start([nt_path, access, extra_options, result] {
    auto res = OpenNtObject(nt_path, access, kShareAll,
                            FILE_NON_DIRECTORY_FILE | extra_options);
    if (res.ok()) {
      result->handle = std::move(*res.value);
    }
    result->status.store(res.status, std::memory_order_release);
  })) << fstest::core::FormatWin32Error(opener->last_error());
}

bool MatchesGatedPeerCreate(const OpContext &ctx, DWORD self_pid,
                            const std::wstring &target_key,
                            ACCESS_MASK peer_access, ULONG extra_options,
                            NTSTATUS *status_out, bool *reject_external) {
  *reject_external = false;
  if (ctx.file_info == nullptr || ctx.normalized_path != target_key) {
    return false;
  }
  if (ctx.file_info->ProcessId != self_pid) {
    *status_out = STATUS_ACCESS_DENIED;
    *reject_external = true;
    return false;
  }
  // Skip synchronous minifilter metadata probes (such as fileinfo.sys) that
  // carry FILE_COMPLETE_IF_OPLOCKED or FILE_OPEN_FOR_BACKUP_INTENT.
  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  return ctx.desired_access == peer_access &&
         (ctx.create_options & kFilterProbeOpts) == 0 &&
         (ctx.create_options & extra_options) == extra_options;
}

void AssertPeerOplockExpectation(HANDLE holder, bool expect_modern_granted,
                                 DWORD wait_ms) {
  if (expect_modern_granted) {
    ASSERT_NO_FATAL_FAILURE(AssertModernExclusiveOplocksGranted(holder));
    ASSERT_NO_FATAL_FAILURE(
        AssertLegacyExclusiveOplocksDenied(holder, wait_ms));
    return;
  }
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveOplockDenied(holder, wait_ms));
}

void InstallGatedPeerCreateHook(const std::shared_ptr<ControllableFs> &fs,
                                const std::shared_ptr<CallbackGate> &gate,
                                const std::wstring &target_key,
                                ACCESS_MASK peer_access,
                                NTSTATUS reject_status) {
  const DWORD self_pid = ::GetCurrentProcessId();
  auto gated_once = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kCreate, [gate, gated_once, self_pid, target_key,
                              peer_access, reject_status](
                                 const OpContext &ctx, NTSTATUS *status_out) {
    bool reject_ext = false;
    if (!MatchesGatedPeerCreate(ctx, self_pid, target_key, peer_access, 0u,
                                status_out, &reject_ext)) {
      return reject_ext;
    }
    if (gated_once->fetch_add(1, std::memory_order_acq_rel) == 0) {
      gate->Enter();
    }
    if (reject_status != STATUS_SUCCESS) {
      // Also reject synchronous minifilter reissues (such as fileinfo.sys)
      // after the initial failure status.
      *status_out = reject_status;
      return true;
    }
    return false;
  });
}

void RunInFlightPeerCreateFailVsOplock(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key,
    ACCESS_MASK peer_access, bool expect_modern_granted, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  const std::wstring path = mount.Path(rel_name);
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  InstallGatedPeerCreateHook(fs, gate, normalized_key, peer_access,
                             STATUS_ACCESS_DENIED);

  auto opener_res = std::make_shared<NtOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_NO_FATAL_FAILURE(
      StartNtOpenWorker(nt_path, peer_access, 0u, &opener, opener_res));

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  ASSERT_NO_FATAL_FAILURE(AssertPeerOplockExpectation(
      holder.get(), expect_modern_granted, wait_ms));

  gate->ReleaseAll();
  ASSERT_TRUE(opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(opener.last_error());
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  EXPECT_FALSE(opener_res->handle.valid());
  EXPECT_EQ(opener_res->status.load(std::memory_order_acquire),
            STATUS_ACCESS_DENIED);
  ASSERT_NO_FATAL_FAILURE(
      AssertAttrOnlyCountUnwound(holder.get(), path, wait_ms));
}

void RunInFlightAttrOnlyCreateSuccessVsOplock(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key,
    ACCESS_MASK peer_access, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  const std::wstring path = mount.Path(rel_name);
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  InstallGatedPeerCreateHook(fs, gate, normalized_key, peer_access,
                             STATUS_SUCCESS);

  auto opener_res = std::make_shared<NtOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_NO_FATAL_FAILURE(
      StartNtOpenWorker(nt_path, peer_access, 0u, &opener, opener_res));

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  ASSERT_NO_FATAL_FAILURE(AssertPeerOplockExpectation(
      holder.get(), /*expect_modern_granted=*/true, wait_ms));

  gate->ReleaseAll();
  ASSERT_TRUE(opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(opener.last_error());
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(opener_res->handle.valid()) << fstest::core::FormatNtStatus(
      opener_res->status.load(std::memory_order_acquire));

  // Verify the count stays valid after transitioning from PendingCreateCount to
  // UncleanCount, then unwinds on IRP_MJ_CLEANUP.
  ASSERT_NO_FATAL_FAILURE(AssertPeerOplockExpectation(
      holder.get(), /*expect_modern_granted=*/true, wait_ms));
  opener_res->handle.reset();
  ASSERT_NO_FATAL_FAILURE(
      AssertAttrOnlyCountUnwound(holder.get(), path, wait_ms));
}

void RunInFlightAttrOnlyTimeoutVsOplock(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring path = mount.Path(rel_name);
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto check_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  auto timeout_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(check_gate->valid() && timeout_gate->valid());
  fs->TrackGate(check_gate);
  fs->TrackGate(timeout_gate);
  auto gated_once = std::make_shared<std::atomic<int>>(0);
  auto reset_ok = std::make_shared<std::atomic<int>>(0);
  const std::wstring target_key(normalized_key);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [check_gate, timeout_gate, gated_once, reset_ok, self_pid,
                      target_key](const OpContext &ctx, NTSTATUS *status_out) {
        bool reject_ext = false;
        if (!MatchesGatedPeerCreate(ctx, self_pid, target_key, kAttrAccess, 0u,
                                    status_out, &reject_ext)) {
          return reject_ext;
        }
        if (gated_once->fetch_add(1, std::memory_order_acq_rel) != 0) {
          return false;
        }
        check_gate->Enter();
        if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        timeout_gate->Enter();
        return false;
      });

  auto opener_res = std::make_shared<NtOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard timeout_guard{timeout_gate};
  GateReleaseGuard check_guard{check_gate};
  ASSERT_NO_FATAL_FAILURE(
      StartNtOpenWorker(nt_path, kAttrAccess, 0u, &opener, opener_res));

  ASSERT_TRUE(check_gate->WaitForEntries(1, wait_ms));
  ASSERT_NO_FATAL_FAILURE(AssertModernExclusiveOplocksGranted(holder.get()));
  ASSERT_NO_FATAL_FAILURE(
      AssertLegacyExclusiveOplocksDenied(holder.get(), wait_ms));
  check_gate->ReleaseAll();
  EXPECT_TRUE(check_gate->WaitForDrain(wait_ms));
  EXPECT_EQ(check_gate->SafetyTimeoutCount(), 0);

  ASSERT_TRUE(timeout_gate->WaitForEntries(1, wait_ms));
  const bool joined = opener.Join(wait_ms);
  timeout_gate->ReleaseAll();
  EXPECT_TRUE(timeout_gate->WaitForDrain(wait_ms));
  EXPECT_EQ(timeout_gate->SafetyTimeoutCount(), 0);

  ASSERT_TRUE(joined) << "Timed-out attribute-only create did not finish";
  EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 1);
  EXPECT_FALSE(opener_res->handle.valid());
  EXPECT_EQ(opener_res->status.load(std::memory_order_acquire),
            STATUS_INSUFFICIENT_RESOURCES);
  ASSERT_NO_FATAL_FAILURE(
      AssertAttrOnlyCountUnwound(holder.get(), path, wait_ms));
}

void RunInFlightAttrOnlyAtomicOplockBlocksPeer(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring path = mount.Path(rel_name);
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);

  fstest::core::UniqueHandle holder(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto gated_once = std::make_shared<std::atomic<int>>(0);
  auto destructive_calls = std::make_shared<std::atomic<int>>(0);
  const std::wstring target_key(normalized_key);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [gate, gated_once, destructive_calls, self_pid,
                      target_key](const OpContext &ctx, NTSTATUS *status_out) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == target_key &&
            ctx.create_disposition == FILE_OVERWRITE_IF) {
          destructive_calls->fetch_add(1, std::memory_order_acq_rel);
          return false;
        }
        bool reject_ext = false;
        if (!MatchesGatedPeerCreate(ctx, self_pid, target_key, kAttrAccess,
                                    fstest::nt::kFileOpenRequiringOplock,
                                    status_out, &reject_ext)) {
          return reject_ext;
        }
        if (gated_once->fetch_add(1, std::memory_order_acq_rel) == 0) {
          gate->Enter();
        }
        *status_out = STATUS_ACCESS_DENIED;
        return true;
      });

  auto opener_res = std::make_shared<NtOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_NO_FATAL_FAILURE(StartNtOpenWorker(
      nt_path, kAttrAccess, fstest::nt::kFileOpenRequiringOplock, &opener,
      opener_res));

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  // Even though the peer is attribute-only, its unclaimed atomic oplock
  // reservation must deny RW/RWH on holder and reject OWI|REQUIRING_OPLOCK.
  ASSERT_NO_FATAL_FAILURE(AssertExclusiveOplockDenied(holder.get(), wait_ms));

  fstest::core::NtResult<fstest::core::UniqueHandle> owi;
  ASSERT_TRUE(RunBoundedNtOpen(
      nt_path, FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      fstest::nt::kFileOverwriteIf,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
          fstest::nt::kFileOpenRequiringOplock,
      wait_ms, [&gate] { gate->ReleaseAll(); }, &owi));
  EXPECT_EQ(owi.status, fstest::nt::kStatusCannotBreakOplock)
      << fstest::core::FormatNtStatus(owi.status);
  EXPECT_EQ(destructive_calls->load(std::memory_order_acquire), 0);

  gate->ReleaseAll();
  ASSERT_TRUE(opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(opener.last_error());
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(opener_res->status.load(std::memory_order_acquire),
            STATUS_ACCESS_DENIED);
  ASSERT_NO_FATAL_FAILURE(
      AssertAttrOnlyCountUnwound(holder.get(), path, wait_ms));
}

void RunAttrOnlyRequesterBlockedByDataOrControlPeer(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    const wchar_t *rel_name, const wchar_t *normalized_key, DWORD wait_ms) {
  SCOPED_TRACE(normalized_key);
  constexpr ACCESS_MASK kDataAccess = FILE_READ_DATA | SYNCHRONIZE;
  const std::wstring nt_path =
      fstest::core::VerbatimToNtPath(mount.Path(rel_name));

  auto attr_holder = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(attr_holder.ok())
      << fstest::core::FormatNtStatus(attr_holder.status);

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  InstallGatedPeerCreateHook(fs, gate, normalized_key, kDataAccess,
                             STATUS_SUCCESS);

  auto opener_res = std::make_shared<NtOpenerResult>();
  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_NO_FATAL_FAILURE(
      StartNtOpenWorker(nt_path, kDataAccess, 0u, &opener, opener_res));

  // Unconditional across all OS builds: an attribute-only requester still
  // counts itself, so an in-flight or open data peer denies RW/RWH.
  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  ASSERT_NO_FATAL_FAILURE(
      AssertExclusiveOplockDenied(attr_holder.value->get(), wait_ms));

  gate->ReleaseAll();
  ASSERT_TRUE(opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(opener.last_error());
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(opener_res->handle.valid()) << fstest::core::FormatNtStatus(
      opener_res->status.load(std::memory_order_acquire));
  ASSERT_NO_FATAL_FAILURE(
      AssertExclusiveOplockDenied(attr_holder.value->get(), wait_ms));
  opener_res->handle.reset();

  ASSERT_NO_FATAL_FAILURE(
      AssertModernExclusiveOplocksGranted(attr_holder.value->get()));
  ASSERT_NO_FATAL_FAILURE(
      AssertLegacyLevel1OplockGranted(attr_holder.value->get()));

  auto rc_peer =
      OpenNtObject(nt_path, READ_CONTROL, kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(rc_peer.ok()) << fstest::core::FormatNtStatus(rc_peer.status);
  ASSERT_NO_FATAL_FAILURE(
      AssertExclusiveOplockDenied(attr_holder.value->get(), wait_ms));
  rc_peer.value->reset();
  ASSERT_NO_FATAL_FAILURE(
      AssertExclusiveRwhOplockGranted(attr_holder.value->get()));
}

// Verifies DokanFCB::AttributeOnlyOpenCount excludes in-flight and open peer
// attribute-only handles from FSCTL_REQUEST_OPLOCK (RW/RWH) while keeping
// legacy Level 1/Batch/Filter counting all opens, rejects non-attribute-only
// and atomic-oplock peers, counts an attribute-only requester itself, and
// unwinds across fail, success+cleanup, and timeout completions.
TEST(CancelSuite, InFlightAttributeOnlyCreateOplockCountingAndUnwind) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  const wchar_t *kFiles[] = {
      L"\\attr80_fail.bin",  L"\\attr80_ok.bin",   L"\\attr80_to.bin",
      L"\\attr180_fail.bin", L"\\attr180_ok.bin",  L"\\rc_fail.bin",
      L"\\ea_fail.bin",      L"\\attr_atomic.bin", L"\\attr_req.bin",
  };
  for (const wchar_t *name : kFiles) {
    fs->SeedFile(name, std::vector<uint8_t>(kBlockSize, 0x51u));
  }

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  constexpr ACCESS_MASK kAttr80 = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ACCESS_MASK kAttr180 =
      FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
  ASSERT_NO_FATAL_FAILURE(RunInFlightPeerCreateFailVsOplock(
      fs, mount, L"attr80_fail.bin", L"\\ATTR80_FAIL.BIN", kAttr80,
      /*expect_modern_granted=*/true, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightAttrOnlyCreateSuccessVsOplock(
      fs, mount, L"attr80_ok.bin", L"\\ATTR80_OK.BIN", kAttr80, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightAttrOnlyTimeoutVsOplock(
      fs, mount, L"attr80_to.bin", L"\\ATTR80_TO.BIN", wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightPeerCreateFailVsOplock(
      fs, mount, L"attr180_fail.bin", L"\\ATTR180_FAIL.BIN", kAttr180,
      /*expect_modern_granted=*/true, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightAttrOnlyCreateSuccessVsOplock(
      fs, mount, L"attr180_ok.bin", L"\\ATTR180_OK.BIN", kAttr180, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightPeerCreateFailVsOplock(
      fs, mount, L"rc_fail.bin", L"\\RC_FAIL.BIN", READ_CONTROL,
      /*expect_modern_granted=*/false, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightPeerCreateFailVsOplock(
      fs, mount, L"ea_fail.bin", L"\\EA_FAIL.BIN", FILE_READ_EA,
      /*expect_modern_granted=*/false, wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunInFlightAttrOnlyAtomicOplockBlocksPeer(
      fs, mount, L"attr_atomic.bin", L"\\ATTR_ATOMIC.BIN", wait_ms));
  ASSERT_NO_FATAL_FAILURE(RunAttrOnlyRequesterBlockedByDataOrControlPeer(
      fs, mount, L"attr_req.bin", L"\\ATTR_REQ.BIN", wait_ms));

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_attr_only_oplock.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

bool LoadVersionDllBytes(std::vector<uint8_t> *out, std::string *error) {
  std::vector<wchar_t> sys_dir(MAX_PATH, L'\0');
  const UINT len =
      ::GetSystemDirectoryW(sys_dir.data(), static_cast<UINT>(sys_dir.size()));
  if (len == 0 || len >= sys_dir.size()) {
    *error = "GetSystemDirectoryW failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const std::wstring dll_path =
      std::wstring(sys_dir.data(), len) + L"\\version.dll";
  fstest::core::UniqueHandle h(::CreateFileW(dll_path.c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    *error = "CreateFileW(version.dll) failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  auto bytes = fstest::core::ReadAllBytes(h.get());
  if (!bytes || bytes.value->empty()) {
    *error = "ReadAllBytes(version.dll) failed";
    return false;
  }
  out->assign(bytes.value->begin(), bytes.value->end());
  return true;
}

struct ExternalCreateTracker {
  std::atomic<int> count{0};
  std::atomic<ULONGLONG> last_tick{0};

  void Record() noexcept {
    last_tick.store(::GetTickCount64(), std::memory_order_release);
    count.fetch_add(1, std::memory_order_acq_rel);
  }
};

struct ImageAtomicHookState {
  std::shared_ptr<CallbackGate> gate;
  std::atomic<bool> arm_gate{false};
  std::atomic<int> destructive_calls{0};
  ExternalCreateTracker ext_any;
  ExternalCreateTracker ext_conflicting;
};

bool HandleImageAtomicCreateHook(ImageAtomicHookState *state, DWORD self_pid,
                                 const std::wstring &target_key,
                                 const OpContext &ctx, NTSTATUS *status_out) {
  if (ctx.file_info == nullptr || ctx.normalized_path != target_key) {
    return false;
  }
  if (ctx.file_info->ProcessId != self_pid) {
    constexpr ACCESS_MASK kAttrMask =
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
    const bool has_atomic =
        (ctx.create_options & fstest::nt::kFileOpenRequiringOplock) != 0;
    const bool non_attr =
        ctx.desired_access == 0 || (ctx.desired_access & ~kAttrMask) != 0;
    const bool destructive = ctx.create_disposition == FILE_OVERWRITE ||
                             ctx.create_disposition == FILE_OVERWRITE_IF ||
                             ctx.create_disposition == FILE_SUPERSEDE;
    state->ext_any.Record();
    if (has_atomic || non_attr || destructive) {
      state->ext_conflicting.Record();
    }
    *status_out = STATUS_ACCESS_DENIED;
    return true;
  }
  if (ctx.create_disposition == FILE_OVERWRITE_IF) {
    state->destructive_calls.fetch_add(1, std::memory_order_acq_rel);
    return false;
  }
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  if (ctx.desired_access == kAttrAccess &&
      (ctx.create_options & fstest::nt::kFileOpenRequiringOplock) != 0) {
    if (state->arm_gate.exchange(false, std::memory_order_acq_rel)) {
      auto gate = state->gate;
      gate->Enter();
    }
    *status_out = STATUS_ACCESS_DENIED;
    return true;
  }
  return false;
}

bool ObservedRecentOrNewExternalCreate(const ExternalCreateTracker &tracker,
                                       int before, ULONGLONG attempt_tick,
                                       DWORD poll_ms) {
  // Cover both an already-rejected external create still unwinding in
  // DokanCompleteCreate and an admitted one still on its way to user mode.
  constexpr ULONGLONG kUnwindGraceMs = 250;
  const ULONGLONG last = tracker.last_tick.load(std::memory_order_acquire);
  if (last != 0 && attempt_tick >= last &&
      attempt_tick - last <= kUnwindGraceMs) {
    ::Sleep(5);
    return true;
  }
  const ULONGLONG deadline = ::GetTickCount64() + poll_ms;
  while (tracker.count.load(std::memory_order_acquire) == before) {
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    ::Sleep(5);
  }
  return true;
}

void AssertOplockGrantedIgnoringExternalRace(
    HANDLE handle, DWORD fsctl_code, DWORD modern_level,
    const ExternalCreateTracker &tracker, DWORD wait_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  for (;;) {
    const int before = tracker.count.load(std::memory_order_acquire);
    const ULONGLONG attempt_tick = ::GetTickCount64();
    AsyncRequestGuard guard;
    const DWORD err =
        TryStartPendingOplockFsctl(handle, fsctl_code, modern_level, &guard);
    if (err == ERROR_IO_PENDING) {
      guard.CancelAndDrain();
      return;
    }
    if (err != ERROR_OPLOCK_NOT_GRANTED || ::GetTickCount64() >= deadline ||
        !ObservedRecentOrNewExternalCreate(tracker, before, attempt_tick,
                                           /*poll_ms=*/100)) {
      FAIL() << "Oplock FSCTL 0x" << std::hex << fsctl_code
             << " failed: " << fstest::core::FormatWin32Error(err);
    }
  }
}

void AssertImageFcbUnwound(const std::wstring &path,
                           const ImageAtomicHookState &hook_state,
                           DWORD wait_ms) {
  {
    fstest::core::UniqueHandle excl_probe;
    const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
    for (;;) {
      const int before =
          hook_state.ext_conflicting.count.load(std::memory_order_acquire);
      const ULONGLONG attempt_tick = ::GetTickCount64();
      excl_probe.reset(::CreateFileW(
          path.c_str(), GENERIC_READ, /*dwShareMode=*/0, nullptr, OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
      if (excl_probe.valid()) {
        break;
      }
      const DWORD err = ::GetLastError();
      if (err != ERROR_SHARING_VIOLATION || ::GetTickCount64() >= deadline ||
          !ObservedRecentOrNewExternalCreate(hook_state.ext_conflicting, before,
                                             attempt_tick, /*poll_ms=*/100)) {
        FAIL() << "Exclusive probe open failed: "
               << fstest::core::FormatWin32Error(err);
      }
    }
    ASSERT_NO_FATAL_FAILURE(AssertOplockGrantedIgnoringExternalRace(
        excl_probe.get(), FSCTL_REQUEST_OPLOCK, kOplockRwh,
        hook_state.ext_conflicting, wait_ms));
    ASSERT_NO_FATAL_FAILURE(AssertOplockGrantedIgnoringExternalRace(
        excl_probe.get(), fstest::nt::kFsctlRequestOplockLevel1, 0u,
        hook_state.ext_any, wait_ms));
  }
  fstest::core::UniqueHandle shared_probe(::CreateFileW(
      path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(shared_probe.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle data_peer(
      ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(data_peer.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(
      AssertExclusiveOplockDenied(shared_probe.get(), wait_ms));
}

struct ParkedImageOverwrite {
  std::shared_ptr<CallbackGate> gate;
  std::shared_ptr<NtOpenerResult> opener_res =
      std::make_shared<NtOpenerResult>();
  std::shared_ptr<std::atomic<NTSTATUS>> owi_status =
      std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  std::shared_ptr<fstest::core::UniqueHandle> owi_started =
      std::make_shared<fstest::core::UniqueHandle>(
          ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  std::shared_ptr<fstest::core::UniqueHandle> owi_done =
      std::make_shared<fstest::core::UniqueHandle>(
          ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  // Declared before gate_guard so early assertion exits release the gated
  // atomic create (waking owi_worker) before joining either thread.
  ScopedWorker opener;
  ScopedWorker owi_worker;
  GateReleaseGuard gate_guard;

  ParkedImageOverwrite(std::shared_ptr<CallbackGate> g, DWORD wait_ms)
      : gate(std::move(g)),
        opener(wait_ms),
        owi_worker(wait_ms),
        gate_guard{gate} {}
};

void StartParkedImageOverwrite(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<ImageAtomicHookState> &hook_state,
    const std::wstring &nt_path, DWORD wait_ms, DWORD neg_ms,
    ParkedImageOverwrite *parked) {
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kSyncFile =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  ASSERT_TRUE(parked->gate->valid());
  ASSERT_TRUE(parked->owi_started->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_TRUE(parked->owi_done->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fs->TrackGate(parked->gate);
  hook_state->gate = parked->gate;
  hook_state->arm_gate.store(true, std::memory_order_release);

  ASSERT_NO_FATAL_FAILURE(StartNtOpenWorker(
      nt_path, kAttrAccess, fstest::nt::kFileOpenRequiringOplock,
      &parked->opener, parked->opener_res));
  ASSERT_TRUE(parked->gate->WaitForEntries(1, wait_ms));

  auto owi_status = parked->owi_status;
  auto owi_started = parked->owi_started;
  auto owi_done = parked->owi_done;
  ASSERT_TRUE(parked->owi_worker.Start([nt_path, owi_status, owi_started,
                                        owi_done] {
    ::SetEvent(owi_started->get());
    auto res = fstest::core::NtCreateFilePath(
        nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        kShareAll, fstest::nt::kFileOverwriteIf, kSyncFile);
    owi_status->store(res.status, std::memory_order_release);
    ::SetEvent(owi_done->get());
  })) << fstest::core::FormatWin32Error(parked->owi_worker.last_error());

  ASSERT_EQ(::WaitForSingleObject(parked->owi_started->get(), wait_ms),
            WAIT_OBJECT_0);
  EXPECT_EQ(::WaitForSingleObject(parked->owi_done->get(), neg_ms),
            WAIT_TIMEOUT)
      << "Plain FILE_OVERWRITE_IF did not park on in-flight atomic oplock";
}

void FinishGatedAtomicOpener(ParkedImageOverwrite *parked,
                             const ImageAtomicHookState &hook_state,
                             const std::wstring &path, DWORD wait_ms) {
  EXPECT_TRUE(parked->gate->WaitForDrain(wait_ms));
  EXPECT_EQ(parked->gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(parked->opener_res->status.load(std::memory_order_acquire),
            STATUS_ACCESS_DENIED);
  EXPECT_EQ(hook_state.destructive_calls.load(std::memory_order_acquire), 0);
  ASSERT_NO_FATAL_FAILURE(AssertImageFcbUnwound(path, hook_state, wait_ms));
}

void RunImageMappedAtomicBackoutWakesOverwrite(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<ImageAtomicHookState> &hook_state,
    const std::wstring &path, const std::wstring &nt_path, DWORD wait_ms,
    DWORD neg_ms) {
  SCOPED_TRACE("backout_wakes_owi");
  constexpr ULONG kSyncFile =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  ParkedImageOverwrite parked(
      CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms)), wait_ms);
  ASSERT_NO_FATAL_FAILURE(StartParkedImageOverwrite(fs, hook_state, nt_path,
                                                    wait_ms, neg_ms, &parked));

  fstest::core::NtResult<fstest::core::UniqueHandle> req_res;
  ASSERT_TRUE(RunBoundedNtOpen(
      nt_path, FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      fstest::nt::kFileOverwriteIf,
      kSyncFile | fstest::nt::kFileOpenRequiringOplock, wait_ms,
      [&parked] { parked.gate->ReleaseAll(); }, &req_res));
  EXPECT_EQ(req_res.status, fstest::nt::kStatusCannotBreakOplock)
      << fstest::core::FormatNtStatus(req_res.status);

  fstest::core::NtResult<fstest::core::UniqueHandle> cio_res;
  ASSERT_TRUE(RunBoundedNtOpen(
      nt_path, FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      fstest::nt::kFileOverwriteIf,
      kSyncFile | fstest::nt::kFileCompleteIfOplocked, wait_ms,
      [&parked] { parked.gate->ReleaseAll(); }, &cio_res));
  EXPECT_EQ(cio_res.status, STATUS_SHARING_VIOLATION)
      << fstest::core::FormatNtStatus(cio_res.status);

  EXPECT_EQ(::WaitForSingleObject(parked.owi_done->get(), 0), WAIT_TIMEOUT)
      << "Intervening probe woke parked FILE_OVERWRITE_IF early";
  parked.gate->ReleaseAll();
  ASSERT_TRUE(parked.opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(parked.opener.last_error());
  ASSERT_TRUE(parked.owi_worker.Join(wait_ms))
      << fstest::core::FormatWin32Error(parked.owi_worker.last_error());
  EXPECT_EQ(parked.owi_status->load(std::memory_order_acquire),
            STATUS_SHARING_VIOLATION)
      << fstest::core::FormatNtStatus(
             parked.owi_status->load(std::memory_order_acquire));
  ASSERT_NO_FATAL_FAILURE(
      FinishGatedAtomicOpener(&parked, *hook_state, path, wait_ms));
}

void RunImageMappedCancelParkedOverwrite(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<ImageAtomicHookState> &hook_state,
    const std::wstring &path, const std::wstring &nt_path, DWORD wait_ms,
    DWORD neg_ms) {
  SCOPED_TRACE("cancel_parked_owi");
  ParkedImageOverwrite parked(
      CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms)), wait_ms);
  ASSERT_NO_FATAL_FAILURE(StartParkedImageOverwrite(fs, hook_state, nt_path,
                                                    wait_ms, neg_ms, &parked));

  ASSERT_TRUE(CancelSyncUntilDone(parked.owi_worker.native_handle(),
                                  parked.owi_done->get(), wait_ms));
  ASSERT_TRUE(parked.owi_worker.Join(wait_ms))
      << fstest::core::FormatWin32Error(parked.owi_worker.last_error());
  EXPECT_EQ(parked.owi_status->load(std::memory_order_acquire),
            STATUS_CANCELLED)
      << fstest::core::FormatNtStatus(
             parked.owi_status->load(std::memory_order_acquire));

  parked.gate->ReleaseAll();
  ASSERT_TRUE(parked.opener.Join(wait_ms))
      << fstest::core::FormatWin32Error(parked.opener.last_error());
  ASSERT_NO_FATAL_FAILURE(
      FinishGatedAtomicOpener(&parked, *hook_state, path, wait_ms));
}

// Verifies a plain FILE_OVERWRITE_IF on an active SEC_IMAGE mapping parks in
// FsRtlOplockBreakH behind an in-flight attribute-only
// FILE_OPEN_REQUIRING_OPLOCK create, wakes with STATUS_SHARING_VIOLATION when
// that create fails and backs out its atomic oplock, and cancels cleanly via
// CancelSynchronousIo without leaking FCB counts or oplock state.
TEST(CancelSuite, ImageMappedOverwriteWaitsForInFlightAtomicOplockAndCancels) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
  std::vector<uint8_t> pe_bytes;
  std::string error;
  ASSERT_TRUE(LoadVersionDllBytes(&pe_bytes, &error)) << error;

  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\img_atomic.dll", pe_bytes);

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, MakeLongIrpTimeoutConfig(wait_ms), &error))
      << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring target_key = L"\\IMG_ATOMIC.DLL";
  auto hook_state = std::make_shared<ImageAtomicHookState>();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kCreate, [hook_state, self_pid, target_key](
                                 const OpContext &ctx, NTSTATUS *status_out) {
    return HandleImageAtomicCreateHook(hook_state.get(), self_pid, target_key,
                                       ctx, status_out);
  });

  const std::wstring path = mount.Path(L"img_atomic.dll");
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
  fstest::core::UniqueHandle exec_sec;
  fstest::core::UniqueViewOfFile exec_view;
  {
    fstest::core::UniqueHandle h_exec(
        ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_EXECUTE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h_exec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    exec_sec.reset(::CreateFileMappingW(
        h_exec.get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
    ASSERT_TRUE(exec_sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    exec_view.reset(::MapViewOfFile(exec_sec.get(), FILE_MAP_READ, 0, 0, 0));
    ASSERT_TRUE(exec_view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  ASSERT_NO_FATAL_FAILURE(RunImageMappedAtomicBackoutWakesOverwrite(
      fs, hook_state, path, nt_path, wait_ms, neg_ms));
  ASSERT_NO_FATAL_FAILURE(RunImageMappedCancelParkedOverwrite(
      fs, hook_state, path, nt_path, wait_ms, neg_ms));

  exec_view.reset();
  exec_sec.reset();
  fs->ClearHooks();

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\img_atomic.dll", &stored));
  EXPECT_EQ(stored, pe_bytes);
  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_img_atomic_oplock.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
