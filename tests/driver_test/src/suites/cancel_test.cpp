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
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

constexpr DWORD kShareAll =
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr DWORD kBlockSize = 4096;
constexpr DWORD kLargeWriteSize = 64u * 1024u;
static_assert(kLargeWriteSize > EVENT_CONTEXT_MAX_SIZE);
constexpr DWORD kCancelDrainMs = 5000;
constexpr DWORD kOplockRwh = OPLOCK_LEVEL_CACHE_READ |
                             OPLOCK_LEVEL_CACHE_WRITE |
                             OPLOCK_LEVEL_CACHE_HANDLE;

struct ScopedClearHooks {
  std::shared_ptr<ControllableFs> fs;
  ~ScopedClearHooks() {
    if (fs != nullptr) {
      fs->ClearHooks();
    }
  }
};

// Cyclic barrier built solely on SRWLOCK + CONDITION_VARIABLE so the binary
// avoids MSVC <barrier>'s api-ms-win-core-synch-l1-2-0.dll import dependency.
class ReusableBarrier {
 public:
  explicit ReusableBarrier(int parties) noexcept : parties_(parties) {}
  ReusableBarrier(const ReusableBarrier &) = delete;
  ReusableBarrier &operator=(const ReusableBarrier &) = delete;
  ReusableBarrier(ReusableBarrier &&) = delete;
  ReusableBarrier &operator=(ReusableBarrier &&) = delete;

  void ArriveAndWait() noexcept {
    ::AcquireSRWLockExclusive(&lock_);
    const uint64_t gen = generation_;
    if (++waiting_ == parties_) {
      waiting_ = 0;
      ++generation_;
      ::WakeAllConditionVariable(&cv_);
    } else {
      while (generation_ == gen) {
        ::SleepConditionVariableSRW(&cv_, &lock_, INFINITE, 0);
      }
    }
    ::ReleaseSRWLockExclusive(&lock_);
  }

  void ArriveAndDrop() noexcept {
    ::AcquireSRWLockExclusive(&lock_);
    if (parties_ > 0) {
      --parties_;
    }
    if (waiting_ >= parties_) {
      waiting_ = 0;
      ++generation_;
      ::WakeAllConditionVariable(&cv_);
    }
    ::ReleaseSRWLockExclusive(&lock_);
  }

 private:
  SRWLOCK lock_ = SRWLOCK_INIT;
  CONDITION_VARIABLE cv_ = CONDITION_VARIABLE_INIT;
  int parties_ = 0;
  int waiting_ = 0;
  uint64_t generation_ = 0;
};

struct VirtualBuffer {
  void *ptr = nullptr;
  DWORD size = 0;

  explicit VirtualBuffer(DWORD bytes) noexcept : size(bytes) {
    ptr = ::VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE,
                         PAGE_READWRITE);
  }
  ~VirtualBuffer() {
    if (ptr != nullptr) {
      ::VirtualFree(ptr, 0, MEM_RELEASE);
    }
  }
  VirtualBuffer(const VirtualBuffer &) = delete;
  VirtualBuffer &operator=(const VirtualBuffer &) = delete;
};

// Heap-owned overlapped request state; if cancellation fails to drain before
// timeout, intentionally abandon the instance so late completion cannot touch
// freed memory.
struct AsyncRequest {
  fstest::core::UniqueHandle event;
  OVERLAPPED ov{};
  VirtualBuffer buf;
  bool pending = false;

  explicit AsyncRequest(DWORD bytes, uint64_t offset = 0)
      : event(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                             /*bInitialState=*/FALSE, nullptr)),
        buf(bytes) {
    ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    ov.hEvent = event.get();
  }

  bool valid() const noexcept { return event.valid() && buf.ptr != nullptr; }

  void Reset(uint64_t offset = 0) noexcept {
    ::ResetEvent(event.get());
    ov = OVERLAPPED{};
    ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    ov.hEvent = event.get();
    pending = false;
  }
};

struct AsyncRequestGuard {
  HANDLE handle = INVALID_HANDLE_VALUE;
  std::unique_ptr<AsyncRequest> req;

  ~AsyncRequestGuard() { CancelAndDrain(); }

