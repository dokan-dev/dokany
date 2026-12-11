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
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>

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
constexpr int kMinPullThreads = 2;
constexpr int kMaxPullThreads = 16;

// Matches dokan3.dll's pull-thread calculation (affinity popcount clamped to
// [2, 16]) so tests waiting on simultaneously parked callbacks never starve on
// low-vCPU hosts.
int ComputePullThreadCount() noexcept {
  DWORD_PTR proc_mask = 0;
  DWORD_PTR sys_mask = 0;
  if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc_mask, &sys_mask) ==
      FALSE) {
    return kMinPullThreads;
  }
  int bits = 0;
  while (proc_mask != 0) {
    bits += static_cast<int>(proc_mask & 1u);
    proc_mask >>= 1u;
  }
  return std::clamp(bits, kMinPullThreads, kMaxPullThreads);
}

// Cyclic barrier built on SRWLOCK + CONDITION_VARIABLE to avoid pulling
// MSVC <barrier>'s api-ms-win-core-synch-l1-2-0.dll import dependency.
class SyncBarrier {
 public:
  explicit SyncBarrier(int parties) noexcept : parties_(parties) {}
  SyncBarrier(const SyncBarrier &) = delete;
  SyncBarrier &operator=(const SyncBarrier &) = delete;
  SyncBarrier(SyncBarrier &&) = delete;
  SyncBarrier &operator=(SyncBarrier &&) = delete;

  bool ArriveAndWait() noexcept {
    ::AcquireSRWLockExclusive(&lock_);
    if (aborted_) {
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

  void Abort() noexcept {
    ::AcquireSRWLockExclusive(&lock_);
    aborted_ = true;
    ::WakeAllConditionVariable(&cv_);
    ::ReleaseSRWLockExclusive(&lock_);
  }

 private:
  SRWLOCK lock_ = SRWLOCK_INIT;
  CONDITION_VARIABLE cv_ = CONDITION_VARIABLE_INIT;
  int parties_ = 0;
  int waiting_ = 0;
  uint64_t generation_ = 0;
  bool aborted_ = false;
};

struct VirtualBuffer {
  void *ptr = nullptr;

  explicit VirtualBuffer(DWORD bytes) noexcept
      : ptr(::VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE,
                           PAGE_READWRITE)) {}
  ~VirtualBuffer() {
    if (ptr != nullptr) {
      ::VirtualFree(ptr, 0, MEM_RELEASE);
    }
  }
  VirtualBuffer(const VirtualBuffer &) = delete;
  VirtualBuffer &operator=(const VirtualBuffer &) = delete;
};

struct WatchState {
  fstest::core::UniqueHandle event;
  OVERLAPPED ov{};
  std::vector<uint8_t> buf;
  bool pending = false;

  WatchState()
      : event(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                             /*bInitialState=*/FALSE, nullptr)),
        buf(4096, 0) {
    ov.hEvent = event.get();
  }
};

struct WatchGuard {
  HANDLE dir_handle = INVALID_HANDLE_VALUE;
  std::unique_ptr<WatchState> state;

  ~WatchGuard() { CancelAndDrain(); }

  void CancelAndDrain() noexcept {
    if (state == nullptr || !state->pending ||
        dir_handle == INVALID_HANDLE_VALUE) {
      return;
    }
    state->pending = false;
    ::CancelIoEx(dir_handle, &state->ov);
    if (::WaitForSingleObject(state->event.get(), 5000) != WAIT_OBJECT_0) {
      std::fprintf(stderr,
                   "[teardown_test] ReadDirectoryChangesW failed to drain; "
                   "abandoning WatchState.\n");
      static_cast<void>(state.release());
    }
  }
};

bool WaitUntilMountAbsent(const std::wstring &mount_point, DWORD timeout_ms) {
  fstest::core::UniqueHandle wait_ev(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    std::string enum_err;
    if (!FindActiveMountPoint(mount_point, nullptr, &enum_err) &&
        enum_err.empty()) {
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      return false;
    }
    const DWORD step =
        static_cast<DWORD>(std::min<ULONGLONG>(25, deadline - now));
    if (wait_ev.valid()) {
      ::WaitForSingleObject(wait_ev.get(), step);
    } else {
      ::Sleep(step);
    }
  }
}

