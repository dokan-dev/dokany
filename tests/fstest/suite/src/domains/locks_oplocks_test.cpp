// SPDX-License-Identifier: MIT

#include "fstest/suite/register_suites.h"

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/os_info.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/test_fixture.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <ios>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fstest {
namespace {

constexpr DWORD kWaitObject0 = static_cast<DWORD>(WAIT_OBJECT_0);
constexpr DWORD kWaitTimeout = static_cast<DWORD>(WAIT_TIMEOUT);
constexpr DWORD kOplockRh = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE;
constexpr DWORD kOplockRwh = OPLOCK_LEVEL_CACHE_READ |
                             OPLOCK_LEVEL_CACHE_WRITE |
                             OPLOCK_LEVEL_CACHE_HANDLE;
// WDK <ntifs.h> IoStatus.Information values for legacy oplock completions.
constexpr DWORD kFileOplockBrokenToLevel2 = 0x00000007u;
constexpr DWORD kFileOplockBrokenToNone = 0x00000008u;

core::Win32Result<core::UniqueHandle> OpenRw(
    const std::wstring &path, DWORD flags = FILE_ATTRIBUTE_NORMAL) {
  return core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE,
                               core::kShareAll, OPEN_EXISTING, flags);
}

BOOL LockRange(HANDLE h, uint64_t offset, uint64_t length,
               DWORD flags) noexcept {
  OVERLAPPED ov = MakeOffsetOverlapped(offset);
  const DWORD len_low = static_cast<DWORD>(length & 0xFFFFFFFFULL);
  const DWORD len_high = static_cast<DWORD>(length >> 32);
  return ::LockFileEx(h, flags, /*dwReserved=*/0, len_low, len_high, &ov);
}

BOOL UnlockRange(HANDLE h, uint64_t offset, uint64_t length) noexcept {
  OVERLAPPED ov = MakeOffsetOverlapped(offset);
  const DWORD len_low = static_cast<DWORD>(length & 0xFFFFFFFFULL);
  const DWORD len_high = static_cast<DWORD>(length >> 32);
  return ::UnlockFileEx(h, /*dwReserved=*/0, len_low, len_high, &ov);
}

void AssertLockConflict(HANDLE h, uint64_t offset, uint64_t length,
                        DWORD flags = LOCKFILE_EXCLUSIVE_LOCK |
                                      LOCKFILE_FAIL_IMMEDIATELY) {
  EXPECT_WIN32_ERROR(LockRange(h, offset, length, flags), ERROR_LOCK_VIOLATION);
}

core::Win32Result<std::string> ReadAt(HANDLE h, int64_t offset, DWORD len) {
  core::Win32Result<std::string> res{};
  if (!SeekBegin(h, offset)) {
    res.error = ::GetLastError();
    return res;
  }
  std::string buf(len, '\0');
  DWORD bytes_read = 0;
  ::SetLastError(ERROR_SUCCESS);
  if (::ReadFile(h, buf.data(), len, &bytes_read, nullptr) == FALSE) {
    res.error = ::GetLastError();
    return res;
  }
  buf.resize(bytes_read);
  res.error = ERROR_SUCCESS;
  res.value = std::move(buf);
  return res;
}

core::Win32Result<DWORD> WriteAt(HANDLE h, int64_t offset,
                                 std::string_view data) {
  core::Win32Result<DWORD> res{};
  if (!SeekBegin(h, offset)) {
    res.error = ::GetLastError();
    return res;
  }
  DWORD written = 0;
  ::SetLastError(ERROR_SUCCESS);
  if (::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written,
                  nullptr) == FALSE) {
    res.error = ::GetLastError();
    return res;
  }
  res.error = ERROR_SUCCESS;
  res.value = written;
  return res;
}

REQUEST_OPLOCK_INPUT_BUFFER MakeOplockRequest(DWORD level,
                                              DWORD flags) noexcept {
  REQUEST_OPLOCK_INPUT_BUFFER buf{};
  buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  buf.StructureLength = sizeof(REQUEST_OPLOCK_INPUT_BUFFER);
  buf.RequestedOplockLevel = level;
  buf.Flags = flags;
  return buf;
}

// Ensures any in-flight overlapped IRP is cancelled and drained before its
// stack-scoped OVERLAPPED and output buffers unwind on an early ASSERT failure.
class PendingIoGuard {
 public:
  PendingIoGuard() noexcept = default;
  PendingIoGuard(HANDLE h, OVERLAPPED *ov) noexcept
      : handle_(h), ov_(ov), armed_(h != nullptr && ov != nullptr) {}
  ~PendingIoGuard() { CancelAndDrain(); }

  PendingIoGuard(const PendingIoGuard &) = delete;
  PendingIoGuard &operator=(const PendingIoGuard &) = delete;

  void Arm(HANDLE h, OVERLAPPED *ov) noexcept {
    CancelAndDrain();
    handle_ = h;
    ov_ = ov;
    armed_ = (h != nullptr && ov != nullptr);
  }

  void Disarm() noexcept { armed_ = false; }
  bool armed() const noexcept { return armed_; }

  void CancelAndDrain() noexcept {
    if (!armed_ || handle_ == nullptr || ov_ == nullptr) {
      return;
    }
    armed_ = false;
    ::CancelIoEx(handle_, ov_);
    DWORD ignored = 0;
    ::GetOverlappedResult(handle_, ov_, &ignored, TRUE);
  }

 private:
  HANDLE handle_ = nullptr;
  OVERLAPPED *ov_ = nullptr;
  bool armed_ = false;
};

// Heap-allocated (std::shared_ptr) worker context co-owned by ScopedThread: it
// owns copies of every path plus its own completion event, so a worker that
// outlives a timed-out Join() never touches the test's stack frame.
struct OplockWorkerContext {
  enum class Action {
    kOpen,
    kOpenRead,
    kNtCreate,
    kMove,
    kDelete,
    kSetRename,
    kSetDisposition,
  };

  Action action = Action::kOpen;
  std::wstring path;
  std::wstring target_path;
  core::UniqueHandle op_handle;
  bool delete_file = true;
  DWORD desired_access = GENERIC_READ;
  DWORD share_mode = core::kShareAll;
  DWORD creation_disposition = OPEN_EXISTING;
  ULONG nt_create_options = 0;
  bool retain_handle = false;
  core::UniqueHandle opened_handle;
  core::UniqueHandle started_event;
  core::UniqueHandle done_event;
  std::atomic<DWORD> err{ERROR_SUCCESS};
  std::atomic<NTSTATUS> nt_status{STATUS_UNSUCCESSFUL};
  std::atomic<bool> succeeded{false};
  std::string read_data;

  static DWORD WINAPI Run(LPVOID param) {
    auto *ctx = static_cast<OplockWorkerContext *>(param);
    if (ctx->started_event.valid()) {
      ::SetEvent(ctx->started_event.get());
    }
    if (ctx->action == Action::kOpen || ctx->action == Action::kOpenRead) {
      auto h2 = core::CreateWin32File(
          ctx->path, ctx->desired_access, ctx->share_mode,
          ctx->creation_disposition, FILE_ATTRIBUTE_NORMAL);
      if (!h2) {
        ctx->err.store(h2.error, std::memory_order_release);
      } else if (ctx->action == Action::kOpenRead) {
        auto rd = core::ReadAllBytes(h2.value->get());
        if (!rd) {
          ctx->err.store(rd.error, std::memory_order_release);
        } else {
          ctx->read_data = std::move(*rd.value);
          ctx->succeeded.store(true, std::memory_order_release);
        }
      } else {
        ctx->succeeded.store(true, std::memory_order_release);
      }
    } else if (ctx->action == Action::kNtCreate) {
      auto h2 = core::NtCreateFilePath(
          ctx->path, ctx->desired_access, FILE_ATTRIBUTE_NORMAL,
          ctx->share_mode, ctx->creation_disposition, ctx->nt_create_options);
      const bool valid = h2.value.has_value() && h2.value->valid();
      ctx->nt_status.store(h2.status, std::memory_order_release);
      ctx->succeeded.store(valid, std::memory_order_release);
      if (ctx->retain_handle && valid) {
        ctx->opened_handle = std::move(*h2.value);
      }
    } else if (ctx->action == Action::kMove) {
      ::SetLastError(ERROR_SUCCESS);
      if (::MoveFileExW(ctx->path.c_str(), ctx->target_path.c_str(), 0) !=
          FALSE) {
        ctx->succeeded.store(true, std::memory_order_release);
      } else {
        ctx->err.store(::GetLastError(), std::memory_order_release);
      }
    } else if (ctx->action == Action::kSetRename ||
               ctx->action == Action::kSetDisposition) {
      const core::NtResult<void> res =
          (ctx->action == Action::kSetRename)
              ? core::SetRenameInfo(ctx->op_handle.get(), ctx->target_path,
                                    nullptr, /*replace_if_exists=*/false)
              : core::SetDisposition(ctx->op_handle.get(), ctx->delete_file);
      ctx->nt_status.store(res.status, std::memory_order_release);
      ctx->op_handle.reset();
      if (nt::NtSuccess(res.status)) {
        ctx->succeeded.store(true, std::memory_order_release);
      } else {
        ctx->err.store(ERROR_GEN_FAILURE, std::memory_order_release);
      }
    } else {
      ::SetLastError(ERROR_SUCCESS);
      if (::DeleteFileW(ctx->path.c_str()) != FALSE) {
        ctx->succeeded.store(true, std::memory_order_release);
      } else {
        ctx->err.store(::GetLastError(), std::memory_order_release);
      }
    }
    ::SetEvent(ctx->done_event.get());
    return 0;
  }
};

::testing::AssertionResult StartPendingFsctl(HANDLE h, DWORD ioctl_code,
                                             void *in_buf, DWORD in_size,
                                             void *out_buf, DWORD out_size,
                                             OVERLAPPED *ov) {
  DWORD bytes_ret = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::DeviceIoControl(h, ioctl_code, in_buf, in_size, out_buf,
                                    out_size, &bytes_ret, ov);
  const DWORD err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
  if (ok != FALSE) {
    return ::testing::AssertionFailure()
           << "Expected DeviceIoControl(0x" << std::hex << ioctl_code
           << ") to return ERROR_IO_PENDING, but it completed synchronously";
  }
  if (err != static_cast<DWORD>(ERROR_IO_PENDING)) {
    return ::testing::AssertionFailure()
           << "Expected ERROR_IO_PENDING from DeviceIoControl(0x" << std::hex
           << ioctl_code << "), got " << core::FormatWin32Error(err);
  }
  return ::testing::AssertionSuccess();
}

// Reusable RAII oplock test harness enforcing teardown order:
//   1. Cancel/drain pending overlapped IRPs (ack_guard, ov_guard)
//   2. Close file handle (unblocking any waiting peer worker thread)
//   3. Join worker thread (ScopedThread)
//   4. Destroy OVERLAPPED structs, output buffers, and event handles
// The peer worker never references harness or test stack storage: each worker
// run gets a fresh heap OplockWorkerContext co-owned by `worker`.
struct OplockHarness {
  core::UniqueHandle break_event;
  core::UniqueHandle ack_event;
  REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  REQUEST_OPLOCK_OUTPUT_BUFFER ack_out_buf{};
  OVERLAPPED ov{};
  OVERLAPPED ack_ov{};
  std::shared_ptr<OplockWorkerContext> worker_ctx;
  ScopedThread worker;
  core::UniqueHandle handle;
  PendingIoGuard ov_guard;
  PendingIoGuard ack_guard;

  ~OplockHarness() { CloseHandle(); }

  OplockHarness() = default;
  OplockHarness(const OplockHarness &) = delete;
  OplockHarness &operator=(const OplockHarness &) = delete;

  void CloseHandle() noexcept {
    ack_guard.CancelAndDrain();
    ov_guard.CancelAndDrain();
    handle.reset();
  }

  ::testing::AssertionResult Init() {
    for (core::UniqueHandle *ev : {&break_event, &ack_event}) {
      ::SetLastError(ERROR_SUCCESS);
      ev->reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
      const DWORD err = ::GetLastError();
      if (!ev->valid()) {
        return ::testing::AssertionFailure()
               << "CreateEventW failed: " << core::FormatWin32Error(err);
      }
    }
    ov = MakeOffsetOverlapped(0, break_event.get());
    ack_ov = MakeOffsetOverlapped(0, ack_event.get());
    return ::testing::AssertionSuccess();
  }

  // Manual-reset event signaled when the most recently started worker has
  // finished its action (nullptr before the first worker is started).
  HANDLE WorkerDoneEvent() const noexcept {
    return worker_ctx != nullptr ? worker_ctx->done_event.get() : nullptr;
  }

  ::testing::AssertionResult WaitWorkerStarted(DWORD timeout_ms) const {
    if (worker_ctx == nullptr) {
      return ::testing::AssertionFailure() << "No worker was started";
    }
    const DWORD wait_rc =
        ::WaitForSingleObject(worker_ctx->started_event.get(), timeout_ms);
    if (wait_rc != kWaitObject0) {
      return ::testing::AssertionFailure()
             << "Worker did not start in time (wait_rc=" << wait_rc << ")";
    }
    return ::testing::AssertionSuccess();
  }