  void CancelAndDrain() noexcept {
    if (req == nullptr || !req->pending || handle == INVALID_HANDLE_VALUE) {
      return;
    }
    req->pending = false;
    ::CancelIoEx(handle, &req->ov);
    if (::WaitForSingleObject(req->event.get(), kCancelDrainMs) !=
        WAIT_OBJECT_0) {
      std::fprintf(stderr,
                   "[cancel_test] Overlapped request failed to drain; "
                   "abandoning AsyncRequest state.\n");
      static_cast<void>(req.release());
    }
  }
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

::testing::AssertionResult WaitOverlappedError(HANDLE handle, AsyncRequest *req,
                                               DWORD timeout_ms, DWORD *err_out,
                                               DWORD *bytes_out = nullptr) {
  const DWORD wait_rc = ::WaitForSingleObject(req->event.get(), timeout_ms);
  if (wait_rc != WAIT_OBJECT_0) {
    return ::testing::AssertionFailure()
           << "Timed out waiting for overlapped completion (wait_rc=" << wait_rc
           << ")";
  }
  req->pending = false;
  DWORD transferred = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok =
      ::GetOverlappedResult(handle, &req->ov, &transferred, /*bWait=*/FALSE);
  *err_out = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
  if (bytes_out != nullptr) {
    *bytes_out = transferred;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CancelSyncUntilDone(HANDLE thread, HANDLE done_event,
                                               DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool issued = false;
  while (::GetTickCount64() < deadline) {
    if (::CancelSynchronousIo(thread) != FALSE) {
      issued = true;
    }
    const DWORD wait_rc =
        ::WaitForSingleObject(done_event, /*dwMilliseconds=*/10);
    if (wait_rc == WAIT_OBJECT_0) {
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
  const auto *bytes = static_cast<const uint8_t *>(guard.req->buf.ptr);
  EXPECT_TRUE(
      std::all_of(bytes, bytes + kBlockSize,
                  [expected_fill](uint8_t b) { return b == expected_fill; }));
}

std::wstring Win32DrivePathToNtPath(const std::wstring &path) {
  return L"\\??\\" + path;
}

DWORD WINAPI BlockingReadThreadProc(LPVOID param) {
  const auto *path = static_cast<const std::wstring *>(param);
  fstest::core::UniqueHandle h(::CreateFileW(path->c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_FLAG_NO_BUFFERING, nullptr));
  if (!h.valid()) {
    return 20;
  }
  VirtualBuffer buf(kBlockSize);
  if (buf.ptr == nullptr) {
    return 21;
  }
  DWORD read_bytes = 0;
  ::ReadFile(h.get(), buf.ptr, kBlockSize, &read_bytes, nullptr);
  return 0;
}

DWORD ParseHelperTimeoutMs(const std::vector<std::wstring> &args,
                           DWORD fallback_ms) noexcept {
  std::wstring raw;
  if (!GetHelperArgValue(args, L"timeout-ms", &raw) || raw.empty()) {
    return fallback_ms;
  }
  uint64_t val = 0;
  for (const wchar_t ch : raw) {
    if (ch < L'0' || ch > L'9') {
      return fallback_ms;
    }
    val = val * 10u + static_cast<uint64_t>(ch - L'0');
    if (val > 300000u) {
      return 300000u;
    }
  }
  return static_cast<DWORD>(std::max<uint64_t>(val, 1000u));
}

int RunTerminateThreadClient(const std::vector<std::wstring> &args) {
  std::wstring file_path;
  std::wstring kill_event_name;
  if (!GetHelperArgValue(args, L"file", &file_path) ||
      !GetHelperArgValue(args, L"kill-event", &kill_event_name)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, /*fallback_ms=*/15000);
  fstest::core::UniqueHandle kill_event(::OpenEventW(
      SYNCHRONIZE, /*bInheritHandle=*/FALSE, kill_event_name.c_str()));
  if (!kill_event.valid()) {
    return 11;
  }
  // Intentionally leaked: the worker may be terminated via TerminateThread
  // while still reading from the string.
  auto *heap_path = new std::wstring(file_path);
  fstest::core::UniqueHandle worker(::CreateThread(
      nullptr, 0, &BlockingReadThreadProc, heap_path, 0, nullptr));
  if (!worker.valid()) {
    delete heap_path;
    return 12;
  }
  if (::WaitForSingleObject(kill_event.get(),
                            std::max(timeout_ms, DWORD{30000})) !=
      WAIT_OBJECT_0) {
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
  if (!GetHelperArgValue(args, L"file", &file_path)) {
    return 10;
  }
  return static_cast<int>(BlockingReadThreadProc(&file_path));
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
  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(op, [gate, target_key](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == target_key) {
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
  fs->SetHook(op, nullptr);
  const bool final_joined = joined || worker.Join(timeout_ms);

  ASSERT_TRUE(cancel_res);
  ASSERT_TRUE(final_joined)
      << fstest::core::FormatWin32Error(worker.last_error());
  EXPECT_EQ(state->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_OPERATION_ABORTED));
}

::testing::AssertionResult StartRwhOplock(HANDLE handle,
                                          AsyncRequestGuard *guard) {
  auto req = std::make_unique<AsyncRequest>(
      static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)));
  if (!req->valid()) {
    return ::testing::AssertionFailure() << "Failed to allocate AsyncRequest";
  }
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = kOplockRwh;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  DWORD returned = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::DeviceIoControl(
      handle, FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf), req->buf.ptr,
      static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)), &returned,
      &req->ov);
  if (ok != FALSE) {
    return ::testing::AssertionFailure()
           << "FSCTL_REQUEST_OPLOCK completed synchronously";
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_IO_PENDING) {
    return ::testing::AssertionFailure() << "FSCTL_REQUEST_OPLOCK failed: "
                                         << fstest::core::FormatWin32Error(err);
  }
  req->pending = true;
  guard->handle = handle;
  guard->req = std::move(req);
  return ::testing::AssertionSuccess();
}

IoctlOutcome AckOplockToNone(HANDLE handle, DWORD timeout_ms) {
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = 0;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_ACK;
  REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  return SendIoctlBounded(handle, FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf),
                          &out_buf, sizeof(out_buf), timeout_ms);
}

// Known build-26100 (Windows Server 2025) failure tracked as GAP-02 (#1497)
// in baselines/dokan_driver.json.
TEST(CancelSuite, CancelSynchronousCreateAtGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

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

// Known Windows Server 2016-2025 (builds <= 26100) failure tracked as GAP-03
// (#1498) in baselines/dokan_driver.json (passes on Windows 11 25H2 build
// 26200 under Driver Verifier).
TEST(CancelSuite, CancelSynchronousSetEndOfFileAtGate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\sync_target.bin", std::vector<uint8_t>(kBlockSize, 0x2Au));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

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
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\ov.bin", std::vector<uint8_t>(kBlockSize * 2, 0x3Cu));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

  const std::wstring path = mount.Path(L"ov.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  // 1. CancelIo on the issuing thread cancels both overlapped read and write.
  {
    auto gate = CallbackGate::Create(timeout_ms);
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    auto hook = [gate](const OpContext &ctx, NTSTATUS *) {
      if (ctx.normalized_path == L"\\OV.BIN") {
        gate->Enter();
      }
      return false;
    };
    fs->SetHook(FsOp::kRead, hook);
    fs->SetHook(FsOp::kWrite, hook);

    AsyncRequestGuard rd{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    AsyncRequestGuard wr{
        h.get(), std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
    ASSERT_TRUE(rd.req->valid());
    ASSERT_TRUE(wr.req->valid());
    std::memset(wr.req->buf.ptr, 0x3Cu, kBlockSize);

    ASSERT_TRUE(StartPendingRead(h.get(), rd.req.get(), kBlockSize));
    ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kBlockSize));
    ASSERT_TRUE(gate->WaitForEntries(2, timeout_ms));

    ASSERT_NE(::CancelIo(h.get()), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    DWORD rd_err = ERROR_SUCCESS;
    DWORD wr_err = ERROR_SUCCESS;
    EXPECT_TRUE(
        WaitOverlappedError(h.get(), rd.req.get(), timeout_ms, &rd_err));
    EXPECT_TRUE(
        WaitOverlappedError(h.get(), wr.req.get(), timeout_ms, &wr_err));
    EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));

    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    fs->ClearHooks();
  }

  // 2. CancelIoEx targeting a single OVERLAPPED leaves the sibling intact.
  {
    auto gate1 = CallbackGate::Create(timeout_ms);
    auto gate2 = CallbackGate::Create(timeout_ms);
    ASSERT_TRUE(gate1->valid() && gate2->valid());
    fs->TrackGate(gate1);
    fs->TrackGate(gate2);
    auto seq = std::make_shared<std::atomic<int>>(0);
    const DWORD self_pid = ::GetCurrentProcessId();
    fs->SetHook(FsOp::kRead, [gate1, gate2, seq, self_pid](const OpContext &ctx,
                                                           NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\OV.BIN") {
        const int idx = seq->fetch_add(1, std::memory_order_acq_rel);
        if (idx == 0) {
          gate1->Enter();
        } else if (idx == 1) {
          gate2->Enter();
        }
      }
      return false;
    });

    AsyncRequestGuard r1{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    AsyncRequestGuard r2{
        h.get(), std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
    ASSERT_TRUE(r1.req->valid() && r2.req->valid());

    // Wait for r1 to claim gate1 before issuing r2 so mapping is deterministic.
    ASSERT_TRUE(StartPendingRead(h.get(), r1.req.get(), kBlockSize));
    ASSERT_TRUE(gate1->WaitForEntries(1, timeout_ms));
    ASSERT_TRUE(StartPendingRead(h.get(), r2.req.get(), kBlockSize));
    ASSERT_TRUE(gate2->WaitForEntries(1, timeout_ms));

    ASSERT_NE(::CancelIoEx(h.get(), &r1.req->ov), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    DWORD r1_err = ERROR_SUCCESS;
    EXPECT_TRUE(
        WaitOverlappedError(h.get(), r1.req.get(), timeout_ms, &r1_err));
    EXPECT_EQ(r1_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    EXPECT_EQ(::WaitForSingleObject(r2.req->event.get(), neg_ms), WAIT_TIMEOUT);

    gate2->ReleaseAll();
    DWORD r2_err = ERROR_SUCCESS;
    DWORD r2_bytes = 0;
    EXPECT_TRUE(WaitOverlappedError(h.get(), r2.req.get(), timeout_ms, &r2_err,
                                    &r2_bytes));
    EXPECT_EQ(r2_err, ERROR_SUCCESS) << fstest::core::FormatWin32Error(r2_err);
    EXPECT_EQ(r2_bytes, kBlockSize);

    gate1->ReleaseAll();
    EXPECT_TRUE(gate1->WaitForDrain(timeout_ms));
    EXPECT_TRUE(gate2->WaitForDrain(timeout_ms));
    fs->ClearHooks();
  }

  // 3. Cross-thread CancelIoEx(handle, nullptr) aborts all pending requests.
  {
    auto gate = CallbackGate::Create(timeout_ms);
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    auto hook = [gate](const OpContext &ctx, NTSTATUS *) {
      if (ctx.normalized_path == L"\\OV.BIN") {
        gate->Enter();
      }
      return false;
    };
    fs->SetHook(FsOp::kRead, hook);
    fs->SetHook(FsOp::kWrite, hook);

    AsyncRequestGuard rd{h.get(),
                         std::make_unique<AsyncRequest>(kBlockSize, 0)};
    AsyncRequestGuard wr{
        h.get(), std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
    ASSERT_TRUE(rd.req->valid() && wr.req->valid());
    std::memset(wr.req->buf.ptr, 0x3Cu, kBlockSize);

    ASSERT_TRUE(StartPendingRead(h.get(), rd.req.get(), kBlockSize));
    ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kBlockSize));
    ASSERT_TRUE(gate->WaitForEntries(2, timeout_ms));

    const HANDLE raw_h = h.get();
    auto cancel_ok = std::make_shared<std::atomic<bool>>(false);
    ScopedWorker canceler(timeout_ms);
    ASSERT_TRUE(canceler.Start([raw_h, cancel_ok] {
      cancel_ok->store(::CancelIoEx(raw_h, nullptr) != FALSE,
                       std::memory_order_release);
    }));
    ASSERT_TRUE(canceler.Join(timeout_ms));
    EXPECT_TRUE(cancel_ok->load(std::memory_order_acquire));

    DWORD rd_err = ERROR_SUCCESS;
    DWORD wr_err = ERROR_SUCCESS;
    EXPECT_TRUE(
        WaitOverlappedError(h.get(), rd.req.get(), timeout_ms, &rd_err));
    EXPECT_TRUE(
        WaitOverlappedError(h.get(), wr.req.get(), timeout_ms, &wr_err));
    EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));

    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    fs->ClearHooks();
  }

  ASSERT_NO_FATAL_FAILURE(AssertHealthyDirectRead(h.get(), 0x3Cu, timeout_ms));
  h.reset();
  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(mount, L"post_ov_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, CancelIoExVsCompletionBarrierRace) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int iterations = GetTestConfig().iterations;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\race.bin", std::vector<uint8_t>(kBlockSize, 0x5Au));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

  const std::wstring path = mount.Path(L"race.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(FsOp::kRead, [gate](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\RACE.BIN") {
      gate->Enter();
    }
    return false;
  });