bool VerifyVolumeCrudRoundTrip(const ScopedMount &mount, const wchar_t *name,
                               const std::string &payload,
                               std::string *error_out) {
  error_out->clear();
  const std::wstring path = mount.Path(name);
  fstest::core::UniqueHandle w(::CreateFileW(path.c_str(), GENERIC_WRITE,
                                             kShareAll, nullptr, CREATE_ALWAYS,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!w.valid()) {
    *error_out = "CreateFileW(write) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  DWORD written = 0;
  if (::WriteFile(w.get(), payload.data(), static_cast<DWORD>(payload.size()),
                  &written, nullptr) == FALSE) {
    *error_out =
        "WriteFile failed: " + fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (written != payload.size()) {
    *error_out = "WriteFile short write: wrote " + std::to_string(written) +
                 " of " + std::to_string(payload.size());
    return false;
  }
  w.reset();

  fstest::core::UniqueHandle r(::CreateFileW(path.c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!r.valid()) {
    *error_out = "CreateFileW(read) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::string actual(payload.size(), '\0');
  DWORD read_bytes = 0;
  if (::ReadFile(r.get(), actual.data(), static_cast<DWORD>(actual.size()),
                 &read_bytes, nullptr) == FALSE) {
    *error_out =
        "ReadFile failed: " + fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (read_bytes != payload.size() || actual != payload) {
    *error_out = "ReadFile payload mismatch (read " +
                 std::to_string(read_bytes) + " of " +
                 std::to_string(payload.size()) + " bytes)";
    return false;
  }
  r.reset();

  if (::DeleteFileW(path.c_str()) == FALSE) {
    *error_out = "DeleteFileW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

int RunCrashMountHelper(const std::vector<std::wstring> &args) {
  std::wstring dll_path;
  std::wstring mount_point;
  std::wstring ready_name;
  std::wstring entered_name;
  if (!GetHelperArgValue(args, L"mount-point", &mount_point) ||
      !GetHelperArgValue(args, L"ready-event", &ready_name) ||
      !GetHelperArgValue(args, L"entered-event", &entered_name)) {
    return 10;
  }
  GetHelperArgValue(args, L"dokan-dll", &dll_path);

  constexpr DWORD kHelperTimeoutMs = 15000;
  constexpr DWORD kHelperParkMs = 60000;
  fstest::core::UniqueHandle ready(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, ready_name.c_str()));
  auto entered = std::make_shared<fstest::core::UniqueHandle>(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, entered_name.c_str()));
  if (!ready.valid() || !entered->valid()) {
    return 11;
  }

  DokanRuntime runtime;
  std::string error;
  if (!runtime.Initialize(dll_path, &error)) {
    std::fprintf(stderr, "[crash-mount] %s\n", error.c_str());
    return 12;
  }
  SetDokanApi(&runtime.api());

  auto fs = ControllableFs::Create(L"CrashMount");
  // Keep non-buffered read and write targets separate so they do not serialize
  // on the same FCB resource inside dokan3.sys.
  fs->SeedFile(L"\\blocked_read.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x42u));
  fs->SeedFile(L"\\blocked_write.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x43u));

  ScopedMount mount;
  MountConfig cfg;
  cfg.explicit_mount_point = mount_point;
  if (!mount.Mount(fs, cfg, &error)) {
    std::fprintf(stderr, "[crash-mount] mount failed: %s\n", error.c_str());
    SetDokanApi(nullptr);
    return 13;
  }
  if (!WaitForDispatchReady(fs, mount, kHelperTimeoutMs, &error)) {
    std::fprintf(stderr, "[crash-mount] %s\n", error.c_str());
    mount.Unmount(kHelperTimeoutMs, &error);
    SetDokanApi(nullptr);
    return 14;
  }

  auto gate = CallbackGate::Create(/*safety_timeout_ms=*/kHelperParkMs);
  if (!gate->valid()) {
    mount.Unmount(kHelperTimeoutMs, &error);
    SetDokanApi(nullptr);
    return 15;
  }
  fs->TrackGate(gate);

  auto read_seen = std::make_shared<std::atomic<bool>>(false);
  auto write_seen = std::make_shared<std::atomic<bool>>(false);
  auto distinct_seen = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kRead, [gate, read_seen, distinct_seen, entered](
                               const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\BLOCKED_READ.BIN") {
      if (!read_seen->exchange(true, std::memory_order_acq_rel) &&
          distinct_seen->fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
        ::SetEvent(entered->get());
      }
      gate->Enter();
    }
    return false;
  });
  fs->SetHook(FsOp::kWrite, [gate, write_seen, distinct_seen, entered](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\BLOCKED_WRITE.BIN") {
      if (!write_seen->exchange(true, std::memory_order_acq_rel) &&
          distinct_seen->fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
        ::SetEvent(entered->get());
      }
      gate->Enter();
    }
    return false;
  });
  ::SetEvent(ready.get());

  // Park until parent kills this process with TerminateProcess.
  fstest::core::UniqueHandle idle(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  if (idle.valid()) {
    ::WaitForSingleObject(idle.get(), kHelperParkMs);
  }
  gate->ReleaseAll();
  mount.Unmount(kHelperTimeoutMs, &error);
  SetDokanApi(nullptr);
  return 0;
}

const ScopedHelperRegistration kRegisterCrashMount(L"crash-mount",
                                                   &RunCrashMountHelper);

struct OpWorkerBundle {
  const char *name = "";
  std::shared_ptr<fstest::core::UniqueHandle> done;
  ScopedWorker worker;

  OpWorkerBundle(const char *label, DWORD timeout_ms)
      : name(label),
        done(std::make_shared<fstest::core::UniqueHandle>(
            ::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                           /*bInitialState=*/FALSE, nullptr))),
        worker(timeout_ms) {}
};

void RunSingleOpGatedUnmount(const char *label, FsOp op, DWORD timeout_ms) {
  SCOPED_TRACE(label);
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\file.bin", std::vector<uint8_t>(kBlockSize, 0x33u));
  fs->SeedFile(L"\\close_me.bin", {'c'});
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\item.txt", {'i'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto file_h = std::make_shared<fstest::core::UniqueHandle>();
  if (op == FsOp::kRead || op == FsOp::kWrite) {
    const std::wstring p = mount.Path(L"file.bin");
    file_h->reset(::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE,
                                kShareAll, nullptr, OPEN_EXISTING,
                                FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(file_h->valid());
  } else if (op == FsOp::kCleanup) {
    const std::wstring p = mount.Path(L"close_me.bin");
    file_h->reset(::CreateFileW(p.c_str(), GENERIC_READ, kShareAll, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(file_h->valid());
  }

  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(op, [gate, op](const OpContext &ctx, NTSTATUS *) {
    const bool match =
        (op == FsOp::kCreate && ctx.normalized_path == L"\\GATED_OPEN.BIN") ||
        ((op == FsOp::kRead || op == FsOp::kWrite) &&
         ctx.normalized_path == L"\\FILE.BIN") ||
        (op == FsOp::kCleanup && ctx.normalized_path == L"\\CLOSE_ME.BIN") ||
        (op == FsOp::kFindFiles && ctx.normalized_path == L"\\DIR");
    if (match) {
      gate->Enter();
    }
    return false;
  });

  const std::wstring mount_path = mount.mount_point();
  const std::wstring create_p = mount.Path(L"gated_open.bin");
  const std::wstring find_p = mount.Path(L"dir\\*");

  OpWorkerBundle bundle(label, timeout_ms);
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(bundle.done->valid());
  const auto done_ev = bundle.done;
  ASSERT_TRUE(bundle.worker.Start([op, create_p, find_p, file_h, done_ev] {
    if (op == FsOp::kCreate) {
      fstest::core::UniqueHandle h(
          ::CreateFileW(create_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    } else if (op == FsOp::kRead || op == FsOp::kWrite) {
      VirtualBuffer buf(kBlockSize);
      if (buf.ptr != nullptr) {
        DWORD xfer = 0;
        if (op == FsOp::kRead) {
          ::ReadFile(file_h->get(), buf.ptr, kBlockSize, &xfer, nullptr);
        } else {
          std::memset(buf.ptr, 0x44u, kBlockSize);
          ::WriteFile(file_h->get(), buf.ptr, kBlockSize, &xfer, nullptr);
        }
      }
    } else if (op == FsOp::kCleanup) {
      file_h->reset();
    } else if (op == FsOp::kFindFiles) {
      WIN32_FIND_DATAW fd{};
      HANDLE fh = ::FindFirstFileW(find_p.c_str(), &fd);
      if (fh != INVALID_HANDLE_VALUE) {
        ::FindClose(fh);
      }
    }
    ::SetEvent(done_ev->get());
  }));
  // Drop main thread's reference once Start succeeds so Cleanup runs on the
  // worker thread (and Read/Write handles remain alive if a worker detaches).
  file_h.reset();

  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_path.c_str()), FALSE);
  const DWORD wait_rc = ::WaitForSingleObject(bundle.done->get(), timeout_ms);

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(wait_rc, WAIT_OBJECT_0)
      << label << " caller stayed blocked after DokanRemoveMountPoint";
  EXPECT_TRUE(bundle.worker.Join(timeout_ms));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(TeardownAndMountSuite,
     UnmountUnblocksAllGatedOperationsAndReadDirectoryChanges) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  // Separate files for non-buffered read and write prevent Fcb->Resource
  // serialization when 5+ pull threads allow all callbacks to park at once.
  fs->SeedFile(L"\\read_file.bin", std::vector<uint8_t>(kBlockSize * 2, 0x1Au));
  fs->SeedFile(L"\\write_file.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x1Bu));
  fs->SeedFile(L"\\close_me.bin", {'z'});
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\child.txt", {'c'});
  fs->SeedDirectory(L"\\watch_dir");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring read_p = mount.Path(L"read_file.bin");
  const std::wstring write_p = mount.Path(L"write_file.bin");
  auto read_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(read_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
  auto write_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(write_p.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
  const std::wstring close_p = mount.Path(L"close_me.bin");
  auto close_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(close_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  const std::wstring watch_p = mount.Path(L"watch_dir");
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      watch_p.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(read_h->valid() && write_h->valid() && close_h->valid() &&
              watch_h.valid());

  WatchGuard watch_guard{watch_h.get(), std::make_unique<WatchState>()};
  ASSERT_TRUE(watch_guard.state->event.valid());
  ASSERT_NE(::ReadDirectoryChangesW(
                watch_h.get(), watch_guard.state->buf.data(),
                static_cast<DWORD>(watch_guard.state->buf.size()),
                /*bWatchSubtree=*/FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE,
                nullptr, &watch_guard.state->ov, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  watch_guard.state->pending = true;

  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto install = [&](FsOp op, std::wstring key) {
    fs->SetHook(op,
                [gate, key = std::move(key)](const OpContext &ctx, NTSTATUS *) {
                  if (ctx.normalized_path == key) {
                    gate->Enter();
                  }
                  return false;
                });
  };
  install(FsOp::kCreate, L"\\GATED_OPEN.BIN");
  install(FsOp::kRead, L"\\READ_FILE.BIN");
  install(FsOp::kWrite, L"\\WRITE_FILE.BIN");
  install(FsOp::kCleanup, L"\\CLOSE_ME.BIN");
  install(FsOp::kFindFiles, L"\\DIR");

  std::vector<std::unique_ptr<OpWorkerBundle>> workers;
  GateReleaseGuard gate_guard{gate};
  auto launch = [&](const char *label, std::function<void()> body) {
    auto b = std::make_unique<OpWorkerBundle>(label, timeout_ms);
    ASSERT_TRUE(b->done->valid());
    auto fn = std::make_shared<std::function<void()>>(std::move(body));
    const auto done_ev = b->done;
    ASSERT_TRUE(b->worker.Start([fn, done_ev] {
      (*fn)();
      ::SetEvent(done_ev->get());
    }));
    workers.push_back(std::move(b));
  };

  const std::wstring create_p = mount.Path(L"gated_open.bin");
  const std::wstring find_p = mount.Path(L"dir\\*");

  launch("Create", [create_p] {
    fstest::core::UniqueHandle h(
        ::CreateFileW(create_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  });
  launch("Read", [read_h] {
    VirtualBuffer buf(kBlockSize);
    DWORD xfer = 0;
    if (buf.ptr != nullptr) {
      ::ReadFile(read_h->get(), buf.ptr, kBlockSize, &xfer, nullptr);
    }
  });
  launch("Write", [write_h] {
    VirtualBuffer buf(kBlockSize);
    DWORD xfer = 0;
    if (buf.ptr != nullptr) {
      std::memset(buf.ptr, 0x2Bu, kBlockSize);
      ::WriteFile(write_h->get(), buf.ptr, kBlockSize, &xfer, nullptr);
    }
  });
  launch("Cleanup", [close_h] { close_h->reset(); });
  launch("FindFiles", [find_p] {
    WIN32_FIND_DATAW fd{};
    HANDLE fh = ::FindFirstFileW(find_p.c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
      ::FindClose(fh);
    }
  });
  // Drop main thread's ownership references after launch so Cleanup runs on
  // the worker and Read/Write handles stay valid if a worker detaches.
  read_h.reset();
  write_h.reset();
  close_h.reset();
  ASSERT_EQ(workers.size(), 5u);

  const int pull_threads = ComputePullThreadCount();
  const int expected_parked = std::min(5, pull_threads);
  ASSERT_TRUE(gate->WaitForEntries(expected_parked, timeout_ms))
      << "Expected " << expected_parked << " parked callbacks, observed "
      << gate->EnteredCount();

  const std::wstring mount_point = mount.mount_point();
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_point.c_str()), FALSE);

  // Verify every caller and ReadDirectoryChangesW unblock while callbacks are
  // still held inside the gate.
  std::vector<std::string> stuck;
  for (const auto &b : workers) {
    if (::WaitForSingleObject(b->done->get(), timeout_ms) != WAIT_OBJECT_0) {
      stuck.emplace_back(b->name);
    }
  }
  const DWORD watch_rc =
      ::WaitForSingleObject(watch_guard.state->event.get(), timeout_ms);
  if (watch_rc == WAIT_OBJECT_0) {
    watch_guard.state->pending = false;
  }

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  for (const auto &b : workers) {
    EXPECT_TRUE(b->worker.Join(timeout_ms)) << b->name;
  }
  watch_guard.CancelAndDrain();
  watch_h.reset();

  EXPECT_TRUE(stuck.empty())
      << "Callers remained blocked during unmount (count=" << stuck.size()
      << ", first=" << stuck.front() << ")";
  EXPECT_EQ(watch_rc, WAIT_OBJECT_0)
      << "ReadDirectoryChangesW did not complete during unmount";

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));

  // On hosts with fewer than 5 pull threads, also guarantee each individual
  // callback kind was parked inside user mode at RemoveMountPoint time.
  if (pull_threads < 5) {
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Create", FsOp::kCreate, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Read", FsOp::kRead, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Write", FsOp::kWrite, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Cleanup", FsOp::kCleanup, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("FindFiles", FsOp::kFindFiles, timeout_ms));
  }
}

void RunCrashMountCase(const char *label, bool use_junction) {
  SCOPED_TRACE(label);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  const bool reserved = use_junction
                            ? MountSlot::ReserveJunctionDir(&slot, &error)
                            : MountSlot::ReserveDriveLetter(&slot, &error);
  ASSERT_TRUE(reserved) << error;
  SlotAbandonGuard slot_guard(&slot);

  const std::wstring ready_name = MakeUniqueKernelObjectName(L"crash_ready");
  const std::wstring entered_name = MakeUniqueKernelObjectName(L"crash_enter");
  fstest::core::UniqueHandle ready(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     ready_name.c_str()));
  fstest::core::UniqueHandle entered(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     entered_name.c_str()));
  ASSERT_TRUE(ready.valid() && entered.valid());

  // Declared before child so early ASSERT unwinds terminate the helper
  // process before ~ScopedWorker waits for reader and writer to exit.
  ScopedWorker reader(timeout_ms);
  ScopedWorker writer(timeout_ms);
  ChildHelperProcess child;
  ASSERT_TRUE(child.Launch(
      L"crash-mount",
      {L"--dokan-dll=" + GetDokanApi().loaded_path,
       L"--mount-point=" + slot.mount_point(), L"--ready-event=" + ready_name,
       L"--entered-event=" + entered_name},
      &error))
      << error;
  ASSERT_EQ(::WaitForSingleObject(ready.get(), timeout_ms), WAIT_OBJECT_0)
      << "crash-mount helper did not signal ready";

  std::wstring mount_prefix = slot.mount_point();
  if (!mount_prefix.ends_with(L'\\')) {
    mount_prefix.push_back(L'\\');
  }

  struct IoState {
    std::wstring path;
    bool write = false;
    std::atomic<bool> succeeded{true};
    std::atomic<DWORD> err{ERROR_SUCCESS};
    fstest::core::UniqueHandle done;
  };
  auto make_state = [&](bool write) {
    auto s = std::make_shared<IoState>();
    s->path =
        mount_prefix + (write ? L"blocked_write.bin" : L"blocked_read.bin");
    s->write = write;
    s->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                 /*bInitialState=*/FALSE, nullptr));
    return s;
  };
  auto rd_st = make_state(/*write=*/false);
  auto wr_st = make_state(/*write=*/true);
  ASSERT_TRUE(rd_st->done.valid() && wr_st->done.valid());

  auto io_proc = [](std::shared_ptr<IoState> st) {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(::CreateFileW(
        st->path.c_str(), st->write ? GENERIC_WRITE : GENERIC_READ, kShareAll,
        nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
    if (!h.valid()) {
      st->succeeded.store(false, std::memory_order_release);
      st->err.store(::GetLastError(), std::memory_order_release);
      ::SetEvent(st->done.get());
      return;
    }
    VirtualBuffer buf(kBlockSize);
    DWORD xfer = 0;
    BOOL ok = FALSE;
    if (buf.ptr != nullptr) {
      if (st->write) {
        LARGE_INTEGER pos{};
        pos.QuadPart = kBlockSize;
        ::SetFilePointerEx(h.get(), pos, nullptr, FILE_BEGIN);
        std::memset(buf.ptr, 0x55u, kBlockSize);
        ok = ::WriteFile(h.get(), buf.ptr, kBlockSize, &xfer, nullptr);
      } else {
        ok = ::ReadFile(h.get(), buf.ptr, kBlockSize, &xfer, nullptr);
      }
    }
    st->succeeded.store(ok != FALSE, std::memory_order_release);
    st->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                  std::memory_order_release);
    ::SetEvent(st->done.get());
  };

  ASSERT_TRUE(reader.Start([rd_st, io_proc] { io_proc(rd_st); }));
  ASSERT_TRUE(writer.Start([wr_st, io_proc] { io_proc(wr_st); }));

  const HANDLE wait_handles[3] = {entered.get(), rd_st->done.get(),
                                  wr_st->done.get()};
  const DWORD enter_rc =
      ::WaitForMultipleObjects(3, wait_handles, /*bWaitAll=*/FALSE, timeout_ms);
  ASSERT_EQ(enter_rc, WAIT_OBJECT_0)
      << "Reader/writer did not both park inside crash-mount helper (rc="
      << enter_rc << ", read_err="
      << fstest::core::FormatWin32Error(
             rd_st->err.load(std::memory_order_acquire))
      << ", write_err="
      << fstest::core::FormatWin32Error(
             wr_st->err.load(std::memory_order_acquire))
      << ")";
  ASSERT_TRUE(child.Terminate(0xBADu, timeout_ms));

  EXPECT_EQ(::WaitForSingleObject(rd_st->done.get(), timeout_ms), WAIT_OBJECT_0)
      << "Reader remained blocked after TerminateProcess";
  EXPECT_EQ(::WaitForSingleObject(wr_st->done.get(), timeout_ms), WAIT_OBJECT_0)
      << "Writer remained blocked after TerminateProcess";
  ASSERT_TRUE(reader.Join(timeout_ms));
  ASSERT_TRUE(writer.Join(timeout_ms));
  EXPECT_FALSE(rd_st->succeeded.load(std::memory_order_acquire));
  EXPECT_FALSE(wr_st->succeeded.load(std::memory_order_acquire));

  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms))
      << "Mount remained registered after helper TerminateProcess";

  // Verify the exact same drive letter or junction path can be remounted.
  auto fresh_fs = ControllableFs::Create(L"Remounted");
  ScopedMount remount;
  MountConfig remount_cfg;
  remount_cfg.kind =
      use_junction ? MountKind::kJunction : MountKind::kDriveLetter;
  remount_cfg.explicit_mount_point = slot.mount_point();
  ASSERT_TRUE(remount.Mount(fresh_fs, remount_cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fresh_fs, remount, timeout_ms, &error))
      << error;
  EXPECT_TRUE(
      VerifyVolumeCrudRoundTrip(remount, L"remount_ok.txt", "alive", &error))
      << error;
  ASSERT_TRUE(remount.Unmount(timeout_ms, &error)) << error;
  slot_guard.Disarm();
}

TEST(TeardownAndMountSuite, ChildProcessCrashReleasesCallersAndAllowsRemount) {
  ASSERT_NO_FATAL_FAILURE(
      RunCrashMountCase("drive_letter", /*use_junction=*/false));
  ASSERT_NO_FATAL_FAILURE(RunCrashMountCase("junction", /*use_junction=*/true));
}

void RunParallelMountChurn(bool wait_dispatch_ready) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int num_workers = GetTestConfig().churn_mounts;
  const int num_rounds = GetTestConfig().churn_rounds;

  struct Shared {
    explicit Shared(int n) : barrier(n) {}
    SyncBarrier barrier;
    SRWLOCK err_lock = SRWLOCK_INIT;
    std::vector<std::string> errors;

    void AddError(std::string msg) {
      ::AcquireSRWLockExclusive(&err_lock);
      errors.push_back(std::move(msg));
      ::ReleaseSRWLockExclusive(&err_lock);
    }
  };
  auto shared = std::make_shared<Shared>(num_workers);

  std::vector<ScopedWorker> workers;
  // Declared after workers so an early ASSERT aborts barrier waiters before
  // ~ScopedWorker joins them.
  struct BarrierAbortGuard {
    std::shared_ptr<Shared> state;
    ~BarrierAbortGuard() {
      if (state != nullptr) {
        state->barrier.Abort();
      }
    }
  } abort_guard{shared};
  const DWORD churn_budget_ms = static_cast<DWORD>(
      std::min<uint64_t>(static_cast<uint64_t>(timeout_ms) *
                             static_cast<uint64_t>(std::max(4, num_rounds + 1)),
                         static_cast<uint64_t>(INFINITE - 1)));
  workers.reserve(static_cast<size_t>(num_workers));
  for (int w = 0; w < num_workers; ++w) {
    workers.emplace_back(churn_budget_ms);
    ASSERT_TRUE(workers.back().Start([shared, w, num_rounds, timeout_ms,
                                      wait_dispatch_ready] {
      constexpr MountKind kKinds[3] = {
          MountKind::kDriveLetter,
          MountKind::kJunction,
          MountKind::kMountManagerDrive,
      };
      for (int r = 0; r < num_rounds; ++r) {
        if (!shared->barrier.ArriveAndWait()) {
          return;
        }
        auto fs = ControllableFs::Create(L"ChurnVol");
        ScopedMount mount;
        MountConfig cfg;
        cfg.kind = kKinds[(w + r) % 3];
        std::string err;
        if (!mount.Mount(fs, cfg, &err)) {
          shared->AddError("w=" + std::to_string(w) +
                           " r=" + std::to_string(r) + " mount: " + err);
          continue;
        }
        if (wait_dispatch_ready &&
            !WaitForDispatchReady(fs, mount, timeout_ms, &err)) {
          shared->AddError("w=" + std::to_string(w) +
                           " r=" + std::to_string(r) + " ready: " + err);
        } else {
          std::wstring device_name;
          if (!FindActiveMountPoint(mount.mount_point(), &device_name, &err)) {
            shared->AddError("w=" + std::to_string(w) +
                             " r=" + std::to_string(r) +
                             " missing from mount list: " + err);
          } else {
            if (!VerifyVolumeCrudRoundTrip(mount, L"churn.txt", "round_payload",
                                           &err)) {
              shared->AddError("w=" + std::to_string(w) +
                               " r=" + std::to_string(r) + " crud: " + err);
            }
            VolumeMetricsSnapshot metrics{};
            if (!QueryVolumeMetricsRaw(device_name, &metrics, timeout_ms,
                                       &err)) {
              shared->AddError("w=" + std::to_string(w) +
                               " r=" + std::to_string(r) + " metrics: " + err);
            }
          }
        }
        if (!mount.Unmount(timeout_ms, &err)) {
          shared->AddError("w=" + std::to_string(w) +
                           " r=" + std::to_string(r) + " unmount: " + err);
        }
      }
    }));
  }

  for (int w = 0; w < num_workers; ++w) {
    ASSERT_TRUE(workers[static_cast<size_t>(w)].Join(churn_budget_ms))
        << "Churn worker " << w << " timed out";
  }

  std::string combined;
  for (const auto &e : shared->errors) {
    if (!combined.empty()) {
      combined += "\n  ";
    }
    combined += e;
  }
  EXPECT_TRUE(shared->errors.empty()) << "Churn failures:\n  " << combined;
}

TEST(TeardownAndMountSuite,
     ParallelMultiMountChurnDriveJunctionAndMountManager) {
  RunParallelMountChurn(/*wait_dispatch_ready=*/true);
}

// Known dokan3.dll / dokan3.sys startup race tracked as GAP-04 (#1488) with
// allow_xpass: true in baselines/dokan_driver.json: DokanCreateFileSystem
// queues pull threads via QueueIoEvent and calls DokanMount() immediately
// without waiting for the first FSCTL_EVENT_PROCESS_N_PULL to set
// Vcb->HasEventWait. Opens arriving right after Mounted fires take
// DokanDispatchCreate's pre-IOCTL_EVENT_WAIT dummy-handle branch (leaving
// FsContext2 == NULL), so WriteFile fails DokanCheckCCB with
// ERROR_INVALID_PARAMETER.
TEST(TeardownAndMountSuite, MountCallbackGuaranteesDispatchReady) {
  RunParallelMountChurn(/*wait_dispatch_ready=*/false);
}

TEST(TeardownAndMountSuite, PreMountWindowRejectsSpecialFilesWithoutDeadlock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  const std::wstring base_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  const wchar_t *kRejectedPaths[] = {
      L"\\snapvol.cfg",
      L"\\SNAPVOL.CFG",
      L"\\System Volume Information",
  };
  for (const wchar_t *rel : kRejectedPaths) {
    const std::wstring target = base_nt + rel;
    SCOPED_TRACE(fstest::core::WideToUtf8(target));
    auto status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
    ScopedWorker opener(timeout_ms);
    ASSERT_TRUE(opener.Start([target, status] {
      auto res = OpenNtObject(target, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      status->store(res.status, std::memory_order_release);
    }));
    ASSERT_TRUE(opener.Join(timeout_ms))
        << "Pre-mount open deadlocked on " << fstest::core::WideToUtf8(target);
    EXPECT_EQ(status->load(std::memory_order_acquire), STATUS_NO_SUCH_FILE)
        << fstest::core::FormatNtStatus(
               status->load(std::memory_order_acquire));
  }

  // Opening the root and querying FileFsDeviceInformation must also complete
  // immediately without event-pull threads attached.
  auto dev_status =
      std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
  auto dev_type = std::make_shared<std::atomic<ULONG>>(0);
  const std::wstring root_nt = base_nt + L"\\";
  ScopedWorker query_worker(timeout_ms);
  ASSERT_TRUE(query_worker.Start([root_nt, dev_status, dev_type] {
    auto root = OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    if (!root.ok()) {
      dev_status->store(root.status, std::memory_order_release);
      return;
    }
    fstest::nt::FileFsDeviceInfo info{};
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS st = fstest::core::Ntdll().NtQueryVolumeInformationFile(
        root.value->get(), &iosb, &info, sizeof(info),
        fstest::nt::FsInfoClass::FileFsDeviceInformation);
    dev_status->store(st, std::memory_order_release);
    dev_type->store(info.device_type, std::memory_order_release);
  }));
  ASSERT_TRUE(query_worker.Join(timeout_ms))
      << "Pre-mount FileFsDeviceInformation deadlocked";
  EXPECT_TRUE(
      fstest::nt::NtSuccess(dev_status->load(std::memory_order_acquire)))
      << fstest::core::FormatNtStatus(
             dev_status->load(std::memory_order_acquire));
  EXPECT_EQ(dev_type->load(std::memory_order_acquire),
            static_cast<ULONG>(FILE_DEVICE_DISK));

  EXPECT_TRUE(session.Release(timeout_ms));
  EXPECT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
}

struct RawPullStormState {
  explicit RawPullStormState(int parties) : barrier(parties) {}
  SyncBarrier barrier;
  SRWLOCK err_lock = SRWLOCK_INIT;
  std::vector<std::string> errors;
  std::atomic<int> exited_pullers{0};
  std::atomic<int> non_empty_events{0};
  std::atomic<int> empty_wakes{0};

  void AddError(std::string msg) {
    ::AcquireSRWLockExclusive(&err_lock);
    errors.push_back(std::move(msg));
    ::ReleaseSRWLockExclusive(&err_lock);
  }

  std::vector<std::string> TakeErrors() {
    ::AcquireSRWLockExclusive(&err_lock);
    std::vector<std::string> out = std::move(errors);
    errors.clear();
    ::ReleaseSRWLockExclusive(&err_lock);
    return out;
  }
};

void RunRawPullerWorker(const std::shared_ptr<RawPullStormState> &state,
                        const std::wstring &disk_nt, DWORD timeout_ms,
                        int worker_index) {
  auto h = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!state->barrier.ArriveAndWait()) {
    return;
  }
  if (!h.ok()) {
    state->AddError("puller " + std::to_string(worker_index) +
                    " open failed: " + fstest::core::FormatNtStatus(h.status));
    return;
  }

  constexpr int kMaxConsecutiveEmptyWakes = 32;
  int consecutive_empty = 0;
  std::vector<uint8_t> out(EVENT_CONTEXT_MAX_SIZE, 0);
  for (;;) {
    const FsctlOutcome res = SendFsctlBounded(
        h.value->get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, out.data(),
        static_cast<ULONG>(out.size()), timeout_ms);
    if (res.timed_out) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " timed out waiting for unmount wake");
      break;
    }
    if (res.status == STATUS_NO_SUCH_DEVICE) {
      break;
    }
    if (res.status != STATUS_SUCCESS) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " expected STATUS_NO_SUCH_DEVICE, got " +
                      fstest::core::FormatNtStatus(res.status));
      break;
    }
    if (res.information >= sizeof(EVENT_CONTEXT)) {
      state->non_empty_events.fetch_add(1, std::memory_order_relaxed);
      consecutive_empty = 0;
      continue;
    }
    if (res.information > 0) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " returned truncated STATUS_SUCCESS with " +
                      std::to_string(res.information) + " bytes");
      break;
    }
    state->empty_wakes.fetch_add(1, std::memory_order_relaxed);
    if (++consecutive_empty > kMaxConsecutiveEmptyWakes) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " spun on >32 consecutive 0-byte STATUS_SUCCESS replies");
      break;
    }
  }
  state->exited_pullers.fetch_add(1, std::memory_order_release);
}