  // Replaces `worker_ctx` with a fresh heap context owning its own start and
  // completion events. A previous worker (if still running) keeps its own
  // context alive through `worker`, so contexts are never shared between runs.
  ::testing::AssertionResult NewWorkerContext() {
    auto ctx = std::make_shared<OplockWorkerContext>();
    for (core::UniqueHandle *ev : {&ctx->started_event, &ctx->done_event}) {
      ::SetLastError(ERROR_SUCCESS);
      ev->reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
      const DWORD err = ::GetLastError();
      if (!ev->valid()) {
        return ::testing::AssertionFailure()
               << "CreateEventW(worker event) failed: "
               << core::FormatWin32Error(err);
      }
    }
    worker_ctx = std::move(ctx);
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult StartWorker() {
    if (!worker.Start(&OplockWorkerContext::Run, worker_ctx)) {
      return ::testing::AssertionFailure()
             << "Worker start failed: "
             << core::FormatWin32Error(worker.LastError());
    }
    return ::testing::AssertionSuccess();
  }

  // Fails if a previous oplock request issued through `ov` is still pending:
  // overwriting `ov` / `out_buf` under an in-flight IRP would corrupt it.
  ::testing::AssertionResult CheckNoPendingRequest(const char *caller) const {
    if (ov_guard.armed()) {
      return ::testing::AssertionFailure()
             << caller
             << " called while a previous oplock request is still pending; "
                "call WaitBreak() or CloseHandle() first";
    }
    return ::testing::AssertionSuccess();
  }

  // Fails if a previous acknowledgment issued through `ack_ov` is still
  // pending.
  ::testing::AssertionResult CheckNoPendingAck(const char *caller) const {
    if (ack_guard.armed()) {
      return ::testing::AssertionFailure()
             << caller
             << " called while a previous oplock acknowledgment is still "
                "pending; call WaitPendingAckBreak() or CloseHandle() first";
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult Open(const std::wstring &path, DWORD access,
                                  DWORD share = core::kShareAll,
                                  DWORD disp = OPEN_EXISTING,
                                  DWORD flags = FILE_ATTRIBUTE_NORMAL |
                                                FILE_FLAG_OVERLAPPED) {
    auto opened = core::CreateWin32File(path, access, share, disp, flags);
    if (!opened) {
      return ::testing::AssertionFailure()
             << "CreateWin32File failed: "
             << core::FormatWin32Error(opened.error);
    }
    handle = std::move(*opened.value);
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult RequestModernOnSlot(
      DWORD level, HANDLE event, OVERLAPPED *slot_ov,
      REQUEST_OPLOCK_OUTPUT_BUFFER *slot_out, PendingIoGuard *slot_guard) {
    std::memset(slot_out, 0xCC, sizeof(*slot_out));
    ::ResetEvent(event);
    *slot_ov = MakeOffsetOverlapped(0, event);
    REQUEST_OPLOCK_INPUT_BUFFER in_buf =
        MakeOplockRequest(level, REQUEST_OPLOCK_INPUT_FLAG_REQUEST);
    auto res =
        StartPendingFsctl(handle.get(), nt::kFsctlRequestOplock, &in_buf,
                          sizeof(in_buf), slot_out, sizeof(*slot_out), slot_ov);
    if (!res) {
      return res;
    }
    slot_guard->Arm(handle.get(), slot_ov);
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult RequestModern(DWORD level) {
    if (auto idle = CheckNoPendingRequest("RequestModern"); !idle) {
      return idle;
    }
    return RequestModernOnSlot(level, break_event.get(), &ov, &out_buf,
                               &ov_guard);
  }

  ::testing::AssertionResult RequestModernUpgrade(DWORD level) {
    if (auto idle = CheckNoPendingAck("RequestModernUpgrade"); !idle) {
      return idle;
    }
    return RequestModernOnSlot(level, ack_event.get(), &ack_ov, &ack_out_buf,
                               &ack_guard);
  }

  ::testing::AssertionResult RequestLegacy(DWORD ioctl_code) {
    if (auto idle = CheckNoPendingRequest("RequestLegacy"); !idle) {
      return idle;
    }
    ::ResetEvent(break_event.get());
    ov = MakeOffsetOverlapped(0, break_event.get());
    auto res = StartPendingFsctl(handle.get(), ioctl_code, nullptr, 0, nullptr,
                                 0, &ov);
    if (!res) {
      return res;
    }
    ov_guard.Arm(handle.get(), &ov);
    return ::testing::AssertionSuccess();
  }

  // Issues an oplock request FSCTL that the filesystem must reject
  // synchronously with `expected_error` (FSCTL_REQUEST_OPLOCK uses
  // `modern_level`; legacy FSCTLs pass no buffers). The request uses the
  // harness-owned OVERLAPPED and output buffer, never test stack storage: if
  // the filesystem wrongly grants the oplock (ERROR_IO_PENDING), the pending
  // IRP is cancelled and drained through ov_guard before this returns.
  ::testing::AssertionResult ExpectRequestRejected(DWORD ioctl_code,
                                                   DWORD expected_error,
                                                   DWORD modern_level = 0) {
    if (auto idle = CheckNoPendingRequest("ExpectRequestRejected"); !idle) {
      return idle;
    }
    const bool modern = (ioctl_code == nt::kFsctlRequestOplock);
    out_buf = REQUEST_OPLOCK_OUTPUT_BUFFER{};
    ::ResetEvent(break_event.get());
    ov = MakeOffsetOverlapped(0, break_event.get());
    REQUEST_OPLOCK_INPUT_BUFFER in_buf =
        MakeOplockRequest(modern_level, REQUEST_OPLOCK_INPUT_FLAG_REQUEST);
    void *in_ptr = modern ? &in_buf : nullptr;
    const DWORD in_size = modern ? static_cast<DWORD>(sizeof(in_buf)) : 0u;
    void *out_ptr = modern ? &out_buf : nullptr;
    const DWORD out_size = modern ? static_cast<DWORD>(sizeof(out_buf)) : 0u;
    DWORD bytes_ret = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::DeviceIoControl(handle.get(), ioctl_code, in_ptr, in_size,
                                      out_ptr, out_size, &bytes_ret, &ov);
    const DWORD err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
    if (ok != FALSE) {
      return ::testing::AssertionFailure()
             << "Expected oplock FSCTL 0x" << std::hex << ioctl_code
             << " to fail with " << core::FormatWin32Error(expected_error)
             << ", but it completed successfully";
    }
    if (err == static_cast<DWORD>(ERROR_IO_PENDING)) {
      ov_guard.Arm(handle.get(), &ov);
      ov_guard.CancelAndDrain();
      return ::testing::AssertionFailure()
             << "Expected oplock FSCTL 0x" << std::hex << ioctl_code
             << " to fail with " << core::FormatWin32Error(expected_error)
             << ", but the oplock was granted (request pended)";
    }
    if (err != expected_error) {
      return ::testing::AssertionFailure()
             << "Expected oplock FSCTL 0x" << std::hex << ioctl_code
             << " to fail with " << core::FormatWin32Error(expected_error)
             << ", got " << core::FormatWin32Error(err);
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult StartOpenWorker(const std::wstring &path,
                                             DWORD access,
                                             DWORD disp = OPEN_EXISTING,
                                             DWORD share = core::kShareAll,
                                             bool read_contents = false) {
    if (auto fresh = NewWorkerContext(); !fresh) {
      return fresh;
    }
    worker_ctx->action = read_contents ? OplockWorkerContext::Action::kOpenRead
                                       : OplockWorkerContext::Action::kOpen;
    worker_ctx->path = path;
    worker_ctx->desired_access = access;
    worker_ctx->share_mode = share;
    worker_ctx->creation_disposition = disp;
    return StartWorker();
  }

  ::testing::AssertionResult StartNtCreateWorker(const std::wstring &nt_path,
                                                 ACCESS_MASK access,
                                                 ULONG share, ULONG disp,
                                                 ULONG create_options,
                                                 bool retain_handle = false) {
    if (auto fresh = NewWorkerContext(); !fresh) {
      return fresh;
    }
    worker_ctx->action = OplockWorkerContext::Action::kNtCreate;
    worker_ctx->path = nt_path;
    worker_ctx->desired_access = access;
    worker_ctx->share_mode = share;
    worker_ctx->creation_disposition = disp;
    worker_ctx->nt_create_options = create_options;
    worker_ctx->retain_handle = retain_handle;
    return StartWorker();
  }

  ::testing::AssertionResult WaitNtCreateWorker(
      DWORD timeout_ms, NTSTATUS *status_out, bool *handle_valid_out = nullptr,
      core::UniqueHandle *handle_out = nullptr) {
    if (worker_ctx == nullptr) {
      return ::testing::AssertionFailure() << "No worker was started";
    }
    const DWORD wait_rc = ::WaitForSingleObject(WorkerDoneEvent(), timeout_ms);
    if (wait_rc != kWaitObject0) {
      return ::testing::AssertionFailure()
             << "NtCreateFile worker timed out (wait_rc=" << wait_rc << ")";
    }
    if (!worker.Join(timeout_ms)) {
      return ::testing::AssertionFailure()
             << "Worker join failed: "
             << core::FormatWin32Error(worker.LastError());
    }
    if (status_out != nullptr) {
      *status_out = worker_ctx->nt_status.load(std::memory_order_acquire);
    }
    if (handle_valid_out != nullptr) {
      *handle_valid_out = worker_ctx->succeeded.load(std::memory_order_acquire);
    }
    if (handle_out != nullptr) {
      *handle_out = std::move(worker_ctx->opened_handle);
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult RunNtCreateWorker(
      const std::wstring &nt_path, ACCESS_MASK access, ULONG share, ULONG disp,
      ULONG create_options, DWORD timeout_ms, NTSTATUS *status_out,
      bool *handle_valid_out = nullptr,
      core::UniqueHandle *handle_out = nullptr) {
    if (auto started =
            StartNtCreateWorker(nt_path, access, share, disp, create_options,
                                /*retain_handle=*/handle_out != nullptr);
        !started) {
      return started;
    }
    return WaitNtCreateWorker(timeout_ms, status_out, handle_valid_out,
                              handle_out);
  }

  ::testing::AssertionResult StartPathActionWorker(
      OplockWorkerContext::Action action, const std::wstring &path,
      const std::wstring *target_path = nullptr) {
    if (auto fresh = NewWorkerContext(); !fresh) {
      return fresh;
    }
    worker_ctx->action = action;
    worker_ctx->path = path;
    if (target_path != nullptr) {
      worker_ctx->target_path = *target_path;
    }
    return StartWorker();
  }

  ::testing::AssertionResult StartSetRenameWorker(
      core::UniqueHandle op_handle, const std::wstring &nt_target_path) {
    if (auto fresh = NewWorkerContext(); !fresh) {
      return fresh;
    }
    worker_ctx->action = OplockWorkerContext::Action::kSetRename;
    worker_ctx->op_handle = std::move(op_handle);
    worker_ctx->target_path = nt_target_path;
    return StartWorker();
  }

  ::testing::AssertionResult StartSetDispositionWorker(
      core::UniqueHandle op_handle, bool delete_file) {
    if (auto fresh = NewWorkerContext(); !fresh) {
      return fresh;
    }
    worker_ctx->action = OplockWorkerContext::Action::kSetDisposition;
    worker_ctx->op_handle = std::move(op_handle);
    worker_ctx->delete_file = delete_file;
    return StartWorker();
  }

  ::testing::AssertionResult WaitBreak(DWORD timeout_ms,
                                       DWORD *bytes_out = nullptr) {
    const DWORD wait_rc = ::WaitForSingleObject(break_event.get(), timeout_ms);
    if (wait_rc != kWaitObject0) {
      return ::testing::AssertionFailure()
             << "Timed out waiting for oplock break (wait_rc=" << wait_rc
             << ")";
    }
    DWORD bytes_ret = 0;
    ::SetLastError(ERROR_SUCCESS);
    if (::GetOverlappedResult(handle.get(), &ov, &bytes_ret, FALSE) == FALSE) {
      const DWORD err = ::GetLastError();
      return ::testing::AssertionFailure()
             << "GetOverlappedResult(break) failed: "
             << core::FormatWin32Error(err);
    }
    ov_guard.Disarm();
    if (bytes_out != nullptr) {
      *bytes_out = bytes_ret;
    }
    return ::testing::AssertionSuccess();
  }

  static ::testing::AssertionResult VerifyModernBreakBuffer(
      const REQUEST_OPLOCK_OUTPUT_BUFFER &buf, DWORD bytes_ret,
      DWORD expected_orig, DWORD expected_new, bool expect_ack_required) {
    constexpr DWORD kExpectedBytes =
        static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
    if (bytes_ret != kExpectedBytes) {
      return ::testing::AssertionFailure()
             << "Expected " << kExpectedBytes
             << " bytes in REQUEST_OPLOCK_OUTPUT_BUFFER, got " << bytes_ret;
    }
    if (buf.StructureVersion != REQUEST_OPLOCK_CURRENT_VERSION) {
      return ::testing::AssertionFailure()
             << "Expected StructureVersion=" << REQUEST_OPLOCK_CURRENT_VERSION
             << ", got " << buf.StructureVersion;
    }
    if (buf.StructureLength != kExpectedBytes) {
      return ::testing::AssertionFailure()
             << "Expected StructureLength=" << kExpectedBytes << ", got "
             << buf.StructureLength;
    }
    if (buf.OriginalOplockLevel != expected_orig) {
      return ::testing::AssertionFailure()
             << "Expected OriginalOplockLevel=0x" << std::hex << expected_orig
             << ", got 0x" << buf.OriginalOplockLevel;
    }
    if (buf.NewOplockLevel != expected_new) {
      return ::testing::AssertionFailure()
             << "Expected NewOplockLevel=0x" << std::hex << expected_new
             << ", got 0x" << buf.NewOplockLevel;
    }
    const bool actual_ack =
        (buf.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED) != 0u;
    if (actual_ack != expect_ack_required) {
      return ::testing::AssertionFailure()
             << "Expected ACK_REQUIRED=" << (expect_ack_required ? 1 : 0)
             << ", got Flags=0x" << std::hex << buf.Flags;
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult WaitModernBreak(DWORD timeout_ms,
                                             DWORD expected_orig,
                                             DWORD expected_new,
                                             bool expect_ack_required) {
    DWORD bytes_ret = 0;
    if (auto res = WaitBreak(timeout_ms, &bytes_ret); !res) {
      return res;
    }
    return VerifyModernBreakBuffer(out_buf, bytes_ret, expected_orig,
                                   expected_new, expect_ack_required);
  }

  ::testing::AssertionResult WaitModernPendingAckBreak(
      DWORD timeout_ms, DWORD expected_orig, DWORD expected_new,
      bool expect_ack_required) {
    DWORD bytes_ret = 0;
    if (auto res = WaitPendingAckBreak(timeout_ms, &bytes_ret); !res) {
      return res;
    }
    return VerifyModernBreakBuffer(ack_out_buf, bytes_ret, expected_orig,
                                   expected_new, expect_ack_required);
  }

  ::testing::AssertionResult SendModernPendingAck(DWORD new_level) {
    if (new_level == 0u) {
      return ::testing::AssertionFailure()
             << "SendModernPendingAck requires non-zero new_level";
    }
    if (auto idle = CheckNoPendingAck("SendModernPendingAck"); !idle) {
      return idle;
    }
    std::memset(&ack_out_buf, 0xCC, sizeof(ack_out_buf));
    ::ResetEvent(ack_event.get());
    ack_ov = MakeOffsetOverlapped(0, ack_event.get());
    REQUEST_OPLOCK_INPUT_BUFFER ack_in =
        MakeOplockRequest(new_level, REQUEST_OPLOCK_INPUT_FLAG_ACK);
    auto res = StartPendingFsctl(handle.get(), nt::kFsctlRequestOplock, &ack_in,
                                 sizeof(ack_in), &ack_out_buf,
                                 sizeof(ack_out_buf), &ack_ov);
    if (!res) {
      return res;
    }
    ack_guard.Arm(handle.get(), &ack_ov);
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult SendModernImmediateAck(
      DWORD new_level, DWORD timeout_ms, DWORD *bytes_out = nullptr) {
    if (auto idle = CheckNoPendingAck("SendModernImmediateAck"); !idle) {
      return idle;
    }
    std::memset(&ack_out_buf, 0xCC, sizeof(ack_out_buf));
    ::ResetEvent(ack_event.get());
    ack_ov = MakeOffsetOverlapped(0, ack_event.get());
    REQUEST_OPLOCK_INPUT_BUFFER ack_in =
        MakeOplockRequest(new_level, REQUEST_OPLOCK_INPUT_FLAG_ACK);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::DeviceIoControl(handle.get(), nt::kFsctlRequestOplock,
                                      &ack_in, sizeof(ack_in), &ack_out_buf,
                                      sizeof(ack_out_buf), nullptr, &ack_ov);
    auto io_res = helpers::CompleteOverlappedIo(
        handle.get(), &ack_ov, ack_event.get(), ok, timeout_ms);
    if (!io_res) {
      return ::testing::AssertionFailure()
             << "Immediate FSCTL_REQUEST_OPLOCK(ACK) failed: "
             << core::FormatWin32Error(io_res.error);
    }
    if (bytes_out != nullptr) {
      *bytes_out = *io_res.value;
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult SendLegacyPendingAck(DWORD ioctl_code) {
    if (auto idle = CheckNoPendingAck("SendLegacyPendingAck"); !idle) {
      return idle;
    }
    ::ResetEvent(ack_event.get());
    ack_ov = MakeOffsetOverlapped(0, ack_event.get());
    auto res = StartPendingFsctl(handle.get(), ioctl_code, nullptr, 0, nullptr,
                                 0, &ack_ov);
    if (!res) {
      return res;
    }
    ack_guard.Arm(handle.get(), &ack_ov);
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult WaitPendingAckBreak(DWORD timeout_ms,
                                                 DWORD *bytes_out = nullptr) {
    const DWORD wait_rc = ::WaitForSingleObject(ack_event.get(), timeout_ms);
    if (wait_rc != kWaitObject0) {
      return ::testing::AssertionFailure()
             << "Timed out waiting for downgraded oplock break (wait_rc="
             << wait_rc << ")";
    }
    DWORD bytes_ret = 0;
    ::SetLastError(ERROR_SUCCESS);
    if (::GetOverlappedResult(handle.get(), &ack_ov, &bytes_ret, FALSE) ==
        FALSE) {
      const DWORD err = ::GetLastError();
      return ::testing::AssertionFailure()
             << "GetOverlappedResult(ack_break) failed: "
             << core::FormatWin32Error(err);
    }
    ack_guard.Disarm();
    if (bytes_out != nullptr) {
      *bytes_out = bytes_ret;
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult SendLegacyImmediateAck(
      DWORD ioctl_code, DWORD timeout_ms, DWORD *bytes_out = nullptr) {
    if (auto idle = CheckNoPendingAck("SendLegacyImmediateAck"); !idle) {
      return idle;
    }
    ::ResetEvent(ack_event.get());
    ack_ov = MakeOffsetOverlapped(0, ack_event.get());
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::DeviceIoControl(handle.get(), ioctl_code, nullptr, 0,
                                      nullptr, 0, nullptr, &ack_ov);
    auto io_res = helpers::CompleteOverlappedIo(
        handle.get(), &ack_ov, ack_event.get(), ok, timeout_ms);
    if (!io_res) {
      return ::testing::AssertionFailure()
             << "Immediate ack FSCTL 0x" << std::hex << ioctl_code
             << " failed: " << core::FormatWin32Error(io_res.error);
    }
    if (bytes_out != nullptr) {
      *bytes_out = *io_res.value;
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult WaitWorkerClean(DWORD timeout_ms) {
    if (worker_ctx == nullptr) {
      return ::testing::AssertionFailure() << "No worker was started";
    }
    const DWORD wait_rc = ::WaitForSingleObject(WorkerDoneEvent(), timeout_ms);
    if (wait_rc != kWaitObject0) {
      return ::testing::AssertionFailure()
             << "Worker timed out waiting for completion (wait_rc=" << wait_rc
             << ")";
    }
    if (!worker.Join(timeout_ms)) {
      return ::testing::AssertionFailure()
             << "Worker join failed: "
             << core::FormatWin32Error(worker.LastError());
    }
    const DWORD err = worker_ctx->err.load(std::memory_order_acquire);
    if (err != ERROR_SUCCESS ||
        !worker_ctx->succeeded.load(std::memory_order_acquire)) {
      if (worker_ctx->action == OplockWorkerContext::Action::kSetRename ||
          worker_ctx->action == OplockWorkerContext::Action::kSetDisposition) {
        const NTSTATUS st =
            worker_ctx->nt_status.load(std::memory_order_acquire);
        return ::testing::AssertionFailure()
               << "Worker NT action failed: " << core::FormatNtStatus(st);
      }
      return ::testing::AssertionFailure()
             << "Worker action failed: " << core::FormatWin32Error(err);
    }
    return ::testing::AssertionSuccess();
  }
};

// Opens H1 with FILE_SHARE_DELETE and an RH oplock, verifies that opening H2
// with DELETE access does NOT break RH on create, then runs SetRenameInfo
// (when `nt_rename_target != nullptr`) or SetDisposition(TRUE) on H2 and
// verifies RH handle-cache break, ACK_REQUIRED, clean completion while H1 is
// still open, and teardown.
void VerifyRhBreakOnSetInfo(const std::wstring &path, DWORD timeout_ms,
                            const std::wstring *nt_rename_target) {
  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ, core::kShareAll));
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  auto h2 = core::CreateWin32File(path, DELETE | SYNCHRONIZE, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h2);
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);

  if (nt_rename_target != nullptr) {
    ASSERT_TRUE(
        harness.StartSetRenameWorker(std::move(*h2.value), *nt_rename_target));
  } else {
    ASSERT_TRUE(harness.StartSetDispositionWorker(std::move(*h2.value),
                                                  /*delete_file=*/true));
  }

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRh,
                                      OPLOCK_LEVEL_CACHE_READ,
                                      /*expect_ack_required=*/true));
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  // Acknowledge without closing H1: with FILE_SHARE_DELETE granted, SetInfo
  // must complete cleanly once H1 drops handle caching.
  ASSERT_TRUE(harness.SendModernPendingAck(OPLOCK_LEVEL_CACHE_READ));
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  EXPECT_NT_STATUS(
      harness.worker_ctx->nt_status.load(std::memory_order_acquire),
      STATUS_SUCCESS);

  // Worker already closed H2; closing H1 completes any pending delete.
  harness.CloseHandle();
}

// Heap-allocated (std::shared_ptr) state shared by all stress workers; it owns
// the path so no worker ever dereferences the test's stack frame.
struct LockStressState {
  std::wstring path;
  size_t region_size = 0;
  int iterations = 0;
  DWORD timeout_ms = 0;
  ScopedCriticalSection cs;
  std::atomic<int> error_count{0};
  std::atomic<int> completed_iterations{0};
  std::vector<std::string> errors;

  void RecordError(int tid, int iter, const std::string &msg) {
    error_count.fetch_add(1, std::memory_order_relaxed);
    ScopedCsLock lock(cs);
    if (errors.size() < 16u) {
      errors.push_back("tid=" + std::to_string(tid) +
                       " iter=" + std::to_string(iter) + ": " + msg);
    }
  }
};

bool CompleteStressOverlappedOp(HANDLE h, HANDLE ev, OVERLAPPED *ov,
                                BOOL immediate_ok, DWORD timeout_ms,
                                DWORD *transferred_out, const char *op_name,
                                std::string *err_out) {
  auto res = helpers::CompleteOverlappedIo(h, ov, ev, immediate_ok, timeout_ms);
  if (!res) {
    *err_out =
        std::string(op_name) + " failed: " + core::FormatWin32Error(res.error);
    return false;
  }
  if (transferred_out != nullptr) {
    *transferred_out = *res.value;
  }
  return true;
}

bool TransferStressRegion(HANDLE h, HANDLE ev, uint8_t *buf, size_t len,
                          bool is_write, DWORD timeout_ms,
                          std::string *err_out) {
  const char *op_name = is_write ? "WriteFile" : "ReadFile";
  size_t total = 0;
  while (total < len) {
    if (::ResetEvent(ev) == FALSE) {
      const DWORD reset_err = ::GetLastError();
      *err_out = std::string("ResetEvent(") + op_name +
                 ") failed: " + core::FormatWin32Error(reset_err);
      return false;
    }
    OVERLAPPED ov = MakeOffsetOverlapped(static_cast<uint64_t>(total), ev);
    DWORD chunk = 0;
    const DWORD remaining = static_cast<DWORD>(len - total);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = is_write
                        ? ::WriteFile(h, buf + total, remaining, nullptr, &ov)
                        : ::ReadFile(h, buf + total, remaining, nullptr, &ov);
    if (!CompleteStressOverlappedOp(h, ev, &ov, ok, timeout_ms, &chunk, op_name,
                                    err_out)) {
      return false;
    }
    if (chunk == 0) {
      *err_out = std::string(op_name) + " transferred 0 bytes at offset " +
                 std::to_string(total);
      return false;
    }
    total += chunk;
  }
  return true;
}

struct LockStressWorkerContext {
  int tid = 0;
  std::shared_ptr<LockStressState> shared;

  static DWORD WINAPI Run(LPVOID param) {
    auto *ctx = static_cast<LockStressWorkerContext *>(param);
    const int worker_id = ctx->tid;
    LockStressState &state = *ctx->shared;
    const size_t region_size = state.region_size;

    auto h = OpenRw(state.path, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
    if (!h) {
      state.RecordError(
          worker_id, -1,
          "CreateFileW failed: " + core::FormatWin32Error(h.error));
      return 0;
    }

    ::SetLastError(ERROR_SUCCESS);
    core::UniqueHandle io_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    const DWORD io_event_err = ::GetLastError();
    if (!io_event.valid()) {
      state.RecordError(
          worker_id, -1,
          "CreateEventW failed: " + core::FormatWin32Error(io_event_err));
      return 0;
    }

    std::vector<uint8_t> write_buf(region_size, 0);
    std::vector<uint8_t> read_buf(region_size, 0);

    for (int iter = 0; iter < state.iterations; ++iter) {
      if (::ResetEvent(io_event.get()) == FALSE) {
        const DWORD reset_err = ::GetLastError();
        state.RecordError(
            worker_id, iter,
            "ResetEvent(lock) failed: " + core::FormatWin32Error(reset_err));
        return 0;
      }

      OVERLAPPED lock_ov = MakeOffsetOverlapped(0, io_event.get());
      ::SetLastError(ERROR_SUCCESS);
      const BOOL lock_ok = ::LockFileEx(
          h.value->get(), LOCKFILE_EXCLUSIVE_LOCK, /*dwReserved=*/0,
          static_cast<DWORD>(region_size), 0, &lock_ov);
      std::string err_msg;
      if (!CompleteStressOverlappedOp(h.value->get(), io_event.get(), &lock_ov,
                                      lock_ok, state.timeout_ms, nullptr,
                                      "LockFileEx", &err_msg)) {
        state.RecordError(worker_id, iter, err_msg);
        return 0;
      }

      bool iter_ok = true;
      const uint8_t fill_byte =
          static_cast<uint8_t>(1 + worker_id * state.iterations + iter);
      write_buf.assign(region_size, fill_byte);
      read_buf.assign(region_size, 0);

      if (!TransferStressRegion(
              h.value->get(), io_event.get(), write_buf.data(), region_size,
              /*is_write=*/true, state.timeout_ms, &err_msg)) {
        state.RecordError(worker_id, iter, err_msg);
        iter_ok = false;
      }

      if (iter_ok && !TransferStressRegion(h.value->get(), io_event.get(),
                                           read_buf.data(), region_size,
                                           /*is_write=*/false, state.timeout_ms,
                                           &err_msg)) {
        state.RecordError(worker_id, iter, err_msg);
        iter_ok = false;
      }

      if (iter_ok && !helpers::AllBytesEqual(read_buf, fill_byte)) {
        state.RecordError(worker_id, iter,
                          "Data interleaving mismatch in locked region");
        iter_ok = false;
      }

      if (::ResetEvent(io_event.get()) == FALSE) {
        const DWORD reset_err = ::GetLastError();
        state.RecordError(
            worker_id, iter,
            "ResetEvent(unlock) failed: " + core::FormatWin32Error(reset_err));
        return 0;
      }
      OVERLAPPED unlock_ov = MakeOffsetOverlapped(0, io_event.get());
      ::SetLastError(ERROR_SUCCESS);
      const BOOL unlock_ok =
          ::UnlockFileEx(h.value->get(), /*dwReserved=*/0,
                         static_cast<DWORD>(region_size), 0, &unlock_ov);
      if (!CompleteStressOverlappedOp(h.value->get(), io_event.get(),
                                      &unlock_ov, unlock_ok, state.timeout_ms,
                                      nullptr, "UnlockFileEx", &err_msg)) {
        state.RecordError(worker_id, iter, err_msg);
        return 0;
      }

      if (!iter_ok) {
        return 0;
      }
      state.completed_iterations.fetch_add(1, std::memory_order_relaxed);
    }

    return 0;
  }
};

// A suspended copy of the current executable, used purely as a second process
// that can hold a duplicated file handle. The child never executes a single
// instruction (CREATE_SUSPENDED, never resumed) and is terminated on scope
// exit, which also closes every handle duplicated into it.
class SuspendedSelfProcess {
 public:
  SuspendedSelfProcess() noexcept = default;
  ~SuspendedSelfProcess() { Terminate(); }

  SuspendedSelfProcess(const SuspendedSelfProcess &) = delete;
  SuspendedSelfProcess &operator=(const SuspendedSelfProcess &) = delete;

  core::Win32Result<void> Start() {
    core::Win32Result<void> res{};
    auto self_exe = helpers::GetCurrentExecutablePath();
    if (!self_exe) {
      res.error = self_exe.error;
      return res;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    ::SetLastError(ERROR_SUCCESS);
    if (::CreateProcessW(self_exe.value->c_str(), nullptr, nullptr, nullptr,
                         /*bInheritHandles=*/FALSE,
                         CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr,
                         &si, &pi) == FALSE) {
      res.error = ::GetLastError();
      if (res.error == ERROR_SUCCESS) {
        res.error = ERROR_GEN_FAILURE;
      }
      return res;
    }
    process_.reset(pi.hProcess);
    thread_.reset(pi.hThread);
    res.error = ERROR_SUCCESS;
    return res;
  }

  HANDLE process() const noexcept { return process_.get(); }

  void Terminate() noexcept {
    if (process_.valid()) {
      ::TerminateProcess(process_.get(), 0);
      ::WaitForSingleObject(process_.get(), 5000);
    }
    thread_.reset();
    process_.reset();
  }

 private:
  core::UniqueHandle process_;
  core::UniqueHandle thread_;
};

// Verifies that requesting legacy Level 2 or modern shared (R / RH) oplocks
// fails synchronously with ERROR_OPLOCK_NOT_GRANTED.
void ExpectSharedOplocksRejected(OplockHarness &harness) {
  const auto expected = static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED);
  {
    SCOPED_TRACE("FSCTL_REQUEST_OPLOCK_LEVEL_2");
    EXPECT_TRUE(
        harness.ExpectRequestRejected(nt::kFsctlRequestOplockLevel2, expected));
  }
  {
    SCOPED_TRACE("OPLOCK_LEVEL_CACHE_READ");
    EXPECT_TRUE(harness.ExpectRequestRejected(nt::kFsctlRequestOplock, expected,
                                              OPLOCK_LEVEL_CACHE_READ));
  }
  {
    SCOPED_TRACE("OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE");
    EXPECT_TRUE(harness.ExpectRequestRejected(nt::kFsctlRequestOplock, expected,
                                              kOplockRh));
  }
}

}  // namespace

// Spec: [MS-FSA] 2.1.5.8 -- an exclusive byte-range lock makes overlapping
// exclusive and shared lock requests from another handle fail
// ERROR_LOCK_VIOLATION.
TEST_F(LocksOplocksTest, ExclusiveLockBlocksConflictingLocksFromOtherHandle) {
  const std::wstring path = TestPath(L"lock_exclusive_locks.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'A')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  // Conflicting exclusive and overlapping shared locks from H2 fail
  // ERROR_LOCK_VIOLATION.
  AssertLockConflict(h2.value->get(), 0, 100);
  AssertLockConflict(h2.value->get(), 50, 100, LOCKFILE_FAIL_IMMEDIATELY);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.2 -- an exclusive byte-range lock fails
// overlapping ReadFile from another handle with ERROR_LOCK_VIOLATION while
// non-overlapping reads succeed.
TEST_F(LocksOplocksTest, ExclusiveLockBlocksOverlappingReadFromOtherHandle) {
  const std::wstring path = TestPath(L"lock_exclusive_read.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'A')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  // Reads from H2 inside or straddling the locked range fail.
  EXPECT_WIN32_ERROR_CODE(ReadAt(h2.value->get(), 0, 50).error,
                          ERROR_LOCK_VIOLATION);
  EXPECT_WIN32_ERROR_CODE(ReadAt(h2.value->get(), 90, 20).error,
                          ERROR_LOCK_VIOLATION);

  // Non-overlapping read from H2 succeeds.
  auto rd_nonoverlap = ReadAt(h2.value->get(), 100, 16);
  ASSERT_WIN32_OK(rd_nonoverlap);
  EXPECT_EQ(*rd_nonoverlap.value, std::string(16, 'A'));

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.4 -- an exclusive byte-range lock fails
// overlapping, straddling, and >32 KiB WriteFile calls from another handle with
// ERROR_LOCK_VIOLATION without modifying locked or unlocked tail bytes, while
// non-overlapping writes succeed.
TEST_F(LocksOplocksTest, ExclusiveLockBlocksOverlappingWriteFromOtherHandle) {
  constexpr size_t kFileSize = 64u * 1024u;
  const std::wstring path = TestPath(L"lock_exclusive_write.dat");
  const std::string initial(kFileSize, 'A');
  ASSERT_WIN32_OK(core::WriteFileContents(path, initial));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  EXPECT_WIN32_ERROR_CODE(WriteAt(h2.value->get(), 0, "BLOCKED_WRITE").error,
                          ERROR_LOCK_VIOLATION);
  EXPECT_WIN32_ERROR_CODE(
      WriteAt(h2.value->get(), 90, std::string(20, 'X')).error,
      ERROR_LOCK_VIOLATION);
  // Exceed Dokan's 32 KiB EVENT_CONTEXT_MAX_SIZE threshold so both inline and
  // large-write dispatch branches enforce byte-range locks.
  EXPECT_WIN32_ERROR_CODE(
      WriteAt(h2.value->get(), 0, std::string(kFileSize, 'L')).error,
      ERROR_LOCK_VIOLATION);

  auto nonoverlap = WriteAt(h2.value->get(), 100, std::string(16, 'N'));
  ASSERT_WIN32_OK(nonoverlap);
  EXPECT_EQ(*nonoverlap.value, 16u);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  h1.value->reset();
  h2.value->reset();

  std::string expected = initial;
  expected.replace(100, 16, 16, 'N');
  EXPECT_TRUE(helpers::CheckFileContents(path, expected));
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.8 -- the handle that owns an exclusive
// byte-range lock can still read and write inside the locked range.
TEST_F(LocksOplocksTest, ExclusiveLockOwnerCanReadAndWriteLockedRange) {
  const std::wstring path = TestPath(L"lock_exclusive_owner.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'A')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  auto rd_owner = ReadAt(h1.value->get(), 0, 16);
  ASSERT_WIN32_OK(rd_owner);
  EXPECT_EQ(*rd_owner.value, std::string(16, 'A'));

  const std::string owner_write = "LOCKED_BY_H1";
  auto wr_owner = WriteAt(h1.value->get(), 0, owner_write);
  ASSERT_WIN32_OK(wr_owner);
  EXPECT_EQ(*wr_owner.value, static_cast<DWORD>(owner_write.size()));

  auto rd_back =
      ReadAt(h1.value->get(), 0, static_cast<DWORD>(owner_write.size()));
  ASSERT_WIN32_OK(rd_back);
  EXPECT_EQ(*rd_back.value, owner_write);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.4.10 -- shared byte-range locks on the same
// range coexist across handles and still allow every holder to read it.
TEST_F(LocksOplocksTest, SharedLocksCoexistAcrossHandlesAndAllowReads) {
  const std::wstring path = TestPath(L"lock_shared_coexist.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'B')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  auto h3 = OpenRw(path);
  ASSERT_WIN32_OK(h3);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100, LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100, LOCKFILE_FAIL_IMMEDIATELY));

  for (HANDLE h : {h1.value->get(), h2.value->get(), h3.value->get()}) {
    auto rd = ReadAt(h, 0, 32);
    ASSERT_WIN32_OK(rd);
    EXPECT_EQ(*rd.value, std::string(32, 'B'));
  }

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.8 -- an exclusive lock request overlapping shared
// byte-range locks held by other handles fails ERROR_LOCK_VIOLATION until all
// shared holders unlock.
TEST_F(LocksOplocksTest, SharedLocksBlockExclusiveLockFromOtherHandle) {
  const std::wstring path = TestPath(L"lock_shared_excl.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'B')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  auto h3 = OpenRw(path);
  ASSERT_WIN32_OK(h3);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100, LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100, LOCKFILE_FAIL_IMMEDIATELY));

  AssertLockConflict(h3.value->get(), 0, 100);

  // Unlocking h1 alone leaves h2's shared lock active, so h3 stays blocked.
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  AssertLockConflict(h3.value->get(), 0, 100);

  // Once h2 also unlocks, h3 acquires the exclusive lock cleanly.
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(
      LockRange(h3.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h3.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.4 -- a shared byte-range lock fails
// overlapping, straddling, and >32 KiB WriteFile calls with
// ERROR_LOCK_VIOLATION on every handle until all shared locks are released,
// leaving file contents unmodified.
TEST_F(LocksOplocksTest, SharedLocksBlockWritesOnAllHandles) {
  constexpr size_t kFileSize = 64u * 1024u;
  const std::wstring path = TestPath(L"lock_shared_write.dat");
  const std::string initial(kFileSize, 'B');
  ASSERT_WIN32_OK(core::WriteFileContents(path, initial));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  auto h3 = OpenRw(path);
  ASSERT_WIN32_OK(h3);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100, LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100, LOCKFILE_FAIL_IMMEDIATELY));

  for (HANDLE h : {h1.value->get(), h2.value->get(), h3.value->get()}) {
    EXPECT_WIN32_ERROR_CODE(WriteAt(h, 0, "NO_WRITE").error,
                            ERROR_LOCK_VIOLATION);
    EXPECT_WIN32_ERROR_CODE(WriteAt(h, 90, std::string(20, 'X')).error,
                            ERROR_LOCK_VIOLATION);
  }
  EXPECT_WIN32_ERROR_CODE(
      WriteAt(h3.value->get(), 0, std::string(kFileSize, 'L')).error,
      ERROR_LOCK_VIOLATION);
  EXPECT_TRUE(helpers::CheckFileContents(path, initial));

  // Unlocking h1 alone leaves h2's shared lock active; writes stay blocked.
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  EXPECT_WIN32_ERROR_CODE(WriteAt(h1.value->get(), 0, "STILL_NO").error,
                          ERROR_LOCK_VIOLATION);
  EXPECT_TRUE(helpers::CheckFileContents(path, initial));

  // Once h2 also unlocks, writes succeed.
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
  const std::string after = "ALLOWED!";
  auto wr_ok = WriteAt(h1.value->get(), 0, after);
  ASSERT_WIN32_OK(wr_ok);
  EXPECT_EQ(*wr_ok.value, static_cast<DWORD>(after.size()));
  h1.value->reset();
  h2.value->reset();
  h3.value->reset();

  std::string expected = initial;
  expected.replace(0, after.size(), after);
  EXPECT_TRUE(helpers::CheckFileContents(path, expected));
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.5.9 -- shared byte-range locks stack per handle
// requiring matching unlocks, and same-handle shared-to-exclusive upgrade fails
// with ERROR_LOCK_VIOLATION.
TEST_F(LocksOplocksTest, SharedLockStackingAndSameHandleUpgradeConflict) {
  const std::wstring path = TestPath(L"lock_shared_stack.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'S')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  // Stack two identical shared locks on [0, 64) via H1.
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 64, LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 64, LOCKFILE_FAIL_IMMEDIATELY));

  // Same-handle shared -> exclusive upgrade must conflict.
  AssertLockConflict(h1.value->get(), 0, 64);

  // First unlock drops refcount from 2 -> 1: H2 exclusive and H1 upgrade
  // remain blocked.
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 64));
  AssertLockConflict(h2.value->get(), 0, 64);
  AssertLockConflict(h1.value->get(), 0, 64);

  // Second unlock drops refcount to 0: further unlock fails ERROR_NOT_LOCKED
  // and H2 can acquire the exclusive lock cleanly.
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 64));
  EXPECT_WIN32_ERROR(UnlockRange(h1.value->get(), 0, 64), ERROR_NOT_LOCKED);

  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 64,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 64));
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.8 / 2.1.5.15.5 -- byte-range locks do not
// block memory-mapped I/O (MapViewOfFile) or SetEndOfFile from another handle.
TEST_F(LocksOplocksTest, ByteRangeLockDoesNotBlockSetEndOfFileOrMappedIo) {
  const std::wstring path = TestPath(L"lock_eof_mmap.dat");
  constexpr size_t kInitialSize = 8192u;
  ASSERT_WIN32_OK(
      core::WriteFileContents(path, std::string(kInitialSize, 'L')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 4096,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  // Sanity check: ordinary ReadFile from H2 inside [0, 4096) is blocked.
  EXPECT_WIN32_ERROR_CODE(ReadAt(h2.value->get(), 0, 16).error,
                          ERROR_LOCK_VIOLATION);

  // Memory-mapped read and write via H2 succeed despite H1's exclusive lock.
  const std::string mapped_patch = "MAPPED_PAST_LOCK";
  {
    ::SetLastError(ERROR_SUCCESS);
    core::UniqueHandle mapping(
        ::CreateFileMappingW(h2.value->get(), nullptr, PAGE_READWRITE, 0,
                             static_cast<DWORD>(kInitialSize), nullptr));
    const DWORD mapping_err = ::GetLastError();
    ASSERT_TRUE(mapping.valid()) << core::FormatWin32Error(mapping_err);
    ::SetLastError(ERROR_SUCCESS);
    core::UniqueViewOfFile view(::MapViewOfFile(
        mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0, kInitialSize));
    const DWORD view_err = ::GetLastError();
    ASSERT_TRUE(view) << core::FormatWin32Error(view_err);

    auto *mapped = static_cast<char *>(view.get());
    EXPECT_TRUE(
        helpers::AllBytesEqual(std::string_view(mapped, kInitialSize), 'L'));
    std::memcpy(mapped, mapped_patch.data(), mapped_patch.size());
    ASSERT_WIN32_TRUE(::FlushViewOfFile(view.get(), kInitialSize));
  }

  // SetEndOfFile (both extend and truncate inside locked [0, 4096)) succeeds
  // from H2 while H1 still holds the exclusive lock.
  ASSERT_WIN32_TRUE(SeekBegin(h2.value->get(), 12288));
  ASSERT_WIN32_TRUE(::SetEndOfFile(h2.value->get()));
  LARGE_INTEGER sz{};
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h2.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, 12288);

  ASSERT_WIN32_TRUE(SeekBegin(h2.value->get(), 2048));
  ASSERT_WIN32_TRUE(::SetEndOfFile(h2.value->get()));
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h2.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, 2048);

  // H1 sees the mapped write written by H2.
  auto rd1 =
      ReadAt(h1.value->get(), 0, static_cast<DWORD>(mapped_patch.size()));
  ASSERT_WIN32_OK(rd1);
  EXPECT_EQ(*rd1.value, mapped_patch);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 4096));
}

// Spec: [MS-FSA] 2.1.5.8 Byte-Range Lock -- adjacent exclusive ranges coexist,
// boundary-straddling requests conflict, and locks beyond EOF do not grow EOF.
TEST_F(LocksOplocksTest, NonOverlappingRangesAndBeyondEofLock) {
  const std::wstring path = TestPath(L"lock_ranges.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'C')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 100, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  AssertLockConflict(h1.value->get(), 99, 2);
  AssertLockConflict(h2.value->get(), 99, 2);

  // Locking [1 MiB, 2 MiB) beyond EOF succeeds without changing EOF.
  constexpr uint64_t kOneMib = 1024ULL * 1024ULL;
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), kOneMib, kOneMib,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  LARGE_INTEGER sz{};
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h1.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, 256);

  AssertLockConflict(h2.value->get(), kOneMib, 1);

  // Locking with 64-bit offset and length >= 4 GiB exercises high-DWORD fields
  // without changing EOF.
  constexpr uint64_t kHighOffset = (4ULL << 30) + 123ULL;
  constexpr uint64_t kHighLength = (1ULL << 32) + 4096ULL;
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), kHighOffset, kHighLength,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h1.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, 256);
  AssertLockConflict(h2.value->get(), kHighOffset, 1);
  AssertLockConflict(h2.value->get(), kHighOffset + kHighLength - 1, 1);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), kHighOffset, kHighLength));
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), kOneMib, kOneMib));
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 100, 100));
}

// Spec: [MS-FSA] 2.1.5.5 / 2.1.5.9 -- UnlockFileEx explicitly releases a lock,
// and closing the owning handle automatically releases remaining locks.
TEST_F(LocksOplocksTest, UnlockAndAutoReleaseOnHandleClose) {
  const std::wstring path = TestPath(L"lock_release.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'R')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  AssertLockConflict(h2.value->get(), 0, 100);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));

  // Re-lock on H1 and close H1 without calling UnlockFileEx.
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  h1.value->reset();

  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.9 Byte-Range Unlock -- unlocking an unlocked range or a
// range whose offset/length does not exactly match fails ERROR_NOT_LOCKED.
TEST_F(LocksOplocksTest, UnlockNonExistentOrMismatchedRangeFails) {
  const std::wstring path = TestPath(L"lock_mismatch.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'M')));

  auto h = OpenRw(path);
  ASSERT_WIN32_OK(h);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  EXPECT_WIN32_ERROR(UnlockRange(h.value->get(), 0, 100), ERROR_NOT_LOCKED);

  ASSERT_WIN32_TRUE(
      LockRange(h.value->get(), 10, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  EXPECT_WIN32_ERROR(UnlockRange(h.value->get(), 10, 99), ERROR_NOT_LOCKED);
  EXPECT_WIN32_ERROR(UnlockRange(h.value->get(), 10, 101), ERROR_NOT_LOCKED);
  EXPECT_WIN32_ERROR(UnlockRange(h.value->get(), 11, 100), ERROR_NOT_LOCKED);
  // Unlocking h's range from a different handle h2 fails ERROR_NOT_LOCKED and
  // leaves h's lock intact.
  EXPECT_WIN32_ERROR(UnlockRange(h2.value->get(), 10, 100), ERROR_NOT_LOCKED);
  AssertLockConflict(h2.value->get(), 10, 100);

  ASSERT_WIN32_TRUE(UnlockRange(h.value->get(), 10, 100));
  EXPECT_WIN32_ERROR(UnlockRange(h.value->get(), 10, 100), ERROR_NOT_LOCKED);
}

// Spec: [MS-FSA] 2.1.5.8 / Win32 LockFileEx -- omitting
// LOCKFILE_FAIL_IMMEDIATELY pends until the conflicting holder unlocks, then
// acquires the range cleanly.
TEST_F(LocksOplocksTest, BlockingLockUnblocksWhenUnlocked) {
  const std::wstring path = TestPath(L"lock_blocking.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'K')));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle lock_ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  const DWORD lock_ev_err = ::GetLastError();
  ASSERT_TRUE(lock_ev.valid()) << core::FormatWin32Error(lock_ev_err);
  OVERLAPPED lock_ov = MakeOffsetOverlapped(0, lock_ev.get());

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(h2);
  PendingIoGuard lock_guard;

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  // Blocking overlapped LockFileEx synchronously returns ERROR_IO_PENDING once
  // queued in the filesystem, eliminating thread-scheduling races.
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::LockFileEx(h2.value->get(), LOCKFILE_EXCLUSIVE_LOCK,
                               /*dwReserved=*/0, 100, 0, &lock_ov);
  const DWORD err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
  ASSERT_EQ(ok, FALSE);
  ASSERT_WIN32_ERROR_CODE(err, ERROR_IO_PENDING);
  lock_guard.Arm(h2.value->get(), &lock_ov);

  EXPECT_EQ(::WaitForSingleObject(lock_ev.get(), 100), kWaitTimeout);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  ASSERT_EQ(::WaitForSingleObject(lock_ev.get(), timeout_ms), kWaitObject0);

  DWORD ignored = 0;
  ASSERT_WIN32_TRUE(
      ::GetOverlappedResult(h2.value->get(), &lock_ov, &ignored, FALSE));
  lock_guard.Disarm();

  // Confirm H2 now owns the exclusive lock before unlocking.
  AssertLockConflict(h1.value->get(), 0, 100);
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.8 / Win32 LockFileEx / CancelIoEx -- CancelIoEx aborts a
// pending blocking LockFileEx IRP with ERROR_OPERATION_ABORTED.
TEST_F(LocksOplocksTest, CancelIoExAbortsPendingBlockingLock) {
  const std::wstring path = TestPath(L"lock_cancel_pending.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'X')));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle lock_ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  const DWORD lock_ev_err = ::GetLastError();
  ASSERT_TRUE(lock_ev.valid()) << core::FormatWin32Error(lock_ev_err);
  OVERLAPPED lock_ov = MakeOffsetOverlapped(0, lock_ev.get());

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(h2);
  PendingIoGuard lock_guard;

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::LockFileEx(h2.value->get(), LOCKFILE_EXCLUSIVE_LOCK,
                               /*dwReserved=*/0, 100, 0, &lock_ov);
  const DWORD err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
  ASSERT_EQ(ok, FALSE);
  ASSERT_WIN32_ERROR_CODE(err, ERROR_IO_PENDING);
  lock_guard.Arm(h2.value->get(), &lock_ov);

  ASSERT_WIN32_TRUE(::CancelIoEx(h2.value->get(), &lock_ov));
  ASSERT_EQ(::WaitForSingleObject(lock_ev.get(), timeout_ms), kWaitObject0);

  DWORD ignored = 0;
  EXPECT_WIN32_ERROR(
      ::GetOverlappedResult(h2.value->get(), &lock_ov, &ignored, FALSE),
      ERROR_OPERATION_ABORTED);
  lock_guard.Disarm();

  // H1 still holds the lock; once unlocked, H2 acquires and releases cleanly.
  AssertLockConflict(h2.value->get(), 0, 100);
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- FSCTL_REQUEST_OPLOCK (RH) breaks to
// None with ACK_REQUIRED on a non-share-conflicting write open (CREATE_ALWAYS)
// without blocking the opener.
TEST_F(LocksOplocksTest, OplockRequestReadAndBreakOnConflictingWriteOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_rh_break.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "initial_oplock_data"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  // Conflicting write open (CREATE_ALWAYS / FILE_OVERWRITE_IF breaks RH -> 0).
  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_WRITE, CREATE_ALWAYS));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRh, 0u,
                                      /*expect_ack_required=*/true));
  // ACK_REQUIRED is set, while the non-share-conflicting CREATE_ALWAYS opener
  // completes without blocking because RH holds no WRITE cache and has no
  // sharing conflict ([MS-FSA] 2.1.4.12). Verify the opener finishes BEFORE
  // closing H1.
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.18 -- a shared Read oplock (OPLOCK_LEVEL_CACHE_READ)
// does not break when a second handle opens and reads the file.
TEST_F(LocksOplocksTest, OplockReadSharedDoesNotBreakOnReadOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_read_shared.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "shared_read_data"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));

  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_READ, OPEN_EXISTING,
                                      core::kShareAll, /*read_contents=*/true));
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  EXPECT_EQ(harness.worker_ctx->read_data, "shared_read_data");

  // H1's read oplock must still be unbroken.
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.8 -- a zero-length exclusive lock at offset
// 100 blocks strictly straddling reads while allowing boundary reads and exact
// (100, 0) unlock.
TEST_F(LocksOplocksTest, ZeroLengthByteRangeLockSemantics) {
  const std::wstring path = TestPath(L"lock_zero_len.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'Z')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 100, 0,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  // Per [MS-FSA] 2.1.4.10 (FsRtlCheckLockForReadAccess), a zero-length
  // exclusive lock at offset 100 blocks reads strictly straddling 100
  // (ReadStart < 100 < ReadEnd), while boundary-adjacent reads ending at 100
  // or starting at 100 succeed.
  auto rd_before = ReadAt(h2.value->get(), 0, 100);
  ASSERT_WIN32_OK(rd_before);
  EXPECT_EQ(*rd_before.value, std::string(100, 'Z'));

  auto rd_after = ReadAt(h2.value->get(), 100, 50);
  ASSERT_WIN32_OK(rd_after);
  EXPECT_EQ(*rd_after.value, std::string(50, 'Z'));

  EXPECT_WIN32_ERROR_CODE(ReadAt(h2.value->get(), 99, 2).error,
                          ERROR_LOCK_VIOLATION);
  EXPECT_WIN32_ERROR_CODE(ReadAt(h2.value->get(), 0, 200).error,
                          ERROR_LOCK_VIOLATION);

  // Strictly straddling exclusive locks conflict, while boundary-adjacent locks
  // and a co-located zero-length lock at (100, 0) are permitted.
  AssertLockConflict(h2.value->get(), 99, 2);
  AssertLockConflict(h2.value->get(), 0, 200);
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 100, 50,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 100, 50));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 100, 0,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 100, 0));

  EXPECT_WIN32_ERROR(UnlockRange(h1.value->get(), 101, 0), ERROR_NOT_LOCKED);
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 100, 0));
  EXPECT_WIN32_ERROR(UnlockRange(h1.value->get(), 100, 0), ERROR_NOT_LOCKED);
}

// Spec: [MS-FSA] 2.1.4.10 / 2.1.5.4 / 2.1.5.8 -- a zero-length exclusive lock
// at offset 100 blocks strictly straddling writes with ERROR_LOCK_VIOLATION
// without altering file bytes, while allowing boundary-adjacent writes.
TEST_F(LocksOplocksTest, ZeroLengthByteRangeLockBlocksStraddlingWrite) {
  const std::wstring path = TestPath(L"lock_zero_len_write.dat");
  std::string expected(256, 'Z');
  ASSERT_WIN32_OK(core::WriteFileContents(path, expected));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 100, 0,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  EXPECT_WIN32_ERROR_CODE(WriteAt(h2.value->get(), 99, "XY").error,
                          ERROR_LOCK_VIOLATION);
  // Read through the lock-owning handle h1 while the zero-length exclusive lock
  // at offset 100 stays active (a fresh handle read across 100 returns
  // ERROR_LOCK_VIOLATION).
  auto rd_unchanged =
      ReadAt(h1.value->get(), 0, static_cast<DWORD>(expected.size()));
  ASSERT_WIN32_OK(rd_unchanged);
  EXPECT_EQ(*rd_unchanged.value, expected);

  auto wr_before = WriteAt(h2.value->get(), 96, "AAAA");
  ASSERT_WIN32_OK(wr_before);
  EXPECT_EQ(*wr_before.value, 4u);
  auto wr_after = WriteAt(h2.value->get(), 100, "BBBB");
  ASSERT_WIN32_OK(wr_after);
  EXPECT_EQ(*wr_after.value, 4u);
  expected.replace(96, 4, "AAAA");
  expected.replace(100, 4, "BBBB");

  EXPECT_WIN32_ERROR_CODE(
      WriteAt(h2.value->get(), 0, std::string(200, 'W')).error,
      ERROR_LOCK_VIOLATION);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 100, 0));
  h1.value->reset();
  h2.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(path, expected));
}