  struct RaceShared {
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::atomic<LPOVERLAPPED> target_ov{nullptr};
    std::atomic<bool> stop{false};
    ReusableBarrier start_barrier{2};
    ReusableBarrier done_barrier{2};
  };
  auto shared = std::make_shared<RaceShared>();
  shared->handle = h.get();

  ScopedWorker canceler(timeout_ms);
  ASSERT_TRUE(canceler.Start([shared] {
    for (;;) {
      shared->start_barrier.ArriveAndWait();
      if (shared->stop.load(std::memory_order_acquire)) {
        return;
      }
      LPOVERLAPPED ov = shared->target_ov.load(std::memory_order_acquire);
      ::CancelIoEx(shared->handle, ov);
      shared->done_barrier.ArriveAndWait();
    }
  }));

  struct StopCanceler {
    std::shared_ptr<RaceShared> state;
    bool stopped = false;
    void Stop() {
      if (!stopped) {
        stopped = true;
        state->stop.store(true, std::memory_order_release);
        state->start_barrier.ArriveAndDrop();
      }
    }
    ~StopCanceler() { Stop(); }
  } stop_guard{shared};

  AsyncRequestGuard req_guard{h.get(),
                              std::make_unique<AsyncRequest>(kBlockSize)};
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

    shared->target_ov.store(&req_guard.req->ov, std::memory_order_release);
    shared->start_barrier.ArriveAndWait();
    gate->ReleaseAll();
    shared->done_barrier.ArriveAndWait();

    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(h.get(), req_guard.req.get(), timeout_ms,
                                    &err, &bytes))
        << "iter=" << i;
    EXPECT_TRUE(HasOverlappedIoCompleted(&req_guard.req->ov)) << "iter=" << i;
    if (err == ERROR_SUCCESS) {
      ++ok_count;
      ASSERT_EQ(bytes, kBlockSize) << "iter=" << i;
      const auto *data = static_cast<const uint8_t *>(req_guard.req->buf.ptr);
      EXPECT_EQ(data[0], 0x5Au) << "iter=" << i;
      EXPECT_EQ(data[kBlockSize - 1], 0x5Au) << "iter=" << i;
    } else {
      ++abort_count;
      EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
          << "iter=" << i << ": " << fstest::core::FormatWin32Error(err);
    }
    ASSERT_TRUE(gate->WaitForDrain(timeout_ms)) << "iter=" << i;
  }

  stop_guard.Stop();
  ASSERT_TRUE(canceler.Join(timeout_ms));
  fs->ClearHooks();
  std::printf(
      "[CancelIoExVsCompletionBarrierRace] iterations=%d ok=%d "
      "aborted=%d\n",
      iterations, ok_count, abort_count);

  ASSERT_NO_FATAL_FAILURE(AssertHealthyDirectRead(h.get(), 0x5Au, timeout_ms));
  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, TerminateThreadAndAbruptProcessExitWithParkedCallbacks) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\proc_cancel.bin", std::vector<uint8_t>(kBlockSize, 0x77u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  const std::wstring file_path = mount.Path(L"proc_cancel.bin");

  // Subcase 1: TerminateThread inside an isolated child while callback is
  // parked in user mode.
  {
    auto gate = CallbackGate::Create(timeout_ms);
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    fs->SetHook(FsOp::kRead, [gate](const OpContext &ctx, NTSTATUS *) {
      if (ctx.normalized_path == L"\\PROC_CANCEL.BIN") {
        gate->Enter();
      }
      return false;
    });

    const std::wstring kill_name = MakeUniqueKernelObjectName(L"term_thread");
    fstest::core::UniqueHandle kill_event(
        ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                       kill_name.c_str()));
    ASSERT_TRUE(kill_event.valid());

    ChildHelperProcess child;
    ASSERT_TRUE(
        child.Launch(L"terminate-thread-client",
                     {L"--file=" + file_path, L"--kill-event=" + kill_name,
                      L"--timeout-ms=" + std::to_wstring(timeout_ms)},
                     &error))
        << error;
    ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
    ASSERT_NE(::SetEvent(kill_event.get()), FALSE);

    DWORD exit_code = 1;
    const bool exited = child.Wait(timeout_ms, &exit_code);
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    fs->ClearHooks();

    ASSERT_TRUE(exited)
        << "Child blocked waiting for terminated thread while callback parked";
    EXPECT_EQ(exit_code, 0u);
    ASSERT_NO_FATAL_FAILURE(
        AssertHealthyVolume(mount, L"post_terminate_thread.txt"));
  }

  // Subcase 2: TerminateProcess while callback remains parked in user mode.
  {
    auto gate = CallbackGate::Create(timeout_ms);
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    fs->SetHook(FsOp::kRead, [gate](const OpContext &ctx, NTSTATUS *) {
      if (ctx.normalized_path == L"\\PROC_CANCEL.BIN") {
        gate->Enter();
      }
      return false;
    });

    ChildHelperProcess child;
    ASSERT_TRUE(
        child.Launch(L"abrupt-client", {L"--file=" + file_path}, &error))
        << error;
    ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
    const bool terminated = child.Terminate(1u, timeout_ms);
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    fs->ClearHooks();

    ASSERT_TRUE(terminated)
        << "Child process did not exit after TerminateProcess";
    ASSERT_NO_FATAL_FAILURE(
        AssertHealthyVolume(mount, L"post_terminate_process.txt"));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Known build-26100 (Windows Server 2025) guest hang tracked with
// skip_crash: true as GAP-01 (#1496) in baselines/dokan_driver.json.
TEST(CancelSuite, PendingRetryIrpOplockCancelRaces) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\oplock.bin", std::vector<uint8_t>(kBlockSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

  const std::wstring path = mount.Path(L"oplock.bin");
  const std::wstring nt_path = Win32DrivePathToNtPath(path);

  // Subcase 1: A not-yet-requested FILE_OPEN_REQUIRING_OPLOCK handle rejects a
  // second FILE_OPEN_REQUIRING_OPLOCK immediately with
  // STATUS_CANNOT_BREAK_OPLOCK and blocks a conflicting normal synchronous
  // NtCreateFile until cancelled.
  {
    auto h1 = OpenNtObject(
        nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
    ASSERT_TRUE(h1.ok()) << fstest::core::FormatNtStatus(h1.status);

    auto h2 = OpenNtObject(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        /*share_access=*/0,
        FILE_NON_DIRECTORY_FILE | fstest::nt::kFileOpenRequiringOplock);
    EXPECT_EQ(h2.status, fstest::nt::kStatusCannotBreakOplock);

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
      auto res = OpenNtObject(
          st->target, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
          /*share_access=*/0,
          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      st->status.store(res.status, std::memory_order_release);
      ::SetEvent(st->done.get());
    }));
    const auto cancel_res =
        CancelSyncUntilDone(opener.native_handle(), st->done.get(), timeout_ms);
    const bool joined =
        static_cast<bool>(cancel_res) ? opener.Join(timeout_ms) : false;
    h1.value->reset();
    const bool final_joined = joined || opener.Join(timeout_ms);
    ASSERT_TRUE(cancel_res);
    ASSERT_TRUE(final_joined);
    EXPECT_EQ(st->status.load(std::memory_order_acquire), STATUS_CANCELLED);
  }

  // Subcase 2: Barrier race between CancelSynchronousIo and RWH oplock break
  // acknowledgement on PendingRetryIrp.
  const int race_iters = std::min(GetTestConfig().iterations, 25);
  int opened_count = 0;
  int cancelled_count = 0;
  for (int i = 0; i < race_iters; ++i) {
    fstest::core::UniqueHandle holder(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid()) << "iter=" << i;

    AsyncRequestGuard break_guard;
    ASSERT_TRUE(StartRwhOplock(holder.get(), &break_guard)) << "iter=" << i;

    struct OpenerState {
      std::wstring target;
      fstest::core::UniqueHandle done;
      std::atomic<DWORD> err{ERROR_SUCCESS};
    };
    auto opener_st = std::make_shared<OpenerState>();
    opener_st->target = path;
    opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                         /*bInitialState=*/FALSE, nullptr));
    ASSERT_TRUE(opener_st->done.valid());

    ScopedWorker opener(timeout_ms);
    ASSERT_TRUE(opener.Start([opener_st] {
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle h(::CreateFileW(
          opener_st->target.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      opener_st->err.store(h.valid() ? ERROR_SUCCESS : ::GetLastError(),
                           std::memory_order_release);
      ::SetEvent(opener_st->done.get());
    }));

    DWORD break_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                    timeout_ms, &break_err))
        << "iter=" << i;
    ASSERT_EQ(break_err, ERROR_SUCCESS)
        << "iter=" << i << ": " << fstest::core::FormatWin32Error(break_err);

    auto gate_barrier = std::make_shared<ReusableBarrier>(2);
    const HANDLE opener_thread = opener.native_handle();
    ScopedWorker canceler(timeout_ms);
    ASSERT_TRUE(canceler.Start([gate_barrier, opener_thread] {
      gate_barrier->ArriveAndWait();
      ::CancelSynchronousIo(opener_thread);
    }));
    gate_barrier->ArriveAndWait();
    const IoctlOutcome ack = AckOplockToNone(holder.get(), timeout_ms);
    ASSERT_TRUE(canceler.Join(timeout_ms)) << "iter=" << i;
    ASSERT_TRUE(ack.succeeded && !ack.timed_out)
        << "iter=" << i << " ack failed (timed_out=" << ack.timed_out
        << "): " << fstest::core::FormatWin32Error(ack.win32_error);

    ASSERT_EQ(::WaitForSingleObject(opener_st->done.get(), timeout_ms),
              WAIT_OBJECT_0)
        << "iter=" << i;
    ASSERT_TRUE(opener.Join(timeout_ms)) << "iter=" << i;
    const DWORD err = opener_st->err.load(std::memory_order_acquire);
    if (err == ERROR_SUCCESS) {
      ++opened_count;
    } else {
      ++cancelled_count;
      EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
          << "iter=" << i << ": " << fstest::core::FormatWin32Error(err);
    }
  }
  std::printf(
      "[PendingRetryIrpOplockCancelRaces] iters=%d opened=%d "
      "aborted=%d\n",
      race_iters, opened_count, cancelled_count);

  // Subcase 3: After oplock break ack re-dispatches the retried create, gate
  // ZwCreateFile, shrink its pending IRP timeout via DokanResetTimeout(1), and
  // verify it completes cleanly when timed out.
  {
    fstest::core::UniqueHandle holder(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid());
    AsyncRequestGuard break_guard;
    ASSERT_TRUE(StartRwhOplock(holder.get(), &break_guard));

    const DWORD wait_ms = std::max(timeout_ms, DWORD{20000});
    auto retry_gate = CallbackGate::Create(wait_ms);
    ASSERT_TRUE(retry_gate->valid());
    fs->TrackGate(retry_gate);
    auto reset_ok = std::make_shared<std::atomic<int>>(0);
    const DWORD self_pid = ::GetCurrentProcessId();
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
    ScopedWorker opener(wait_ms);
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
    ASSERT_TRUE(WaitOverlappedError(holder.get(), break_guard.req.get(),
                                    wait_ms, &break_err));
    ASSERT_EQ(break_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(break_err);
    const IoctlOutcome ack = AckOplockToNone(holder.get(), wait_ms);
    ASSERT_TRUE(ack.succeeded && !ack.timed_out)
        << "ack failed (timed_out=" << ack.timed_out
        << "): " << fstest::core::FormatWin32Error(ack.win32_error);

    const bool entered = retry_gate->WaitForEntries(1, wait_ms);
    const DWORD done_wait =
        entered ? ::WaitForSingleObject(retry_st->done.get(), wait_ms)
                : WAIT_TIMEOUT;
    retry_gate->ReleaseAll();
    EXPECT_TRUE(retry_gate->WaitForDrain(wait_ms));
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
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertHealthyVolume(mount, L"post_oplock_cancel.txt"));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(CancelSuite, IrpTimeoutRacesLateUserModeCompletion) {
  // Timeout sweep runs every DOKAN_CHECK_INTERVAL (5000 ms). Allow generous
  // headroom even if the user passed a tighter --timeout-ms.
  const DWORD wait_ms = std::max(GetTestConfig().timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\timeout.bin", std::vector<uint8_t>(kBlockSize * 2, 0x66u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

  const std::wstring path = mount.Path(L"timeout.bin");
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(wait_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto reset_ok = std::make_shared<std::atomic<int>>(0);
  auto hook = [gate, reset_ok](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\TIMEOUT.BIN") {
      if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
        reset_ok->fetch_add(1, std::memory_order_acq_rel);
      }
      gate->Enter();
    }
    return false;
  };
  fs->SetHook(FsOp::kRead, hook);
  fs->SetHook(FsOp::kWrite, hook);

  // Issue both read and write together so both expire on the same 5 s sweep
  // (within DOKAN_MAIN_PULL_THREAD_COUNT_MIN == 2).
  AsyncRequestGuard rd{h.get(), std::make_unique<AsyncRequest>(kBlockSize, 0)};
  AsyncRequestGuard wr{h.get(),
                       std::make_unique<AsyncRequest>(kBlockSize, kBlockSize)};
  ASSERT_TRUE(rd.req->valid() && wr.req->valid());
  std::memset(wr.req->buf.ptr, 0x66u, kBlockSize);

  ASSERT_TRUE(StartPendingRead(h.get(), rd.req.get(), kBlockSize));
  ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kBlockSize));
  ASSERT_TRUE(gate->WaitForEntries(2, wait_ms));
  EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 2);

  DWORD rd_err = ERROR_SUCCESS;
  DWORD wr_err = ERROR_SUCCESS;
  const auto rd_wait =
      WaitOverlappedError(h.get(), rd.req.get(), wait_ms, &rd_err);
  const auto wr_wait =
      WaitOverlappedError(h.get(), wr.req.get(), wait_ms, &wr_err);

  // Deliver the late user-mode completions only after both timed out.
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  fs->ClearHooks();

  ASSERT_TRUE(rd_wait);
  ASSERT_TRUE(wr_wait);
  EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES))
      << fstest::core::FormatWin32Error(rd_err);
  EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES))
      << fstest::core::FormatWin32Error(wr_err);

  // Keepalive remains active across DokanCreateFileSystem, so subsequent I/O
  // must succeed on both the handle and the volume.
  ASSERT_NO_FATAL_FAILURE(AssertHealthyDirectRead(h.get(), 0x66u, wait_ms));
  h.reset();
  ASSERT_NO_FATAL_FAILURE(AssertHealthyVolume(mount, L"post_timeout.txt"));
  ASSERT_TRUE(mount.Unmount(wait_ms, &error)) << error;
}

