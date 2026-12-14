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

#include "harness/gate.h"

#include "harness/dokan_loader.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <utility>

namespace dokan_driver_test {

CallbackGate::CallbackGate(DWORD safety_timeout_ms)
    : release_event_(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr)),
      safety_timeout_ms_(safety_timeout_ms) {}

CallbackGate::~CallbackGate() {
  DisarmAndReleaseAll();
  WaitForDrain(safety_timeout_ms_);
}

std::shared_ptr<CallbackGate> CallbackGate::Create(DWORD safety_timeout_ms) {
  return std::make_shared<CallbackGate>(safety_timeout_ms);
}

bool CallbackGate::valid() const noexcept { return release_event_.valid(); }

bool CallbackGate::Enter() {
  ::AcquireSRWLockExclusive(&lock_);
  if (disarmed_ || released_) {
    ++entered_count_;
    ::WakeAllConditionVariable(&entered_cv_);
    ::ReleaseSRWLockExclusive(&lock_);
    return true;
  }
  ++entered_count_;
  ++active_count_;
  ::WakeAllConditionVariable(&entered_cv_);
  ::ReleaseSRWLockExclusive(&lock_);

  const DWORD wait_rc =
      ::WaitForSingleObject(release_event_.get(), safety_timeout_ms_);

  ::AcquireSRWLockExclusive(&lock_);
  --active_count_;
  if (wait_rc != WAIT_OBJECT_0) {
    ++safety_timeout_count_;
  }
  const bool drained = (active_count_ == 0);
  if (drained) {
    ::WakeAllConditionVariable(&drained_cv_);
  }
  ::ReleaseSRWLockExclusive(&lock_);
  return wait_rc == WAIT_OBJECT_0;
}

bool CallbackGate::WaitForEntries(int min_count, DWORD timeout_ms) const {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  ::AcquireSRWLockExclusive(&lock_);
  while (entered_count_ < min_count && !disarmed_) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      ::ReleaseSRWLockExclusive(&lock_);
      return false;
    }
    const DWORD remaining = static_cast<DWORD>(deadline - now);
    if (::SleepConditionVariableSRW(&entered_cv_, &lock_, remaining, 0) ==
        FALSE) {
      const bool met = entered_count_ >= min_count;
      ::ReleaseSRWLockExclusive(&lock_);
      return met;
    }
  }
  const bool met = entered_count_ >= min_count;
  ::ReleaseSRWLockExclusive(&lock_);
  return met;
}

bool CallbackGate::WaitForDrain(DWORD timeout_ms) const {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  ::AcquireSRWLockExclusive(&lock_);
  while (active_count_ > 0) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      ::ReleaseSRWLockExclusive(&lock_);
      return false;
    }
    const DWORD remaining = static_cast<DWORD>(deadline - now);
    if (::SleepConditionVariableSRW(&drained_cv_, &lock_, remaining, 0) ==
        FALSE) {
      const bool drained = (active_count_ == 0);
      ::ReleaseSRWLockExclusive(&lock_);
      return drained;
    }
  }
  ::ReleaseSRWLockExclusive(&lock_);
  return true;
}

void CallbackGate::ReleaseAll() noexcept {
  ::AcquireSRWLockExclusive(&lock_);
  released_ = true;
  if (release_event_.valid()) {
    ::SetEvent(release_event_.get());
  }
  ::ReleaseSRWLockExclusive(&lock_);
}

void CallbackGate::DisarmAndReleaseAll() noexcept {
  ::AcquireSRWLockExclusive(&lock_);
  disarmed_ = true;
  released_ = true;
  if (release_event_.valid()) {
    ::SetEvent(release_event_.get());
  }
  ::WakeAllConditionVariable(&entered_cv_);
  ::ReleaseSRWLockExclusive(&lock_);
}

bool CallbackGate::Reset() noexcept {
  ::AcquireSRWLockExclusive(&lock_);
  if (disarmed_ || active_count_ != 0) {
    ::ReleaseSRWLockExclusive(&lock_);
    return false;
  }
  entered_count_ = 0;
  safety_timeout_count_ = 0;
  released_ = false;
  if (release_event_.valid()) {
    ::ResetEvent(release_event_.get());
  }
  ::ReleaseSRWLockExclusive(&lock_);
  return true;
}

int CallbackGate::EnteredCount() const noexcept {
  ::AcquireSRWLockShared(&lock_);
  const int count = entered_count_;
  ::ReleaseSRWLockShared(&lock_);
  return count;
}

int CallbackGate::ActiveCount() const noexcept {
  ::AcquireSRWLockShared(&lock_);
  const int count = active_count_;
  ::ReleaseSRWLockShared(&lock_);
  return count;
}

int CallbackGate::SafetyTimeoutCount() const noexcept {
  ::AcquireSRWLockShared(&lock_);
  const int count = safety_timeout_count_;
  ::ReleaseSRWLockShared(&lock_);
  return count;
}