// Spec: [MS-FSA] 2.1.5.8 / Win32 DuplicateHandle -- re-locking exclusively on
// the same handle fails, while duplicated handles share lock ownership until
// all duplicates close.
TEST_F(LocksOplocksTest,
       SameHandleExclusiveLockConflictAndDuplicateHandleOwnership) {
  const std::wstring path = TestPath(L"lock_dup_owner.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'D')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h3 = OpenRw(path);
  ASSERT_WIN32_OK(h3);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  AssertLockConflict(h1.value->get(), 0, 100);
  AssertLockConflict(h1.value->get(), 50, 100);

  // DuplicateHandle shares the same kernel FILE_OBJECT and lock ownership.
  core::UniqueHandle h1_dup;
  ASSERT_WIN32_TRUE(::DuplicateHandle(::GetCurrentProcess(), h1.value->get(),
                                      ::GetCurrentProcess(), h1_dup.put(), 0,
                                      FALSE, DUPLICATE_SAME_ACCESS));

  auto rd_dup = ReadAt(h1_dup.get(), 0, 16);
  ASSERT_WIN32_OK(rd_dup);
  EXPECT_EQ(*rd_dup.value, std::string(16, 'D'));

  const std::string dup_payload = "DUP_WRITE_OK____";
  auto wr_dup = WriteAt(h1_dup.get(), 0, dup_payload);
  ASSERT_WIN32_OK(wr_dup);
  EXPECT_EQ(*wr_dup.value, 16u);

  // Closing original H1 while h1_dup stays open must keep the lock active.
  h1.value->reset();

  AssertLockConflict(h3.value->get(), 0, 100);
  EXPECT_WIN32_ERROR_CODE(ReadAt(h3.value->get(), 0, 16).error,
                          ERROR_LOCK_VIOLATION);

  // h1_dup owns the same lock and can explicitly unlock it; re-locking on
  // h1_dup and closing it then auto-releases the lock so H3 succeeds.
  ASSERT_WIN32_TRUE(UnlockRange(h1_dup.get(), 0, 100));
  ASSERT_WIN32_TRUE(
      LockRange(h3.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h3.value->get(), 0, 100));

  ASSERT_WIN32_TRUE(
      LockRange(h1_dup.get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  AssertLockConflict(h3.value->get(), 0, 100);
  h1_dup.reset();

  ASSERT_WIN32_TRUE(
      LockRange(h3.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  auto rd_h3 = ReadAt(h3.value->get(), 0, 16);
  ASSERT_WIN32_OK(rd_h3);
  EXPECT_EQ(*rd_h3.value, dup_payload);
  ASSERT_WIN32_TRUE(UnlockRange(h3.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.9 Byte-Range Unlock -- unlocking a partial sub-range of
// a locked extent fails ERROR_NOT_LOCKED and leaves the full lock intact.
TEST_F(LocksOplocksTest, UnlockPartialSubRangeFailsNotLocked) {
  const std::wstring path = TestPath(L"lock_partial_unlock.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'P')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  EXPECT_WIN32_ERROR(UnlockRange(h1.value->get(), 0, 50), ERROR_NOT_LOCKED);
  EXPECT_WIN32_ERROR(UnlockRange(h1.value->get(), 50, 50), ERROR_NOT_LOCKED);

  // Probe each half independently so a buggy partial unlock cannot hide behind
  // a full-range conflict check.
  AssertLockConflict(h2.value->get(), 0, 1);
  AssertLockConflict(h2.value->get(), 50, 1);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 100));
  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- RWH oplock downgrades (dropping WRITE,
// retaining READ) on a conflicting read open and unblocks the peer upon ACK.
TEST_F(LocksOplocksTest, OplockRwhDowngradeToReadOnConflictingReadOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_rwh_downgrade.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "rwh_downgrade_payload"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestModern(kOplockRwh));

  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_READ, OPEN_EXISTING));

  // On NTFS, RWH with no sharing conflict breaks strictly to RH (R|H),
  // stripping WRITE while retaining READ and HANDLE caching.
  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRwh, kOplockRh,
                                      /*expect_ack_required=*/true));
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  // Acknowledge the downgrade while keeping H1 open; the ACK stays pending for
  // the retained RH oplock and unblocks H2.
  ASSERT_TRUE(harness.SendModernPendingAck(kOplockRh));
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));

  // Confirm the downgraded RH oplock remains armed by breaking it to None on a
  // truncating write open.
  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_WRITE, CREATE_ALWAYS));
  ASSERT_TRUE(harness.WaitModernPendingAckBreak(timeout_ms, kOplockRh, 0u,
                                                /*expect_ack_required=*/true));
  // Non-share-conflicting CREATE_ALWAYS breaks RH -> 0 without blocking H2.
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  harness.CloseHandle();
}

