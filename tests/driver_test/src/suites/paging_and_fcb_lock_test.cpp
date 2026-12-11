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
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

constexpr DWORD kShareAll =
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr DWORD kFileSize = 64u * 1024u;
constexpr DWORD kBlockSize = 4096u;
constexpr DWORD kCancelDrainMs = 5000u;
constexpr DWORD kGcWaitMs = 2500u;
// Mirrors ResolvePullThreadsAndIpcBatching() (DOKAN_MAIN_PULL_THREAD_COUNT_MIN
// / DOKAN_MAIN_PULL_THREAD_COUNT_MAX in dokan/dokan_pool.h) so the parked
// callback cap stays within dokan3.dll's active pull-thread pool size.
constexpr int kMinPullThreads = 2;
constexpr int kMaxPullThreads = 16;

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjCleanup = 0x12;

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

// Cyclic abortable barrier on SRWLOCK + CONDITION_VARIABLE so the binary avoids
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

struct AsyncBufferState {
  fstest::core::UniqueHandle event;
  OVERLAPPED ov{};
  std::vector<uint8_t> buf;
  bool pending = false;

  explicit AsyncBufferState(size_t bytes)
      : event(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                             /*bInitialState=*/FALSE, nullptr)),
        buf(bytes, 0) {
    ov.hEvent = event.get();
  }
};

struct AsyncIoGuard {
  HANDLE handle = INVALID_HANDLE_VALUE;
  std::unique_ptr<AsyncBufferState> state;

  ~AsyncIoGuard() { CancelAndDrain(); }

  void CancelAndDrain() noexcept {
    if (state == nullptr || !state->pending || handle == nullptr ||
        handle == INVALID_HANDLE_VALUE) {
      return;
    }
    state->pending = false;
    ::CancelIoEx(handle, &state->ov);
    if (::WaitForSingleObject(state->event.get(), kCancelDrainMs) !=
        WAIT_OBJECT_0) {
      std::fprintf(stderr,
                   "[paging_test] overlapped IO failed to drain; abandoning "
                   "AsyncBufferState.\n");
      static_cast<void>(state.release());
    }
  }
};