void RunTimedOutCreateOrphanSubcase(
    const char *label, const std::shared_ptr<ControllableFs> &fs,
    const ScopedMount &mount, ULONG64 tracked_ctx, DWORD desired_access,
    DWORD flags_and_attrs, ACCESS_MASK required_access_mask,
    ULONG required_create_options, DWORD timeout_ms, DWORD sweep_wait_ms) {
  SCOPED_TRACE(label);
  auto gate = CallbackGate::Create(sweep_wait_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);

  auto parked_once = std::make_shared<std::atomic<bool>>(false);
  auto reset_ok = std::make_shared<std::atomic<int>>(0);
  auto cleanup_count = std::make_shared<std::atomic<int>>(0);
  auto cleanup_delete_pending = std::make_shared<std::atomic<bool>>(false);
  auto close_count = std::make_shared<std::atomic<int>>(0);
  auto cleanup_ev = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  auto close_ev = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(cleanup_ev->valid() && close_ev->valid());

  const DWORD self_pid = ::GetCurrentProcessId();
  ScopedClearHooks clear_hooks{fs};
  // Filter by desired_access and create_options so PreCreate minifilter probes
  // do not steal the gate. If a minifilter reissues the matching create after
  // the timed-out IRP completes with STATUS_INSUFFICIENT_RESOURCES (observed
  // with FILE_FLAG_DELETE_ON_CLOSE under WdFilter on Windows 11), fail the
  // reissue with STATUS_INSUFFICIENT_RESOURCES instead of falling through to
  // ControllableFs and opening/deleting the file.
  fs->SetHook(FsOp::kCreate, [gate, parked_once, reset_ok, self_pid,
                              tracked_ctx, required_access_mask,
                              required_create_options](const OpContext &ctx,
                                                       NTSTATUS *status_out) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\ORPHAN_CREATE.BIN" &&
        (ctx.desired_access & required_access_mask) == required_access_mask &&
        (ctx.create_options & required_create_options) ==
            required_create_options) {
      if (!parked_once->exchange(true, std::memory_order_acq_rel)) {
        ctx.file_info->Context = tracked_ctx;
        if (GetDokanApi().ResetTimeout(/*timeout=*/1, ctx.file_info) != FALSE) {
          reset_ok->fetch_add(1, std::memory_order_acq_rel);
        }
        gate->Enter();
        *status_out = STATUS_SUCCESS;
        return true;
      }
      *status_out = STATUS_INSUFFICIENT_RESOURCES;
      return true;
    }
    return false;
  });
  fs->SetHook(
      FsOp::kCleanup, [tracked_ctx, cleanup_count, cleanup_delete_pending,
                       cleanup_ev](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->Context == tracked_ctx) {
          if (ctx.file_info->DeletePending != FALSE) {
            cleanup_delete_pending->store(true, std::memory_order_release);
          }
          cleanup_count->fetch_add(1, std::memory_order_acq_rel);
          ::SetEvent(cleanup_ev->get());
        }
        return false;
      });
  fs->SetHook(FsOp::kClose, [tracked_ctx, close_count, close_ev](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->Context == tracked_ctx) {
      close_count->fetch_add(1, std::memory_order_acq_rel);
      ::SetEvent(close_ev->get());
    }
    return false;
  });

  struct OpenerState {
    std::wstring path;
    DWORD access = 0;
    DWORD flags = 0;
    fstest::core::UniqueHandle done;
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto opener_st = std::make_shared<OpenerState>();
  opener_st->path = mount.Path(L"orphan_create.bin");
  opener_st->access = desired_access;
  opener_st->flags = flags_and_attrs;
  opener_st->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(opener_st->done.valid());

  ScopedWorker opener(sweep_wait_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(opener.Start([opener_st] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(
        ::CreateFileW(opener_st->path.c_str(), opener_st->access, kShareAll,
                      nullptr, OPEN_EXISTING, opener_st->flags, nullptr));
    opener_st->err.store(h.valid() ? ERROR_SUCCESS : ::GetLastError(),
                         std::memory_order_release);
    ::SetEvent(opener_st->done.get());
  }));

  const bool entered = gate->WaitForEntries(1, sweep_wait_ms);
  const DWORD done_wait =
      entered ? ::WaitForSingleObject(opener_st->done.get(), sweep_wait_ms)
              : WAIT_TIMEOUT;
  // Release user mode only after the caller's CreateFileW fails with timeout so
  // the STATUS_SUCCESS + non-zero Context reply arrives after PendingIrp
  // removal.
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(sweep_wait_ms));
  ASSERT_TRUE(opener.Join(sweep_wait_ms));

  ASSERT_TRUE(entered) << "Gated ZwCreateFile never entered callback";
  EXPECT_EQ(reset_ok->load(std::memory_order_acquire), 1);
  ASSERT_EQ(done_wait, WAIT_OBJECT_0);
  const DWORD err = opener_st->err.load(std::memory_order_acquire);
  EXPECT_EQ(err, static_cast<DWORD>(ERROR_NO_SYSTEM_RESOURCES))
      << fstest::core::FormatWin32Error(err);

  const HANDLE orphan_events[2] = {cleanup_ev->get(), close_ev->get()};
  const DWORD orphan_wait =
      ::WaitForMultipleObjects(2, orphan_events, /*bWaitAll=*/TRUE, timeout_ms);
  fs->ClearHooks();

  EXPECT_EQ(orphan_wait, WAIT_OBJECT_0)
      << "Timed out waiting for synthetic orphan Cleanup/CloseFile (cleanup="
      << cleanup_count->load(std::memory_order_acquire)
      << ", close=" << close_count->load(std::memory_order_acquire) << ")";
  EXPECT_EQ(cleanup_count->load(std::memory_order_acquire), 1);
  EXPECT_FALSE(cleanup_delete_pending->load(std::memory_order_acquire));
  EXPECT_EQ(close_count->load(std::memory_order_acquire), 1);
}