namespace {

void RunCompleteIfOplocked(const std::wstring &path,
                           const std::wstring &nt_path, DWORD timeout_ms,
                           NTSTATUS *status_out) {
  ASSERT_NE(status_out, nullptr);
  *status_out = STATUS_UNSUCCESSFUL;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestModern(kOplockRwh));

  // H2 must complete immediately WITHOUT H1 acknowledging or closing yet.
  NTSTATUS cio_status = STATUS_UNSUCCESSFUL;
  bool cio_valid = false;
  ASSERT_TRUE(harness.RunNtCreateWorker(
      nt_path, FILE_READ_DATA | SYNCHRONIZE, core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileCompleteIfOplocked, timeout_ms,
      &cio_status, &cio_valid));

  *status_out = cio_status;
  EXPECT_TRUE(cio_valid);

  // A non-conflicting read open strips WRITE caching, keeps R|H caching, and
  // requires H1 to acknowledge the break (the FILE_COMPLETE_IF_OPLOCKED opener
  // merely does not wait for that acknowledgment).
  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRwh, kOplockRh,
                                      /*expect_ack_required=*/true));

  harness.CloseHandle();
}

void RunOpbatchAckClosePending(const std::wstring &path, DWORD timeout_ms,
                               DWORD opener_access, DWORD opener_share) {
  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestBatchOplock));

  ASSERT_TRUE(harness.StartOpenWorker(path, opener_access, OPEN_EXISTING,
                                      opener_share));
  DWORD break_info = 0;
  ASSERT_TRUE(harness.WaitBreak(timeout_ms, &break_info));
  EXPECT_EQ(break_info, kFileOplockBrokenToLevel2);
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  DWORD ack_info = 0xFFFFFFFFu;
  ASSERT_TRUE(harness.SendLegacyImmediateAck(nt::kFsctlOpbatchAckClosePending,
                                             timeout_ms, &ack_info));
  EXPECT_EQ(ack_info, 0u);

  // Opener is already inside CreateFileW (proven by the break received above)
  // and must stay blocked until H1 actually closes.
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  // Closing H1 releases the close-pending wait and lets H2 succeed cleanly.
  harness.CloseHandle();
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
}

}  // namespace

// Spec: [MS-FSA] 2.1.5.1.2 -- NtCreateFile with FILE_COMPLETE_IF_OPLOCKED
// returns STATUS_OPLOCK_BREAK_IN_PROGRESS immediately without waiting for ACK.
TEST_F(LocksOplocksTest, OplockCompleteIfOplockedFlag) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_cio.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "complete_if_oplocked_data"));
  NTSTATUS cio_status = STATUS_UNSUCCESSFUL;
  ASSERT_NO_FATAL_FAILURE(
      RunCompleteIfOplocked(path, TestNtPath(L"oplock_cio.dat"),
                            Config().timing.async_timeout_ms, &cio_status));
  EXPECT_NT_STATUS(cio_status, nt::kStatusOplockBreakInProgress);
}

// Spec: [MS-FSA] 2.1.5.1.2 -- NtCreateFile with FILE_COMPLETE_IF_OPLOCKED
// returns a valid handle without blocking on H1's ACK and still initiates the
// RWH -> RH oplock break (tracked separately from the exact
// STATUS_OPLOCK_BREAK_IN_PROGRESS return code in OplockCompleteIfOplockedFlag).
TEST_F(LocksOplocksTest, OplockCompleteIfOplockedDoesNotBlockAndBreaksOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_cio_noblock.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "complete_if_oplocked_data"));
  NTSTATUS cio_status = STATUS_UNSUCCESSFUL;
  ASSERT_NO_FATAL_FAILURE(
      RunCompleteIfOplocked(path, TestNtPath(L"oplock_cio_noblock.dat"),
                            Config().timing.async_timeout_ms, &cio_status));
  EXPECT_NT_SUCCESS(cio_status);
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- a directory RH oplock breaks to None
// when a child file is created inside the directory.
TEST_F(LocksOplocksTest, DirectoryOplockBreaksOnChildCreate) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring dir_path = TestPath(L"oplock_dir");
  const std::wstring child_path = TestPath(L"oplock_dir\\child.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_path.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(dir_path, FILE_LIST_DIRECTORY, core::kShareAll,
                           OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED));
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  ASSERT_TRUE(harness.StartOpenWorker(child_path, GENERIC_WRITE, CREATE_NEW));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRh, 0u,
                                      /*expect_ack_required=*/true));
  // Non-share-conflicting child creation breaks directory RH -> 0 with
  // ACK_REQUIRED set, without blocking the opener.
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.1.2.2 / 2.1.5.18 -- while an asynchronous
// FILE_OPEN_REQUIRING_OPLOCK open exists, a conflicting
// FILE_OPEN_REQUIRING_OPLOCK open fails STATUS_CANNOT_BREAK_OPLOCK both before
// and after FSCTL_REQUEST_OPLOCK (without breaking H1), while a normal
// conflicting open breaks H1's oplock cleanly.
TEST_F(LocksOplocksTest, OpenRequiringOplockAtomicGrant) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_open_requiring.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "atomic_oplock_data"));
  const std::wstring nt_path = TestNtPath(L"oplock_open_requiring.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());

  // Open H1 with FILE_OPEN_REQUIRING_OPLOCK (asynchronous).
  auto h1 = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock);
  ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
  ASSERT_TRUE(h1.value.has_value());
  harness.handle = std::move(*h1.value);

  // Contract 1: While H1 holds unacknowledged FILE_OPEN_REQUIRING_OPLOCK
  // (BEFORE FSCTL_REQUEST_OPLOCK), a conflicting open with
  // FILE_OPEN_REQUIRING_OPLOCK fails STATUS_CANNOT_BREAK_OPLOCK (0xC0000909).
  {
    NTSTATUS pre_status = STATUS_UNSUCCESSFUL;
    bool pre_valid = false;
    ASSERT_TRUE(harness.RunNtCreateWorker(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        /*share=*/0, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock, timeout_ms,
        &pre_status, &pre_valid));
    EXPECT_FALSE(pre_valid);
    EXPECT_NT_STATUS(pre_status, nt::kStatusCannotBreakOplock);
  }

  // Acquire RH oplock on H1 via FSCTL_REQUEST_OPLOCK.
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  // Contract 2: Conflicting FILE_OPEN_REQUIRING_OPLOCK open fails
  // STATUS_CANNOT_BREAK_OPLOCK WITHOUT breaking H1's RH oplock.
  {
    NTSTATUS post_status = STATUS_UNSUCCESSFUL;
    bool post_valid = false;
    ASSERT_TRUE(harness.RunNtCreateWorker(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        /*share=*/0, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock, timeout_ms,
        &post_status, &post_valid));
    EXPECT_FALSE(post_valid);
    EXPECT_NT_STATUS(post_status, nt::kStatusCannotBreakOplock);
    EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0),
              kWaitTimeout);
  }

  // A normal conflicting open (without FILE_OPEN_REQUIRING_OPLOCK) DOES break
  // H1 cleanly.
  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_WRITE, CREATE_ALWAYS));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRh, 0u,
                                      /*expect_ack_required=*/true));
  // Non-share-conflicting CREATE_ALWAYS breaks RH -> 0 without blocking H2.
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  harness.CloseHandle();
}