void WaitBoundedMs(DWORD delay_ms) noexcept {
  fstest::core::UniqueHandle ev(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  if (ev.valid()) {
    ::WaitForSingleObject(ev.get(), delay_ms);
  }
}

std::wstring Win32DrivePathToNtPath(const std::wstring &path) {
  return L"\\??\\" + path;
}

bool AllBytesEqual(const std::vector<uint8_t> &buf, uint8_t value) noexcept {
  for (const uint8_t b : buf) {
    if (b != value) {
      return false;
    }
  }
  return !buf.empty();
}

void AssertDirectWriteAndRead(HANDLE handle, uint8_t fill) {
  VirtualBuffer wr_buf(kBlockSize);
  VirtualBuffer rd_buf(kBlockSize);
  ASSERT_NE(wr_buf.ptr, nullptr);
  ASSERT_NE(rd_buf.ptr, nullptr);
  std::memset(wr_buf.ptr, fill, kBlockSize);

  LARGE_INTEGER zero{};
  ASSERT_NE(::SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN), FALSE);
  DWORD written = 0;
  ASSERT_NE(::WriteFile(handle, wr_buf.ptr, kBlockSize, &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, kBlockSize);

  ASSERT_NE(::SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN), FALSE);
  DWORD read_bytes = 0;
  ASSERT_NE(::ReadFile(handle, rd_buf.ptr, kBlockSize, &read_bytes, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(read_bytes, kBlockSize);
  EXPECT_EQ(std::memcmp(wr_buf.ptr, rd_buf.ptr, kBlockSize), 0);
}

struct RaceStopGuard {
  std::shared_ptr<CallbackGate> gate_ref;
  std::shared_ptr<std::atomic<bool>> stop_ref;
  ~RaceStopGuard() {
    if (stop_ref != nullptr) {
      stop_ref->store(true, std::memory_order_release);
    }
    if (gate_ref != nullptr) {
      gate_ref->ReleaseAll();
    }
  }
};

void RunSizeMutationWorker(
    const std::shared_ptr<fstest::core::UniqueHandle> &dirty1_h,
    const std::shared_ptr<std::atomic<DWORD>> &size_err) {
  if (::FlushFileBuffers(dirty1_h->get()) == FALSE) {
    size_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  FILE_ALLOCATION_INFO alloc{};
  alloc.AllocationSize.QuadPart = static_cast<LONGLONG>(kFileSize) * 2;
  if (::SetFileInformationByHandle(dirty1_h->get(), FileAllocationInfo, &alloc,
                                   sizeof(alloc)) == FALSE) {
    size_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  LARGE_INTEGER eof{};
  eof.QuadPart = kFileSize;
  if (::SetFilePointerEx(dirty1_h->get(), eof, nullptr, FILE_BEGIN) == FALSE ||
      ::SetEndOfFile(dirty1_h->get()) == FALSE) {
    size_err->store(::GetLastError(), std::memory_order_release);
  }
}

void RunSiblingCreateEnumWorker(
    const std::wstring &sib_dir,
    const std::shared_ptr<std::atomic<bool>> &sib_stop,
    const std::shared_ptr<std::atomic<DWORD>> &sib_err,
    const std::shared_ptr<std::atomic<int>> &sib_iters,
    const std::shared_ptr<fstest::core::UniqueHandle> &sib_ready) {
  const std::wstring sib_file = sib_dir + L"\\probe.txt";
  const std::wstring pattern = sib_dir + L"\\*";
  while (!sib_stop->load(std::memory_order_acquire)) {
    fstest::core::UniqueHandle h(
        ::CreateFileW(sib_file.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      sib_err->store(::GetLastError(), std::memory_order_release);
      ::SetEvent(sib_ready->get());
      return;
    }
    h.reset();
    WIN32_FIND_DATAW fd{};
    HANDLE fh = ::FindFirstFileW(pattern.c_str(), &fd);
    if (fh == INVALID_HANDLE_VALUE) {
      sib_err->store(::GetLastError(), std::memory_order_release);
      ::SetEvent(sib_ready->get());
      return;
    }
    ::FindClose(fh);
    if (sib_iters->fetch_add(1, std::memory_order_acq_rel) + 1 == 5) {
      ::SetEvent(sib_ready->get());
    }
  }
}

void DirtyUnmappedSection(const std::wstring &path, uint8_t fill,
                          fstest::core::UniqueHandle *handle_out) {
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid());
  fstest::core::UniqueHandle map(::CreateFileMappingW(
      h.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(map.valid());
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      map.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(view.valid());
  std::memset(view.get(), fill, kFileSize);
  // Transfer file handle ownership to the caller so view and section close on
  // return without emitting IRP_MJ_CLEANUP (which flushes and purges the FCB).
  *handle_out = std::move(h);
}

void InstallRenameRaceHooks(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<CallbackGate> &gate,
    const std::shared_ptr<std::atomic<int>> &paging_writes,
    const std::shared_ptr<fstest::core::UniqueHandle> &tree_opened,
    const std::shared_ptr<fstest::core::UniqueHandle> &dirty2_flushed) {
  auto tree_seen = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kCreate,
              [tree_seen, tree_opened](const OpContext &ctx, NTSTATUS *) {
                if (ctx.normalized_path == L"\\TREE" &&
                    !tree_seen->exchange(true, std::memory_order_acq_rel)) {
                  ::SetEvent(tree_opened->get());
                }
                return false;
              });
  auto parked_once = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kWrite, [gate, parked_once, paging_writes, dirty2_flushed](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr || ctx.file_info->PagingIo == FALSE) {
      return false;
    }
    if (ctx.normalized_path == L"\\TREE\\DIRTY2.BIN") {
      ::SetEvent(dirty2_flushed->get());
    } else if (ctx.normalized_path == L"\\TREE\\MAPPED.BIN") {
      paging_writes->fetch_add(1, std::memory_order_acq_rel);
      if (!parked_once->exchange(true, std::memory_order_acq_rel)) {
        gate->Enter();
      }
    }
    return false;
  });
}

// Stalls the first paging WriteFile (leaving at least one pull thread free for
// sibling traffic on 2-vCPU hosts) and races parent directory rename
// (FlushAllCachedFcb), sibling create/close/enum (Vcb->Resource), and
// FlushFileBuffers / FileAllocationInfo / SetEndOfFile concurrently.
void RunPagingWriteRenameRace(const std::shared_ptr<ControllableFs> &fs,
                              const ScopedMount &mount, DWORD timeout_ms) {
  const std::wstring dirty1_p = mount.Path(L"tree\\dirty1.bin");
  const std::wstring dirty2_p = mount.Path(L"tree\\dirty2.bin");
  const std::wstring mapped_p = mount.Path(L"tree\\mapped.bin");

  auto dirty1_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(dirty1_p.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(dirty1_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const std::vector<uint8_t> d1_bytes(kFileSize, 0x22u);
  DWORD written = 0;
  ASSERT_NE(::WriteFile(dirty1_h->get(), d1_bytes.data(), kFileSize, &written,
                        nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, kFileSize);

  // Leave dirty2.bin as an unmapped-but-cached modified section (handle held
  // open until after rename so cleanup does not flush and purge it early).
  fstest::core::UniqueHandle dirty2_h;
  ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(dirty2_p, 0x33u, &dirty2_h));

  auto mapped_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(mapped_p.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(mapped_h->valid());
  auto mapped_sec =
      std::make_shared<fstest::core::UniqueHandle>(::CreateFileMappingW(
          mapped_h->get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(mapped_sec->valid());
  auto mapped_view =
      std::make_shared<fstest::core::UniqueViewOfFile>(::MapViewOfFile(
          mapped_sec->get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(mapped_view->valid());
  std::memset(mapped_view->get(), 0x44u, kFileSize);

  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto paging_writes = std::make_shared<std::atomic<int>>(0);
  auto tree_opened =
      std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
          nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  auto dirty2_flushed =
      std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
          nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(tree_opened->valid() && dirty2_flushed->valid());
  InstallRenameRaceHooks(fs, gate, paging_writes, tree_opened, dirty2_flushed);

  auto flush_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto rename_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto size_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto sib_stop = std::make_shared<std::atomic<bool>>(false);
  auto sib_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto sib_iters = std::make_shared<std::atomic<int>>(0);
  auto sib_ready = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(sib_ready->valid());

  ScopedWorker flush_worker(timeout_ms);
  ScopedWorker rename_worker(timeout_ms);
  ScopedWorker size_worker(timeout_ms);
  ScopedWorker sibling_worker(timeout_ms);
  RaceStopGuard stop_guard{gate, sib_stop};

  ASSERT_TRUE(
      flush_worker.Start([mapped_h, mapped_sec, mapped_view, flush_err] {
        ::SetLastError(ERROR_SUCCESS);
        if (::FlushViewOfFile(mapped_view->get(), kFileSize) == FALSE) {
          flush_err->store(::GetLastError(), std::memory_order_release);
        }
      }));
  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms))
      << "Paging WriteFile gate was never entered on FlushViewOfFile";

  const std::wstring tree_old = mount.Path(L"tree");
  const std::wstring tree_new = mount.Path(L"tree_renamed");
  ASSERT_TRUE(rename_worker.Start([tree_old, tree_new, rename_err] {
    ::SetLastError(ERROR_SUCCESS);
    if (::MoveFileExW(tree_old.c_str(), tree_new.c_str(), 0) == FALSE) {
      rename_err->store(::GetLastError(), std::memory_order_release);
    }
  }));
  // Wait for MoveFileExW to open \tree, give FlushAllCachedFcb a short bounded
  // window to pass unparked dirty2.bin (unless the modified page writer already
  // flushed it), and confirm rename_worker stays parked behind mapped.bin.
  ASSERT_EQ(::WaitForSingleObject(tree_opened->get(), timeout_ms),
            WAIT_OBJECT_0);
  ::WaitForSingleObject(dirty2_flushed->get(), 100);
  EXPECT_EQ(::WaitForSingleObject(rename_worker.native_handle(), 100),
            WAIT_TIMEOUT)
      << "MoveFileExW completed before releasing the stalled paging WriteFile";

  ASSERT_TRUE(size_worker.Start(
      [dirty1_h, size_err] { RunSizeMutationWorker(dirty1_h, size_err); }));
  const std::wstring sib_dir = mount.Path(L"sibling");
  ASSERT_TRUE(
      sibling_worker.Start([sib_dir, sib_stop, sib_err, sib_iters, sib_ready] {
        RunSiblingCreateEnumWorker(sib_dir, sib_stop, sib_err, sib_iters,
                                   sib_ready);
      }));

  // Proves Vcb->Resource stays unblocked for sibling creates/enumerations
  // while FlushAllCachedFcb remains stalled behind the gated paging WriteFile.
  const DWORD sib_rc = ::WaitForSingleObject(sib_ready->get(), timeout_ms);
  const DWORD rename_during_sib =
      ::WaitForSingleObject(rename_worker.native_handle(), 0);
  gate->ReleaseAll();
  sib_stop->store(true, std::memory_order_release);

  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  ASSERT_TRUE(flush_worker.Join(timeout_ms));
  ASSERT_TRUE(rename_worker.Join(timeout_ms));
  ASSERT_TRUE(size_worker.Join(timeout_ms));
  ASSERT_TRUE(sibling_worker.Join(timeout_ms));
  fs->ClearHooks();

  EXPECT_EQ(sib_rc, WAIT_OBJECT_0)
      << "Sibling ops starved while paging WriteFile was stalled";
  EXPECT_EQ(rename_during_sib, WAIT_TIMEOUT)
      << "MoveFileExW finished before sibling progress completed";
  EXPECT_EQ(sib_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_EQ(flush_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_EQ(size_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_EQ(rename_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_GE(paging_writes->load(std::memory_order_acquire), 1);

  mapped_view->reset();
  mapped_sec->reset();
  mapped_h->reset();
  dirty2_h.reset();
  dirty1_h->reset();

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\tree_renamed\\mapped.bin", &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, 0x44u));

  stored.clear();
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\tree_renamed\\dirty2.bin", &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, 0x33u));
}

void FaultReadMappedFile(
    const std::wstring &rf_p, const std::shared_ptr<std::atomic<bool>> &read_ok,
    const std::shared_ptr<std::atomic<DWORD>> &worker_err) {
  fstest::core::UniqueHandle rf_h(
      ::CreateFileW(rf_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!rf_h.valid()) {
    worker_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  fstest::core::UniqueHandle rf_sec(::CreateFileMappingW(
      rf_h.get(), nullptr, PAGE_READONLY, 0, kFileSize, nullptr));
  if (!rf_sec.valid()) {
    worker_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  fstest::core::UniqueViewOfFile rf_view(
      ::MapViewOfFile(rf_sec.get(), FILE_MAP_READ, 0, 0, kFileSize));
  if (!rf_view.valid()) {
    worker_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  const auto *bytes = static_cast<const volatile uint8_t *>(rf_view.get());
  for (DWORD off = 0; off < kFileSize; off += kBlockSize) {
    if (bytes[off] != 0x55u) {
      return;
    }
  }
  read_ok->store(true, std::memory_order_release);
}

void RunPagingReadFaultRace(const std::shared_ptr<ControllableFs> &fs,
                            const ScopedMount &mount, DWORD timeout_ms) {
  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto parked_once = std::make_shared<std::atomic<bool>>(false);
  auto total_reads = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kRead, [gate, parked_once, total_reads](
                               const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr &&
        ctx.normalized_path == L"\\READ_FAULT.BIN") {
      total_reads->fetch_add(1, std::memory_order_acq_rel);
      if (ctx.file_info->PagingIo != FALSE &&
          !parked_once->exchange(true, std::memory_order_acq_rel)) {
        gate->Enter();
      }
    }
    return false;
  });

  const std::wstring rf_p = mount.Path(L"read_fault.bin");
  auto read_ok = std::make_shared<std::atomic<bool>>(false);
  auto worker_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  ScopedWorker fault_worker(timeout_ms);
  GateReleaseGuard release_guard{gate};
  // Open, map, and fault inside the worker so any read-ahead issued during
  // MapViewOfFile blocks the worker instead of the test thread.
  ASSERT_TRUE(fault_worker.Start([rf_p, read_ok, worker_err] {
    FaultReadMappedFile(rf_p, read_ok, worker_err);
  }));

  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms))
      << "Paging ReadFile gate was never entered on mapped page fault "
         "(total_reads="
      << total_reads->load(std::memory_order_acquire) << ", worker_err="
      << fstest::core::FormatWin32Error(
             worker_err->load(std::memory_order_acquire))
      << ")";
  const std::wstring sib_p = mount.Path(L"sibling\\during_read_fault.txt");
  fstest::core::UniqueHandle sib(
      ::CreateFileW(sib_p.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_TRUE(sib.valid());
  sib.reset();

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  ASSERT_TRUE(fault_worker.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_TRUE(read_ok->load(std::memory_order_acquire));
}

TEST(PagingAndFcbLockSuite, SlowPagingIoRacesSubtreeRenameSiblingOpsAndSizes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedDirectory(L"\\tree");
  fs->SeedFile(L"\\tree\\dirty1.bin", std::vector<uint8_t>(kFileSize, 0x11u));
  fs->SeedFile(L"\\tree\\dirty2.bin", std::vector<uint8_t>(kFileSize, 0x12u));
  fs->SeedFile(L"\\tree\\mapped.bin", std::vector<uint8_t>(kFileSize, 0x13u));
  fs->SeedFile(L"\\read_fault.bin", std::vector<uint8_t>(kFileSize, 0x55u));
  fs->SeedDirectory(L"\\sibling");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(RunPagingWriteRenameRace(fs, mount, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunPagingReadFaultRace(fs, mount, timeout_ms));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct OplockCase {
  const char *name;
  const wchar_t *suffix;
  DWORD level;
  uint8_t fill;
};

void MapFaultAndFlushWorker(
    const std::shared_ptr<fstest::core::UniqueHandle> &file_h, uint8_t fill,
    const std::shared_ptr<std::atomic<bool>> &io_ok,
    const std::shared_ptr<std::atomic<DWORD>> &flush_err) {
  fstest::core::UniqueHandle sec(::CreateFileMappingW(
      file_h->get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  if (!sec.valid()) {
    flush_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  if (!view.valid()) {
    flush_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  const auto *src = static_cast<const uint8_t *>(view.get());
  for (DWORD i = 0; i < kFileSize; ++i) {
    if (src[i] != 0x5Au) {
      return;
    }
  }
  std::memset(view.get(), fill, kFileSize);
  ::SetLastError(ERROR_SUCCESS);
  if (::FlushViewOfFile(view.get(), kFileSize) == FALSE) {
    flush_err->store(::GetLastError(), std::memory_order_release);
    return;
  }
  io_ok->store(true, std::memory_order_release);
}

void RunOplockDirectoryWatcherCase(const std::shared_ptr<ControllableFs> &fs,
                                   const ScopedMount &mount,
                                   const std::wstring &watch_path,
                                   const OplockCase &tc, DWORD timeout_ms) {
  SCOPED_TRACE(tc.name);
  const std::wstring rel = std::wstring(L"watch\\op_") + tc.suffix + L".bin";
  const std::wstring key = ControllableFs::NormalizeKey(L"\\" + rel);
  const std::wstring full = mount.Path(rel);

  auto file_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      full.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(file_h->valid());

  // Drop any pages cached by a post-create minifilter scan during CreateFileW
  // (DokanDispatchSetInformation calls DokanFlushAndPurgeFcb on
  // FileEndOfFileInformation) so the worker's mapped read faults from Dokan
  // while the oplock and directory watcher are active.
  FILE_END_OF_FILE_INFO eof_info{};
  eof_info.EndOfFile.QuadPart = kFileSize;
  ASSERT_NE(::SetFileInformationByHandle(file_h->get(), FileEndOfFileInfo,
                                         &eof_info, sizeof(eof_info)),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  // Open a fresh watcher handle after FileEndOfFileInfo so FsRtl's per-handle
  // notify buffer cannot replay the size-reset event from this iteration.
  fstest::core::UniqueHandle watch_dir(::CreateFileW(
      watch_path.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_dir.valid());
  AsyncIoGuard watch_guard{watch_dir.get(),
                           std::make_unique<AsyncBufferState>(4096)};
  ASSERT_TRUE(watch_guard.state->event.valid());
  ASSERT_NE(::ReadDirectoryChangesW(
                watch_dir.get(), watch_guard.state->buf.data(),
                static_cast<DWORD>(watch_guard.state->buf.size()),
                /*bWatchSubtree=*/FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE |
                    FILE_NOTIFY_CHANGE_LAST_WRITE,
                nullptr, &watch_guard.state->ov, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  watch_guard.state->pending = true;

  AsyncIoGuard oplock_guard{
      file_h->get(),
      std::make_unique<AsyncBufferState>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER))};
  ASSERT_TRUE(oplock_guard.state->event.valid());
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = tc.level;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  DWORD returned = 0;
  ::SetLastError(ERROR_SUCCESS);
  ASSERT_EQ(
      ::DeviceIoControl(file_h->get(), FSCTL_REQUEST_OPLOCK, &in_buf,
                        sizeof(in_buf), oplock_guard.state->buf.data(),
                        static_cast<DWORD>(oplock_guard.state->buf.size()),
                        &returned, &oplock_guard.state->ov),
      FALSE);
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  oplock_guard.state->pending = true;

  // Install paging hooks only after the oplock is granted so a post-create
  // filter read during CreateFileW cannot stall on read_gate before the worker
  // starts.
  auto read_gate = CallbackGate::Create(timeout_ms);
  auto write_gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(read_gate->valid() && write_gate->valid());
  fs->TrackGate(read_gate);
  fs->TrackGate(write_gate);
  auto read_parked = std::make_shared<std::atomic<bool>>(false);
  auto write_parked = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kRead, [read_gate, read_parked, key](const OpContext &ctx,
                                                         NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
        ctx.normalized_path == key &&
        !read_parked->exchange(true, std::memory_order_acq_rel)) {
      read_gate->Enter();
    }
    return false;
  });
  fs->SetHook(FsOp::kWrite, [write_gate, write_parked, key](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
        ctx.normalized_path == key &&
        !write_parked->exchange(true, std::memory_order_acq_rel)) {
      write_gate->Enter();
    }
    return false;
  });

  auto io_ok = std::make_shared<std::atomic<bool>>(false);
  auto flush_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  const uint8_t fill = tc.fill;
  ScopedWorker worker(timeout_ms);
  GateReleaseGuard rd_guard{read_gate};
  GateReleaseGuard wr_guard{write_gate};
  ASSERT_TRUE(worker.Start([file_h, fill, io_ok, flush_err] {
    MapFaultAndFlushWorker(file_h, fill, io_ok, flush_err);
  }));

  ASSERT_TRUE(read_gate->WaitForEntries(1, timeout_ms));
  EXPECT_EQ(::WaitForSingleObject(oplock_guard.state->event.get(), 0),
            WAIT_TIMEOUT);
  read_gate->ReleaseAll();
  EXPECT_TRUE(read_gate->WaitForDrain(timeout_ms));

  ASSERT_TRUE(write_gate->WaitForEntries(1, timeout_ms));
  EXPECT_EQ(::WaitForSingleObject(oplock_guard.state->event.get(), 0),
            WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(watch_guard.state->event.get(), 0),
            WAIT_TIMEOUT);
  write_gate->ReleaseAll();
  EXPECT_TRUE(write_gate->WaitForDrain(timeout_ms));

  ASSERT_TRUE(worker.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_EQ(flush_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_TRUE(io_ok->load(std::memory_order_acquire));
  EXPECT_EQ(::WaitForSingleObject(oplock_guard.state->event.get(), 0),
            WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(watch_guard.state->event.get(), 0),
            WAIT_TIMEOUT);

  oplock_guard.CancelAndDrain();
  file_h->reset();
  watch_guard.CancelAndDrain();

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\" + rel, &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, tc.fill));
}

TEST(PagingAndFcbLockSuite, SlowPagingIoUnderOplocksAndDirectoryWatcher) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedDirectory(L"\\watch");

  const std::array<OplockCase, 3> cases = {{
      {"R", L"R", OPLOCK_LEVEL_CACHE_READ, 0xA1u},
      {"RH", L"RH", OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE, 0xB2u},
      {"RW", L"RW", OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE, 0xC3u},
  }};
  for (const auto &tc : cases) {
    fs->SeedFile(std::wstring(L"\\watch\\op_") + tc.suffix + L".bin",
                 std::vector<uint8_t>(kFileSize, 0x5Au));
  }

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring watch_path = mount.Path(L"watch");
  for (const auto &tc : cases) {
    ASSERT_NO_FATAL_FAILURE(
        RunOplockDirectoryWatcherCase(fs, mount, watch_path, tc, timeout_ms));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunConcurrentDeleteCleanupCase(const std::shared_ptr<ControllableFs> &fs,
                                    const ScopedMount &mount, bool is_dir,
                                    bool use_disposition, int handle_count,
                                    int case_id, DWORD timeout_ms) {
  const std::wstring rel = (is_dir ? L"del_dir_" : L"del_file_") +
                           std::to_wstring(handle_count) + L"_" +
                           std::to_wstring(case_id);
  const std::wstring key = ControllableFs::NormalizeKey(L"\\" + rel);
  const std::wstring full = mount.Path(rel);
  if (is_dir) {
    fs->SeedDirectory(L"\\" + rel);
  } else {
    fs->SeedFile(L"\\" + rel, {'d', 'e', 'l'});
  }

  const DWORD base_flags =
      is_dir ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
  std::vector<std::shared_ptr<fstest::core::UniqueHandle>> handles;
  handles.reserve(static_cast<size_t>(handle_count));
  for (int i = 0; i < handle_count; ++i) {
    const DWORD flags = (i == 0 && !use_disposition)
                            ? (base_flags | FILE_FLAG_DELETE_ON_CLOSE)
                            : base_flags;
    const DWORD access =
        (i == 0) ? (DELETE | FILE_READ_ATTRIBUTES) : FILE_READ_ATTRIBUTES;
    auto h = std::make_shared<fstest::core::UniqueHandle>(
        ::CreateFileW(full.c_str(), access, kShareAll, nullptr, OPEN_EXISTING,
                      flags, nullptr));
    ASSERT_TRUE(h->valid())
        << "i=" << i << " " << fstest::core::FormatWin32Error(::GetLastError());
    handles.push_back(std::move(h));
  }
  if (use_disposition) {
    FILE_DISPOSITION_INFO disp{};
    disp.DeleteFile = TRUE;
    ASSERT_NE(::SetFileInformationByHandle(
                  handles[0]->get(), FileDispositionInfo, &disp, sizeof(disp)),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  // Cap parked callbacks at the active pull-thread count so 2-vCPU runners do
  // not stall waiting for entries queued behind occupied pull threads.
  const int park_target = std::min(handle_count - 1, ComputePullThreadCount());
  auto gate = CallbackGate::Create(timeout_ms);
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto entered_count = std::make_shared<std::atomic<int>>(0);
  fs->ClearCleanupRecords();
  fs->SetHook(FsOp::kCleanup, [gate, entered_count, park_target, key](
                                  const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == key) {
      const int idx = entered_count->fetch_add(1, std::memory_order_acq_rel);
      if (idx < park_target) {
        gate->Enter();
      }
    }
    return false;
  });

  auto barrier = std::make_shared<SyncBarrier>(handle_count);
  std::vector<ScopedWorker> workers;
  struct CleanupGuards {
    std::shared_ptr<SyncBarrier> b;
    std::shared_ptr<CallbackGate> g;
    ~CleanupGuards() {
      if (b != nullptr) {
        b->Abort();
      }
      if (g != nullptr) {
        g->ReleaseAll();
      }
    }
  } guards{barrier, gate};

  workers.reserve(static_cast<size_t>(handle_count));
  for (int i = 0; i < handle_count; ++i) {
    workers.emplace_back(timeout_ms);
    auto h = handles[static_cast<size_t>(i)];
    ASSERT_TRUE(workers.back().Start([barrier, h] {
      if (!barrier->ArriveAndWait()) {
        return;
      }
      h->reset();
    }));
  }
  handles.clear();

  ASSERT_TRUE(gate->WaitForEntries(park_target, timeout_ms))
      << "park_target=" << park_target << " observed=" << gate->EnteredCount();
  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  for (auto &w : workers) {
    ASSERT_TRUE(w.Join(timeout_ms));
  }
  fs->ClearHooks();

  const auto records = fs->SnapshotCleanupRecords();
  int matching = 0;
  int delete_pending_count = 0;
  for (const auto &rec : records) {
    if (ControllableFs::NormalizeKey(rec.path) == key) {
      ++matching;
      if (rec.delete_pending) {
        ++delete_pending_count;
      }
    }
  }
  EXPECT_EQ(matching, handle_count);
  EXPECT_EQ(delete_pending_count, 1);
  EXPECT_EQ(::GetFileAttributesW(full.c_str()), INVALID_FILE_ATTRIBUTES);
}

TEST(PagingAndFcbLockSuite, ConcurrentCloseDeliversDeleteOnCloseOnce) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Deterministic 2-handle check: park handle 0 (carrying DELETE_ON_CLOSE) in
  // Cleanup and close handle 1 while handle 0 is still parked; verify handle 0
  // did not observe DeletePending and handle 1 did.
  {
    fs->SeedFile(L"\\staggered_del.bin", {'s'});
    const std::wstring full = mount.Path(L"staggered_del.bin");
    auto h0 = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
        full.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    auto h1 = std::make_shared<fstest::core::UniqueHandle>(
        ::CreateFileW(full.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h0->valid() && h1->valid());

    auto gate = CallbackGate::Create(timeout_ms);
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    auto seq = std::make_shared<std::atomic<int>>(0);
    auto first_del = std::make_shared<std::atomic<int>>(-1);
    auto second_del = std::make_shared<std::atomic<int>>(-1);
    fs->SetHook(FsOp::kCleanup, [gate, seq, first_del, second_del](
                                    const OpContext &ctx, NTSTATUS *) {
      if (ctx.normalized_path == L"\\STAGGERED_DEL.BIN") {
        const int del =
            (ctx.file_info != nullptr && ctx.file_info->DeletePending != FALSE)
                ? 1
                : 0;
        const int idx = seq->fetch_add(1, std::memory_order_acq_rel);
        if (idx == 0) {
          first_del->store(del, std::memory_order_release);
          gate->Enter();
        } else if (idx == 1) {
          second_del->store(del, std::memory_order_release);
        }
      }
      return false;
    });

    ScopedWorker w0(timeout_ms);
    GateReleaseGuard release_guard{gate};
    ASSERT_TRUE(w0.Start([h0] { h0->reset(); }));
    h0.reset();
    ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
    EXPECT_EQ(first_del->load(std::memory_order_acquire), 0);

    // Second close runs while the first cleanup remains parked in user mode.
    h1->reset();
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    ASSERT_TRUE(w0.Join(timeout_ms));
    fs->ClearHooks();
    EXPECT_EQ(second_del->load(std::memory_order_acquire), 1);
    EXPECT_EQ(::GetFileAttributesW(full.c_str()), INVALID_FILE_ATTRIBUTES);
  }

  int case_id = 0;
  for (const bool is_dir : {false, true}) {
    for (const bool use_disp : {false, true}) {
      for (const int k : {2, 4, 8}) {
        SCOPED_TRACE(std::string(is_dir ? "dir" : "file") + "/" +
                     (use_disp ? "disposition" : "delete_on_close") +
                     "/K=" + std::to_string(k));
        ASSERT_NO_FATAL_FAILURE(RunConcurrentDeleteCleanupCase(
            fs, mount, is_dir, use_disp, k, case_id++, timeout_ms));
      }
    }
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

uint64_t LiveFcbCount(const VolumeMetricsSnapshot &m) noexcept {
  return (m.fcb_allocations >= m.fcb_deletions)
             ? (m.fcb_allocations - m.fcb_deletions)
             : 0;
}

bool PollForFcbReclamation(std::wstring_view device_name, uint64_t min_del,
                           uint64_t max_live, DWORD timeout_ms,
                           VolumeMetricsSnapshot *after_out,
                           std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    if (!QueryVolumeMetricsRaw(device_name, after_out, timeout_ms, error_out)) {
      return false;
    }
    if (after_out->fcb_deletions > min_del &&
        after_out->fcb_allocations >= after_out->fcb_deletions &&
        LiveFcbCount(*after_out) <= max_live) {
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      return true;
    }
    WaitBoundedMs(static_cast<DWORD>(std::min<ULONGLONG>(50, deadline - now)));
  }
}

TEST(PagingAndFcbLockSuite, DokanRenameFcbAvlLifetimeStress) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int iters = GetTestConfig().rename_iters;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  VolumeMetricsSnapshot before_metrics{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(device_name, &before_metrics, timeout_ms, &error))
      << error;

  const std::wstring path_a = mount.Path(L"rn_a.bin");
  const std::wstring path_b = mount.Path(L"rn_b.bin");
  const std::wstring path_c = mount.Path(L"rn_c.bin");
  const std::wstring path_d = mount.Path(L"rn_d.bin");
  const std::wstring nt_b = Win32DrivePathToNtPath(path_b);
  const std::wstring nt_c = Win32DrivePathToNtPath(path_c);
  const std::wstring nt_d = Win32DrivePathToNtPath(path_d);
  const ULONG kPosixReplace = fstest::nt::kFileRenameReplaceIfExists |
                              fstest::nt::kFileRenamePosixSemantics;

  auto write_seed = [](const std::wstring &p, uint8_t tag) {
    fstest::core::UniqueHandle h(
        ::CreateFileW(p.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      return false;
    }
    std::array<uint8_t, 64> buf{};
    buf.fill(tag);
    DWORD written = 0;
    return ::WriteFile(h.get(), buf.data(), static_cast<DWORD>(buf.size()),
                       &written, nullptr) != FALSE &&
           written == buf.size();
  };

  std::vector<fstest::core::UniqueHandle> retained;
  for (int i = 0; i < iters; ++i) {
    SCOPED_TRACE("iter=" + std::to_string(i));
    const auto tag = static_cast<uint8_t>((i & 0x7F) + 1);
    ASSERT_TRUE(write_seed(path_a, tag));
    ASSERT_TRUE(write_seed(path_b, static_cast<uint8_t>(tag + 1)));
    ASSERT_TRUE(write_seed(path_c, static_cast<uint8_t>(tag + 2)));

    // Keep open handles to targets B and C so DokanRenameFcb detaches their
    // FCBs (ReplacedByRename = TRUE) instead of freeing them immediately.
    fstest::core::UniqueHandle hb(::CreateFileW(
        path_b.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    fstest::core::UniqueHandle hc(::CreateFileW(
        path_c.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(hb.valid() && hc.valid());

    // Also seed a cached FCB at path_d on the first iteration (subsequent
    // iterations replace the live retained path_d via POSIX rename).
    if (i == 0) {
      ASSERT_TRUE(write_seed(path_d, static_cast<uint8_t>(tag + 3)));
    }

    fstest::core::UniqueHandle ha(
        ::CreateFileW(path_a.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(ha.valid());
    const auto r1 =
        fstest::core::SetRenameInfoEx(ha.get(), nt_b, nullptr, kPosixReplace);
    ASSERT_EQ(r1.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(r1.status);
    const auto r2 =
        fstest::core::SetRenameInfoEx(ha.get(), nt_c, nullptr, kPosixReplace);
    ASSERT_EQ(r2.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(r2.status);
    ha.reset();

    // Re-rename a displaced handle back into the namespace to test clearing
    // ReplacedByRename on re-insertion (DokanRenameFcb in sys/util/fcb.c).
    const auto r3 =
        fstest::core::SetRenameInfoEx(hb.get(), nt_d, nullptr, kPosixReplace);
    ASSERT_EQ(r3.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(r3.status);

    // Exercise query and write on every surviving displaced/re-inserted handle.
    for (HANDLE h : {hb.get(), hc.get()}) {
      BY_HANDLE_FILE_INFORMATION info{};
      EXPECT_NE(::GetFileInformationByHandle(h, &info), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      DWORD written = 0;
      const uint8_t marker = 0xEEu;
      LARGE_INTEGER zero{};
      EXPECT_NE(::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN), FALSE);
      EXPECT_NE(::WriteFile(h, &marker, 1, &written, nullptr), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
    }

    retained.push_back(std::move(hb));
    retained.push_back(std::move(hc));
    if (retained.size() > 8) {
      retained.erase(retained.begin(), retained.begin() + 2);
    }

    // Standard FileRenameInformation overwrite over the GC-cached path_c entry.
    ASSERT_TRUE(write_seed(path_a, tag));
    EXPECT_NE(::MoveFileExW(path_a.c_str(), path_c.c_str(),
                            MOVEFILE_REPLACE_EXISTING),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_NE(::DeleteFileW(path_c.c_str()), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  // Keep the final retained displaced handles alive across one full default
  // 2000 ms FCB GC interval before querying and closing them.
  WaitBoundedMs(kGcWaitMs);
  for (const auto &h : retained) {
    BY_HANDLE_FILE_INFORMATION info{};
    EXPECT_NE(::GetFileInformationByHandle(h.get(), &info), FALSE);
  }
  VolumeMetricsSnapshot mid_metrics{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(device_name, &mid_metrics, timeout_ms, &error))
      << error;
  retained.clear();
  EXPECT_NE(::DeleteFileW(path_d.c_str()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  // Wait for final displaced/cached FCBs to reclaim back near baseline.
  const uint64_t live_before = LiveFcbCount(before_metrics);
  constexpr uint64_t kAllowedLiveSlack = 8;
  VolumeMetricsSnapshot after_metrics{};
  ASSERT_TRUE(PollForFcbReclamation(device_name, mid_metrics.fcb_deletions,
                                    live_before + kAllowedLiveSlack, timeout_ms,
                                    &after_metrics, &error))
      << error;
  EXPECT_GT(after_metrics.fcb_allocations, before_metrics.fcb_allocations);
  EXPECT_GT(after_metrics.fcb_deletions, before_metrics.fcb_deletions);
  EXPECT_GT(after_metrics.fcb_deletions, mid_metrics.fcb_deletions);
  EXPECT_GE(after_metrics.fcb_allocations, after_metrics.fcb_deletions);
  EXPECT_LE(LiveFcbCount(after_metrics), live_before + kAllowedLiveSlack)
      << "alloc=" << after_metrics.fcb_allocations
      << " del=" << after_metrics.fcb_deletions
      << " live_before=" << live_before
      << " gc_passes=" << after_metrics.normal_gc_passes;

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct WriteStatusCase {
  const char *name;
  NTSTATUS status;
  DWORD win32_error;
};

constexpr std::array<WriteStatusCase, 4> kWriteStatusCases = {{
    {"STATUS_DISK_FULL", STATUS_DISK_FULL, ERROR_DISK_FULL},
    {"STATUS_IO_DEVICE_ERROR", STATUS_IO_DEVICE_ERROR, ERROR_IO_DEVICE},
    {"STATUS_ACCESS_DENIED", STATUS_ACCESS_DENIED, ERROR_ACCESS_DENIED},
    {"STATUS_MEDIA_WRITE_PROTECTED", STATUS_MEDIA_WRITE_PROTECTED,
     ERROR_WRITE_PROTECT},
}};

void RunNonPagingWriteFailures(const std::shared_ptr<ControllableFs> &fs,
                               const ScopedMount &mount) {
  const std::wstring direct_p = mount.Path(L"direct_err.bin");
  fstest::core::UniqueHandle dh(
      ::CreateFileW(direct_p.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(dh.valid());
  VirtualBuffer buf(kBlockSize);
  ASSERT_NE(buf.ptr, nullptr);

  for (const auto &tc : kWriteStatusCases) {
    SCOPED_TRACE(std::string("non_paging/") + tc.name);
    const NTSTATUS injected = tc.status;
    fs->SetHook(FsOp::kWrite, [injected](const OpContext &ctx, NTSTATUS *st) {
      if (ctx.file_info != nullptr && ctx.file_info->PagingIo == FALSE &&
          ctx.normalized_path == L"\\DIRECT_ERR.BIN") {
        *st = injected;
        return true;
      }
      return false;
    });
    LARGE_INTEGER zero{};
    ASSERT_NE(::SetFilePointerEx(dh.get(), zero, nullptr, FILE_BEGIN), FALSE);
    DWORD written = 0;
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(::WriteFile(dh.get(), buf.ptr, kBlockSize, &written, nullptr),
              FALSE);
    EXPECT_EQ(::GetLastError(), tc.win32_error);
  }
  fs->ClearHooks();
  ASSERT_NO_FATAL_FAILURE(AssertDirectWriteAndRead(dh.get(), 0x7Au));
}

void RunPagingWriteFailures(const std::shared_ptr<ControllableFs> &fs,
                            const ScopedMount &mount) {
  for (size_t i = 0; i < kWriteStatusCases.size(); ++i) {
    const auto &tc = kWriteStatusCases[i];
    SCOPED_TRACE(std::string("paging/") + tc.name);
    const std::wstring rel = L"paging_err_" + std::to_wstring(i) + L".bin";
    const std::wstring key = ControllableFs::NormalizeKey(L"\\" + rel);
    fs->SeedFile(L"\\" + rel, std::vector<uint8_t>(kFileSize, 0x20u));

    auto injected_hits = std::make_shared<std::atomic<int>>(0);
    const NTSTATUS injected = tc.status;
    fs->SetHook(FsOp::kWrite, [injected, key, injected_hits](
                                  const OpContext &ctx, NTSTATUS *st) {
      if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
          ctx.normalized_path == key) {
        injected_hits->fetch_add(1, std::memory_order_acq_rel);
        *st = injected;
        return true;
      }
      return false;
    });

    const std::wstring full = mount.Path(rel);
    fstest::core::UniqueHandle mh(
        ::CreateFileW(full.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(mh.valid());
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        mh.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
    ASSERT_TRUE(sec.valid());
    fstest::core::UniqueViewOfFile view(::MapViewOfFile(
        sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
    ASSERT_TRUE(view.valid());
    std::memset(view.get(), 0x99u, kFileSize);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL flushed = ::FlushViewOfFile(view.get(), kFileSize);
    const DWORD err = ::GetLastError();
    view.reset();
    sec.reset();
    fs->ClearHooks();
    mh.reset();

    EXPECT_GE(injected_hits->load(std::memory_order_acquire), 1);
    EXPECT_EQ(flushed, FALSE);
    EXPECT_EQ(err, tc.win32_error) << fstest::core::FormatWin32Error(err);
  }
}

bool CleanupEventMatchesKey(const EVENT_CONTEXT *ev, ULONG_PTR bytes_received,
                            std::wstring_view want_key) {
  const size_t name_offset =
      FIELD_OFFSET(EVENT_CONTEXT, Operation.Cleanup.FileName[0]);
  if (bytes_received < name_offset) {
    return false;
  }
  const size_t avail = static_cast<size_t>(bytes_received) - name_offset;
  const size_t name_bytes = ev->Operation.Cleanup.FileNameLength;
  if (name_bytes > avail || (name_bytes % sizeof(wchar_t)) != 0) {
    return false;
  }
  std::wstring_view raw_name(ev->Operation.Cleanup.FileName,
                             name_bytes / sizeof(wchar_t));
  while (!raw_name.empty() && raw_name.back() == L'\0') {
    raw_name.remove_suffix(1);
  }
  return ControllableFs::NormalizeKey(raw_name) == want_key;
}

struct RawCleanupPumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  std::atomic<bool> stop{false};
  std::atomic<bool> cleanup_injected{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  DWORD timeout_ms = 0;
};

struct SessionReleaseGuard {
  RawDriverSession *session = nullptr;
  std::shared_ptr<std::atomic<bool>> stop;
  DWORD timeout_ms = 0;
  bool released = false;

  void ReleaseNow() noexcept {
    if (stop != nullptr) {
      stop->store(true, std::memory_order_release);
    }
    if (session != nullptr && !released) {
      released = session->Release(timeout_ms);
    }
  }
  ~SessionReleaseGuard() { ReleaseNow(); }
};

void RunRawCleanupPump(const std::shared_ptr<RawCleanupPumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0);
  EVENT_INFORMATION reply{};
  const void *in_ptr = nullptr;
  ULONG in_size = 0;
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      st->last_status.store(res.status, std::memory_order_release);
      st->last_timed_out.store(res.timed_out, std::memory_order_release);
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data());
    reply = EVENT_INFORMATION{};
    reply.SerialNumber = ev->SerialNumber;
    reply.Context = 1;
    if (ev->MajorFunction == kIrpMjClose) {
      // IRP_MJ_CLOSE does not register a pending IRP entry to complete.
      continue;
    }
    if (ev->MajorFunction == kIrpMjCreate) {
      reply.Status = STATUS_SUCCESS;
      reply.Operation.Create.Information =
          static_cast<ULONG>(fstest::nt::kFileOpened);
    } else if (ev->MajorFunction == kIrpMjCleanup &&
               CleanupEventMatchesKey(ev, res.information, L"\\CLEANUP.BIN") &&
               !st->cleanup_injected.load(std::memory_order_acquire)) {
      reply.Status = STATUS_IO_DEVICE_ERROR;
      const FsctlOutcome ack =
          SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &reply,
                           sizeof(reply), nullptr, 0, st->timeout_ms);
      if (ack.ok()) {
        st->cleanup_injected.store(true, std::memory_order_release);
      }
      continue;
    } else if (ev->MajorFunction == kIrpMjCleanup) {
      reply.Status = STATUS_SUCCESS;
    } else {
      reply.Status = STATUS_NOT_IMPLEMENTED;
    }
    in_ptr = &reply;
    in_size = sizeof(reply);
  }
  if (in_ptr != nullptr) {
    static_cast<void>(SendFsctlBounded(st->disk.get(),
                                       FSCTL_EVENT_PROCESS_N_PULL, in_ptr,
                                       in_size, nullptr, 0, st->timeout_ms));
  }
}

// Injects a failing NTSTATUS directly into DokanCompleteCleanup (in
// sys/cleanup.c) via RawDriverSession, because DOKAN_OPERATIONS::Cleanup has a
// void return type.
void RunRawCleanupStatusSubcase(DWORD timeout_ms) {
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  // Open the raw disk device object with attribute-only access (matching Win32
  // CreateFileW(..., 0, ...) in DokanCreateFileSystem) so the I/O manager
  // routes FSCTLs to the DCB (DokanDiskUserFsRequest) instead of traversing the
  // VPB to the VCB.
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto opened_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<RawCleanupPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                      /*bInitialState=*/FALSE, nullptr));
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid());

  ScopedWorker pump(timeout_ms);
  // Stop and release the session before ~ScopedWorker() joins so an early
  // ASSERT return unblocks FSCTL_EVENT_PROCESS_N_PULL immediately.
  SessionReleaseGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawCleanupPump(st); }));

  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  const std::wstring nt_file =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\cleanup.bin";
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!st->cleanup_injected.load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    auto h = OpenNtObject(nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    if (h.ok()) {
      h.value->reset();
    }
    if (!st->cleanup_injected.load(std::memory_order_acquire)) {
      WaitBoundedMs(10);
    }
  }
  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_TRUE(st->cleanup_injected.load(std::memory_order_acquire))
      << "Raw pump never injected failing reply for \\cleanup.bin (last_status="
      << fstest::core::FormatNtStatus(
             st->last_status.load(std::memory_order_acquire))
      << ", timed_out=" << st->last_timed_out.load(std::memory_order_acquire)
      << ")";
  ASSERT_TRUE(release_guard.released);
  slot_guard.Disarm();
}

TEST(PagingAndFcbLockSuite, CallbackFailureStatusPathsRemainClean) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  {
    auto fs = ControllableFs::Create();
    fs->SeedFile(L"\\direct_err.bin", std::vector<uint8_t>(kBlockSize, 0x10u));
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    ASSERT_NO_FATAL_FAILURE(RunNonPagingWriteFailures(fs, mount));
    ASSERT_NO_FATAL_FAILURE(RunPagingWriteFailures(fs, mount));
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
  ASSERT_NO_FATAL_FAILURE(RunRawCleanupStatusSubcase(timeout_ms));
}

// Known dokan3.sys root-FCB poisoning bug tracked as GAP-10 (#1459) in
// baselines/dokan_driver.json: DokanDispatchCleanup transfers
// DOKAN_DELETE_ON_CLOSE to DOKAN_FCB_STATE_DELETE_PENDING on the volume root
// FCB, poisoning subsequent opens with STATUS_DELETE_PENDING.
TEST(PagingAndFcbLockSuite, VolumeRootDeleteOnCloseDoesNotPoisonRootFcb) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RootDocVol");

  ScopedMount mount;
  MountConfig cfg;
  // Enable alternate stream syntax so \::$INDEX_ALLOCATION and
  // \:$I30:$INDEX_ALLOCATION reach FCB lookup and user-mode CreateFile.
  cfg.extra_options = DOKAN_OPTION_ALT_STREAM;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_GE(mount.mount_point().size(), 2u);
  const std::wstring nt_drive = L"\\??\\" + mount.mount_point().substr(0, 2);
  const std::wstring root_nt = nt_drive + L"\\";

  struct RootAliasCase {
    const char *name;
    const wchar_t *suffix;
  };
  const std::array<RootAliasCase, 3> cases = {{
      {"root", L"\\"},
      {"root_index_allocation", L"\\::$INDEX_ALLOCATION"},
      {"root_i30_index_allocation", L"\\:$I30:$INDEX_ALLOCATION"},
  }};

  for (size_t i = 0; i < cases.size(); ++i) {
    const auto &tc = cases[i];
    SCOPED_TRACE(tc.name);
    fs->ClearCleanupRecords();

    const std::wstring alias_nt = nt_drive + tc.suffix;

    // Hold a sibling FILE_READ_ATTRIBUTES handle on the root (and on the
    // specific alias when distinct) so the kernel FCB stays pinned across close
    // instead of resetting OpenCount to 0.
    auto root_pin =
        OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(root_pin.ok()) << fstest::core::FormatNtStatus(root_pin.status);
    fstest::core::UniqueHandle alias_pin;
    if (alias_nt != root_nt) {
      auto pin =
          OpenNtObject(alias_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                       FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      ASSERT_TRUE(pin.ok()) << fstest::core::FormatNtStatus(pin.status);
      alias_pin = std::move(*pin.value);
    }

    auto doc_open = OpenNtObject(
        alias_nt, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE |
            FILE_SYNCHRONOUS_IO_NONALERT);
    // Accept either STATUS_SUCCESS (suppressing DOKAN_DELETE_ON_CLOSE on the
    // root FCB) or STATUS_CANNOT_DELETE (WDK FastFAT / [MS-FSA] create-time
    // rejection of root FILE_DELETE_ON_CLOSE).
    ASSERT_TRUE(doc_open.status == STATUS_SUCCESS ||
                doc_open.status == STATUS_CANNOT_DELETE)
        << fstest::core::FormatNtStatus(doc_open.status);
    if (doc_open.ok()) {
      doc_open.value->reset();
    }

    // Immediately re-open the tested root path, re-open "\", and create a child
    // file while the sibling pin holds the FCB alive.
    auto reopen_alias =
        OpenNtObject(alias_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(reopen_alias.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(reopen_alias.status);
    if (reopen_alias.ok()) {
      reopen_alias.value->reset();
    }

    auto reopen_root =
        OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(reopen_root.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(reopen_root.status);
    if (reopen_root.ok()) {
      reopen_root.value->reset();
    }

    const std::wstring child_path = mount.Path(L"after_root_doc.txt");
    fstest::core::UniqueHandle child(
        ::CreateFileW(child_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(child.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    child.reset();

    // Release sibling pins so last-handle Cleanup also runs and is audited for
    // spurious DeletePending == TRUE on the volume root.
    alias_pin.reset();
    root_pin.value->reset();

    for (const auto &rec : fs->SnapshotCleanupRecords()) {
      if (rec.node_id == 1 || ControllableFs::IsVolumeRootPath(rec.path)) {
        EXPECT_FALSE(rec.delete_pending)
            << "Cleanup reported DeletePending == TRUE for root path '"
            << fstest::core::WideToUtf8(rec.path) << "'";
      }
    }
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Known dokan3.sys FCB AllocationSize clamp gap tracked as GAP-11 (#1411) in
// baselines/dokan_driver.json: DokanCompleteQueryInformation copies
// AllocationSize = 0 verbatim into AdvancedFCBHeader.AllocationSize, causing
// DokanCommonLockControl to skip oplock breaks for byte-range locks past offset
// 0 on zero-allocated placeholder files.
TEST(PagingAndFcbLockSuite,
     PlaceholderZeroAllocationSizeStillBreaksReadOplock) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PlaceholderVol");
  fs->SeedFile(L"\\placeholder.bin", std::vector<uint8_t>(kFileSize, 0x7Eu));
  ASSERT_TRUE(fs->SetNodeAllocationSize(L"\\placeholder.bin",
                                        DOKAN_ALLOCATION_SIZE_ZERO));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"placeholder.bin");
  fstest::core::UniqueHandle h1(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  // Populate AdvancedFCBHeader.AllocationSize via FileStandardInformation and
  // confirm userland reported AllocationSize == 0 for the 64 KiB placeholder.
  alignas(fstest::nt::kInfoBufferAlignment)
      fstest::nt::FileStandardInfo std_info{};
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS q_st = ntdll.NtQueryInformationFile(
      h1.get(), &iosb, &std_info, static_cast<ULONG>(sizeof(std_info)),
      fstest::nt::FileInfoClass::FileStandardInformation);
  ASSERT_EQ(q_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(q_st);
  ASSERT_EQ(std_info.end_of_file.QuadPart, static_cast<LONGLONG>(kFileSize));
  ASSERT_EQ(std_info.allocation_size.QuadPart, 0);

  AsyncIoGuard oplock_guard{
      h1.get(),
      std::make_unique<AsyncBufferState>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER))};
  ASSERT_TRUE(oplock_guard.state->event.valid());
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = OPLOCK_LEVEL_CACHE_READ;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  DWORD returned = 0;
  ::SetLastError(ERROR_SUCCESS);
  ASSERT_EQ(
      ::DeviceIoControl(h1.get(), FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf),
                        oplock_guard.state->buf.data(),
                        static_cast<DWORD>(oplock_guard.state->buf.size()),
                        &returned, &oplock_guard.state->ov),
      FALSE);
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  oplock_guard.state->pending = true;

  fstest::core::UniqueHandle h2(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h2.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(::WaitForSingleObject(oplock_guard.state->event.get(), 0),
            WAIT_TIMEOUT);

  // Acquiring a byte-range lock at offset 4096 (within logical EndOfFile) must
  // break handle 1's Read oplock even though AllocationSize is 0.
  constexpr DWORD kLockOffset = kBlockSize;
  constexpr DWORD kLockLength = 64u;
  OVERLAPPED lock_ov{};
  lock_ov.Offset = kLockOffset;
  ASSERT_NE(::LockFileEx(h2.get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLockLength,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  const DWORD break_rc =
      ::WaitForSingleObject(oplock_guard.state->event.get(), timeout_ms);
  if (break_rc == WAIT_OBJECT_0) {
    oplock_guard.state->pending = false;
    DWORD out_bytes = 0;
    EXPECT_NE(::GetOverlappedResult(h1.get(), &oplock_guard.state->ov,
                                    &out_bytes, /*bWait=*/FALSE),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    if (out_bytes >= sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)) {
      const auto *out = reinterpret_cast<const REQUEST_OPLOCK_OUTPUT_BUFFER *>(
          oplock_guard.state->buf.data());
      EXPECT_EQ(out->NewOplockLevel, 0u);
    }
  }
  EXPECT_EQ(break_rc, WAIT_OBJECT_0)
      << "Read oplock did not break on byte-range lock when AllocationSize == "
         "0";

  static_cast<void>(::UnlockFileEx(h2.get(), /*dwReserved=*/0, kLockLength,
                                   /*nNumberOfBytesToUnlockHigh=*/0, &lock_ov));
  h2.reset();
  oplock_guard.CancelAndDrain();
  h1.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