void RunRawPullFiniteTimeoutPhase(const MountSlot &slot, DWORD timeout_ms,
                                  bool *slot_clean) {
  std::string error;
  RawDriverSession session;
  *slot_clean = false;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  EVENT_INFORMATION pull_in{};
  pull_in.PullEventTimeoutMs = 100;
  std::vector<uint8_t> pull_out(EVENT_CONTEXT_MAX_SIZE, 0);
  bool observed_idle_timeout = false;
  constexpr int kMaxIdleAttempts = 10;
  for (int attempt = 0; attempt < kMaxIdleAttempts; ++attempt) {
    const FsctlOutcome res =
        SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                         &pull_in, sizeof(pull_in), pull_out.data(),
                         static_cast<ULONG>(pull_out.size()), timeout_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    if (res.status == STATUS_SUCCESS && res.information == 0) {
      observed_idle_timeout = true;
      break;
    }
    // Any incidental OS probe on the freshly mounted drive letter must deliver
    // a complete EVENT_CONTEXT rather than a truncated frame.
    EXPECT_GE(res.information, sizeof(EVENT_CONTEXT));
  }
  EXPECT_TRUE(observed_idle_timeout)
      << "Never observed idle 0-byte STATUS_SUCCESS on finite timeout pull";

  ASSERT_TRUE(session.Release(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  *slot_clean = true;
}

void RunRawPullUnmountRound(const MountSlot &slot, DWORD timeout_ms,
                            int num_pullers, int num_io_probes,
                            DWORD release_delay_ms, bool *slot_clean) {
  std::string error;
  RawDriverSession session;
  *slot_clean = false;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  const std::wstring probe_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\storm_probe.txt";

  auto state =
      std::make_shared<RawPullStormState>(num_pullers + num_io_probes + 1);
  std::vector<ScopedWorker> workers;
  struct BarrierAbortGuard {
    std::shared_ptr<RawPullStormState> st;
    ~BarrierAbortGuard() {
      if (st != nullptr) {
        st->barrier.Abort();
      }
    }
  } abort_guard{state};
  workers.reserve(static_cast<size_t>(num_pullers + num_io_probes));

  for (int i = 0; i < num_pullers; ++i) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, disk_nt, timeout_ms, i] {
      RunRawPullerWorker(state, disk_nt, timeout_ms, i);
    }));
  }
  for (int i = 0; i < num_io_probes; ++i) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, probe_nt] {
      if (!state->barrier.ArriveAndWait()) {
        return;
      }
      // Trigger DokanEventNotification concurrently with pullers and unmount;
      // expected to fail once unmount cancels PendingIrp.
      static_cast<void>(OpenNtObject(probe_nt,
                                     FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                     kShareAll, FILE_SYNCHRONOUS_IO_NONALERT));
    }));
  }

  ASSERT_TRUE(state->barrier.ArriveAndWait());
  ::Sleep(release_delay_ms);
  ASSERT_TRUE(session.Release(timeout_ms));

  for (size_t i = 0; i < workers.size(); ++i) {
    EXPECT_TRUE(workers[i].Join(timeout_ms))
        << "worker " << i << " stayed blocked after FSCTL_EVENT_RELEASE";
  }
  EXPECT_EQ(state->exited_pullers.load(std::memory_order_acquire), num_pullers);
  if (num_io_probes == 0 &&
      state->non_empty_events.load(std::memory_order_relaxed) == 0) {
    EXPECT_EQ(state->empty_wakes.load(std::memory_order_relaxed), 0)
        << "Quiet-volume unmount woke puller with 0-byte STATUS_SUCCESS";
  }
  const std::vector<std::string> round_errors = state->TakeErrors();
  std::string combined;
  for (const auto &e : round_errors) {
    if (!combined.empty()) {
      combined += "\n  ";
    }
    combined += e;
  }
  EXPECT_TRUE(round_errors.empty()) << "Storm failures:\n  " << combined;
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  *slot_clean = true;
}