// Spec: WDK NtCreateFile / CreateFile2 FILE_FLAG_OPEN_REQUIRING_OPLOCK -- NTFS
// accepts FILE_OPEN_REQUIRING_OPLOCK together with synchronous create options
// (FILE_SYNCHRONOUS_IO_NONALERT), and the handle may be closed without ever
// requesting the oplock, leaving no oplock state behind.
TEST_F(LocksOplocksTest, OpenRequiringOplockAcceptsSynchronousCreateOptions) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_open_requiring_sync.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "sync_atomic_oplock_data"));
  const std::wstring nt_path = TestNtPath(L"oplock_open_requiring_sync.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());

  auto h_sync = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock |
          nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(h_sync.status, STATUS_SUCCESS);
  ASSERT_TRUE(h_sync.value.has_value());

  // Confirm the atomic oplock reservation is actually installed while h_sync
  // remains open: a conflicting FILE_OPEN_REQUIRING_OPLOCK open must fail with
  // STATUS_CANNOT_BREAK_OPLOCK.
  {
    NTSTATUS conflict_status = STATUS_UNSUCCESSFUL;
    bool conflict_valid = false;
    ASSERT_TRUE(harness.RunNtCreateWorker(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        /*share=*/0, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock, timeout_ms,
        &conflict_status, &conflict_valid));
    EXPECT_FALSE(conflict_valid);
    EXPECT_NT_STATUS(conflict_status, nt::kStatusCannotBreakOplock);
  }

  // No other operation is issued through the handle: the documented contract
  // only allows requesting the oplock or closing the handle at this point.
  h_sync.value->reset();

  // Nothing lingers after the close: a conflicting exclusive open completes
  // promptly (run on a worker so a stuck open cannot hang the test).
  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_READ | GENERIC_WRITE,
                                      OPEN_EXISTING, /*share=*/0));
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- acknowledging a legacy Level 1 oplock
// break with FSCTL_OPLOCK_BREAK_ACK_NO_2 releases the opener and drops the
// oplock directly to None without granting Level 2.
TEST_F(LocksOplocksTest, OplockBreakAckNo2TransitionsToNone) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_ack_no2.dat");
  const std::string payload = "ack_no2_payload";
  const std::string updated = "ack_no2_written";
  ASSERT_WIN32_OK(core::WriteFileContents(path, payload));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestOplockLevel1));

  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_READ, OPEN_EXISTING));
  DWORD break_info = 0;
  ASSERT_TRUE(harness.WaitBreak(timeout_ms, &break_info));
  EXPECT_EQ(break_info, kFileOplockBrokenToLevel2);
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  // FSCTL_OPLOCK_BREAK_ACK_NO_2 transitions directly to None and completes
  // immediately with STATUS_SUCCESS and 0 bytes returned (IoStatus.Information)
  // without pending a Level 2 oplock.
  DWORD ack_info = 0xFFFFFFFFu;
  ASSERT_TRUE(harness.SendLegacyImmediateAck(nt::kFsctlOplockBreakAckNo2,
                                             timeout_ms, &ack_info));
  EXPECT_EQ(ack_info, 0u);
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));

  // Verify the file remains writable through a peer handle while H1 stays open.
  {
    auto h3 = OpenRw(path);
    ASSERT_WIN32_OK(h3);
    auto wr3 = WriteAt(h3.value->get(), 0, updated);
    ASSERT_WIN32_OK(wr3);
    EXPECT_EQ(*wr3.value, static_cast<DWORD>(updated.size()));
    auto rd3 = ReadAt(h3.value->get(), 0, static_cast<DWORD>(updated.size()));
    ASSERT_WIN32_OK(rd3);
    EXPECT_EQ(*rd3.value, updated);
  }
  harness.CloseHandle();

  EXPECT_TRUE(helpers::CheckFileContents(path, updated));
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- acknowledging a Batch oplock break with
// FSCTL_OPBATCH_ACK_CLOSE_PENDING holds the conflicting opener until the
// oplock handle closes, then releases the opener cleanly.
TEST_F(LocksOplocksTest, OplockOpbatchAckClosePendingReleasesOpener) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_batch_close_pending.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "batch_close_pending_payload"));
  ASSERT_NO_FATAL_FAILURE(RunOpbatchAckClosePending(
      path, Config().timing.async_timeout_ms, DELETE | GENERIC_WRITE,
      /*opener_share=*/0));
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- acknowledging a Batch oplock break with
// FSCTL_OPBATCH_ACK_CLOSE_PENDING holds a share-compatible conflicting opener
// until H1 closes (exercising FSCTL_OPBATCH_ACK_CLOSE_PENDING independently of
// the ShareMode=0 break-ordering check in
// OplockOpbatchAckClosePendingReleasesOpener).
TEST_F(LocksOplocksTest, OplockOpbatchAckClosePendingWithSharedOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_batch_close_pending_shared.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "batch_close_pending_payload"));
  ASSERT_NO_FATAL_FAILURE(RunOpbatchAckClosePending(
      path, Config().timing.async_timeout_ms, GENERIC_WRITE, core::kShareAll));
}

// Spec: [MS-FSA] 2.1.5.18 / [MS-FSCC] 2.3 -- requesting an exclusive Level 1 or
// RWH oplock while two handles are open fails ERROR_OPLOCK_NOT_GRANTED.
TEST_F(LocksOplocksTest, ExclusiveOplockRejectedWithMultipleHandles) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_two_handles.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "two_open_handles"));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));

  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);

  // Legacy Level 1, Batch, and Filter oplocks must be rejected with
  // ERROR_OPLOCK_NOT_GRANTED.
  const auto kExpectedOplockErr = static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED);
  EXPECT_TRUE(harness.ExpectRequestRejected(nt::kFsctlRequestOplockLevel1,
                                            kExpectedOplockErr));
  EXPECT_TRUE(harness.ExpectRequestRejected(nt::kFsctlRequestBatchOplock,
                                            kExpectedOplockErr));
  EXPECT_TRUE(harness.ExpectRequestRejected(nt::kFsctlRequestFilterOplock,
                                            kExpectedOplockErr));

  // Modern exclusive RW and RWH must also be rejected with
  // ERROR_OPLOCK_NOT_GRANTED.
  EXPECT_TRUE(harness.ExpectRequestRejected(
      nt::kFsctlRequestOplock, kExpectedOplockErr,
      OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE));
  EXPECT_TRUE(harness.ExpectRequestRejected(nt::kFsctlRequestOplock,
                                            kExpectedOplockErr, kOplockRwh));

  // Once H2 closes, H1 is the sole handle and RWH succeeds cleanly.
  h2.value->reset();
  ASSERT_TRUE(harness.RequestModern(kOplockRwh));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 -- acknowledging a Level 1 oplock break
// with FSCTL_OPLOCK_BREAK_ACKNOWLEDGE downgrades to Level 2 (pending), which
// then breaks to None upon a peer WriteFile.
TEST_F(LocksOplocksTest, Level1DowngradeToLevel2BrokenByWrite) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_l1_to_l2.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "level1_to_level2_payload"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestOplockLevel1));

  // Read open breaks Level 1 -> Level 2.
  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_READ, OPEN_EXISTING));
  DWORD break_info = 0;
  ASSERT_TRUE(harness.WaitBreak(timeout_ms, &break_info));
  EXPECT_EQ(break_info, kFileOplockBrokenToLevel2);
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  // Acknowledging with FSCTL_OPLOCK_BREAK_ACKNOWLEDGE returns ERROR_IO_PENDING
  // representing the newly granted Level 2 oplock and unblocks the reader.
  ASSERT_TRUE(harness.SendLegacyPendingAck(nt::kFsctlOplockBreakAcknowledge));
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));

  // Opening a peer RW handle does not break Level 2; WriteFile breaks it.
  auto h3 = OpenRw(path);
  ASSERT_WIN32_OK(h3);
  EXPECT_EQ(::WaitForSingleObject(harness.ack_event.get(), 0), kWaitTimeout);

  const std::string break_payload = "BREAK_LEVEL2!";
  auto wr = WriteAt(h3.value->get(), 0, break_payload);
  ASSERT_WIN32_OK(wr);
  EXPECT_EQ(*wr.value, static_cast<DWORD>(break_payload.size()));

  DWORD l2_break_info = 0;
  ASSERT_TRUE(harness.WaitPendingAckBreak(timeout_ms, &l2_break_info));
  EXPECT_EQ(l2_break_info, kFileOplockBrokenToNone);
  h3.value->reset();
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.18 / 2.1.5.19 / [MS-FSCC] 2.3 --
// FSCTL_REQUEST_FILTER_OPLOCK on an asynchronous read handle (opened without
// FILE_RESERVE_OPFILTER) grants a filter oplock that breaks cleanly when
// another handle opens for write.
TEST_F(LocksOplocksTest, FilterOplockGrantedAndBrokenByWriteOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_filter.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "filter_oplock_payload"));
  const std::wstring nt_path = TestNtPath(L"oplock_filter.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());

  // Open asynchronously without FILE_RESERVE_OPFILTER (which rejects opens if
  // any background AV/filter scanner holds a transient handle) and request a
  // filter oplock directly via FSCTL_REQUEST_FILTER_OPLOCK.
  auto h1 = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile);
  ASSERT_NT_SUCCESS(h1.status);
  ASSERT_TRUE(h1.value.has_value());
  harness.handle = std::move(*h1.value);

  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestFilterOplock));

  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_WRITE, OPEN_EXISTING));
  DWORD break_info = 0;
  ASSERT_TRUE(harness.WaitBreak(timeout_ms, &break_info));
  // A filter oplock cannot downgrade to Level 2; it breaks directly to None.
  EXPECT_EQ(break_info, kFileOplockBrokenToNone);
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  DWORD ack_info = 0xFFFFFFFFu;
  ASSERT_TRUE(harness.SendLegacyImmediateAck(nt::kFsctlOplockBreakAckNo2,
                                             timeout_ms, &ack_info));
  EXPECT_EQ(ack_info, 0u);
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.1.2 / 2.1.5.18 -- opening an existing file with
// FILE_RESERVE_OPFILTER while another handle is already open fails with
// STATUS_OPLOCK_NOT_GRANTED.
TEST_F(LocksOplocksTest, ReserveOpfilterRejectedWhenAnotherHandleOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_reserve_opfilter_conflict.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "reserve_opfilter_conflict"));
  const std::wstring nt_path =
      TestNtPath(L"oplock_reserve_opfilter_conflict.dat");

  auto h1 = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  // Use strictly FILE_READ_ATTRIBUTES with kShareAll (without FILE_READ_DATA or
  // SYNCHRONIZE): NTFS requires attribute-only access and full sharing for
  // FILE_RESERVE_OPFILTER (otherwise even an uncontended open fails with
  // STATUS_OPLOCK_NOT_GRANTED), ensuring this rejection is caused by h1.
  auto h2 = core::NtCreateFilePath(
      nt_path, FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
      nt::kFileOpen, nt::kFileNonDirectoryFile | nt::kFileReserveOpfilter);
  EXPECT_NT_STATUS(h2.status, nt::kStatusOplockNotGranted);
  EXPECT_FALSE(h2.value.has_value() && h2.value->valid());
}

// Spec: [MS-FSA] 2.1.5.1.2 / 2.1.5.18 -- opening an uncontended file with
// FILE_READ_ATTRIBUTES, full sharing, and FILE_RESERVE_OPFILTER succeeds and
// accepts FSCTL_REQUEST_FILTER_OPLOCK.
TEST_F(LocksOplocksTest, ReserveOpfilterSoleHandleGrantsFilterOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_reserve_opfilter_sole.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "reserve_opfilter_sole"));
  const std::wstring nt_path = TestNtPath(L"oplock_reserve_opfilter_sole.dat");

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());

  auto h1 = core::NtCreateFilePath(
      nt_path, FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
      nt::kFileOpen, nt::kFileNonDirectoryFile | nt::kFileReserveOpfilter);
  ASSERT_NT_SUCCESS(h1.status);
  ASSERT_TRUE(h1.value.has_value());
  harness.handle = std::move(*h1.value);

  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestFilterOplock));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.1.2 / 2.1.5.18 -- a conflicting open whose share mode
// (share = 0) collides with a held filter oplock breaks the filter oplock
// before failing with STATUS_SHARING_VIOLATION, so closing H1 allows H2 to
// succeed.
TEST_F(LocksOplocksTest, FilterOplockBrokenByShareConflictOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_filter_share_conflict.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "filter_share_conflict"));
  const std::wstring nt_path = TestNtPath(L"oplock_filter_share_conflict.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());

  auto h1 = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile);
  ASSERT_NT_SUCCESS(h1.status);
  ASSERT_TRUE(h1.value.has_value());
  harness.handle = std::move(*h1.value);

  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestFilterOplock));

  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_WRITE, OPEN_EXISTING,
                                      /*share=*/0));
  DWORD break_info = 0;
  ASSERT_TRUE(harness.WaitBreak(timeout_ms, &break_info));
  // A filter oplock cannot downgrade to Level 2; it breaks directly to None.
  EXPECT_EQ(break_info, kFileOplockBrokenToNone);
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  harness.CloseHandle();
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.4.12 -- a peer WriteFile breaks a shared Read
// (R) oplock to None.
TEST_F(LocksOplocksTest, OplockReadBrokenByPeerWrite) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_break_write.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "initial_write_payload"));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));

  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);
  const std::string peer_write = "PEER_WRITE";
  auto wr = WriteAt(h2.value->get(), 0, peer_write);
  ASSERT_WIN32_OK(wr);
  EXPECT_EQ(*wr.value, static_cast<DWORD>(peer_write.size()));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, OPLOCK_LEVEL_CACHE_READ, 0u,
                                      /*expect_ack_required=*/false));
}

// Spec: [MS-FSA] 2.1.5.15.5 / 2.1.4.12 -- a peer SetEndOfFile breaks a shared
// Read (R) oplock to None.
TEST_F(LocksOplocksTest, OplockReadBrokenByPeerSetEndOfFile) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_break_trunc.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "initial_truncate_payload"));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));

  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);
  ASSERT_WIN32_TRUE(SeekBegin(h2.value->get(), 4));
  ASSERT_WIN32_TRUE(::SetEndOfFile(h2.value->get()));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, OPLOCK_LEVEL_CACHE_READ, 0u,
                                      /*expect_ack_required=*/false));
}

// Spec: [MS-FSA] 2.1.5.15.11 / 2.1.4.12 -- MoveFileExW breaks an RH oplock's
// handle caching (H1 omits FILE_SHARE_DELETE), so once H1 closes in response
// the rename succeeds instead of failing ERROR_SHARING_VIOLATION.
TEST_F(LocksOplocksTest, OplockRhBrokenByMoveFileEx) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring src = TestPath(L"oplock_break_move_src.dat");
  const std::wstring dst = TestPath(L"oplock_break_move_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "move_oplock_payload"));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(
      harness.Open(src, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE));
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  ASSERT_TRUE(harness.StartPathActionWorker(OplockWorkerContext::Action::kMove,
                                            src, &dst));
  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRh,
                                      OPLOCK_LEVEL_CACHE_READ,
                                      /*expect_ack_required=*/true));
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  harness.CloseHandle();
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "move_oplock_payload"));
}

// Spec: [MS-FSA] 2.1.5.1.2 / 2.1.4.12 -- DeleteFileW breaks an RH oplock's
// handle caching (H1 omits FILE_SHARE_DELETE), so once H1 closes in response
// the delete succeeds instead of failing ERROR_SHARING_VIOLATION.
TEST_F(LocksOplocksTest, OplockRhBrokenByDeleteFile) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_break_delete.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "delete_oplock_payload"));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(
      harness.Open(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE));
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  ASSERT_TRUE(harness.StartPathActionWorker(
      OplockWorkerContext::Action::kDelete, path));
  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRh,
                                      OPLOCK_LEVEL_CACHE_READ,
                                      /*expect_ack_required=*/true));
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  harness.CloseHandle();
  ASSERT_TRUE(harness.WaitWorkerClean(timeout_ms));
  EXPECT_TRUE(helpers::CheckFileNotFound(path));
}

// Spec: [MS-FSA] 2.1.5.15.12 / 2.1.4.12 -- even when H1 holds an RH oplock with
// FILE_SHARE_DELETE (so H2's DELETE open succeeds without breaking the oplock
// on create), IRP_MJ_SET_INFORMATION(FileRenameInformation) must break H1's
// handle-caching oplock and wait for acknowledgment before completing.
TEST_F(LocksOplocksTest, OplockRhBrokenByRenameWithShareDelete) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring src = TestPath(L"oplock_rh_share_del_ren_src.dat");
  const std::wstring dst = TestPath(L"oplock_rh_share_del_ren_dst.dat");
  const std::wstring nt_dst = TestNtPath(L"oplock_rh_share_del_ren_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "rh_share_del_rename"));

  ASSERT_NO_FATAL_FAILURE(VerifyRhBreakOnSetInfo(src, timeout_ms, &nt_dst));
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "rh_share_del_rename"));
}

// Spec: [MS-FSA] 2.1.5.15.3 / 2.1.4.12 -- even when H1 holds an RH oplock with
// FILE_SHARE_DELETE, IRP_MJ_SET_INFORMATION(FileDispositionInformation) must
// break H1's handle-caching oplock and wait for acknowledgment before
// completing.
TEST_F(LocksOplocksTest, OplockRhBrokenByDeleteDispositionWithShareDelete) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_rh_share_del_disp.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "rh_share_del_delete"));

  ASSERT_NO_FATAL_FAILURE(VerifyRhBreakOnSetInfo(path, timeout_ms, nullptr));
  EXPECT_TRUE(helpers::CheckFileNotFound(path));
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.4.12 -- a byte-range lock starting at offset
// 4096 inside an 8 KiB file breaks a shared Read (R) oplock to None even when
// no handle has queried file size since reopen.
TEST_F(LocksOplocksTest, ByteRangeLockAbove4KiBBreaksReadOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_break_lock_above_4k.dat");
  // Write 8 KiB, close all handles, and reopen immediately without a prior size
  // query (this does not wait for deferred FCB reclamation).
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(8192, 'O')));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));

  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);

  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 4096, 4096,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, OPLOCK_LEVEL_CACHE_READ, 0u,
                                      /*expect_ack_required=*/false));

  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 4096, 4096));
}

