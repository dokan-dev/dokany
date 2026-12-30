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

#include "harness/dokan_loader.h"
#include "fstest/core/status.h"

#include <winioctl.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace dokan_driver_test {
namespace {

constexpr DWORD kCancelDrainTimeoutMs = 5000;

void RecordErrorIfPresent(BoundedErrorLog *errors, std::string_view msg) {
  if (errors != nullptr) {
    errors->Add(msg);
  }
}

}  // namespace

VirtualBuffer::VirtualBuffer(DWORD bytes) noexcept : size(bytes) {
  ptr =
      ::VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

VirtualBuffer::~VirtualBuffer() {
  if (ptr != nullptr) {
    ::VirtualFree(ptr, 0, MEM_RELEASE);
  }
}

AsyncRequest::AsyncRequest(DWORD bytes, uint64_t offset)
    : event(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                           /*bInitialState=*/FALSE, nullptr)),
      buf(bytes) {
  ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
  ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
  ov.hEvent = event.get();
}

void AsyncRequest::Reset(uint64_t offset) noexcept {
  ::ResetEvent(event.get());
  ov = OVERLAPPED{};
  ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
  ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
  ov.hEvent = event.get();
  pending = false;
}

void AsyncRequestGuard::CancelAndDrain() noexcept {
  if (req == nullptr || !req->pending || handle == nullptr ||
      handle == INVALID_HANDLE_VALUE) {
    return;
  }
  req->pending = false;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL cancel_ok = ::CancelIoEx(handle, &req->ov);
  const DWORD cancel_err = ::GetLastError();
  if (cancel_ok == FALSE && cancel_err != ERROR_NOT_FOUND) {
    std::fprintf(stderr, "[async_io] CancelIoEx failed: error %lu.\n",
                 cancel_err);
    if (IsRunningGtestCase()) {
      try {
        ADD_FAILURE() << "[async_io] CancelIoEx failed during CancelAndDrain: "
                      << fstest::core::FormatWin32Error(cancel_err);
      } catch (...) {
      }
    }
  }
  if (!req->event.valid() ||
      ::WaitForSingleObject(req->event.get(), kCancelDrainTimeoutMs) !=
          WAIT_OBJECT_0) {
    MarkHarnessLeaked();
    RecordFatalTeardownFailure();
    std::fprintf(stderr,
                 "[async_io] Overlapped request failed to drain within %lu ms; "
                 "abandoning AsyncRequest state.\n",
                 kCancelDrainTimeoutMs);
    if (IsRunningGtestCase()) {
      try {
        ADD_FAILURE() << "[async_io] Overlapped request failed to drain within "
                      << kCancelDrainTimeoutMs
                      << " ms; abandoning AsyncRequest state.";
      } catch (...) {
      }
    }
    static_cast<void>(req.release());
    return;
  }
  const NTSTATUS final_status = static_cast<NTSTATUS>(req->ov.Internal);
  if (final_status == STATUS_PENDING) {
    MarkHarnessLeaked();
    RecordFatalTeardownFailure();
    std::fprintf(stderr,
                 "[async_io] Overlapped event signaled while ov.Internal is "
                 "still STATUS_PENDING; abandoning AsyncRequest state.\n");
    if (IsRunningGtestCase()) {
      try {
        ADD_FAILURE() << "[async_io] Overlapped event signaled while "
                         "ov.Internal remained STATUS_PENDING.";
      } catch (...) {
      }
    }
    static_cast<void>(req.release());
  }
}

