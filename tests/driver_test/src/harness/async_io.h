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
#include "fstest/core/handle.h"

#include <gtest/gtest.h>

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
// arms `guard` to own and drain the pending request on unwind.
::testing::AssertionResult StartPendingOplockRequest(HANDLE handle, DWORD level,
                                                     AsyncRequestGuard *guard);

// Issues an overlapped exclusive immediate LockFileEx (or UnlockFileEx when
// `lock` is false) on `handle` and waits up to `timeout_ms` for completion.
::testing::AssertionResult RunByteRangeLockOverlappedSync(
    HANDLE handle, bool lock, DWORD offset, DWORD length, DWORD timeout_ms);

}  // namespace dokan_driver_test