// Spec: [MS-FSA] 2.1.5.18 / [MS-FSCC] 2.3 -- requesting a legacy Level 2 or
// modern shared (R / RH) oplock while another handle holds an exclusive or
// shared byte-range lock on the file fails ERROR_OPLOCK_NOT_GRANTED; once
// unlocked, acquiring Read and Level 2 succeeds.
TEST_F(LocksOplocksTest, OplockRequestRejectedWhileByteRangeLockHeld) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_rejected_while_locked.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(8192, 'L')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));

  {
    SCOPED_TRACE("exclusive lock [0, 4096)");
    ASSERT_WIN32_TRUE(
        LockRange(h1.value->get(), 0, 4096,
                  LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
    ExpectSharedOplocksRejected(harness);
    ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 4096));
  }

  {
    SCOPED_TRACE("shared lock [0, 4096)");
    ASSERT_WIN32_TRUE(
        LockRange(h1.value->get(), 0, 4096, LOCKFILE_FAIL_IMMEDIATELY));
    ExpectSharedOplocksRejected(harness);
    ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 0, 4096));
  }

  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));
  harness.CloseHandle();
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestOplockLevel2));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.18 / [MS-FSCC] 2.3 -- requesting a legacy Level 2 or
// modern shared (R / RH) oplock while another handle holds a byte-range lock
// starting at offset 4096 inside an 8 KiB file fails ERROR_OPLOCK_NOT_GRANTED
// even when no handle has queried file size since reopen.
TEST_F(LocksOplocksTest, OplockRequestRejectedWhileByteRangeLockAbove4KiBHeld) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_rejected_lock_above_4k.dat");
  // Write 8 KiB and close all handles so the next open starts without a prior
  // size query refreshing cached allocation size.
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(8192, 'L')));

  auto h1 = OpenRw(path);
  ASSERT_WIN32_OK(h1);
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 4096, 4096,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));

  ExpectSharedOplocksRejected(harness);

  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 4096, 4096));
  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.5.18 / 2.1.4.12 -- growing a newly created empty
// file via WriteFile to 8 KiB while both handles are already open (without
// reopening or querying file size) makes byte-range locks in [0, 4096) and
// [4096, 8192) reject shared oplock requests and break an active Read oplock.
TEST_F(LocksOplocksTest,
       ByteRangeLockAfterWriteWithoutReopenConflictsWithReadOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_lock_after_write_no_reopen.dat");

  auto h1 =
      core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, core::kShareAll,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));

  const std::string payload(8192, 'W');
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h1.value->get(), payload.data(), payload.size()));

  for (const uint64_t offset : {uint64_t{0}, uint64_t{4096}}) {
    SCOPED_TRACE(offset);
    ASSERT_WIN32_TRUE(
        LockRange(h1.value->get(), offset, 4096,
                  LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
    ExpectSharedOplocksRejected(harness);
    ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), offset, 4096));
  }

  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));
  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 4096, 4096,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, OPLOCK_LEVEL_CACHE_READ, 0u,
                                      /*expect_ack_required=*/false));
  ASSERT_WIN32_TRUE(UnlockRange(h1.value->get(), 4096, 4096));
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.4.12 -- a byte-range lock taken through another
// open breaks a shared Read (R) oplock to None.
TEST_F(LocksOplocksTest, ByteRangeLockBreaksReadOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_break_lock_r.dat");
  // Only locks that start inside the file's allocation interfere with oplocks,
  // so use a non-resident file and lock its first page.
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(8192, 'O')));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestModern(OPLOCK_LEVEL_CACHE_READ));

  // Opening a peer read/write handle alone does not break the R oplock.
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);

  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 4096,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, OPLOCK_LEVEL_CACHE_READ, 0u,
                                      /*expect_ack_required=*/false));

  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 4096));
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.4.12 -- a byte-range lock breaks a legacy
// Level 2 oplock (FSCTL_REQUEST_OPLOCK_LEVEL_2) to None.
TEST_F(LocksOplocksTest, ByteRangeLockBreaksLevel2Oplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring path = TestPath(L"oplock_break_lock_l2.dat");
  // Only locks that start inside the file's allocation interfere with oplocks,
  // so use a non-resident file and lock its first page.
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(8192, 'O')));

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ));
  ASSERT_TRUE(harness.RequestLegacy(nt::kFsctlRequestOplockLevel2));

  // Opening a peer read/write handle alone does not break Level 2.
  auto h2 = OpenRw(path);
  ASSERT_WIN32_OK(h2);
  EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout);

  ASSERT_WIN32_TRUE(
      LockRange(h2.value->get(), 0, 4096,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  // The pending Level 2 request completes: the oplock is broken to None.
  DWORD break_info = 0;
  ASSERT_TRUE(harness.WaitBreak(timeout_ms, &break_info));
  EXPECT_EQ(break_info, kFileOplockBrokenToNone);

  ASSERT_WIN32_TRUE(UnlockRange(h2.value->get(), 0, 4096));
}

// Spec: [MS-FSA] 2.1.4.12 -- operations issued through the open that owns an
// exclusive (RWH) oplock carry that open's own oplock key and therefore never
// break it: read, write, and byte-range lock via the oplocked handle and via a
// DuplicateHandle copy of it (same open) leave the oplock intact.
//
// A second, independent open that shares the oplock key requires the
// kernel-only OPLOCK_KEY_ECP_CONTEXT extra create parameter (IoCreateFileEx),
// which user-mode CreateFileW / NtCreateFile cannot supply, so that variant is
// not testable here; the same-open operations below are the user-mode-visible
// part of the same-key rule.
TEST_F(LocksOplocksTest, OplockNotBrokenBySameOpenIoAndLock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  constexpr size_t kSize = 8192;
  const std::wstring path = TestPath(L"oplock_same_key.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(kSize, 'K')));

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle io_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  const DWORD io_event_err = ::GetLastError();
  ASSERT_TRUE(io_event.valid()) << core::FormatWin32Error(io_event_err);

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestModern(kOplockRwh));

  // A duplicated handle refers to the same open (same FILE_OBJECT / key).
  core::UniqueHandle dup;
  ASSERT_WIN32_TRUE(::DuplicateHandle(
      ::GetCurrentProcess(), harness.handle.get(), ::GetCurrentProcess(),
      dup.put(), 0, FALSE, DUPLICATE_SAME_ACCESS));

  for (HANDLE h : {harness.handle.get(), dup.get()}) {
    std::string err_msg;
    std::vector<uint8_t> write_buf(kSize, static_cast<uint8_t>('W'));
    ASSERT_TRUE(TransferStressRegion(h, io_event.get(), write_buf.data(),
                                     write_buf.size(), /*is_write=*/true,
                                     timeout_ms, &err_msg))
        << err_msg;
    EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout)
        << "write through the oplock owner's open broke its RWH oplock";

    std::vector<uint8_t> read_buf(kSize, 0);
    ASSERT_TRUE(TransferStressRegion(h, io_event.get(), read_buf.data(),
                                     read_buf.size(), /*is_write=*/false,
                                     timeout_ms, &err_msg))
        << err_msg;
    EXPECT_TRUE(helpers::AllBytesEqual(read_buf, static_cast<uint8_t>('W')));
    EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout)
        << "read through the oplock owner's open broke its RWH oplock";

    ASSERT_WIN32_TRUE(::ResetEvent(io_event.get()));
    OVERLAPPED lock_ov = MakeOffsetOverlapped(0, io_event.get());
    ::SetLastError(ERROR_SUCCESS);
    const BOOL lock_ok =
        ::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                     /*dwReserved=*/0, 4096, 0, &lock_ov);
    ASSERT_TRUE(CompleteStressOverlappedOp(h, io_event.get(), &lock_ov, lock_ok,
                                           timeout_ms, nullptr, "LockFileEx",
                                           &err_msg))
        << err_msg;
    EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0), kWaitTimeout)
        << "byte-range lock through the oplock owner's open broke its RWH "
           "oplock";

    ASSERT_WIN32_TRUE(::ResetEvent(io_event.get()));
    OVERLAPPED unlock_ov = MakeOffsetOverlapped(0, io_event.get());
    ::SetLastError(ERROR_SUCCESS);
    const BOOL unlock_ok =
        ::UnlockFileEx(h, /*dwReserved=*/0, 4096, 0, &unlock_ov);
    ASSERT_TRUE(CompleteStressOverlappedOp(h, io_event.get(), &unlock_ov,
                                           unlock_ok, timeout_ms, nullptr,
                                           "UnlockFileEx", &err_msg))
        << err_msg;
  }

  dup.reset();
  harness.CloseHandle();
}

// Spec: [MS-FSA] 2.1.5.8 / WDK IRP_MJ_LOCK_CONTROL (IRP_MN_UNLOCK_ALL) --
// byte-range locks are owned by the (open, process) pair. When the locking
// process closes its last handle to an open that another process still
// references through a duplicated handle, the locker's locks are released even
// though the open itself stays alive (no cleanup has happened yet).
//
// Cross-process approach: the second process is a suspended copy of the
// current executable that never runs; the test duplicates the locked handle
// into it with DuplicateHandle. No helper executable or self re-exec protocol
// exists in the suite, so I/O *issued by* the second process through the
// duplicate (e.g. being blocked by the first process's lock) is not exercised;
// everything asserted here is observed from the test process.
TEST_F(LocksOplocksTest, LockReleasedWhenOwnerProcessClosesDuplicatedHandle) {
  const std::wstring path = TestPath(L"lock_xproc_owner.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(256, 'X')));

  // H1 omits FILE_SHARE_DELETE so that the survival of its open (through the
  // duplicate held by the other process) is observable as a sharing violation.
  auto h1 = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);
  auto h3 = OpenRw(path);
  ASSERT_WIN32_OK(h3);

  ASSERT_WIN32_TRUE(
      LockRange(h1.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));

  SuspendedSelfProcess child;
  auto started = child.Start();
  ASSERT_WIN32_OK(started) << "Failed to create the suspended helper process";

  // The duplicate lives in (and is owned by) the child process; it is closed
  // when `child` terminates the process.
  HANDLE remote_dup = nullptr;
  ASSERT_WIN32_TRUE(::DuplicateHandle(::GetCurrentProcess(), h1.value->get(),
                                      child.process(), &remote_dup, 0, FALSE,
                                      DUPLICATE_SAME_ACCESS));
  ASSERT_NE(remote_dup, nullptr);

  // While this process still holds H1, its exclusive lock is in force.
  AssertLockConflict(h3.value->get(), 0, 100);

  // Close this process's only handle to the locked open. The open survives in
  // the child (so there is no cleanup), yet this process's locks are released.
  h1.value->reset();

  // The open is still alive: its share mode (no FILE_SHARE_DELETE) still
  // blocks DeleteFileW.
  EXPECT_WIN32_ERROR(::DeleteFileW(path.c_str()), ERROR_SHARING_VIOLATION);

  // The lock is gone: an independent handle acquires the same range and reads
  // it.
  ASSERT_WIN32_TRUE(
      LockRange(h3.value->get(), 0, 100,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
  auto rd = ReadAt(h3.value->get(), 0, 16);
  ASSERT_WIN32_OK(rd);
  EXPECT_EQ(*rd.value, std::string(16, 'X'));
  ASSERT_WIN32_TRUE(UnlockRange(h3.value->get(), 0, 100));
}

// Spec: [MS-FSA] 2.1.5.8 / 2.1.5.9 -- concurrent overlapped exclusive locking,
// explicit-offset write/read, and unlock preserve strict mutual exclusion.
TEST_F(LocksOplocksTest, ConcurrentLockUnlockAndReadWriteStress) {
  const std::wstring path = TestPath(L"lock_rw_stress.dat");
  constexpr size_t kFileSize = 256;
  constexpr size_t kRegionSize = 64;
  constexpr int kNumThreads = 4;
  constexpr int kIterations = 25;

  ASSERT_WIN32_OK(core::WriteFileContents(path, std::string(kFileSize, '\0')));

  // Heap-allocated shared state and per-worker contexts are co-owned by the
  // worker threads (ScopedThread), so a worker that fails to exit within the
  // join timeout can never read or write this test's stack frame.
  auto shared = std::make_shared<LockStressState>();
  shared->path = path;
  shared->region_size = kRegionSize;
  shared->iterations = kIterations;
  shared->timeout_ms = Config().timing.async_timeout_ms;

  std::array<ScopedThread, kNumThreads> workers;
  for (int t = 0; t < kNumThreads; ++t) {
    auto ctx = std::make_shared<LockStressWorkerContext>();
    ctx->tid = t;
    ctx->shared = shared;
    ASSERT_TRUE(workers[static_cast<size_t>(t)].Start(
        &LockStressWorkerContext::Run, ctx))
        << core::FormatWin32Error(workers[static_cast<size_t>(t)].LastError());
  }

  // Explicitly join every worker before inspecting any shared result. Scale
  // the overall join budget beyond the single-op async_timeout_ms because all
  // 4 workers serialize 25 contended lock+write+read+unlock cycles on [0, 64).
  const DWORD join_timeout_ms =
      (std::max)(DWORD{60000},
                 static_cast<DWORD>(Config().timing.async_timeout_ms) * 12u);
  bool all_joined = true;
  for (int t = 0; t < kNumThreads; ++t) {
    ScopedThread &worker = workers[static_cast<size_t>(t)];
    if (!worker.Join(join_timeout_ms)) {
      all_joined = false;
      ADD_FAILURE() << "Worker " << t << " did not exit: "
                    << core::FormatWin32Error(worker.LastError());
    }
  }
  ASSERT_TRUE(all_joined)
      << "Not all stress workers exited; results are not inspected";

  std::string combined_errors;
  for (const auto &err : shared->errors) {
    if (!combined_errors.empty()) {
      combined_errors += "\n  ";
    }
    combined_errors += err;
  }
  EXPECT_EQ(shared->error_count.load(std::memory_order_acquire), 0)
      << "Worker errors:\n  " << combined_errors;
  EXPECT_TRUE(shared->errors.empty())
      << "Worker errors:\n  " << combined_errors;
  EXPECT_EQ(shared->completed_iterations.load(std::memory_order_acquire),
            kNumThreads * kIterations);

  auto final_data = core::ReadFileContents(path);
  ASSERT_WIN32_OK(final_data);
  ASSERT_EQ(final_data.value->size(), kFileSize);
  const char last_fill = (*final_data.value)[0];
  EXPECT_NE(last_fill, '\0');
  EXPECT_TRUE(helpers::AllBytesEqual(
      std::string_view(*final_data.value).substr(0, kRegionSize), last_fill));
  EXPECT_TRUE(helpers::AllBytesEqual(
      std::string_view(*final_data.value).substr(kRegionSize), '\0'));
}

namespace {

::testing::AssertionResult CancelBlockedSyncWorker(HANDLE thread,
                                                   HANDLE done_event,
                                                   DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool cancel_issued = false;
  DWORD last_cancel_err = ERROR_SUCCESS;
  while (::GetTickCount64() < deadline) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelSynchronousIo(thread) != FALSE) {
      cancel_issued = true;
    } else {
      last_cancel_err = ::GetLastError();
    }
    const DWORD wait_rc =
        ::WaitForSingleObject(done_event, /*dwMilliseconds=*/10);
    if (wait_rc == kWaitObject0) {
      return ::testing::AssertionSuccess();
    }
    if (wait_rc != kWaitTimeout) {
      return ::testing::AssertionFailure()
             << "WaitForSingleObject(worker done) failed: "
             << core::FormatWin32Error(::GetLastError());
    }
  }
  return ::testing::AssertionFailure()
         << "Blocked synchronous worker did not finish after "
            "CancelSynchronousIo"
         << " (cancel_issued=" << (cancel_issued ? "true" : "false")
         << ", last_cancel_err=" << core::FormatWin32Error(last_cancel_err)
         << ")";
}

}  // namespace

// Spec: Win32 CancelSynchronousIo; [MS-FSA] 2.1.5.1 / 2.1.5.18 -- cancelling a
// conflicting synchronous CreateFileW waiting on an RWH oplock break unblocks
// the caller promptly with ERROR_OPERATION_ABORTED while reporting the expected
// break output buffer and keeping the holder's handle usable for I/O.
TEST_F(LocksOplocksTest, CancelSynchronousIoAbortsRwhBreakWaitCreate) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_cancel_sync_rwh.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "cancel_sync_payload"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  ASSERT_TRUE(harness.Open(path, GENERIC_READ | GENERIC_WRITE));
  ASSERT_TRUE(harness.RequestModern(kOplockRwh));
  ASSERT_TRUE(harness.StartOpenWorker(path, GENERIC_READ | GENERIC_WRITE));

  ASSERT_TRUE(harness.WaitModernBreak(timeout_ms, kOplockRwh, kOplockRh,
                                      /*expect_ack_required=*/true));
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 100),
            kWaitTimeout);

  ASSERT_TRUE(CancelBlockedSyncWorker(harness.worker.Handle(),
                                      harness.WorkerDoneEvent(), timeout_ms));
  ASSERT_TRUE(harness.worker.Join(timeout_ms))
      << core::FormatWin32Error(harness.worker.LastError());
  EXPECT_FALSE(harness.worker_ctx->succeeded.load(std::memory_order_acquire));
  EXPECT_EQ(harness.worker_ctx->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_OPERATION_ABORTED));

  DWORD ack_bytes = 0xFFFFFFFFu;
  ASSERT_TRUE(harness.SendModernImmediateAck(0, timeout_ms, &ack_bytes));
  EXPECT_EQ(ack_bytes, DWORD{0});

  // Verify the holder's overlapped handle stays usable after cancellation.
  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle io_ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  const DWORD ev_err = ::GetLastError();
  ASSERT_TRUE(io_ev.valid()) << core::FormatWin32Error(ev_err);
  const std::string updated = "holder_still_usable";
  OVERLAPPED wov{};
  wov.hEvent = io_ev.get();
  ::SetLastError(ERROR_SUCCESS);
  const BOOL wok =
      ::WriteFile(harness.handle.get(), updated.data(),
                  static_cast<DWORD>(updated.size()), nullptr, &wov);
  auto wres = helpers::CompleteOverlappedIo(harness.handle.get(), &wov,
                                            io_ev.get(), wok, timeout_ms);
  ASSERT_WIN32_OK(wres);
  EXPECT_EQ(*wres.value, static_cast<DWORD>(updated.size()));

  ASSERT_WIN32_TRUE(::ResetEvent(io_ev.get()));
  std::string rd_buf(updated.size(), '\0');
  OVERLAPPED rov{};
  rov.hEvent = io_ev.get();
  ::SetLastError(ERROR_SUCCESS);
  const BOOL rok = ::ReadFile(harness.handle.get(), rd_buf.data(),
                              static_cast<DWORD>(rd_buf.size()), nullptr, &rov);
  auto rres = helpers::CompleteOverlappedIo(harness.handle.get(), &rov,
                                            io_ev.get(), rok, timeout_ms);
  ASSERT_WIN32_OK(rres);
  EXPECT_EQ(*rres.value, static_cast<DWORD>(updated.size()));
  EXPECT_EQ(rd_buf, updated);

  harness.CloseHandle();
  auto verify_open = OpenRw(path);
  ASSERT_WIN32_OK(verify_open);
}