::testing::AssertionResult WaitOverlappedError(HANDLE handle, AsyncRequest *req,
                                               DWORD timeout_ms, DWORD *err_out,
                                               DWORD *bytes_out) {
  if (req == nullptr || err_out == nullptr || !req->event.valid()) {
    return ::testing::AssertionFailure()
           << "WaitOverlappedError called with invalid AsyncRequest or output";
  }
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

::testing::AssertionResult StartPendingOplockRequest(HANDLE handle, DWORD level,
                                                     AsyncRequestGuard *guard,
                                                     DWORD *err_out) {
  if (err_out != nullptr) {
    *err_out = ERROR_SUCCESS;
  }
  if (guard == nullptr) {
    if (err_out != nullptr) {
      *err_out = ERROR_INVALID_PARAMETER;
    }
    return ::testing::AssertionFailure()
           << "StartPendingOplockRequest called with null AsyncRequestGuard";
  }
  guard->CancelAndDrain();
  auto req = std::make_unique<AsyncRequest>(
      static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)));
  if (!req->valid()) {
    if (err_out != nullptr) {
      *err_out = ERROR_OUTOFMEMORY;
    }
    return ::testing::AssertionFailure() << "Failed to allocate AsyncRequest";
  }
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = level;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  DWORD returned = 0;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok =
      ::DeviceIoControl(handle, FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf),
                        req->buf.ptr, req->size(), &returned, &req->ov);
  if (ok != FALSE) {
    return ::testing::AssertionFailure()
           << "FSCTL_REQUEST_OPLOCK completed synchronously";
  }
  const DWORD err = ::GetLastError();
  if (err_out != nullptr) {
    *err_out = err;
  }
  if (err != ERROR_IO_PENDING) {
    return ::testing::AssertionFailure() << "FSCTL_REQUEST_OPLOCK failed: "
                                         << fstest::core::FormatWin32Error(err);
  }
  req->pending = true;
  guard->handle = handle;
  guard->req = std::move(req);
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult RunByteRangeLockOverlappedSync(
    HANDLE handle, bool lock, DWORD offset, DWORD length, DWORD timeout_ms) {
  AsyncRequestGuard guard;
  guard.handle = handle;
  guard.req = std::make_unique<AsyncRequest>(64, offset);
  if (!guard.req->valid()) {
    return ::testing::AssertionFailure() << "Failed to allocate AsyncRequest";
  }
  ::SetLastError(ERROR_SUCCESS);
  BOOL ok = FALSE;
  if (lock) {
    ok = ::LockFileEx(handle,
                      LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                      /*dwReserved=*/0, length,
                      /*nNumberOfBytesToLockHigh=*/0, &guard.req->ov);
  } else {
    ok = ::UnlockFileEx(handle, /*dwReserved=*/0, length,
                        /*nNumberOfBytesToUnlockHigh=*/0, &guard.req->ov);
  }
  if (ok != FALSE) {
    return ::testing::AssertionSuccess();
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_IO_PENDING) {
    return ::testing::AssertionFailure()
           << (lock ? "LockFileEx" : "UnlockFileEx")
           << " failed: " << fstest::core::FormatWin32Error(err);
  }
  guard.req->pending = true;
  DWORD wait_err = ERROR_SUCCESS;
  DWORD bytes = 0;
  auto res = WaitOverlappedError(handle, guard.req.get(), timeout_ms, &wait_err,
                                 &bytes);
  if (!res) {
    return res;
  }
  if (wait_err != ERROR_SUCCESS) {
    return ::testing::AssertionFailure()
           << (lock ? "LockFileEx" : "UnlockFileEx")
           << " overlapped completion failed: "
           << fstest::core::FormatWin32Error(wait_err);
  }
  return ::testing::AssertionSuccess();
}

bool IsExpectedUnmountIoError(
    DWORD err, UnmountRaceOp op,
    const std::atomic<bool> &unmount_started) noexcept {
  if (!unmount_started.load(std::memory_order_acquire)) {
    return false;
  }
  switch (err) {
    case ERROR_INVALID_FUNCTION:
      return op == UnmountRaceOp::kRead;
    case ERROR_INVALID_PARAMETER:
      return op == UnmountRaceOp::kWriteLockOrQuery;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_ACCESS_DENIED:
    case ERROR_INVALID_HANDLE:
    case ERROR_NOT_READY:
    case ERROR_GEN_FAILURE:
    case ERROR_BAD_NETPATH:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_UNEXP_NET_ERR:
    case ERROR_NETNAME_DELETED:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_OPERATION_ABORTED:
    case ERROR_IO_DEVICE:
    case ERROR_DEVICE_REMOVED:
      return true;
    default:
      return false;
  }
}

bool FinishOverlappedForUnmountRace(HANDLE handle, BOOL started_ok,
                                    AsyncRequest *req, DWORD timeout_ms,
                                    UnmountRaceOp op,
                                    const std::atomic<bool> &unmount_started,
                                    const char *label,
                                    BoundedErrorLog *errors) {
  const DWORD start_err = (started_ok == FALSE) ? ::GetLastError() : 0u;
  const char *safe_label = (label != nullptr) ? label : "overlapped";
  if (req == nullptr) {
    RecordErrorIfPresent(errors,
                         std::string(safe_label) + " called with null request");
    return false;
  }
  if (started_ok != FALSE) {
    return true;
  }
  if (start_err != ERROR_IO_PENDING) {
    if (!IsExpectedUnmountIoError(start_err, op, unmount_started)) {
      RecordErrorIfPresent(errors,
                           std::string(safe_label) + " start failed: " +
                               fstest::core::FormatWin32Error(start_err));
    }
    return false;
  }
  req->pending = true;
  DWORD done_err = ERROR_SUCCESS;
  const auto res = WaitOverlappedError(handle, req, timeout_ms, &done_err);
  if (!res) {
    RecordErrorIfPresent(
        errors, std::string(safe_label) + " wait failed: " + res.message());
    return false;
  }
  if (done_err != ERROR_SUCCESS) {
    if (!IsExpectedUnmountIoError(done_err, op, unmount_started)) {
      RecordErrorIfPresent(errors,
                           std::string(safe_label) + " completion failed: " +
                               fstest::core::FormatWin32Error(done_err));
    }
    return false;
  }
  return true;
}

bool UnlockFileRangeForUnmountRace(HANDLE handle, DWORD offset, DWORD length,
                                   const std::atomic<bool> &unmount_started,
                                   BoundedErrorLog *errors) {
  OVERLAPPED ov{};
  ov.Offset = offset;
  ::SetLastError(ERROR_SUCCESS);
  if (::UnlockFileEx(handle, 0, length, 0, &ov) != FALSE) {
    return true;
  }
  const DWORD err = ::GetLastError();
  if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                unmount_started)) {
    RecordErrorIfPresent(
        errors, "UnlockFileEx failed: " + fstest::core::FormatWin32Error(err));
  }
  return false;
}

}  // namespace dokan_driver_test
