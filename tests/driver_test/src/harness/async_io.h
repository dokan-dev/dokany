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

#pragma once

#include "harness/dokan_headers.h"
#include "harness/gate.h"
#include "fstest/core/handle.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>

namespace dokan_driver_test {

// Page-aligned VirtualAlloc buffer suitable for FILE_FLAG_NO_BUFFERING I/O,
// FSCTL output buffers, and ReadDirectoryChangesW notification buffers.
struct VirtualBuffer {
  void *ptr = nullptr;
  DWORD size = 0;

  explicit VirtualBuffer(DWORD bytes) noexcept;
  ~VirtualBuffer();

  VirtualBuffer(const VirtualBuffer &) = delete;
  VirtualBuffer &operator=(const VirtualBuffer &) = delete;
};

// Heap-owned overlapped I/O request state (manual-reset event, OVERLAPPED, and
// page-aligned VirtualBuffer). Pair with AsyncRequestGuard so a timed-out
// cancellation intentionally abandons the allocation instead of risking UAF on
// late kernel completion.
struct AsyncRequest {
  fstest::core::UniqueHandle event;
  OVERLAPPED ov{};
  VirtualBuffer buf;
  bool pending = false;

  explicit AsyncRequest(DWORD bytes, uint64_t offset = 0);

  bool valid() const noexcept { return event.valid() && buf.ptr != nullptr; }
  uint8_t *bytes() noexcept { return static_cast<uint8_t *>(buf.ptr); }
  const uint8_t *bytes() const noexcept {
    return static_cast<const uint8_t *>(buf.ptr);
  }
  DWORD size() const noexcept { return buf.size; }

  void Reset(uint64_t offset = 0) noexcept;
};

// RAII guard that cancels and drains a pending overlapped AsyncRequest on scope
// exit, abandoning the AsyncRequest allocation if kernel cancellation does not
// complete within the drain window.
struct AsyncRequestGuard {
  HANDLE handle = INVALID_HANDLE_VALUE;
  std::unique_ptr<AsyncRequest> req;

  ~AsyncRequestGuard() { CancelAndDrain(); }

  void CancelAndDrain() noexcept;
};

// Waits for a pending overlapped AsyncRequest to complete and reports the
// resulting Win32 error (and optional transferred byte count).
::testing::AssertionResult WaitOverlappedError(HANDLE handle, AsyncRequest *req,
                                               DWORD timeout_ms, DWORD *err_out,
                                               DWORD *bytes_out = nullptr);

// Issues an overlapped FSCTL_REQUEST_OPLOCK request for `level` on `handle` and
// arms `guard` to own and drain the pending request on unwind. When `err_out`
// is non-null, writes ERROR_IO_PENDING on success, ERROR_SUCCESS on unexpected
// synchronous completion, or the failing Win32 error code.
::testing::AssertionResult StartPendingOplockRequest(HANDLE handle, DWORD level,
                                                     AsyncRequestGuard *guard,
                                                     DWORD *err_out = nullptr);

// Issues an overlapped exclusive immediate LockFileEx (or UnlockFileEx when
// `lock` is false) on `handle` and waits up to `timeout_ms` for completion.
::testing::AssertionResult RunByteRangeLockOverlappedSync(
    HANDLE handle, bool lock, DWORD offset, DWORD length, DWORD timeout_ms);

// Operation class used to scope the DokanCheckCCB unmount-race error codes in
// IsExpectedUnmountIoError (when Vcb->Condition transitions to
// VcbDismountInProgress between DokanDispatchMajorFunction's IsUnmountPending
// check and DokanCheckCCB): DokanDispatchRead returns
// STATUS_INVALID_DEVICE_REQUEST (ERROR_INVALID_FUNCTION), while write
// (including FlushViewOfFile paging writes), lock/unlock, directory, volume,
// and security dispatchers return STATUS_INVALID_PARAMETER
// (ERROR_INVALID_PARAMETER).
enum class UnmountRaceOp {
  kRead,
  kWriteLockOrQuery,
};

// Returns true iff `unmount_started` is true (acquire load) and `err` is a
// Win32 error code expected when an in-flight operation of class `op` is
// aborted by a concurrent volume unmount. Gating on `unmount_started` keeps
// pre-unmount failures observable.
bool IsExpectedUnmountIoError(
    DWORD err, UnmountRaceOp op,
    const std::atomic<bool> &unmount_started) noexcept;

// Completes a just-issued overlapped operation during an unmount-race test.
// Returns true on success, or false on failure (recording only errors not
// matched by IsExpectedUnmountIoError, plus wait timeouts, into `errors`).
bool FinishOverlappedForUnmountRace(HANDLE handle, BOOL started_ok,
                                    AsyncRequest *req, DWORD timeout_ms,
                                    UnmountRaceOp op,
                                    const std::atomic<bool> &unmount_started,
                                    const char *label, BoundedErrorLog *errors);

// Calls UnlockFileEx on `handle` during an unmount-race test. NtUnlockFile has
// no Event parameter in the NT ABI and completes synchronously in the kernel
// (even on FILE_FLAG_OVERLAPPED handles) without signaling OVERLAPPED.hEvent
// or returning ERROR_IO_PENDING, so callers must invoke this on a worker thread
// when an unlock may block until the reply or unmount completes the IRP.
// Returns true on success; records unexpected errors (or any failure before
// `unmount_started` becomes true) in `errors`.
bool UnlockFileRangeForUnmountRace(HANDLE handle, DWORD offset, DWORD length,
                                   const std::atomic<bool> &unmount_started,
                                   BoundedErrorLog *errors);

}  // namespace dokan_driver_test