// Spec: Win32 CancelSynchronousIo; [MS-FSA] 2.1.5.1 / 2.1.5.18 -- cancelling a
// conflicting synchronous NtCreateFile waiting on an unacknowledged
// FILE_OPEN_REQUIRING_OPLOCK handle unblocks with STATUS_CANCELLED while
// preserving the holder's atomic oplock reservation.
TEST_F(LocksOplocksTest,
       CancelSynchronousIoAbortsOpenRequiringOplockWaitCreate) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_cancel_sync_atomic.dat");
  const std::wstring nt_path = TestNtPath(L"oplock_cancel_sync_atomic.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "cancel_sync_payload"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  OplockHarness harness;
  ASSERT_TRUE(harness.Init());
  auto h1 = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock);
  ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
  ASSERT_TRUE(h1.value.has_value());
  harness.handle = std::move(*h1.value);

  ASSERT_TRUE(harness.NewWorkerContext());
  harness.worker_ctx->action = OplockWorkerContext::Action::kNtCreate;
  harness.worker_ctx->path = nt_path;
  harness.worker_ctx->desired_access =
      FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE;
  harness.worker_ctx->share_mode = 0;
  harness.worker_ctx->creation_disposition = nt::kFileOpen;
  harness.worker_ctx->nt_create_options =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  ASSERT_TRUE(harness.StartWorker());
  // An unacknowledged FILE_OPEN_REQUIRING_OPLOCK reservation emits no break
  // event. Wait for the worker to start and settle so cancellation targets the
  // oplock wait rather than a nested pre-create open.
  ASSERT_TRUE(harness.WaitWorkerStarted(timeout_ms));
  EXPECT_EQ(::WaitForSingleObject(harness.WorkerDoneEvent(), 150u),
            kWaitTimeout);

  ASSERT_TRUE(CancelBlockedSyncWorker(harness.worker.Handle(),
                                      harness.WorkerDoneEvent(), timeout_ms));
  ASSERT_TRUE(harness.worker.Join(timeout_ms))
      << core::FormatWin32Error(harness.worker.LastError());
  EXPECT_FALSE(harness.worker_ctx->succeeded.load(std::memory_order_acquire));
  EXPECT_NT_STATUS(
      harness.worker_ctx->nt_status.load(std::memory_order_acquire),
      STATUS_CANCELLED);

  // Verify the holder still retains its atomic FILE_OPEN_REQUIRING_OPLOCK
  // reservation and can still claim RH via FSCTL_REQUEST_OPLOCK.
  NTSTATUS probe_status = STATUS_UNSUCCESSFUL;
  bool probe_valid = false;
  ASSERT_TRUE(harness.RunNtCreateWorker(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      /*share=*/0, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileOpenRequiringOplock, timeout_ms,
      &probe_status, &probe_valid));
  EXPECT_FALSE(probe_valid);
  EXPECT_NT_STATUS(probe_status, nt::kStatusCannotBreakOplock);
  ASSERT_TRUE(harness.RequestModern(kOplockRh));

  harness.CloseHandle();
  auto verify_open = OpenRw(path);
  ASSERT_WIN32_OK(verify_open);
}

// Spec: [MS-FSA] 2.1.5.18 (FSCTL_REQUEST_OPLOCK); [MS-FSA] 2.1.5.11 (directory
// change notifications). Page-fault reads and FlushViewOfFile paging writes on
// the oplock-holding open complete cleanly without deadlocking or breaking the
// holder's R, RH, RW, or RWH oplock while a live pending ReadDirectoryChangesW
// IRP monitors the parent directory.
TEST_F(LocksOplocksTest, PagingIoWithOplocksAndDirectoryWatcher) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  constexpr DWORD kFileSize = 64u * 1024u;
  constexpr DWORD kOplockRw =
      OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;
  struct LevelCase {
    const char *name;
    DWORD level;
    char fill;
  };
  const std::array<LevelCase, 4> cases = {{
      {"R", OPLOCK_LEVEL_CACHE_READ, 'R'},
      {"RH", kOplockRh, 'H'},
      {"RW", kOplockRw, 'W'},
      {"RWH", kOplockRwh, 'X'},
  }};

  const std::wstring watch_dir = TestPath(L"oplock_paging_watch");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));

  core::UniqueHandle watch_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(watch_event.valid()) << core::FormatWin32Error(::GetLastError());
  std::vector<BYTE> notify_buf(4096, 0);
  OVERLAPPED watch_ov = MakeOffsetOverlapped(0, watch_event.get());

  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    const std::wstring file_path =
        watch_dir + L"\\mapped_" +
        std::wstring(1, static_cast<wchar_t>(tc.fill)) + L".bin";
    const std::string initial(kFileSize, 'A');
    ASSERT_WIN32_OK(core::WriteFileContents(file_path, initial));

    // Open a fresh watcher handle after WriteFileContents closes so prior
    // queued notifications cannot complete ReadDirectoryChangesW immediately.
    auto dir_handle = core::CreateWin32File(
        watch_dir, FILE_LIST_DIRECTORY, core::kShareAll, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
    ASSERT_WIN32_OK(dir_handle);
    // Declared after dir_handle so CancelAndDrain runs before CloseHandle.
    PendingIoGuard watch_guard;
    ASSERT_WIN32_TRUE(::ResetEvent(watch_event.get()));
    watch_ov = MakeOffsetOverlapped(0, watch_event.get());
    ::SetLastError(ERROR_SUCCESS);
    ASSERT_WIN32_TRUE(::ReadDirectoryChangesW(
        dir_handle.value->get(), notify_buf.data(),
        static_cast<DWORD>(notify_buf.size()), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_LAST_WRITE,
        nullptr, &watch_ov, nullptr));
    watch_guard.Arm(dir_handle.value->get(), &watch_ov);

    const DWORD pre_wait = ::WaitForSingleObject(watch_event.get(), 0);
    if (pre_wait != kWaitTimeout) {
      DWORD premature_bytes = 0;
      ::SetLastError(ERROR_SUCCESS);
      const BOOL got = ::GetOverlappedResult(dir_handle.value->get(), &watch_ov,
                                             &premature_bytes, FALSE);
      const DWORD err = (got != FALSE) ? ERROR_SUCCESS : ::GetLastError();
      if (pre_wait == kWaitObject0) {
        watch_guard.Disarm();
      }
      FAIL() << "Watcher IRP did not remain pending before mapped I/O "
                "(wait_rc="
             << pre_wait << ", bytes=" << premature_bytes
             << ", status=" << core::FormatWin32Error(err) << ")";
    }

    OplockHarness harness;
    ASSERT_TRUE(harness.Init());
    ASSERT_TRUE(harness.Open(file_path, GENERIC_READ | GENERIC_WRITE));
    ASSERT_TRUE(harness.RequestModern(tc.level));

    core::UniqueHandle mapping(::CreateFileMappingW(
        harness.handle.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
    ASSERT_TRUE(mapping.valid()) << core::FormatWin32Error(::GetLastError());
    core::UniqueViewOfFile view(::MapViewOfFile(
        mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
    ASSERT_TRUE(view.valid()) << core::FormatWin32Error(::GetLastError());

    const bool initial_ok = helpers::AllBytesEqual(
        std::string_view(static_cast<const char *>(view.get()), kFileSize),
        'A');
    BOOL flushed = FALSE;
    DWORD flush_err = ERROR_SUCCESS;
    if (initial_ok) {
      std::memset(view.get(), tc.fill, kFileSize);
      ::SetLastError(ERROR_SUCCESS);
      flushed = ::FlushViewOfFile(view.get(), kFileSize);
      flush_err = (flushed != FALSE) ? ERROR_SUCCESS : ::GetLastError();
    }
    EXPECT_NE(::UnmapViewOfFile(view.release()), FALSE);
    mapping.reset();

    ASSERT_TRUE(initial_ok) << "Mapped page fault returned unexpected bytes";
    ASSERT_NE(flushed, FALSE) << core::FormatWin32Error(flush_err);
    EXPECT_EQ(::WaitForSingleObject(harness.break_event.get(), 0),
              kWaitTimeout);

    harness.CloseHandle();

    auto read_back =
        core::CreateWin32File(file_path, GENERIC_READ, core::kShareAll,
                              OPEN_EXISTING, FILE_FLAG_NO_BUFFERING);
    ASSERT_WIN32_OK(read_back);
    auto free_pages = [](void *ptr) noexcept {
      if (ptr != nullptr) {
        ::VirtualFree(ptr, 0, MEM_RELEASE);
      }
    };
    std::unique_ptr<void, decltype(free_pages)> disk_buf(
        ::VirtualAlloc(nullptr, kFileSize, MEM_COMMIT | MEM_RESERVE,
                       PAGE_READWRITE),
        free_pages);
    ASSERT_NE(disk_buf, nullptr) << core::FormatWin32Error(::GetLastError());
    DWORD bytes_read = 0;
    ASSERT_NE(::ReadFile(read_back.value->get(), disk_buf.get(), kFileSize,
                         &bytes_read, nullptr),
              FALSE)
        << core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(bytes_read, kFileSize);
    EXPECT_TRUE(helpers::AllBytesEqual(
        std::string_view(static_cast<const char *>(disk_buf.get()), kFileSize),
        tc.fill));
  }
}

namespace {

constexpr DWORD kOplockRwLevel =
    OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;
constexpr ACCESS_MASK kAttrReadSync = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
constexpr ACCESS_MASK kDataReadAttrSync =
    FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

core::NtResult<core::UniqueHandle> OpenAsyncNtFile(const std::wstring &nt_path,
                                                   ACCESS_MASK access,
                                                   ULONG share,
                                                   ULONG extra_options = 0u) {
  return core::NtCreateFilePath(nt_path, access, FILE_ATTRIBUTE_NORMAL, share,
                                nt::kFileOpen,
                                nt::kFileNonDirectoryFile | extra_options);
}

void ExpectExclusiveOplocksOnHandle(OplockHarness &probe, bool expect_modern,
                                    bool expect_legacy) {
  constexpr DWORD kNotGranted = static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED);
  for (DWORD level : {kOplockRwLevel, kOplockRwh}) {
    SCOPED_TRACE(::testing::Message() << "modern=0x" << std::hex << level);
    if (expect_modern) {
      ASSERT_TRUE(probe.RequestModern(level));
      probe.ov_guard.CancelAndDrain();
    } else {
      EXPECT_TRUE(probe.ExpectRequestRejected(nt::kFsctlRequestOplock,
                                              kNotGranted, level));
    }
  }
  constexpr DWORD kLegacyCodes[] = {
      nt::kFsctlRequestOplockLevel1,
      nt::kFsctlRequestBatchOplock,
      nt::kFsctlRequestFilterOplock,
  };
  for (DWORD code : kLegacyCodes) {
    SCOPED_TRACE(::testing::Message() << "legacy=0x" << std::hex << code);
    if (expect_legacy) {
      ASSERT_TRUE(probe.RequestLegacy(code));
      probe.ov_guard.CancelAndDrain();
    } else {
      EXPECT_TRUE(probe.ExpectRequestRejected(code, kNotGranted));
    }
  }
}

void ExpectProbeExclusiveOplocks(const std::wstring &nt_path,
                                 ACCESS_MASK probe_access, ULONG probe_share,
                                 bool expect_modern, bool expect_legacy) {
  OplockHarness probe;
  ASSERT_TRUE(probe.Init());
  auto opened = OpenAsyncNtFile(nt_path, probe_access, probe_share);
  ASSERT_NT_STATUS(opened.status, STATUS_SUCCESS);
  ASSERT_TRUE(opened.value.has_value());
  probe.handle = std::move(*opened.value);
  ASSERT_NO_FATAL_FAILURE(
      ExpectExclusiveOplocksOnHandle(probe, expect_modern, expect_legacy));
}

void VerifyAtomicClaimBesideAttrOnlyPeer(const std::wstring &nt_path) {
  constexpr DWORD kNotGranted = static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED);
  auto h1 = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll);
  ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);

  // Use a fresh FILE_OPEN_REQUIRING_OPLOCK handle per level so each request
  // exercises the initial claim against the atomic reservation.
  for (DWORD level : {kOplockRwh, kOplockRwLevel}) {
    SCOPED_TRACE(::testing::Message()
                 << "atomic_claim=0x" << std::hex << level);
    OplockHarness h2;
    ASSERT_TRUE(h2.Init());
    auto opened = OpenAsyncNtFile(nt_path, GENERIC_READ, core::kShareAll,
                                  nt::kFileOpenRequiringOplock);
    ASSERT_NT_STATUS(opened.status, STATUS_SUCCESS);
    h2.handle = std::move(*opened.value);
    ASSERT_TRUE(h2.RequestModern(level));
    h2.CloseHandle();
  }
  for (DWORD code :
       {nt::kFsctlRequestOplockLevel1, nt::kFsctlRequestBatchOplock,
        nt::kFsctlRequestFilterOplock}) {
    SCOPED_TRACE(::testing::Message()
                 << "atomic_legacy=0x" << std::hex << code);
    OplockHarness h2;
    ASSERT_TRUE(h2.Init());
    auto opened = OpenAsyncNtFile(nt_path, GENERIC_READ, core::kShareAll,
                                  nt::kFileOpenRequiringOplock);
    ASSERT_NT_STATUS(opened.status, STATUS_SUCCESS);
    h2.handle = std::move(*opened.value);
    EXPECT_TRUE(h2.ExpectRequestRejected(code, kNotGranted));
    h2.CloseHandle();
  }
  // An attribute-only atomic open beside an attribute-only peer can also claim
  // RWH.
  {
    OplockHarness h2;
    ASSERT_TRUE(h2.Init());
    auto opened = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll,
                                  nt::kFileOpenRequiringOplock);
    ASSERT_NT_STATUS(opened.status, STATUS_SUCCESS);
    h2.handle = std::move(*opened.value);
    ASSERT_TRUE(h2.RequestModern(kOplockRwh));
    h2.CloseHandle();
  }
}

// Opens a peer handle on `holder`'s bounded worker so a filesystem that
// wrongly parks the create cannot deadlock the thread owning `holder`.
// On timeout, `holder`'s destructor closes its handle before joining.
void OpenPeerAsyncNtFileBounded(OplockHarness &holder,
                                const std::wstring &nt_path, ACCESS_MASK access,
                                ULONG share, DWORD timeout_ms,
                                core::UniqueHandle *out) {
  NTSTATUS st = STATUS_UNSUCCESSFUL;
  bool valid = false;
  ASSERT_TRUE(holder.RunNtCreateWorker(nt_path, access, share, nt::kFileOpen,
                                       nt::kFileNonDirectoryFile, timeout_ms,
                                       &st, &valid, out));
  ASSERT_NT_STATUS(st, STATUS_SUCCESS);
  ASSERT_TRUE(valid);
}

void VerifyAttrOnlyPeerInteractions(const std::wstring &nt_path,
                                    DWORD timeout_ms) {
  constexpr DWORD kNotGranted = static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED);

  // A lone attribute-only handle can claim both modern and legacy oplocks.
  ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
      nt_path, kAttrReadSync, core::kShareAll, /*expect_modern=*/true,
      /*expect_legacy=*/true));

  // Two attribute-only handles: modern RW/RWH allowed, legacy denied.
  {
    auto h1 = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, kAttrReadSync, core::kShareAll, /*expect_modern=*/true,
        /*expect_legacy=*/false));
  }

  ASSERT_NO_FATAL_FAILURE(VerifyAtomicClaimBesideAttrOnlyPeer(nt_path));

  // An unclaimed atomic oplock on an attribute-only peer still blocks RW/RWH.
  {
    OplockHarness h1;
    ASSERT_TRUE(h1.Init());
    auto h1_open = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll,
                                   nt::kFileOpenRequiringOplock);
    ASSERT_NT_STATUS(h1_open.status, STATUS_SUCCESS);
    h1.handle = std::move(*h1_open.value);

    OplockHarness probe;
    ASSERT_TRUE(probe.Init());
    ASSERT_NO_FATAL_FAILURE(OpenPeerAsyncNtFileBounded(
        h1, nt_path, GENERIC_READ, /*share=*/0u, timeout_ms, &probe.handle));
    ASSERT_NO_FATAL_FAILURE(ExpectExclusiveOplocksOnHandle(
        probe, /*expect_modern=*/false, /*expect_legacy=*/false));
  }

  // An RWH held by an attribute-only handle denies RWH/RW/RH to a second one.
  {
    OplockHarness h1;
    ASSERT_TRUE(h1.Init());
    auto h1_open = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll);
    ASSERT_NT_STATUS(h1_open.status, STATUS_SUCCESS);
    h1.handle = std::move(*h1_open.value);
    ASSERT_TRUE(h1.RequestModern(kOplockRwh));

    OplockHarness h2;
    ASSERT_TRUE(h2.Init());
    ASSERT_NO_FATAL_FAILURE(OpenPeerAsyncNtFileBounded(
        h1, nt_path, kAttrReadSync, core::kShareAll, timeout_ms, &h2.handle));
    for (DWORD level : {kOplockRwh, kOplockRwLevel, kOplockRh}) {
      EXPECT_TRUE(h2.ExpectRequestRejected(nt::kFsctlRequestOplock, kNotGranted,
                                           level));
    }
    EXPECT_EQ(::WaitForSingleObject(h1.break_event.get(), 0), kWaitTimeout);
  }

  // Upgrading RH -> RWH succeeds while a peer holds only attribute access.
  {
    auto h1 = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    OplockHarness h2;
    ASSERT_TRUE(h2.Init());
    auto h2_open = OpenAsyncNtFile(nt_path, GENERIC_READ, core::kShareAll);
    ASSERT_NT_STATUS(h2_open.status, STATUS_SUCCESS);
    h2.handle = std::move(*h2_open.value);
    ASSERT_TRUE(h2.RequestModern(kOplockRh));
    ASSERT_TRUE(h2.RequestModernUpgrade(kOplockRwh));
    EXPECT_EQ(::WaitForSingleObject(h2.ack_event.get(), 0), kWaitTimeout);
    h2.CloseHandle();
  }

  // Two attribute-only peers still allow a single GENERIC_READ handle to claim
  // RW/RWH while denying legacy exclusive oplocks.
  {
    auto h1 = OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    auto h2 = OpenAsyncNtFile(
        nt_path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
        core::kShareAll);
    ASSERT_NT_STATUS(h2.status, STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, GENERIC_READ, /*probe_share=*/0u, /*expect_modern=*/true,
        /*expect_legacy=*/false));
  }

  // Two GENERIC_READ peers block RW/RWH even for an attribute-only requester.
  // With only one GENERIC_READ (or READ_CONTROL) peer, NTFS on builds 19045 and
  // 26300 omits the attribute-only requester from OpenCount and grants RW/RWH
  // (even across processes and with an exclusive byte-range lock on h1);
  // dokan3.sys intentionally counts the requester itself, tested in
  // driver_test.
  {
    auto h1 = OpenAsyncNtFile(nt_path, GENERIC_READ, core::kShareAll);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    auto h2 = OpenAsyncNtFile(nt_path, GENERIC_READ, core::kShareAll);
    ASSERT_NT_STATUS(h2.status, STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, kAttrReadSync, core::kShareAll, /*expect_modern=*/false,
        /*expect_legacy=*/false));
  }
}

enum class ImageOplockKind {
  kAtomicReq,
  kR,
  kRh,
  kRw,
  kRwh,
  kLevel1,
  kBatch,
  kFilter,
};

const char *ImageOplockKindName(ImageOplockKind kind) noexcept {
  switch (kind) {
    case ImageOplockKind::kAtomicReq:
      return "REQ";
    case ImageOplockKind::kR:
      return "R";
    case ImageOplockKind::kRh:
      return "RH";
    case ImageOplockKind::kRw:
      return "RW";
    case ImageOplockKind::kRwh:
      return "RWH";
    case ImageOplockKind::kLevel1:
      return "L1";
    case ImageOplockKind::kBatch:
      return "BAT";
    case ImageOplockKind::kFilter:
      return "FLT";
  }
  return "UNKNOWN";
}

void AcquireImageOplock(const std::wstring &nt_path, ACCESS_MASK access,
                        ULONG share, ImageOplockKind kind, OplockHarness *out) {
  ASSERT_TRUE(out->Init());
  const ULONG extra =
      (kind == ImageOplockKind::kAtomicReq) ? nt::kFileOpenRequiringOplock : 0u;
  auto opened = OpenAsyncNtFile(nt_path, access, share, extra);
  ASSERT_NT_STATUS(opened.status, STATUS_SUCCESS);
  ASSERT_TRUE(opened.value.has_value());
  out->handle = std::move(*opened.value);

  switch (kind) {
    case ImageOplockKind::kAtomicReq:
      return;
    case ImageOplockKind::kR:
      ASSERT_TRUE(out->RequestModern(OPLOCK_LEVEL_CACHE_READ));
      return;
    case ImageOplockKind::kRh:
      ASSERT_TRUE(out->RequestModern(kOplockRh));
      return;
    case ImageOplockKind::kRw:
      ASSERT_TRUE(out->RequestModern(kOplockRwLevel));
      return;
    case ImageOplockKind::kRwh:
      ASSERT_TRUE(out->RequestModern(kOplockRwh));
      return;
    case ImageOplockKind::kLevel1:
      ASSERT_TRUE(out->RequestLegacy(nt::kFsctlRequestOplockLevel1));
      return;
    case ImageOplockKind::kBatch:
      ASSERT_TRUE(out->RequestLegacy(nt::kFsctlRequestBatchOplock));
      return;
    case ImageOplockKind::kFilter:
      ASSERT_TRUE(out->RequestLegacy(nt::kFsctlRequestFilterOplock));
      return;
  }
}