// Known dokan3.sys context leak tracked as GAP-06 (#1461) in
// baselines/dokan_driver.json: when a pending IRP_MJ_CREATE times out before
// user mode returns STATUS_SUCCESS + non-zero Context, DokanCompleteIrp
// discards the late reply without delivering synthetic Cleanup/CloseFile.
TEST(CancelSuite, TimedOutCreateDeliversOrphanCleanupAndClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD sweep_wait_ms = std::max(timeout_ms, DWORD{20000});
  auto fs = ControllableFs::Create();
  const std::vector<uint8_t> seeded(kBlockSize, 0x4Du);
  fs->SeedFile(L"\\orphan_create.bin", seeded);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(RunTimedOutCreateOrphanSubcase(
      "normal_open", fs, mount, 0x0000D0CA14610001ULL,
      GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL,
      FILE_READ_DATA | FILE_WRITE_ATTRIBUTES, /*required_create_options=*/0,
      timeout_ms, sweep_wait_ms));

  ASSERT_NO_FATAL_FAILURE(RunTimedOutCreateOrphanSubcase(
      "delete_on_close", fs, mount, 0x0000D0CA14610002ULL,
      DELETE | FILE_READ_ATTRIBUTES, FILE_FLAG_DELETE_ON_CLOSE, DELETE,
      FILE_DELETE_ON_CLOSE, timeout_ms, sweep_wait_ms));

  // Verify \orphan_create.bin survived the discarded FILE_FLAG_DELETE_ON_CLOSE
  // open and was neither unlinked nor left delete-pending.
  const std::wstring target = mount.Path(L"orphan_create.bin");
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

void FillLargePattern(void *buf, DWORD bytes, uint8_t seed) noexcept {
  auto *out = static_cast<uint8_t *>(buf);
  for (DWORD i = 0; i < bytes; ++i) {
    out[i] = static_cast<uint8_t>((i * 37u + seed) & 0xFFu);
  }
}

void AssertLargeOverlappedWrite(HANDLE handle, uint64_t offset, uint8_t seed,
                                DWORD timeout_ms) {
  AsyncRequestGuard wr{handle,
                       std::make_unique<AsyncRequest>(kLargeWriteSize, offset)};
  ASSERT_TRUE(wr.req->valid());
  FillLargePattern(wr.req->buf.ptr, kLargeWriteSize, seed);

  DWORD transferred = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::WriteFile(handle, wr.req->buf.ptr, kLargeWriteSize,
                              &transferred, &wr.req->ov);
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
  EXPECT_EQ(transferred, kLargeWriteSize);
}

void RunLargeWriteCancelRaceLoop(HANDLE handle, int iterations,
                                 DWORD timeout_ms) {
  struct RaceShared {
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::atomic<LPOVERLAPPED> target_ov{nullptr};
    std::atomic<bool> stop{false};
    ReusableBarrier start_barrier{2};
    ReusableBarrier done_barrier{2};
  };
  auto shared = std::make_shared<RaceShared>();
  shared->handle = handle;

  ScopedWorker canceler(timeout_ms);
  ASSERT_TRUE(canceler.Start([shared] {
    for (;;) {
      shared->start_barrier.ArriveAndWait();
      if (shared->stop.load(std::memory_order_acquire)) {
        return;
      }
      LPOVERLAPPED ov = shared->target_ov.load(std::memory_order_acquire);
      ::CancelIoEx(shared->handle, ov);
      shared->done_barrier.ArriveAndWait();
    }
  }));
  struct StopCanceler {
    std::shared_ptr<RaceShared> state;
    bool stopped = false;
    void Stop() {
      if (!stopped) {
        stopped = true;
        state->stop.store(true, std::memory_order_release);
        state->start_barrier.ArriveAndDrop();
      }
    }
    ~StopCanceler() { Stop(); }
  } stop_guard{shared};

  AsyncRequestGuard wr{handle, std::make_unique<AsyncRequest>(kLargeWriteSize)};
  ASSERT_TRUE(wr.req->valid());
  FillLargePattern(wr.req->buf.ptr, kLargeWriteSize, 0x51u);

  int ok_count = 0;
  int abort_count = 0;
  for (int i = 0; i < iterations; ++i) {
    wr.req->Reset(0);
    DWORD immediate = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::WriteFile(handle, wr.req->buf.ptr, kLargeWriteSize,
                                &immediate, &wr.req->ov);
    if (ok != FALSE) {
      ++ok_count;
      EXPECT_EQ(immediate, kLargeWriteSize) << "iter=" << i;
      continue;
    }
    const DWORD start_err = ::GetLastError();
    ASSERT_EQ(start_err, static_cast<DWORD>(ERROR_IO_PENDING))
        << "iter=" << i << ": " << fstest::core::FormatWin32Error(start_err);
    wr.req->pending = true;

    shared->target_ov.store(&wr.req->ov, std::memory_order_release);
    shared->start_barrier.ArriveAndWait();
    shared->done_barrier.ArriveAndWait();

    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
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
    }
  }
  stop_guard.Stop();
  ASSERT_TRUE(canceler.Join(timeout_ms));
  std::printf(
      "[LargeNonBufferedWriteCancelRacesEventWrite] iters=%d ok=%d "
      "aborted=%d\n",
      iterations, ok_count, abort_count);
}