TEST(TeardownAndMountSuite, RawPullTimeoutAndMultiThreadUnmountStorm) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  bool slot_clean = true;
  SlotAbandonGuard slot_guard(&slot, /*armed=*/false);

  // Phase 1: Finite PullEventTimeoutMs must preserve STATUS_SUCCESS with 0
  // bytes returned so dokan3.dll's idle worker-pool threads exit cleanly.
  slot_guard.Arm();
  RunRawPullFiniteTimeoutPhase(slot, timeout_ms, &slot_clean);
  ASSERT_TRUE(slot_clean);
  slot_guard.Disarm();

  // Phase 2: Quiet-volume multi-puller unmount (8 pullers > typical vCPU count)
  // verifies every blocked puller exits promptly with STATUS_NO_SUCH_DEVICE.
  {
    SCOPED_TRACE("quiet_unmount");
    slot_guard.Arm();
    RunRawPullUnmountRound(slot, timeout_ms, /*num_pullers=*/8,
                           /*num_io_probes=*/0, /*release_delay_ms=*/50,
                           &slot_clean);
    ASSERT_TRUE(slot_clean);
    slot_guard.Disarm();
  }

  // Phase 3: Race 8 indefinite-wait FSCTL_EVENT_PROCESS_N_PULL threads and
  // concurrent volume opens against FSCTL_EVENT_RELEASE across staggered
  // windows; every puller's terminal status must be STATUS_NO_SUCH_DEVICE.
  constexpr int kRounds = 6;
  for (int round = 0; round < kRounds; ++round) {
    SCOPED_TRACE("storm_round=" + std::to_string(round));
    const DWORD delay_ms = static_cast<DWORD>(15 + (round % 3) * 20);
    slot_guard.Arm();
    RunRawPullUnmountRound(slot, timeout_ms, /*num_pullers=*/8,
                           /*num_io_probes=*/2, delay_ms, &slot_clean);
    ASSERT_TRUE(slot_clean);
    slot_guard.Disarm();
  }
}