void VerifyImageOplockBreak(OplockHarness &h, ImageOplockKind kind,
                            DWORD timeout_ms) {
  switch (kind) {
    case ImageOplockKind::kAtomicReq:
      return;
    case ImageOplockKind::kR:
      ASSERT_TRUE(h.WaitModernBreak(timeout_ms, OPLOCK_LEVEL_CACHE_READ, 0u,
                                    /*expect_ack_required=*/false));
      return;
    case ImageOplockKind::kRh:
      ASSERT_TRUE(h.WaitModernBreak(timeout_ms, kOplockRh, 0u,
                                    /*expect_ack_required=*/true));
      return;
    case ImageOplockKind::kRw:
      ASSERT_TRUE(h.WaitModernBreak(timeout_ms, kOplockRwLevel, 0u,
                                    /*expect_ack_required=*/true));
      return;
    case ImageOplockKind::kRwh:
      ASSERT_TRUE(h.WaitModernBreak(timeout_ms, kOplockRwh, 0u,
                                    /*expect_ack_required=*/true));
      return;
    case ImageOplockKind::kLevel1:
    case ImageOplockKind::kBatch:
    case ImageOplockKind::kFilter:
      ASSERT_TRUE(h.WaitBreak(timeout_ms));
      return;
  }
}

void RunImageOverwriteMatrixRow(const std::wstring &nt_path,
                                ACCESS_MASK h1_access, ImageOplockKind kind,
                                bool skips_shared_write_h, DWORD timeout_ms) {
  SCOPED_TRACE(::testing::Message() << "h1=0x" << std::hex << h1_access
                                    << " kind=" << ImageOplockKindName(kind));
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  constexpr ACCESS_MASK kWriteSync = FILE_WRITE_DATA | SYNCHRONIZE;
  const bool is_handle_or_atomic =
      (kind == ImageOplockKind::kAtomicReq || kind == ImageOplockKind::kRh);
  const bool req_cannot_break = kind == ImageOplockKind::kRwh ||
                                kind == ImageOplockKind::kBatch ||
                                kind == ImageOplockKind::kFilter ||
                                (is_handle_or_atomic && !skips_shared_write_h);
  const bool plain_blocks = (kind != ImageOplockKind::kR) &&
                            !(is_handle_or_atomic && skips_shared_write_h);

  // FILE_OVERWRITE_IF | FILE_OPEN_REQUIRING_OPLOCK never breaks h1.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, h1_access, core::kShareAll, kind, &h1));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    bool valid = false;
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, kWriteSync, core::kShareAll, nt::kFileOverwriteIf,
        kSyncFile | nt::kFileOpenRequiringOplock, timeout_ms, &st, &valid));
    EXPECT_FALSE(valid);
    EXPECT_NT_STATUS(st, req_cannot_break ? nt::kStatusCannotBreakOplock
                                          : STATUS_SHARING_VIOLATION);
    if (kind != ImageOplockKind::kAtomicReq) {
      EXPECT_EQ(::WaitForSingleObject(h1.break_event.get(), 0), kWaitTimeout);
    }
  }

  // FILE_OVERWRITE_IF | FILE_COMPLETE_IF_OPLOCKED breaks first, then fails
  // immediately with STATUS_SHARING_VIOLATION.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, h1_access, core::kShareAll, kind, &h1));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    bool valid = false;
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, kWriteSync, core::kShareAll, nt::kFileOverwriteIf,
        kSyncFile | nt::kFileCompleteIfOplocked, timeout_ms, &st, &valid));
    EXPECT_FALSE(valid);
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
    ASSERT_NO_FATAL_FAILURE(VerifyImageOplockBreak(h1, kind, timeout_ms));
  }

  // Plain FILE_OVERWRITE_IF breaks first, then parks on active handle/write
  // oplocks until h1 closes before returning STATUS_SHARING_VIOLATION.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, h1_access, core::kShareAll, kind, &h1));
    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, kWriteSync, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile));
    ASSERT_NO_FATAL_FAILURE(VerifyImageOplockBreak(h1, kind, timeout_ms));
    if (plain_blocks) {
      ASSERT_TRUE(h1.WaitWorkerStarted(timeout_ms));
      const DWORD probe_ms = (kind == ImageOplockKind::kAtomicReq) ? 150u : 80u;
      EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), probe_ms),
                kWaitTimeout);
      h1.CloseHandle();
    }
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    bool valid = false;
    ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st, &valid));
    EXPECT_FALSE(valid);
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
  }
}

void VerifyImageOverwriteDispositionsAndWakeups(const std::wstring &nt_path,
                                                bool skips_shared_write_h,
                                                DWORD timeout_ms) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  constexpr ACCESS_MASK kWriteSync = FILE_WRITE_DATA | SYNCHRONIZE;
  const struct {
    const char *label;
    ACCESS_MASK access;
    ULONG disp;
  } kDisps[] = {
      {"FILE_OVERWRITE", kWriteSync, nt::kFileOverwrite},
      {"FILE_SUPERSEDE", DELETE | kWriteSync, nt::kFileSupersede},
  };
  for (const auto &tc : kDisps) {
    SCOPED_TRACE(tc.label);
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, kAttrReadSync, core::kShareAll,
                           ImageOplockKind::kAtomicReq, &h1));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, tc.access, core::kShareAll, tc.disp,
        kSyncFile | nt::kFileOpenRequiringOplock, timeout_ms, &st));
    EXPECT_NT_STATUS(st, nt::kStatusCannotBreakOplock);

    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, tc.access, core::kShareAll,
                                       tc.disp, kSyncFile));
    ASSERT_TRUE(h1.WaitWorkerStarted(timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), 150u), kWaitTimeout);
    h1.CloseHandle();
    ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);

    OplockHarness h_data;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, kDataReadAttrSync, core::kShareAll,
                           ImageOplockKind::kAtomicReq, &h_data));
    ASSERT_TRUE(h_data.RunNtCreateWorker(
        nt_path, tc.access, core::kShareAll, tc.disp,
        kSyncFile | nt::kFileOpenRequiringOplock, timeout_ms, &st));
    EXPECT_NT_STATUS(st, skips_shared_write_h ? STATUS_SHARING_VIOLATION
                                              : nt::kStatusCannotBreakOplock);
  }

  // Without FILE_SHARE_WRITE, h1(0x100081, REQ) conflicts on every OS build.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, kDataReadAttrSync, FILE_SHARE_READ,
                           ImageOplockKind::kAtomicReq, &h1));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, kWriteSync, core::kShareAll, nt::kFileOverwriteIf,
        kSyncFile | nt::kFileOpenRequiringOplock, timeout_ms, &st));
    EXPECT_NT_STATUS(st, nt::kStatusCannotBreakOplock);
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, kWriteSync, core::kShareAll, nt::kFileOverwriteIf,
        kSyncFile | nt::kFileCompleteIfOplocked, timeout_ms, &st));
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, kWriteSync, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile));
    ASSERT_TRUE(h1.WaitWorkerStarted(timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), 150u), kWaitTimeout);
    h1.CloseHandle();
    ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
  }

  // Without FILE_SHARE_READ on the overwrite itself, h1(0x100081, kShareAll,
  // REQ) conflicts with the incoming open on every OS build.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, kDataReadAttrSync, core::kShareAll,
                           ImageOplockKind::kAtomicReq, &h1));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, kWriteSync, /*share=*/0u, nt::kFileOverwriteIf,
        kSyncFile | nt::kFileOpenRequiringOplock, timeout_ms, &st));
    EXPECT_NT_STATUS(st, nt::kStatusCannotBreakOplock);
    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, kWriteSync, /*share=*/0u,
                                       nt::kFileOverwriteIf, kSyncFile));
    ASSERT_TRUE(h1.WaitWorkerStarted(timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), 150u), kWaitTimeout);
    h1.CloseHandle();
    ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
  }

  // Acknowledging RH -> None wakes a blocked plain overwrite while h1 stays
  // open.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(AcquireImageOplock(
        nt_path, kAttrReadSync, core::kShareAll, ImageOplockKind::kRh, &h1));
    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, kWriteSync, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile));
    ASSERT_TRUE(h1.WaitModernBreak(timeout_ms, kOplockRh, 0u,
                                   /*expect_ack_required=*/true));
    EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), 80u), kWaitTimeout);
    ASSERT_TRUE(h1.SendModernImmediateAck(0u, timeout_ms));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
  }

  // Claiming R on an atomic reservation releases the handle-level wait and
  // wakes a blocked plain overwrite with STATUS_SHARING_VIOLATION.
  {
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(
        AcquireImageOplock(nt_path, kAttrReadSync, core::kShareAll,
                           ImageOplockKind::kAtomicReq, &h1));
    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, kWriteSync, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile));
    ASSERT_TRUE(h1.WaitWorkerStarted(timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), 150u), kWaitTimeout);
    ASSERT_TRUE(h1.RequestModern(OPLOCK_LEVEL_CACHE_READ));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
    EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
  }
}

}  // namespace

// Spec: NTFS FSCTL_REQUEST_OPLOCK open-count parity -- peer handles holding
// only FILE_READ_ATTRIBUTES, FILE_WRITE_ATTRIBUTES, and/or SYNCHRONIZE do not
// block modern RW/RWH grants, while every other access bit blocks RW/RWH and
// legacy Level 1, Batch, and Filter oplocks still count all open handles.
TEST_F(LocksOplocksTest, AttributeOnlyOpenAllowsModernExclusiveOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_attr_only.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "attr_only_oplock_data"));
  const std::wstring nt_path = TestNtPath(L"oplock_attr_only.dat");

  constexpr ACCESS_MASK kAttrOnlyMasks[] = {
      FILE_READ_ATTRIBUTES,
      FILE_WRITE_ATTRIBUTES,
      SYNCHRONIZE,
      FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
      FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
      FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
  };
  for (ACCESS_MASK mask : kAttrOnlyMasks) {
    SCOPED_TRACE(::testing::Message() << "attr_only=0x" << std::hex << mask);
    auto h1 = OpenAsyncNtFile(nt_path, mask, /*share=*/0u);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, GENERIC_READ, /*probe_share=*/0u, /*expect_modern=*/true,
        /*expect_legacy=*/false));
    h1.value->reset();
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, GENERIC_READ, /*probe_share=*/0u, /*expect_modern=*/true,
        /*expect_legacy=*/true));
  }

  // Backup-intent and no-recall create options keep an attribute-only open
  // excluded from modern RW/RWH open counting.
  {
    auto h1 =
        OpenAsyncNtFile(nt_path, kAttrReadSync, core::kShareAll,
                        nt::kFileOpenForBackupIntent | nt::kFileOpenNoRecall);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, GENERIC_READ, /*probe_share=*/0u, /*expect_modern=*/true,
        /*expect_legacy=*/false));
  }

  constexpr ACCESS_MASK kBlockingMasks[] = {
      FILE_READ_DATA,
      FILE_WRITE_DATA,
      FILE_APPEND_DATA,
      FILE_READ_EA,
      FILE_WRITE_EA,
      FILE_EXECUTE,
      FILE_DELETE_CHILD,
      DELETE,
      READ_CONTROL,
      WRITE_DAC,
      WRITE_OWNER,
      MAXIMUM_ALLOWED,
      FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
  };
  for (ACCESS_MASK mask : kBlockingMasks) {
    SCOPED_TRACE(::testing::Message() << "blocking=0x" << std::hex << mask);
    auto h1 = OpenAsyncNtFile(nt_path, mask, core::kShareAll);
    ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
        nt_path, GENERIC_READ, core::kShareAll, /*expect_modern=*/false,
        /*expect_legacy=*/false));
  }

  if (Os().has_security_privilege) {
    auto sec_token = core::CreateTokenWithPrivilege(SE_SECURITY_NAME);
    ASSERT_WIN32_OK(sec_token);
    // Also combine with kAttrReadSync so stripping ACCESS_SYSTEM_SECURITY from
    // DesiredAccess leaves a non-zero attribute-only mask and is still caught.
    constexpr ACCESS_MASK kSecurityMasks[] = {
        ACCESS_SYSTEM_SECURITY,
        kAttrReadSync | ACCESS_SYSTEM_SECURITY,
    };
    for (ACCESS_MASK mask : kSecurityMasks) {
      SCOPED_TRACE(::testing::Message()
                   << "blocking_sec=0x" << std::hex << mask);
      core::UniqueHandle h1;
      {
        core::ScopedImpersonation imp(sec_token.value->get());
        ASSERT_TRUE(imp.active()) << core::FormatWin32Error(imp.error());
        auto opened = OpenAsyncNtFile(nt_path, mask, core::kShareAll);
        ASSERT_NT_STATUS(opened.status, STATUS_SUCCESS);
        h1 = std::move(*opened.value);
      }
      ASSERT_NO_FATAL_FAILURE(ExpectProbeExclusiveOplocks(
          nt_path, GENERIC_READ, core::kShareAll, /*expect_modern=*/false,
          /*expect_legacy=*/false));
    }
  }

  ASSERT_NO_FATAL_FAILURE(VerifyAttrOnlyPeerInteractions(
      nt_path, Config().timing.async_timeout_ms));
}

// Spec: NTFS IRP_MJ_CREATE ordering for destructive creates on an active
// SEC_IMAGE mapping. FILE_OPEN_REQUIRING_OPLOCK checks the image section ahead
// of non-batch/filter oplocks (so R, RW, and Level 1 fail with
// STATUS_SHARING_VIOLATION without breaking, while handle/atomic oplocks invoke
// FsRtlOplockBreakH); plain and FILE_COMPLETE_IF_OPLOCKED overwrites check
// oplocks first, then reject or park on handle oplocks on the image section.
TEST_F(LocksOplocksTest, ImageMappedOverwriteOplockOrdering) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring img_path = TestPath(L"oplock_sec_image.exe");
  const std::wstring nt_path = TestNtPath(L"oplock_sec_image.exe");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  ASSERT_WIN32_OK(CopyCurrentExecutableTo(img_path));

  LARGE_INTEGER orig_size{};
  core::UniqueHandle img_map;
  core::UniqueViewOfFile img_view;
  {
    auto h_img = core::CreateWin32File(img_path, GENERIC_READ | GENERIC_EXECUTE,
                                       core::kShareAll, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_img);
    ASSERT_NE(::GetFileSizeEx(h_img.value->get(), &orig_size), FALSE)
        << core::FormatWin32Error(::GetLastError());
    ASSERT_GT(orig_size.QuadPart, 0);
    img_map.reset(::CreateFileMappingW(
        h_img.value->get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
    ASSERT_TRUE(img_map.valid()) << core::FormatWin32Error(::GetLastError());
    img_view.reset(::MapViewOfFile(img_map.get(), FILE_MAP_READ, 0, 0, 0));
    ASSERT_TRUE(img_view.valid()) << core::FormatWin32Error(::GetLastError());
  }

  constexpr ImageOplockKind kKinds[] = {
      ImageOplockKind::kAtomicReq, ImageOplockKind::kR,
      ImageOplockKind::kRh,        ImageOplockKind::kRw,
      ImageOplockKind::kRwh,       ImageOplockKind::kLevel1,
      ImageOplockKind::kBatch,     ImageOplockKind::kFilter,
  };
  // Starting with Windows Server 2022 (build 20348), sharing-violation handle
  // oplock breaks skip REQ/RH handles whose FileObject shares write access.
  const bool data_skips_h = Os().build >= core::kBuildServer2022;
  for (ImageOplockKind kind : kKinds) {
    ASSERT_NO_FATAL_FAILURE(
        RunImageOverwriteMatrixRow(nt_path, kAttrReadSync, kind,
                                   /*skips_shared_write_h=*/false, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(RunImageOverwriteMatrixRow(
        nt_path, kDataReadAttrSync, kind, data_skips_h, timeout_ms));
  }

  ASSERT_NO_FATAL_FAILURE(VerifyImageOverwriteDispositionsAndWakeups(
      nt_path, data_skips_h, timeout_ms));

  img_view.reset();
  img_map.reset();

  auto check =
      core::CreateWin32File(img_path, FILE_READ_ATTRIBUTES, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(check);
  LARGE_INTEGER final_size{};
  ASSERT_NE(::GetFileSizeEx(check.value->get(), &final_size), FALSE)
      << core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(final_size.QuadPart, orig_size.QuadPart);
}

// Spec: WDK FsRtlOplockBreakH2 / NTFS -- on Windows Server 2022 (build 20348,
// NTDDI_WIN10_FE) and later, FsRtlOplockBreakH2 with
// OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION lets a sharing-violation handle
// oplock break skip an RH handle whose FileObject already shares the requested
// access (here h1 shares write while h2 denies it). Older builds break h1's RH
// oplock and fail FILE_OPEN_REQUIRING_OPLOCK with STATUS_CANNOT_BREAK_OPLOCK.
TEST_F(LocksOplocksTest, SharingViolationSkipsCompatibleHandleOplock) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);

  const std::wstring path = TestPath(L"oplock_share_compat_rh.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "share_compat_rh"));
  const std::wstring nt_path = TestNtPath(L"oplock_share_compat_rh.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  constexpr ACCESS_MASK kWriteSync = FILE_WRITE_DATA | SYNCHRONIZE;
  const bool skips_compat = Os().build >= core::kBuildServer2022;

  for (ACCESS_MASK h1_access : {kDataReadAttrSync, kAttrReadSync}) {
    SCOPED_TRACE(::testing::Message() << "h1=0x" << std::hex << h1_access);
    const bool expect_skip = skips_compat && (h1_access == kDataReadAttrSync);
    OplockHarness h1;
    ASSERT_NO_FATAL_FAILURE(AcquireImageOplock(
        nt_path, h1_access, core::kShareAll, ImageOplockKind::kRh, &h1));
    core::UniqueHandle h2;
    ASSERT_NO_FATAL_FAILURE(OpenPeerAsyncNtFileBounded(
        h1, nt_path, kDataReadAttrSync, FILE_SHARE_READ, timeout_ms, &h2));

    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ASSERT_TRUE(h1.RunNtCreateWorker(
        nt_path, kWriteSync, core::kShareAll, nt::kFileOverwriteIf,
        kSyncFile | nt::kFileOpenRequiringOplock, timeout_ms, &st));
    EXPECT_NT_STATUS(st, expect_skip ? STATUS_SHARING_VIOLATION
                                     : nt::kStatusCannotBreakOplock);
    EXPECT_EQ(::WaitForSingleObject(h1.break_event.get(), 0), kWaitTimeout);

    ASSERT_TRUE(h1.StartNtCreateWorker(nt_path, kWriteSync, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile));
    if (expect_skip) {
      ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
      EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
      EXPECT_EQ(::WaitForSingleObject(h1.break_event.get(), 0), kWaitTimeout);
    } else {
      ASSERT_TRUE(h1.WaitModernBreak(timeout_ms, kOplockRh,
                                     OPLOCK_LEVEL_CACHE_READ,
                                     /*expect_ack_required=*/true));
      EXPECT_EQ(::WaitForSingleObject(h1.WorkerDoneEvent(), 80u), kWaitTimeout);
      h1.CloseHandle();
      ASSERT_TRUE(h1.WaitNtCreateWorker(timeout_ms, &st));
      EXPECT_NT_STATUS(st, STATUS_SHARING_VIOLATION);
    }
  }
}

void ForceLink_LocksOplocks() {}

}  // namespace fstest