// Regression guard (#1403): exercises the > EVENT_CONTEXT_MAX_SIZE (32 KiB)
// FSCTL_EVENT_WRITE large-write path across round-trip data integrity, gated
// CancelIoEx after FSCTL_EVENT_WRITE completion, and gated unmount under
// Driver Verifier.
TEST(CancelSuite, LargeNonBufferedOverlappedWriteCancelAndUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  {
    auto fs = ControllableFs::Create();
    fs->SeedFile(L"\\large_write.bin",
                 std::vector<uint8_t>(kLargeWriteSize * 2, 0u));

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(L"large_write.bin");
    fstest::core::UniqueHandle h(::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

    // 1. Full 64 KiB non-buffered overlapped write round-trip.
    ASSERT_NO_FATAL_FAILURE(
        AssertLargeOverlappedWrite(h.get(), /*offset=*/0, 0x13u, timeout_ms));
    std::vector<uint8_t> expected_first(kLargeWriteSize, 0u);
    FillLargePattern(expected_first.data(), kLargeWriteSize, 0x13u);
    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\large_write.bin", &stored));
    ASSERT_EQ(stored.size(), kLargeWriteSize * 2);
    EXPECT_EQ(
        std::memcmp(stored.data(), expected_first.data(), kLargeWriteSize), 0);

    // 2. Gated 64 KiB write cancelled via CancelIoEx while parked in WriteFile.
    {
      auto gate = CallbackGate::Create(timeout_ms);
      ASSERT_TRUE(gate->valid());
      fs->TrackGate(gate);
      ScopedClearHooks clear_hooks{fs};
      fs->SetHook(FsOp::kWrite, [gate](const OpContext &ctx, NTSTATUS *) {
        if (ctx.normalized_path == L"\\LARGE_WRITE.BIN") {
          gate->Enter();
        }
        return false;
      });
      // Declare wr before gate_guard so scope unwind releases the gate before
      // AsyncRequestGuard::CancelAndDrain waits for the overlapped write.
      AsyncRequestGuard wr{h.get(), std::make_unique<AsyncRequest>(
                                        kLargeWriteSize, kLargeWriteSize)};
      GateReleaseGuard gate_guard{gate};
      ASSERT_TRUE(wr.req->valid());
      FillLargePattern(wr.req->buf.ptr, kLargeWriteSize, 0x29u);

      ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kLargeWriteSize));
      ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
      ASSERT_NE(::CancelIoEx(h.get(), &wr.req->ov), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());

      DWORD wr_err = ERROR_SUCCESS;
      EXPECT_TRUE(
          WaitOverlappedError(h.get(), wr.req.get(), timeout_ms, &wr_err));
      EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
          << fstest::core::FormatWin32Error(wr_err);

      gate->ReleaseAll();
      EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
      fs->ClearHooks();
    }

    // Verify follow-up 64 KiB write commits cleanly after gated cancellation.
    ASSERT_NO_FATAL_FAILURE(AssertLargeOverlappedWrite(h.get(), kLargeWriteSize,
                                                       0x7Bu, timeout_ms));
    std::vector<uint8_t> expected_second(kLargeWriteSize, 0u);
    FillLargePattern(expected_second.data(), kLargeWriteSize, 0x7Bu);
    stored.clear();
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\large_write.bin", &stored));
    ASSERT_EQ(stored.size(), kLargeWriteSize * 2);
    EXPECT_EQ(std::memcmp(stored.data() + kLargeWriteSize,
                          expected_second.data(), kLargeWriteSize),
              0);

    h.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }

  // 3. Unmount while a 64 KiB non-buffered overlapped write is parked in
  // user mode must unblock the caller promptly and tear down cleanly.
  {
    auto fs = ControllableFs::Create();
    fs->SeedFile(L"\\large_unmount.bin",
                 std::vector<uint8_t>(kLargeWriteSize, 0u));

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(L"large_unmount.bin");
    fstest::core::UniqueHandle h(::CreateFileW(
        path.c_str(), GENERIC_WRITE, kShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

    DWORD wr_err = ERROR_SUCCESS;
    ::testing::AssertionResult wait_res = ::testing::AssertionFailure();
    {
      auto gate = CallbackGate::Create(timeout_ms);
      ASSERT_TRUE(gate->valid());
      fs->TrackGate(gate);
      ScopedClearHooks clear_hooks{fs};
      fs->SetHook(FsOp::kWrite, [gate](const OpContext &ctx, NTSTATUS *) {
        if (ctx.normalized_path == L"\\LARGE_UNMOUNT.BIN") {
          gate->Enter();
        }
        return false;
      });
      // Declare wr before gate_guard inside a scope that ends before h.reset()
      // so scope unwind releases the gate and drains overlapped I/O while h is
      // still open.
      AsyncRequestGuard wr{h.get(),
                           std::make_unique<AsyncRequest>(kLargeWriteSize, 0)};
      GateReleaseGuard gate_guard{gate};
      ASSERT_TRUE(wr.req->valid());
      FillLargePattern(wr.req->buf.ptr, kLargeWriteSize, 0x99u);

      ASSERT_TRUE(StartPendingWrite(h.get(), wr.req.get(), kLargeWriteSize));
      ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));

      EXPECT_NE(GetDokanApi().RemoveMountPoint(mount.mount_point().c_str()),
                FALSE);
      wait_res =
          WaitOverlappedError(h.get(), wr.req.get(), timeout_ms, &wr_err);
      gate->ReleaseAll();
      EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    }
    h.reset();

    ASSERT_TRUE(wait_res);
    EXPECT_NE(wr_err, ERROR_SUCCESS);
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

// Known dokan3.sys Driver Verifier 0xC9 (0x7) BugCheck tracked as GAP-12
// (#1403) in baselines/dokan_driver.json (skip_crash): when CancelIoEx races
// FSCTL_EVENT_WRITE, DokanEventWrite (sys/event.c) calls
// IoSetCancelRoutine(writeIrp, DokanIrpCancelRoutine) while IoCancelIrp has
// already cleared CancelRoutine to NULL, re-installing DokanIrpCancelRoutine
// without clearing it back to NULL before DokanIrpCancelRoutine completes the
// IRP.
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
  ASSERT_NO_FATAL_FAILURE(
      AssertLargeOverlappedWrite(h.get(), kLargeWriteSize, 0x7Bu, timeout_ms));
  std::vector<uint8_t> expected_second(kLargeWriteSize, 0u);
  FillLargePattern(expected_second.data(), kLargeWriteSize, 0x7Bu);
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\large_write_race.bin", &stored));
  ASSERT_EQ(stored.size(), kLargeWriteSize * 2);
  EXPECT_EQ(std::memcmp(stored.data() + kLargeWriteSize, expected_second.data(),
                        kLargeWriteSize),
            0);

  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