bool SyncBarrier::ArriveAndWait() noexcept {
  ::AcquireSRWLockExclusive(&lock_);
  if (aborted_ || parties_ <= 0) {
    ::ReleaseSRWLockExclusive(&lock_);
    return false;
  }
  const uint64_t gen = generation_;
  if (++waiting_ == parties_) {
    waiting_ = 0;
    ++generation_;
    ::WakeAllConditionVariable(&cv_);
  } else {
    while (generation_ == gen && !aborted_) {
      ::SleepConditionVariableSRW(&cv_, &lock_, INFINITE, 0);
    }
  }
  const bool ok = !aborted_;
  ::ReleaseSRWLockExclusive(&lock_);
  return ok;
}

void SyncBarrier::Abort() noexcept {
  ::AcquireSRWLockExclusive(&lock_);
  aborted_ = true;
  ::WakeAllConditionVariable(&cv_);
  ::ReleaseSRWLockExclusive(&lock_);
}

void WaitBoundedMs(DWORD delay_ms) noexcept {
  fstest::core::UniqueHandle ev(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  if (ev.valid()) {
    ::WaitForSingleObject(ev.get(), delay_ms);
  }
}

ScopedWorker::ScopedWorker(DWORD teardown_timeout_ms) noexcept
    : teardown_timeout_ms_(teardown_timeout_ms) {}

ScopedWorker::~ScopedWorker() { Teardown(); }

ScopedWorker::ScopedWorker(ScopedWorker &&other) noexcept
    : handle_(std::move(other.handle_)),
      task_(std::move(other.task_)),
      teardown_timeout_ms_(other.teardown_timeout_ms_),
      last_error_(other.last_error_) {
  other.last_error_ = ERROR_SUCCESS;
}

ScopedWorker &ScopedWorker::operator=(ScopedWorker &&other) noexcept {
  if (this != &other) {
    Teardown();
    handle_ = std::move(other.handle_);
    task_ = std::move(other.task_);
    teardown_timeout_ms_ = other.teardown_timeout_ms_;
    last_error_ = other.last_error_;
    other.last_error_ = ERROR_SUCCESS;
  }
  return *this;
}

bool ScopedWorker::Start(std::function<void()> fn) {
  if (handle_.valid()) {
    last_error_ = ERROR_BUSY;
    return false;
  }
  auto task = std::make_shared<std::function<void()>>(std::move(fn));
  // Pass a heap-allocated strong reference to ThreadProc so the task stays
  // alive even if Teardown() abandons a hung thread on wait timeout.
  auto *thread_ref = new std::shared_ptr<std::function<void()>>(task);
  ::SetLastError(ERROR_SUCCESS);
  HANDLE raw = ::CreateThread(nullptr, 0, &ScopedWorker::ThreadProc, thread_ref,
                              0, nullptr);
  if (raw == nullptr) {
    last_error_ = ::GetLastError();
    if (last_error_ == ERROR_SUCCESS) {
      last_error_ = ERROR_GEN_FAILURE;
    }
    delete thread_ref;
    return false;
  }
  handle_.reset(raw);
  task_ = std::move(task);
  last_error_ = ERROR_SUCCESS;
  return true;
}

bool ScopedWorker::Join(DWORD timeout_ms) noexcept {
  if (!handle_.valid()) {
    task_.reset();
    last_error_ = ERROR_SUCCESS;
    return true;
  }
  ::SetLastError(ERROR_SUCCESS);
  const DWORD wait_rc = ::WaitForSingleObject(handle_.get(), timeout_ms);
  if (wait_rc == WAIT_OBJECT_0) {
    handle_.reset();
    task_.reset();
    last_error_ = ERROR_SUCCESS;
    return true;
  }
  if (wait_rc == WAIT_TIMEOUT) {
    last_error_ = ERROR_TIMEOUT;
  } else {
    last_error_ = ::GetLastError();
    if (last_error_ == ERROR_SUCCESS) {
      last_error_ = ERROR_GEN_FAILURE;
    }
  }
  return false;
}

bool ScopedWorker::CancelSyncIo() noexcept {
  if (!handle_.valid()) {
    return false;
  }
  return ::CancelSynchronousIo(handle_.get()) != FALSE;
}

DWORD WINAPI ScopedWorker::ThreadProc(LPVOID param) noexcept {
  std::unique_ptr<std::shared_ptr<std::function<void()>>> owned(
      static_cast<std::shared_ptr<std::function<void()>> *>(param));
  if (owned != nullptr && *owned != nullptr && **owned) {
    (**owned)();
  }
  return 0;
}

void ScopedWorker::Teardown() noexcept {
  if (!handle_.valid()) {
    task_.reset();
    return;
  }
  CancelSyncIo();
  if (!Join(teardown_timeout_ms_)) {
    MarkHarnessLeaked();
    RecordFatalTeardownFailure();
    std::fprintf(stderr,
                 "[ScopedWorker] timed out after %lu ms during teardown "
                 "(error %lu); detaching worker handle without freeing its "
                 "closure.\n",
                 teardown_timeout_ms_, last_error_);
    if (IsRunningGtestCase()) {
      try {
        ADD_FAILURE() << "ScopedWorker timed out after " << teardown_timeout_ms_
                      << " ms during teardown (error " << last_error_
                      << "); detaching worker handle without freeing its "
                         "closure.";
      } catch (...) {
      }
    }
    handle_.reset();
    task_.reset();
  }
}

}  // namespace dokan_driver_test
