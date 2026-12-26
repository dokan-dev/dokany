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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {

// Deterministic callback stall primitive.
// Callback threads call Enter(), notifying entered_cv_ waiters and blocking
// until ReleaseAll(), DisarmAndReleaseAll(), or safety_timeout_ms elapses.
// Hooks should capture CallbackGate by std::shared_ptr so refcounting governs
// gate lifetime across concurrent callbacks.
class CallbackGate {
 public:
  explicit CallbackGate(DWORD safety_timeout_ms = 30000);
  ~CallbackGate();

  CallbackGate(const CallbackGate &) = delete;
  CallbackGate &operator=(const CallbackGate &) = delete;

  static std::shared_ptr<CallbackGate> Create(DWORD safety_timeout_ms = 30000);

  bool valid() const noexcept;

  // Blocks the calling thread while armed and unreleased. Returns true if
  // released explicitly (or already disarmed), false if safety_timeout_ms hit.
  bool Enter();

  // Waits until EnteredCount() >= min_count or timeout_ms elapses.
  bool WaitForEntries(int min_count, DWORD timeout_ms) const;

  // Waits until ActiveCount() == 0 or timeout_ms elapses.
  bool WaitForDrain(DWORD timeout_ms) const;

  // Releases all currently blocked and subsequent callers until Reset().
  void ReleaseAll() noexcept;

  // Permanently disarms the gate and releases all waiters (used on teardown).
  void DisarmAndReleaseAll() noexcept;

  // Re-arms a drained gate for the next iteration. Returns false if waiters
  // are still active or if the gate was permanently disarmed.
  bool Reset() noexcept;

  int EnteredCount() const noexcept;
  int ActiveCount() const noexcept;
  int SafetyTimeoutCount() const noexcept;

 private:
  mutable SRWLOCK lock_ = SRWLOCK_INIT;
  mutable CONDITION_VARIABLE entered_cv_ = CONDITION_VARIABLE_INIT;
  mutable CONDITION_VARIABLE drained_cv_ = CONDITION_VARIABLE_INIT;
  fstest::core::UniqueHandle release_event_;
  DWORD safety_timeout_ms_ = 30000;
  int entered_count_ = 0;
  int active_count_ = 0;
  int safety_timeout_count_ = 0;
  bool released_ = false;
  bool disarmed_ = false;
};

// RAII guard that unconditionally releases a CallbackGate on scope exit.
// Declare after any AsyncRequestGuard / ScopedWorker so scope unwind releases
// parked callbacks before cancelling or joining callers waiting on them.
struct GateReleaseGuard {
  std::shared_ptr<CallbackGate> gate;

  explicit GateReleaseGuard(std::shared_ptr<CallbackGate> target_gate) noexcept
      : gate(std::move(target_gate)) {}
  ~GateReleaseGuard() {
    if (gate != nullptr) {
      gate->ReleaseAll();
    }
  }

  GateReleaseGuard(const GateReleaseGuard &) = delete;
  GateReleaseGuard &operator=(const GateReleaseGuard &) = delete;
};

// Cyclic abortable barrier built on SRWLOCK + CONDITION_VARIABLE so the binary
// avoids MSVC <barrier>'s api-ms-win-core-synch-l1-2-0.dll import dependency.
class SyncBarrier {
 public:
  explicit SyncBarrier(int parties) noexcept : parties_(parties) {}
  SyncBarrier(const SyncBarrier &) = delete;
  SyncBarrier &operator=(const SyncBarrier &) = delete;
  SyncBarrier(SyncBarrier &&) = delete;
  SyncBarrier &operator=(SyncBarrier &&) = delete;

  bool ArriveAndWait() noexcept;
  void Abort() noexcept;

 private:
  SRWLOCK lock_ = SRWLOCK_INIT;
  CONDITION_VARIABLE cv_ = CONDITION_VARIABLE_INIT;
  int parties_ = 0;
  int waiting_ = 0;
  uint64_t generation_ = 0;
  bool aborted_ = false;
};

// RAII guard that aborts a SyncBarrier on scope exit so early ASSERT returns
// unblock waiting workers before ScopedWorker destructors join them.
struct BarrierAbortGuard {
  std::shared_ptr<SyncBarrier> barrier;

  explicit BarrierAbortGuard(
      std::shared_ptr<SyncBarrier> target_barrier) noexcept
      : barrier(std::move(target_barrier)) {}
  ~BarrierAbortGuard() {
    if (barrier != nullptr) {
      barrier->Abort();
    }
  }

  BarrierAbortGuard(const BarrierAbortGuard &) = delete;
  BarrierAbortGuard &operator=(const BarrierAbortGuard &) = delete;
};

// RAII guard that sets a shared atomic stop flag on scope exit. Declare after
// ScopedWorker instances so early ASSERT returns stop worker loops before join.
struct StopFlagGuard {
  std::shared_ptr<std::atomic<bool>> stop;

  explicit StopFlagGuard(std::shared_ptr<std::atomic<bool>> flag) noexcept
      : stop(std::move(flag)) {}
  ~StopFlagGuard() {
    if (stop != nullptr) {
      stop->store(true, std::memory_order_release);
    }
  }

  StopFlagGuard(const StopFlagGuard &) = delete;
  StopFlagGuard &operator=(const StopFlagGuard &) = delete;
};

// Thread-safe bounded string collector backed by SRWLOCK with RAII locking so
// multi-threaded stress workers can record errors or samples without throwing
// while leaving the lock held.
class BoundedErrorLog {
 public:
  explicit BoundedErrorLog(size_t max_entries = 12u) noexcept
      : max_entries_(max_entries) {}

  BoundedErrorLog(const BoundedErrorLog &) = delete;
  BoundedErrorLog &operator=(const BoundedErrorLog &) = delete;

  void Add(std::string_view msg) {
    LockGuard guard(&lock_);
    if (entries_.size() < max_entries_) {
      entries_.emplace_back(msg);
    }
  }

  std::vector<std::string> Take() {
    LockGuard guard(&lock_);
    std::vector<std::string> out = std::move(entries_);
    entries_.clear();
    return out;
  }

  std::vector<std::string> Snapshot() const {
    LockGuard guard(&lock_);
    return entries_;
  }

 private:
  struct LockGuard {
    SRWLOCK *lock;
    explicit LockGuard(SRWLOCK *target) noexcept : lock(target) {
      ::AcquireSRWLockExclusive(lock);
    }
    ~LockGuard() { ::ReleaseSRWLockExclusive(lock); }
    LockGuard(const LockGuard &) = delete;
    LockGuard &operator=(const LockGuard &) = delete;
  };

  size_t max_entries_ = 12u;
  mutable SRWLOCK lock_ = SRWLOCK_INIT;
  std::vector<std::string> entries_;
};

// Scales a wait timeout by 3x (clamped below INFINITE) for CallbackGate safety
// timers so a gate does not auto-release on the exact same deadline the test
// uses to verify cancellation or unmount unblocking.
inline DWORD ClampGateSafetyTimeoutMs(DWORD timeout_ms) noexcept {
  const uint64_t tripled = static_cast<uint64_t>(timeout_ms) * 3u;
  return (tripled >= static_cast<uint64_t>(INFINITE))
             ? (INFINITE - 1u)
             : static_cast<DWORD>(tripled);
}

// Waits for `delay_ms` using a private waitable event rather than Sleep().
void WaitBoundedMs(DWORD delay_ms) noexcept;

// Bounded-join Win32 worker thread wrapper for suites.
// Owns the callable via std::shared_ptr so if a timed-out teardown abandons a
// wedged kernel thread, the callable closure remains allocated instead of
// causing use-after-free. Store mutable outputs inside std::shared_ptr state
// captured by value whenever a worker may outlive a timeout.
class ScopedWorker {
 public:
  explicit ScopedWorker(DWORD teardown_timeout_ms = 15000) noexcept;
  ~ScopedWorker();

  ScopedWorker(const ScopedWorker &) = delete;
  ScopedWorker &operator=(const ScopedWorker &) = delete;
  ScopedWorker(ScopedWorker &&other) noexcept;
  ScopedWorker &operator=(ScopedWorker &&other) noexcept;

  bool Start(std::function<void()> fn);
  bool Join(DWORD timeout_ms) noexcept;
  bool CancelSyncIo() noexcept;

  bool joinable() const noexcept { return handle_.valid(); }
  HANDLE native_handle() const noexcept { return handle_.get(); }
  DWORD last_error() const noexcept { return last_error_; }

 private:
  static DWORD WINAPI ThreadProc(LPVOID param) noexcept;
  void Teardown() noexcept;

  fstest::core::UniqueHandle handle_;
  std::shared_ptr<std::function<void()>> task_;
  DWORD teardown_timeout_ms_ = 15000;
  DWORD last_error_ = ERROR_SUCCESS;
};

}  // namespace dokan_driver_test