// Known dokan3.sys volume-lock / dismount gap tracked as GAP-09 (#1412) in
// baselines/dokan_driver.json: FSCTL_LOCK_VOLUME and FSCTL_UNLOCK_VOLUME return
// STATUS_SUCCESS unconditionally without tracking exclusive ownership, and
// FSCTL_DISMOUNT_VOLUME is unhandled.
TEST(TeardownAndMountSuite, VolumeLockUnlockAndDismountContract) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  // Part 1: Lock/unlock exclusivity, concurrent open rejection, non-owner
  // unlock rejection, owner unlock, and auto-unlock on handle close.
  {
    auto fs = ControllableFs::Create(L"LockVol");
    fs->SeedFile(L"\\held.txt", {'h'});
    fs->SeedFile(L"\\blocked.txt", {'b'});

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring held_p = mount.Path(L"held.txt");
    fstest::core::UniqueHandle held(
        ::CreateFileW(held_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(held.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const std::wstring vol_p = mount.VolumeDevicePath();
    fstest::core::UniqueHandle vol1(
        ::CreateFileW(vol_p.c_str(), GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(vol1.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    // Lock must fail while another file handle is open on the volume.
    const FsctlOutcome lock_busy = SendFsctlBounded(
        vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(lock_busy.timed_out);
    EXPECT_EQ(lock_busy.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(lock_busy.status);

    // Close the open file handle; locking must now succeed.
    held.reset();
    const FsctlOutcome lock_ok = SendFsctlBounded(
        vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(lock_ok.timed_out);
    EXPECT_EQ(lock_ok.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(lock_ok.status);

    // Concurrent file opens must be rejected while the volume is locked.
    const std::wstring blocked_nt = L"\\??\\" + mount.Path(L"blocked.txt");
    auto blocked =
        OpenNtObject(blocked_nt, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(blocked.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(blocked.status);
    if (blocked.ok()) {
      blocked.value->reset();
    }

    // Non-owner handle must not unlock the volume (either opening a second
    // volume handle is denied while locked, or FSCTL_UNLOCK_VOLUME fails).
    {
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle vol2(
          ::CreateFileW(vol_p.c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      if (vol2.valid()) {
        const FsctlOutcome unlock_other =
            SendFsctlBounded(vol2.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0,
                             nullptr, 0, timeout_ms);
        EXPECT_FALSE(unlock_other.timed_out);
        EXPECT_FALSE(unlock_other.ok())
            << "Non-owner FSCTL_UNLOCK_VOLUME unexpectedly succeeded";
      } else {
        EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ACCESS_DENIED))
            << fstest::core::FormatWin32Error(::GetLastError());
      }
    }

    // Owner unlock succeeds and restores normal file opens.
    const FsctlOutcome unlock_owner = SendFsctlBounded(
        vol1.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(unlock_owner.timed_out);
    EXPECT_EQ(unlock_owner.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(unlock_owner.status);

    auto unblocked =
        OpenNtObject(blocked_nt, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(unblocked.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(unblocked.status);
    if (unblocked.ok()) {
      unblocked.value->reset();
    }

    // FSCTL_UNLOCK_VOLUME on a non-locking handle while unlocked must fail.
    {
      fstest::core::UniqueHandle vol2(
          ::CreateFileW(vol_p.c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      ASSERT_TRUE(vol2.valid())
          << fstest::core::FormatWin32Error(::GetLastError());
      const FsctlOutcome unlock_unowned = SendFsctlBounded(
          vol2.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
      EXPECT_FALSE(unlock_unowned.timed_out);
      EXPECT_FALSE(unlock_unowned.ok())
          << "FSCTL_UNLOCK_VOLUME on non-owner handle unexpectedly succeeded";
    }

    // Re-lock and close the locking handle without unlocking: closing must
    // release the lock automatically so subsequent opens succeed.
    const FsctlOutcome relock = SendFsctlBounded(
        vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(relock.timed_out);
    EXPECT_EQ(relock.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(relock.status);

    auto blocked2 =
        OpenNtObject(blocked_nt, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(blocked2.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(blocked2.status);
    if (blocked2.ok()) {
      blocked2.value->reset();
    }

    vol1.reset();
    auto after_close =
        OpenNtObject(blocked_nt, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(after_close.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(after_close.status);
    if (after_close.ok()) {
      after_close.value->reset();
    }

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }

  // Part 2: FSCTL_DISMOUNT_VOLUME on a fresh mount succeeds even with an open
  // regular file handle, invalidates that handle (preventing a no-op stub from
  // passing), and tears down cleanly.
  {
    auto fs = ControllableFs::Create(L"DismountVol");
    fs->SeedFile(L"\\dismount_probe.bin",
                 std::vector<uint8_t>(kBlockSize, 0x5Au));
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring probe_path = mount.Path(L"dismount_probe.bin");
    fstest::core::UniqueHandle open_file(::CreateFileW(
        probe_path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(open_file.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const FsctlOutcome mounted_before =
        SendFsctlBounded(open_file.get(), FSCTL_IS_VOLUME_MOUNTED, nullptr, 0,
                         nullptr, 0, timeout_ms);
    ASSERT_FALSE(mounted_before.timed_out);
    ASSERT_EQ(mounted_before.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(mounted_before.status);

    const std::wstring vol_p = mount.VolumeDevicePath();
    fstest::core::UniqueHandle vol(
        ::CreateFileW(vol_p.c_str(), GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(vol.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    const FsctlOutcome dismount = SendFsctlBounded(
        vol.get(), FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(dismount.timed_out);
    EXPECT_EQ(dismount.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(dismount.status);

    if (dismount.ok()) {
      const FsctlOutcome mounted_after =
          SendFsctlBounded(open_file.get(), FSCTL_IS_VOLUME_MOUNTED, nullptr, 0,
                           nullptr, 0, timeout_ms);
      EXPECT_FALSE(mounted_after.timed_out);
      EXPECT_FALSE(mounted_after.ok())
          << "FSCTL_IS_VOLUME_MOUNTED unexpectedly succeeded after dismount";

      VirtualBuffer read_buf(kBlockSize);
      ASSERT_NE(read_buf.ptr, nullptr);
      DWORD bytes_read = 0;
      EXPECT_EQ(::ReadFile(open_file.get(), read_buf.ptr, kBlockSize,
                           &bytes_read, nullptr),
                FALSE)
          << "Non-buffered ReadFile on pre-dismount handle unexpectedly "
             "succeeded after FSCTL_DISMOUNT_VOLUME";
    }

    open_file.reset();
    vol.reset();

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

struct NotifyEventRecord {
  DWORD action = 0;
  std::wstring name;
};

void AppendNotifyRecords(const uint8_t *buf, DWORD bytes,
                         std::vector<NotifyEventRecord> *out) {
  DWORD offset = 0;
  while (offset + FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName) <= bytes) {
    const auto *info =
        reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(buf + offset);
    const DWORD name_off =
        offset + FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName);
    if (info->FileNameLength > bytes - name_off ||
        (info->FileNameLength % sizeof(wchar_t)) != 0) {
      break;
    }
    NotifyEventRecord rec;
    rec.action = info->Action;
    rec.name.assign(info->FileName, info->FileNameLength / sizeof(wchar_t));
    out->push_back(std::move(rec));
    if (info->NextEntryOffset == 0 || info->NextEntryOffset > bytes - offset) {
      break;
    }
    offset += info->NextEntryOffset;
  }
}

std::wstring MakeExtendedWin32Path(const std::wstring &path) {
  if (path.starts_with(L"\\\\?\\")) {
    return path;
  }
  return L"\\\\?\\" + path;
}

void AssertNotifySequence(HANDLE watch_h, DWORD filter, DWORD timeout_ms,
                          const std::function<void()> &trigger,
                          const std::vector<NotifyEventRecord> &expected) {
  WatchGuard guard{watch_h, std::make_unique<WatchState>()};
  ASSERT_TRUE(guard.state->event.valid());

  auto arm_watch = [&]() -> bool {
    ::ResetEvent(guard.state->event.get());
    guard.state->ov = OVERLAPPED{};
    guard.state->ov.hEvent = guard.state->event.get();
    std::memset(guard.state->buf.data(), 0, guard.state->buf.size());
    if (::ReadDirectoryChangesW(watch_h, guard.state->buf.data(),
                                static_cast<DWORD>(guard.state->buf.size()),
                                /*bWatchSubtree=*/FALSE, filter, nullptr,
                                &guard.state->ov, nullptr) == FALSE) {
      return false;
    }
    guard.state->pending = true;
    return true;
  };

  ASSERT_TRUE(arm_watch()) << fstest::core::FormatWin32Error(::GetLastError());
  trigger();

  std::vector<NotifyEventRecord> observed;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (observed.size() < expected.size()) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD wait_ms =
        static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, timeout_ms));
    const DWORD rc = ::WaitForSingleObject(guard.state->event.get(), wait_ms);
    if (rc != WAIT_OBJECT_0) {
      break;
    }
    guard.state->pending = false;
    DWORD bytes = 0;
    ASSERT_NE(::GetOverlappedResult(watch_h, &guard.state->ov, &bytes,
                                    /*bWait=*/FALSE),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    AppendNotifyRecords(guard.state->buf.data(), bytes, &observed);
    if (observed.size() < expected.size()) {
      ASSERT_TRUE(arm_watch())
          << fstest::core::FormatWin32Error(::GetLastError());
    }
  }
  guard.CancelAndDrain();

  ASSERT_EQ(observed.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(observed[i].action, expected[i].action) << "index=" << i;
    EXPECT_EQ(observed[i].name, expected[i].name) << "index=" << i;
  }
}

void RunNotifyPathGuardForMount(const char *label, MountKind kind,
                                DWORD timeout_ms) {
  SCOPED_TRACE(label);
  auto fs = ControllableFs::Create(L"NotifyVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = kind;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring watch_dir = mount.Path(L"watch");
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      watch_dir.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(watch_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const DWORD filter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
  const DOKAN_HANDLE instance = mount.dokan_handle();
  const auto &api = GetDokanApi();

  const std::wstring file_std = mount.Path(L"watch\\ext_item.txt");
  const std::wstring file_ext = MakeExtendedWin32Path(file_std);
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyCreate(instance, file_std.c_str(),
                                   /*IsDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_ADDED, L"ext_item.txt"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyDelete(instance, file_ext.c_str(),
                                   /*IsDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_REMOVED, L"ext_item.txt"}}));

  const std::wstring old_dir_std = mount.Path(L"watch\\dir_old");
  const std::wstring new_dir_ext =
      MakeExtendedWin32Path(mount.Path(L"watch\\dir_new"));
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyRename(instance, old_dir_std.c_str(),
                                   new_dir_ext.c_str(), /*IsDirectory=*/TRUE,
                                   /*IsInSameDirectory=*/TRUE),
                  FALSE);
      },
      {{FILE_ACTION_RENAMED_OLD_NAME, L"dir_old"},
       {FILE_ACTION_RENAMED_NEW_NAME, L"dir_new"}}));

  const std::wstring dir_ext =
      MakeExtendedWin32Path(mount.Path(L"watch\\ext_dir"));
  const std::wstring dir_std = mount.Path(L"watch\\ext_dir");
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(
            api.NotifyCreate(instance, dir_ext.c_str(), /*IsDirectory=*/TRUE),
            FALSE);
      },
      {{FILE_ACTION_ADDED, L"ext_dir"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(
            api.NotifyDelete(instance, dir_std.c_str(), /*IsDirectory=*/TRUE),
            FALSE);
      },
      {{FILE_ACTION_REMOVED, L"ext_dir"}}));

  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Regression guard (#1359 / #1397): verifies DokanNotifyCreate/Delete/Rename
// end-to-end delivery through ReadDirectoryChangesW across drive-letter,
// junction, and \\?\ extended prefix forms, and verifies closing an activated
// raw keepalive handle unmounts the volume cleanly.
TEST(TeardownAndMountSuite, NotifyPathEventsAndRawKeepaliveUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  ASSERT_NO_FATAL_FAILURE(RunNotifyPathGuardForMount(
      "drive_letter", MountKind::kDriveLetter, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunNotifyPathGuardForMount("junction", MountKind::kJunction, timeout_ms));

  // Verify activating and closing a raw keepalive handle triggers clean
  // unmount without explicit FSCTL_EVENT_RELEASE.
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  const std::wstring keepalive_nt =
      KernelDeviceToNtPath(session.info().device_name) +
      DOKAN_KEEPALIVE_FILE_NAME;
  auto keepalive =
      OpenNtObject(keepalive_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   /*share_access=*/0, /*create_options=*/0);
  ASSERT_TRUE(keepalive.ok()) << fstest::core::FormatNtStatus(keepalive.status);

  const FsctlOutcome activate =
      SendFsctlBounded(keepalive.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_FALSE(activate.timed_out);
  ASSERT_EQ(activate.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(activate.status);

  EXPECT_TRUE(FindActiveMountPoint(slot.mount_point(), nullptr, &error))
      << error;

  keepalive.value->reset();
  const bool keepalive_unmounted =
      WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(keepalive_unmounted)
      << "Closing activated raw keepalive handle did not unmount volume";
  if (keepalive_unmounted) {
    // Keepalive close already tore down the mount; clear RawDriverSession's
    // active state so ~RawDriverSession does not attempt a second release.
    session.Release(timeout_ms);
    slot_guard.Disarm();
  } else {
    // Only disarm SlotAbandonGuard if fallback release confirms the mount is
    // actually gone; otherwise abandon the drive letter to avoid collisions.
    const bool fallback_released = session.Release(timeout_ms);
    const bool absent_after_fallback =
        WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
    EXPECT_TRUE(fallback_released);
    EXPECT_TRUE(absent_after_fallback);
    if (absent_after_fallback) {
      slot_guard.Disarm();
    }
  }
}

}  // namespace
}  // namespace dokan_driver_test
