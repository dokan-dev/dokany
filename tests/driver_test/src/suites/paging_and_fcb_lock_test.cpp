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
#include "harness/event_log_helpers.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/notify_helpers.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/path.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;
constexpr DWORD kFileSize = 64u * 1024u;
constexpr DWORD kBlockSize = 4096u;

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjLockControl = 0x11;
constexpr UCHAR kIrpMnLock = 0x01;
constexpr UCHAR kIrpMnUnlockSingle = 0x02;
constexpr UCHAR kIrpMjCleanup = 0x12;

bool AllBytesEqual(const std::vector<uint8_t> &buf, uint8_t value) noexcept {
  for (const uint8_t b : buf) {
    if (b != value) {
      return false;
    }
  }
  return !buf.empty();
}

bool BufferHasNotifyAction(const uint8_t *buf, DWORD bytes,
                           DWORD expected_action,
                           std::wstring_view expected_name_key) {
  std::vector<NotifyRecord> records;
  std::string error;
  if (!TryParseNotifyRecords(buf, bytes, &records, &error,
                             EmptyNotifyBehavior::kReject)) {
    ADD_FAILURE() << error;
    return false;
  }
  for (const auto &rec : records) {
    if (rec.action == expected_action &&
        rec.name.find(L'\\') == std::wstring::npos &&
        ControllableFs::NormalizeKey(rec.name) == expected_name_key) {
      return true;
    }
  }
  return false;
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
    const std::shared_ptr<fstest::core::UniqueHandle> &worker_entered,
    const std::shared_ptr<std::atomic<DWORD>> &size_err,
    const std::shared_ptr<std::atomic<LONGLONG>> &observed_alloc) {
  ::SetEvent(worker_entered->get());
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
  const auto mid_info = fstest::core::QueryStandardInfo(dirty1_h->get());
  if (mid_info.ok()) {
    observed_alloc->store(mid_info.value->allocation_size.QuadPart,
                          std::memory_order_release);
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

// Closes the file handle (dropping UncleanCount to 0) while the writable view
// is still mapped, then dirties and unmaps it so a dirty DataSectionObject
// remains alive prior to IRP_MJ_CLOSE without blocking ancestor directory
// rename under [MS-FSA] 2.1.5.15.12.
void DirtyClosedHandleUnmappedSection(const std::wstring &path, uint8_t fill) {
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle map(::CreateFileMappingW(
      h.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(map.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      map.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(view.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  h.reset();
  std::memset(view.get(), fill, kFileSize);
}

void InstallRenameRaceHooks(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<CallbackGate> &gate,
    const std::shared_ptr<std::atomic<int>> &paging_writes,
    const std::shared_ptr<std::atomic<int>> &bad_nocache,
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
  fs->SetHook(FsOp::kWrite, [gate, parked_once, paging_writes, bad_nocache,
                             dirty2_flushed](const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info == nullptr || ctx.file_info->PagingIo == FALSE) {
      return false;
    }
    if (ctx.file_info->Nocache == FALSE) {
      bad_nocache->fetch_add(1, std::memory_order_acq_rel);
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
  // Keep dirty1.bin outside \tree so RunSizeMutationWorker can hold an open
  // handle without triggering [MS-FSA] 2.1.5.15.12 open-descendant rejection.
  const std::wstring dirty1_p = mount.Path(L"dirty1.bin");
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

  // Leave dirty2.bin and mapped.bin with closed file handles (UncleanCount ==
  // 0) and dirty sections (OpenCount > 0) so \tree may be renamed while
  // FlushAllCachedFcb still pins and flushes both cached descendants.
  ASSERT_NO_FATAL_FAILURE(DirtyClosedHandleUnmappedSection(dirty2_p, 0x33u));

  fstest::core::UniqueHandle mapped_h(
      ::CreateFileW(mapped_p.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(mapped_h.valid());
  auto mapped_sec =
      std::make_shared<fstest::core::UniqueHandle>(::CreateFileMappingW(
          mapped_h.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(mapped_sec->valid());
  auto mapped_view =
      std::make_shared<fstest::core::UniqueViewOfFile>(::MapViewOfFile(
          mapped_sec->get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(mapped_view->valid());
  mapped_h.reset();
  std::memset(mapped_view->get(), 0x44u, kFileSize);

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto paging_writes = std::make_shared<std::atomic<int>>(0);
  auto bad_nocache = std::make_shared<std::atomic<int>>(0);
  auto tree_opened =
      std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
          nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  auto dirty2_flushed =
      std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
          nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(tree_opened->valid() && dirty2_flushed->valid());
  InstallRenameRaceHooks(fs, gate, paging_writes, bad_nocache, tree_opened,
                         dirty2_flushed);

  auto flush_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto rename_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto size_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto observed_alloc = std::make_shared<std::atomic<LONGLONG>>(-1);
  auto size_entered =
      std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
          nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  auto sib_stop = std::make_shared<std::atomic<bool>>(false);
  auto sib_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto sib_iters = std::make_shared<std::atomic<int>>(0);
  auto sib_ready = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(size_entered->valid() && sib_ready->valid());

  ScopedWorker flush_worker(timeout_ms);
  ScopedWorker rename_worker(timeout_ms);
  ScopedWorker size_worker(timeout_ms);
  ScopedWorker sibling_worker(timeout_ms);
  RaceStopGuard stop_guard{gate, sib_stop};

  ASSERT_TRUE(flush_worker.Start([mapped_sec, mapped_view, flush_err] {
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
  const DWORD dirty2_wait = ::WaitForSingleObject(dirty2_flushed->get(), 100);
  EXPECT_TRUE(dirty2_wait == WAIT_OBJECT_0 || dirty2_wait == WAIT_TIMEOUT)
      << "WaitForSingleObject(dirty2_flushed) failed: " << dirty2_wait;
  EXPECT_EQ(::WaitForSingleObject(rename_worker.native_handle(), 100),
            WAIT_TIMEOUT)
      << "MoveFileExW completed before releasing the stalled paging WriteFile";

  ASSERT_TRUE(
      size_worker.Start([dirty1_h, size_entered, size_err, observed_alloc] {
        RunSizeMutationWorker(dirty1_h, size_entered, size_err, observed_alloc);
      }));
  const std::wstring sib_dir = mount.Path(L"sibling");
  ASSERT_TRUE(
      sibling_worker.Start([sib_dir, sib_stop, sib_err, sib_iters, sib_ready] {
        RunSiblingCreateEnumWorker(sib_dir, sib_stop, sib_err, sib_iters,
                                   sib_ready);
      }));

  // Proves Vcb->Resource stays unblocked for sibling creates/enumerations
  // while FlushAllCachedFcb remains stalled behind the gated paging WriteFile.
  const DWORD size_rc = ::WaitForSingleObject(size_entered->get(), timeout_ms);
  const DWORD sib_rc = ::WaitForSingleObject(sib_ready->get(), timeout_ms);
  const DWORD rename_during_sib =
      ::WaitForSingleObject(rename_worker.native_handle(), 0);
  gate->ReleaseAll();
  sib_stop->store(true, std::memory_order_release);

  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(flush_worker.Join(timeout_ms));
  ASSERT_TRUE(rename_worker.Join(timeout_ms));
  ASSERT_TRUE(size_worker.Join(timeout_ms));
  ASSERT_TRUE(sibling_worker.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_EQ(bad_nocache->load(std::memory_order_acquire), 0);

  EXPECT_EQ(size_rc, WAIT_OBJECT_0)
      << "Size-mutation worker did not start while paging WriteFile stalled";
  EXPECT_EQ(sib_rc, WAIT_OBJECT_0)
      << "Sibling ops starved while paging WriteFile was stalled";
  EXPECT_EQ(rename_during_sib, WAIT_TIMEOUT)
      << "MoveFileExW finished before sibling progress completed";
  EXPECT_EQ(sib_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_EQ(flush_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_EQ(size_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_EQ(observed_alloc->load(std::memory_order_acquire),
            static_cast<LONGLONG>(kFileSize) * 2);
  // Both descendants under \tree closed their file handles before dirtying
  // (UncleanCount == 0), so renaming \tree succeeds once FlushAllCachedFcb
  // finishes (open-handle rejection is covered by
  // RenameDirectoryWithOpenCachedDescendantRejected).
  EXPECT_EQ(rename_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_GE(paging_writes->load(std::memory_order_acquire), 1);

  // Verify mapped.bin and dirty2.bin backing bytes while mapped_view stays
  // mapped (its FCB is now detached from Vcb->FcbTable onto ReplacedFcbList).
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\tree_renamed\\mapped.bin", &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, 0x44u));

  stored.clear();
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\tree_renamed\\dirty2.bin", &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, 0x33u));

  mapped_view->reset();
  mapped_sec->reset();
  dirty1_h->reset();

  stored.clear();
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\dirty1.bin", &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, 0x22u));
}

struct FaultReadState {
  std::atomic<bool> read_ok{false};
  std::atomic<DWORD> worker_err{ERROR_SUCCESS};
  std::atomic<DWORD> mismatch_offset{kFileSize};
  std::atomic<uint8_t> mismatch_byte{0};
};

void FaultReadMappedFile(const std::wstring &rf_p,
                         const std::shared_ptr<FaultReadState> &st) {
  fstest::core::UniqueHandle rf_h(
      ::CreateFileW(rf_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!rf_h.valid()) {
    st->worker_err.store(::GetLastError(), std::memory_order_release);
    return;
  }
  fstest::core::UniqueHandle rf_sec(::CreateFileMappingW(
      rf_h.get(), nullptr, PAGE_READONLY, 0, kFileSize, nullptr));
  if (!rf_sec.valid()) {
    st->worker_err.store(::GetLastError(), std::memory_order_release);
    return;
  }
  fstest::core::UniqueViewOfFile rf_view(
      ::MapViewOfFile(rf_sec.get(), FILE_MAP_READ, 0, 0, kFileSize));
  if (!rf_view.valid()) {
    st->worker_err.store(::GetLastError(), std::memory_order_release);
    return;
  }
  const auto *bytes = static_cast<const volatile uint8_t *>(rf_view.get());
  for (DWORD off = 0; off < kFileSize; ++off) {
    const uint8_t got = bytes[off];
    if (got != 0x55u) {
      st->mismatch_offset.store(off, std::memory_order_release);
      st->mismatch_byte.store(got, std::memory_order_release);
      return;
    }
  }
  st->read_ok.store(true, std::memory_order_release);
}

void RunPagingReadFaultRace(const std::shared_ptr<ControllableFs> &fs,
                            const ScopedMount &mount, DWORD timeout_ms) {
  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto parked_once = std::make_shared<std::atomic<bool>>(false);
  auto total_reads = std::make_shared<std::atomic<int>>(0);
  auto bad_nocache = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kRead, [gate, parked_once, total_reads, bad_nocache](
                               const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr &&
        ctx.normalized_path == L"\\READ_FAULT.BIN") {
      total_reads->fetch_add(1, std::memory_order_acq_rel);
      if (ctx.file_info->PagingIo != FALSE) {
        if (ctx.file_info->Nocache == FALSE) {
          bad_nocache->fetch_add(1, std::memory_order_acq_rel);
        }
        if (!parked_once->exchange(true, std::memory_order_acq_rel)) {
          gate->Enter();
        }
      }
    }
    return false;
  });

  const std::wstring rf_p = mount.Path(L"read_fault.bin");
  auto st = std::make_shared<FaultReadState>();
  ScopedWorker fault_worker(timeout_ms);
  GateReleaseGuard release_guard{gate};
  // Open, map, and fault inside the worker so any read-ahead issued during
  // MapViewOfFile blocks the worker instead of the test thread.
  ASSERT_TRUE(
      fault_worker.Start([rf_p, st] { FaultReadMappedFile(rf_p, st); }));

  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms))
      << "Paging ReadFile gate was never entered on mapped page fault "
         "(total_reads="
      << total_reads->load(std::memory_order_acquire) << ", worker_err="
      << fstest::core::FormatWin32Error(
             st->worker_err.load(std::memory_order_acquire))
      << ")";
  const std::wstring sib_p = mount.Path(L"sibling\\during_read_fault.txt");
  fstest::core::UniqueHandle sib(
      ::CreateFileW(sib_p.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_TRUE(sib.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  sib.reset();
  EXPECT_EQ(::WaitForSingleObject(fault_worker.native_handle(), 0),
            WAIT_TIMEOUT)
      << "Mapped page-fault worker finished before sibling create completed";

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(fault_worker.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_EQ(bad_nocache->load(std::memory_order_acquire), 0);
  const DWORD werr = st->worker_err.load(std::memory_order_acquire);
  EXPECT_EQ(werr, static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(werr);
  EXPECT_TRUE(st->read_ok.load(std::memory_order_acquire))
      << "mismatch at offset="
      << st->mismatch_offset.load(std::memory_order_acquire) << " got=0x"
      << std::hex
      << static_cast<unsigned>(
             st->mismatch_byte.load(std::memory_order_acquire))
      << std::dec;
}

TEST(PagingAndFcbLockSuite, SlowPagingIoRacesSubtreeRenameSiblingOpsAndSizes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedDirectory(L"\\tree");
  fs->SeedFile(L"\\dirty1.bin", std::vector<uint8_t>(kFileSize, 0x11u));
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

// Per [MS-FSA] 2.1.5.15.12, renaming a directory while descendant file handles
// stay open must fail with STATUS_ACCESS_DENIED and leave the directory
// unchanged.
TEST(PagingAndFcbLockSuite, RenameDirectoryWithOpenCachedDescendantRejected) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedDirectory(L"\\tree");
  fs->SeedFile(L"\\tree\\dirty2.bin", std::vector<uint8_t>(kFileSize, 0x12u));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  fstest::core::UniqueHandle dirty2_h;
  ASSERT_NO_FATAL_FAILURE(
      DirtyUnmappedSection(mount.Path(L"tree\\dirty2.bin"), 0x33u, &dirty2_h));
  auto rename_h = OpenNtObject(
      fstest::core::VerbatimToNtPath(mount.Path(L"tree")), DELETE | SYNCHRONIZE,
      kShareAll, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(rename_h.ok()) << fstest::core::FormatNtStatus(rename_h.status);

  const std::wstring nt_dst =
      fstest::core::VerbatimToNtPath(mount.Path(L"tree_renamed"));
  const auto res = fstest::core::SetRenameInfo(rename_h.value->get(), nt_dst,
                                               nullptr, false);
  EXPECT_EQ(res.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(res.status);
  if (res.status == STATUS_ACCESS_DENIED) {
    EXPECT_NE(::GetFileAttributesW(mount.Path(L"tree").c_str()),
              INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(::GetFileAttributesW(mount.Path(L"tree_renamed").c_str()),
              INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
  }
  rename_h.value->reset();
  dirty2_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Regression test (formerly GAP-32): IsCachedDescendantFcb must match
// descendant FCB paths using the mount's case-sensitivity policy so mapping
// \PARENT\TREE\dirty2.bin, closing its file handle (UncleanCount == 0) before
// dirtying and unmapping (leaving a dirty section prior to IRP_MJ_CLOSE), and
// renaming \parent\tree on a default case-insensitive mount (nested beneath
// \parent so neither the renamed directory FCB nor the
// SL_OPEN_TARGET_DIRECTORY parent FCB shares a case-sensitive prefix; a
// root-level rename flushes everything via targetFcb "\") flushes dirty2.bin
// before rename completes.
TEST(PagingAndFcbLockSuite,
     SubtreeRenameFlushesMixedCaseCachedDescendantBeforeClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  fs->SeedDirectory(L"\\parent");
  fs->SeedDirectory(L"\\parent\\tree");
  fs->SeedFile(L"\\parent\\tree\\dirty2.bin",
               std::vector<uint8_t>(kFileSize, 0x12u));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(DirtyClosedHandleUnmappedSection(
      mount.Path(L"PARENT\\TREE\\dirty2.bin"), 0x33u));
  std::vector<uint8_t> before;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\parent\\tree\\dirty2.bin", &before));
  if (AllBytesEqual(before, 0x33u)) {
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
    GTEST_SKIP() << "Modified page writer flushed dirty2.bin before rename";
  }

  ASSERT_NE(::MoveFileExW(mount.Path(L"parent\\tree").c_str(),
                          mount.Path(L"parent\\tree_renamed").c_str(), 0),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  std::vector<uint8_t> stored;
  ASSERT_TRUE(
      fs->ReadNodeBytes(L"\\parent\\tree_renamed\\dirty2.bin", &stored));
  EXPECT_EQ(stored.size(), kFileSize);
  EXPECT_TRUE(AllBytesEqual(stored, 0x33u));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct SiblingFlushCounts {
  std::atomic<int> child_self{0};
  std::atomic<int> child_other{0};
  std::atomic<DWORD> child_other_pid{0};
  std::atomic<int> dir2_self{0};
  std::atomic<int> dir2_other{0};
  std::atomic<int> dst2_self{0};
  std::atomic<int> dst2_other{0};
};

void RecordSiblingPagingWrite(const OpContext &ctx, DWORD self_pid,
                              SiblingFlushCounts *counts) noexcept {
  if (ctx.file_info == nullptr || ctx.file_info->PagingIo == FALSE) {
    return;
  }
  const bool is_self = (ctx.file_info->ProcessId == self_pid);
  if (ctx.normalized_path == L"\\SRC\\DIR\\CHILD.DAT") {
    if (!is_self) {
      counts->child_other_pid.store(ctx.file_info->ProcessId,
                                    std::memory_order_release);
    }
    (is_self ? counts->child_self : counts->child_other)
        .fetch_add(1, std::memory_order_acq_rel);
  } else if (ctx.normalized_path == L"\\SRC\\DIR2\\FILE.DAT") {
    (is_self ? counts->dir2_self : counts->dir2_other)
        .fetch_add(1, std::memory_order_acq_rel);
  } else if (ctx.normalized_path == L"\\DST2\\FILE.DAT") {
    (is_self ? counts->dst2_self : counts->dst2_other)
        .fetch_add(1, std::memory_order_acq_rel);
  }
}

// Verifies IsCachedDescendantFcb enforces a path component boundary on both the
// renamed source directory (\src\Dir vs. \src\Dir2\file.dat) and the
// destination parent directory (\dst vs. \dst2\file.dat), while still flushing
// a mixed-case dirty descendant (\src\DIR\child.dat) of the renamed subtree.
// Uses a cross-parent move so flushing targetFcb (\dst) does not cover \src.
TEST(PagingAndFcbLockSuite, SubtreeRenameDoesNotFlushLexicalSibling) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  auto fs = ControllableFs::Create();
  fs->SeedDirectory(L"\\src");
  fs->SeedDirectory(L"\\src\\Dir");
  fs->SeedDirectory(L"\\src\\Dir2");
  fs->SeedDirectory(L"\\dst");
  fs->SeedDirectory(L"\\dst2");
  fs->SeedFile(L"\\src\\Dir\\child.dat",
               std::vector<uint8_t>(kFileSize, 0x16u));
  fs->SeedFile(L"\\src\\Dir2\\file.dat",
               std::vector<uint8_t>(kFileSize, 0x12u));
  fs->SeedFile(L"\\dst2\\file.dat", std::vector<uint8_t>(kFileSize, 0x14u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Install the hook before dirtying any section so no background
  // modified-page-writer HandleWrite can slip past RunHook (before data_lock_)
  // prior to the pre-rename snapshot.
  auto counts = std::make_shared<SiblingFlushCounts>();
  fs->SetHook(FsOp::kWrite,
              [counts, self_pid](const OpContext &ctx, NTSTATUS *) {
                RecordSiblingPagingWrite(ctx, self_pid, counts.get());
                return false;
              });

  ASSERT_NO_FATAL_FAILURE(DirtyClosedHandleUnmappedSection(
      mount.Path(L"src\\DIR\\child.dat"), 0x55u));
  fstest::core::UniqueHandle dir2_h;
  fstest::core::UniqueHandle dst2_h;
  ASSERT_NO_FATAL_FAILURE(
      DirtyUnmappedSection(mount.Path(L"src\\Dir2\\file.dat"), 0x33u, &dir2_h));
  ASSERT_NO_FATAL_FAILURE(
      DirtyUnmappedSection(mount.Path(L"dst2\\file.dat"), 0x44u, &dst2_h));

  std::vector<uint8_t> before_child;
  std::vector<uint8_t> before_dir2;
  std::vector<uint8_t> before_dst2;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\src\\Dir\\child.dat", &before_child));
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\src\\Dir2\\file.dat", &before_dir2));
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\dst2\\file.dat", &before_dst2));
  const bool pre_flushed =
      !AllBytesEqual(before_child, 0x16u) ||
      !AllBytesEqual(before_dir2, 0x12u) ||
      !AllBytesEqual(before_dst2, 0x14u) ||
      counts->child_other.load(std::memory_order_acquire) > 0 ||
      counts->dir2_other.load(std::memory_order_acquire) > 0 ||
      counts->dst2_other.load(std::memory_order_acquire) > 0;
  if (pre_flushed) {
    const int pre_child_self =
        counts->child_self.load(std::memory_order_acquire);
    const int pre_child_other =
        counts->child_other.load(std::memory_order_acquire);
    fs->ClearHooks();
    dir2_h.reset();
    dst2_h.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
    GTEST_SKIP() << "Dirty section flushed before rename (child_self="
                 << pre_child_self << ", child_other=" << pre_child_other
                 << ")";
  }

  ASSERT_NE(::MoveFileExW(mount.Path(L"src\\Dir").c_str(),
                          mount.Path(L"dst\\Dir_moved").c_str(), 0),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  // Read backing bytes before snapshotting counters and clearing the hook (and
  // before closing sibling handles, whose IRP_MJ_CLEANUP flushes them) so any
  // background modified-page-writer flush visible in the bytes is counted.
  std::vector<uint8_t> child_after;
  std::vector<uint8_t> dir2_after;
  std::vector<uint8_t> dst2_after;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\dst\\Dir_moved\\child.dat", &child_after));
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\src\\Dir2\\file.dat", &dir2_after));
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\dst2\\file.dat", &dst2_after));
  const int child_self = counts->child_self.load(std::memory_order_acquire);
  const int child_other = counts->child_other.load(std::memory_order_acquire);
  const DWORD child_other_pid =
      counts->child_other_pid.load(std::memory_order_acquire);
  const int dir2_self = counts->dir2_self.load(std::memory_order_acquire);
  const int dir2_other = counts->dir2_other.load(std::memory_order_acquire);
  const int dst2_self = counts->dst2_self.load(std::memory_order_acquire);
  const int dst2_other = counts->dst2_other.load(std::memory_order_acquire);
  fs->ClearHooks();

  // Positive control: mixed-case descendant of \src\Dir was flushed on rename
  // on the caller's thread. Also require child_self > 0 whenever a non-caller
  // paging write hits a sibling so a FlushAllCachedFcb flush routed under a
  // non-caller ProcessId fails instead of turning into a skip.
  EXPECT_TRUE(AllBytesEqual(child_after, 0x55u));
  const bool sibling_other_flush = (dir2_other > 0 || dst2_other > 0);
  if (child_other == 0 || sibling_other_flush) {
    EXPECT_GT(child_self, 0)
        << "child_other=" << child_other
        << " child_other_pid=" << child_other_pid
        << " dir2_other=" << dir2_other << " dst2_other=" << dst2_other;
  }
  // Neither lexical sibling may be flushed by FlushAllCachedFcb.
  EXPECT_EQ(dir2_self, 0);
  EXPECT_EQ(dst2_self, 0);
  if (dir2_other == 0) {
    EXPECT_TRUE(AllBytesEqual(dir2_after, 0x12u));
  }
  if (dst2_other == 0) {
    EXPECT_TRUE(AllBytesEqual(dst2_after, 0x14u));
  }

  dir2_h.reset();
  dst2_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  if (sibling_other_flush && !HasFailure()) {
    GTEST_SKIP() << "Background writer flushed sibling during rename "
                    "(dir2_other="
                 << dir2_other << ", dst2_other=" << dst2_other << ")";
  }
  if (child_self == 0 && !HasFailure()) {
    GTEST_SKIP() << "Descendant flushed by non-caller PID during rename "
                    "(child_other="
                 << child_other << ", child_other_pid=" << child_other_pid
                 << ")";
  }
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
  AsyncRequestGuard watch_guard{watch_dir.get(),
                                std::make_unique<AsyncRequest>(kBlockSize)};
  ASSERT_TRUE(watch_guard.req->valid());
  ASSERT_NE(::ReadDirectoryChangesW(watch_dir.get(), watch_guard.req->buf.ptr,
                                    watch_guard.req->size(),
                                    /*bWatchSubtree=*/FALSE,
                                    FILE_NOTIFY_CHANGE_FILE_NAME |
                                        FILE_NOTIFY_CHANGE_SIZE |
                                        FILE_NOTIFY_CHANGE_LAST_WRITE,
                                    nullptr, &watch_guard.req->ov, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  watch_guard.req->pending = true;

  AsyncRequestGuard oplock_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(file_h->get(), tc.level, &oplock_guard));

  // Install paging hooks only after the oplock is granted so a post-create
  // filter read during CreateFileW cannot stall on read_gate before the worker
  // starts.
  auto read_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  auto write_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(read_gate->valid() && write_gate->valid());
  fs->TrackGate(read_gate);
  fs->TrackGate(write_gate);
  auto read_parked = std::make_shared<std::atomic<bool>>(false);
  auto write_parked = std::make_shared<std::atomic<bool>>(false);
  auto bad_nocache = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kRead, [read_gate, read_parked, bad_nocache, key](
                               const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
        ctx.normalized_path == key) {
      if (ctx.file_info->Nocache == FALSE) {
        bad_nocache->fetch_add(1, std::memory_order_acq_rel);
      }
      if (!read_parked->exchange(true, std::memory_order_acq_rel)) {
        read_gate->Enter();
      }
    }
    return false;
  });
  fs->SetHook(FsOp::kWrite, [write_gate, write_parked, bad_nocache, key](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
        ctx.normalized_path == key) {
      if (ctx.file_info->Nocache == FALSE) {
        bad_nocache->fetch_add(1, std::memory_order_acq_rel);
      }
      if (!write_parked->exchange(true, std::memory_order_acq_rel)) {
        write_gate->Enter();
      }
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
  EXPECT_EQ(::WaitForSingleObject(oplock_guard.req->event.get(), 0),
            WAIT_TIMEOUT);
  read_gate->ReleaseAll();
  EXPECT_TRUE(read_gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(read_gate->SafetyTimeoutCount(), 0);

  ASSERT_TRUE(write_gate->WaitForEntries(1, timeout_ms));
  EXPECT_EQ(::WaitForSingleObject(worker.native_handle(), 0), WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(oplock_guard.req->event.get(), 0),
            WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), 0),
            WAIT_TIMEOUT);
  write_gate->ReleaseAll();
  EXPECT_TRUE(write_gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(write_gate->SafetyTimeoutCount(), 0);

  ASSERT_TRUE(worker.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_EQ(bad_nocache->load(std::memory_order_acquire), 0);
  EXPECT_EQ(flush_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_TRUE(io_ok->load(std::memory_order_acquire));
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  EXPECT_EQ(::WaitForSingleObject(oplock_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);

  oplock_guard.CancelAndDrain();
  file_h->reset();

  DWORD watch_err = ERROR_SUCCESS;
  DWORD watch_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(watch_dir.get(), watch_guard.req.get(),
                                  timeout_ms, &watch_err, &watch_bytes));
  EXPECT_EQ(watch_err, static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(watch_err);
  EXPECT_EQ(static_cast<NTSTATUS>(watch_guard.req->ov.Internal),
            STATUS_SUCCESS);
  EXPECT_GT(watch_bytes, 0u);
  if (watch_err == ERROR_SUCCESS && watch_bytes > 0u) {
    const std::wstring want_name = ControllableFs::NormalizeKey(
        std::wstring(L"op_") + tc.suffix + L".bin");
    EXPECT_TRUE(BufferHasNotifyAction(watch_guard.req->bytes(), watch_bytes,
                                      FILE_ACTION_MODIFIED, want_name));
  }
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

  const std::array<OplockCase, 4> cases = {{
      {"R", L"R", OPLOCK_LEVEL_CACHE_READ, 0xA1u},
      {"RH", L"RH", OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE, 0xB2u},
      {"RW", L"RW", OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE, 0xC3u},
      {"RWH", L"RWH",
       OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE |
           OPLOCK_LEVEL_CACHE_HANDLE,
       0xD4u},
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
  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  auto entered_count = std::make_shared<std::atomic<int>>(0);
  auto close_count = std::make_shared<std::atomic<int>>(0);
  auto close_ev = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(close_ev->valid());
  ScopedClearHooks clear_hooks{fs};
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
  // Exact close_count == handle_count matches the existing normalized-path
  // Cleanup matching assumption (no unrelated external handle opens/closes the
  // freshly seeded test path during this window).
  fs->SetHook(FsOp::kClose, [close_count, close_ev, handle_count, key](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == key &&
        close_count->fetch_add(1, std::memory_order_acq_rel) + 1 >=
            handle_count) {
      ::SetEvent(close_ev->get());
    }
    return false;
  });

  auto barrier = std::make_shared<SyncBarrier>(handle_count);
  std::vector<ScopedWorker> workers;
  BarrierAbortGuard abort_guard{barrier};
  GateReleaseGuard gate_guard{gate};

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
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  for (auto &w : workers) {
    ASSERT_TRUE(w.Join(timeout_ms));
  }
  EXPECT_EQ(::WaitForSingleObject(close_ev->get(), timeout_ms), WAIT_OBJECT_0)
      << "observed closes=" << close_count->load(std::memory_order_acquire)
      << " expected=" << handle_count;
  fs->ClearHooks();
  EXPECT_EQ(close_count->load(std::memory_order_acquire), handle_count);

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
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(::GetFileAttributesW(full.c_str()), INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
  if (!is_dir) {
    std::vector<uint8_t> leftover;
    EXPECT_FALSE(fs->ReadNodeBytes(L"\\" + rel, &leftover));
  }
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

    auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
    ASSERT_TRUE(gate->valid());
    fs->TrackGate(gate);
    auto seq = std::make_shared<std::atomic<int>>(0);
    auto first_del = std::make_shared<std::atomic<int>>(-1);
    auto second_del = std::make_shared<std::atomic<int>>(-1);
    auto close_count = std::make_shared<std::atomic<int>>(0);
    auto close_ev = std::make_shared<fstest::core::UniqueHandle>(::CreateEventW(
        nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
    ASSERT_TRUE(close_ev->valid());
    ScopedClearHooks clear_hooks{fs};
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
    fs->SetHook(FsOp::kClose, [close_count, close_ev](const OpContext &ctx,
                                                      NTSTATUS *) {
      if (ctx.normalized_path == L"\\STAGGERED_DEL.BIN" &&
          close_count->fetch_add(1, std::memory_order_acq_rel) + 1 >= 2) {
        ::SetEvent(close_ev->get());
      }
      return false;
    });

    ScopedWorker w0(timeout_ms);
    GateReleaseGuard release_guard{gate};
    ASSERT_TRUE(w0.Start([h0] { h0->reset(); }));
    h0.reset();
    ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
    EXPECT_EQ(first_del->load(std::memory_order_acquire), 0);

    // New opens must fail with STATUS_DELETE_PENDING while h0's cleanup is
    // parked and h1 keeps the file alive.
    auto blocked =
        OpenNtObject(fstest::core::VerbatimToNtPath(full),
                     FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(blocked.status, STATUS_DELETE_PENDING)
        << fstest::core::FormatNtStatus(blocked.status);
    if (blocked.ok()) {
      blocked.value->reset();
    }

    // Second close runs while the first cleanup remains parked in user mode.
    h1->reset();
    gate->ReleaseAll();
    EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
    ASSERT_TRUE(w0.Join(timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(close_ev->get(), timeout_ms), WAIT_OBJECT_0)
        << "observed closes=" << close_count->load(std::memory_order_acquire);
    fs->ClearHooks();
    EXPECT_EQ(seq->load(std::memory_order_acquire), 2);
    EXPECT_EQ(close_count->load(std::memory_order_acquire), 2);
    EXPECT_EQ(second_del->load(std::memory_order_acquire), 1);
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(::GetFileAttributesW(full.c_str()), INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
    std::vector<uint8_t> leftover;
    EXPECT_FALSE(fs->ReadNodeBytes(L"\\staggered_del.bin", &leftover));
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
      if (error_out != nullptr) {
        *error_out = "Timed out waiting for FCB reclamation (alloc=" +
                     std::to_string(after_out->fcb_allocations) +
                     ", del=" + std::to_string(after_out->fcb_deletions) +
                     ", min_del=" + std::to_string(min_del) +
                     ", live=" + std::to_string(LiveFcbCount(*after_out)) +
                     ", max_live=" + std::to_string(max_live) + ", gc_passes=" +
                     std::to_string(after_out->normal_gc_passes) + ")";
      }
      return false;
    }
    WaitBoundedMs(static_cast<DWORD>(std::min<ULONGLONG>(50, deadline - now)));
  }
}

TEST(PagingAndFcbLockSuite, DokanRenameFcbAvlLifetimeStress) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int iters = GetTestConfig().rename_iters;
  auto fs = ControllableFs::Create();
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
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
  const std::wstring nt_b = fstest::core::VerbatimToNtPath(path_b);
  const std::wstring nt_c = fstest::core::VerbatimToNtPath(path_c);
  const std::wstring nt_d = fstest::core::VerbatimToNtPath(path_d);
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

    // Seed path_d once to confirm rejected re-renames of a POSIX-displaced
    // handle leave an existing target untouched.
    constexpr uint8_t kSeedTagD = 0x04u;
    if (i == 0) {
      ASSERT_TRUE(write_seed(path_d, kSeedTagD));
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

    // Re-renaming a POSIX-displaced handle must fail with STATUS_ACCESS_DENIED
    // (matching NTFS); legacy class-10 re-insertion via MarkFcbAttachedLocked
    // remains covered by RenameBaseFileEvictsGcQueuedAndLiveAdsFcbs.
    const auto r3 =
        fstest::core::SetRenameInfoEx(hb.get(), nt_d, nullptr, kPosixReplace);
    ASSERT_EQ(r3.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(r3.status);

    // Exercise query and write on every surviving displaced/re-inserted handle.
    BY_HANDLE_FILE_INFORMATION info_b{};
    BY_HANDLE_FILE_INFORMATION info_c{};
    const BOOL got_b = ::GetFileInformationByHandle(hb.get(), &info_b);
    EXPECT_NE(got_b, FALSE) << fstest::core::FormatWin32Error(::GetLastError());
    const BOOL got_c = ::GetFileInformationByHandle(hc.get(), &info_c);
    EXPECT_NE(got_c, FALSE) << fstest::core::FormatWin32Error(::GetLastError());
    if (got_b != FALSE && got_c != FALSE) {
      const uint64_t idx_b =
          (static_cast<uint64_t>(info_b.nFileIndexHigh) << 32) |
          info_b.nFileIndexLow;
      const uint64_t idx_c =
          (static_cast<uint64_t>(info_c.nFileIndexHigh) << 32) |
          info_c.nFileIndexLow;
      EXPECT_NE(idx_b, idx_c);
      EXPECT_EQ(info_b.nFileSizeHigh, 0u);
      EXPECT_EQ(info_b.nFileSizeLow, 64u);
      EXPECT_EQ(info_c.nFileSizeHigh, 0u);
      EXPECT_EQ(info_c.nFileSizeLow, 64u);
      EXPECT_EQ(info_b.nNumberOfLinks, 0u);
      EXPECT_EQ(info_c.nNumberOfLinks, 0u);
    }
    for (HANDLE h : {hb.get(), hc.get()}) {
      DWORD written = 0;
      const uint8_t marker = 0xEEu;
      LARGE_INTEGER zero{};
      EXPECT_NE(::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN), FALSE);
      EXPECT_NE(::WriteFile(h, &marker, 1, &written, nullptr), FALSE)
          << fstest::core::FormatWin32Error(::GetLastError());
      EXPECT_EQ(written, 1u);
    }
    for (const std::wstring &absent : {path_a, path_b}) {
      ::SetLastError(ERROR_SUCCESS);
      EXPECT_EQ(::GetFileAttributesW(absent.c_str()), INVALID_FILE_ATTRIBUTES);
      EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
    }
    std::vector<uint8_t> stored_c;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\rn_c.bin", &stored_c));
    EXPECT_EQ(stored_c.size(), 64u);
    EXPECT_TRUE(AllBytesEqual(stored_c, tag));
    std::array<uint8_t, 64> read_b{};
    LARGE_INTEGER zero_b{};
    DWORD read_b_len = 0;
    EXPECT_NE(::SetFilePointerEx(hb.get(), zero_b, nullptr, FILE_BEGIN), FALSE);
    EXPECT_NE(
        ::ReadFile(hb.get(), read_b.data(), static_cast<DWORD>(read_b.size()),
                   &read_b_len, nullptr),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(read_b_len, read_b.size());
    EXPECT_EQ(read_b[0], static_cast<uint8_t>(0xEEu));
    const auto b_tag = static_cast<uint8_t>(tag + 1);
    EXPECT_TRUE(std::all_of(read_b.begin() + 1, read_b.end(),
                            [b_tag](uint8_t b) { return b == b_tag; }));
    std::vector<uint8_t> stored_d;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\rn_d.bin", &stored_d));
    EXPECT_EQ(stored_d.size(), 64u);
    EXPECT_TRUE(AllBytesEqual(stored_d, kSeedTagD));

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

  // Snapshot metrics after the rename loop, then create/close/delete a fresh
  // non-renamed probe file so DokanScheduleFcbForGarbageCollection marks it
  // un-aged and signals FcbGarbageListNotEmpty (avoiding an indefinite wait if
  // FcbGarbageList already drained) while keeping the final retained handles
  // open across at least two post-loop GC passes.
  ASSERT_GE(iters, 1);
  VolumeMetricsSnapshot post_loop_metrics{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(device_name, &post_loop_metrics, timeout_ms,
                                    &error))
      << error;
  const std::wstring gc_probe = mount.Path(L"rn_gc_probe.bin");
  ASSERT_TRUE(write_seed(gc_probe, 0xCCu));
  ASSERT_NE(::DeleteFileW(gc_probe.c_str()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  VolumeMetricsSnapshot mid_metrics{};
  const ULONGLONG gc_deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    ASSERT_TRUE(
        QueryVolumeMetricsRaw(device_name, &mid_metrics, timeout_ms, &error))
        << error;
    if (mid_metrics.normal_gc_passes >=
            post_loop_metrics.normal_gc_passes + 2 &&
        mid_metrics.fcb_deletions > post_loop_metrics.fcb_deletions) {
      break;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= gc_deadline) {
      break;
    }
    WaitBoundedMs(
        static_cast<DWORD>(std::min<ULONGLONG>(50, gc_deadline - now)));
  }
  EXPECT_GE(mid_metrics.normal_gc_passes,
            post_loop_metrics.normal_gc_passes + 2);
  EXPECT_GT(mid_metrics.fcb_deletions, post_loop_metrics.fcb_deletions);
  if (iters > 4) {
    EXPECT_GT(mid_metrics.fcb_deletions, before_metrics.fcb_deletions);
  }
  for (size_t idx = 0; idx < retained.size(); ++idx) {
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = ::GetFileInformationByHandle(retained[idx].get(), &info);
    EXPECT_NE(ok, FALSE) << "idx=" << idx << ": "
                         << fstest::core::FormatWin32Error(::GetLastError());
    if (ok != FALSE) {
      EXPECT_EQ(info.nFileSizeHigh, 0u) << "idx=" << idx;
      EXPECT_EQ(info.nFileSizeLow, 64u) << "idx=" << idx;
      EXPECT_EQ(info.nNumberOfLinks, 0u) << "idx=" << idx;
    }
  }
  retained.clear();
  EXPECT_NE(::DeleteFileW(path_d.c_str()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  // Wait for final displaced/cached FCBs to reclaim back near baseline.
  const uint64_t live_before = LiveFcbCount(before_metrics);
  constexpr uint64_t kAllowedLiveSlack = 2;
  const uint64_t expected_min_delta =
      static_cast<uint64_t>(std::max(iters, 0)) * 2u;
  VolumeMetricsSnapshot after_metrics{};
  EXPECT_TRUE(PollForFcbReclamation(device_name, mid_metrics.fcb_deletions,
                                    live_before + kAllowedLiveSlack, timeout_ms,
                                    &after_metrics, &error))
      << error;
  EXPECT_GE(after_metrics.fcb_allocations,
            before_metrics.fcb_allocations + expected_min_delta);
  EXPECT_GE(after_metrics.fcb_deletions,
            before_metrics.fcb_deletions + expected_min_delta);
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
  std::memset(buf.ptr, 0xA5u, kBlockSize);

  const DWORD self_pid = ::GetCurrentProcessId();
  auto flag_mismatch = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  for (const auto &tc : kWriteStatusCases) {
    SCOPED_TRACE(std::string("non_paging/") + tc.name);
    const NTSTATUS injected = tc.status;
    auto write_hits = std::make_shared<std::atomic<int>>(0);
    fs->SetHook(FsOp::kWrite, [injected, self_pid, flag_mismatch, write_hits](
                                  const OpContext &ctx, NTSTATUS *st) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.file_info->PagingIo == FALSE &&
          ctx.normalized_path == L"\\DIRECT_ERR.BIN") {
        if (ctx.file_info->Nocache == FALSE ||
            ctx.file_info->SynchronousIo == FALSE ||
            ctx.file_info->Context == 0 || ctx.offset != 0 ||
            ctx.length != kBlockSize) {
          flag_mismatch->fetch_add(1, std::memory_order_acq_rel);
        }
        write_hits->fetch_add(1, std::memory_order_acq_rel);
        *st = injected;
        return true;
      }
      return false;
    });
    LARGE_INTEGER zero{};
    ASSERT_NE(::SetFilePointerEx(dh.get(), zero, nullptr, FILE_BEGIN), FALSE);
    DWORD written = kBlockSize;
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(::WriteFile(dh.get(), buf.ptr, kBlockSize, &written, nullptr),
              FALSE);
    EXPECT_EQ(::GetLastError(), tc.win32_error);
    EXPECT_EQ(written, 0u);
    EXPECT_EQ(write_hits->load(std::memory_order_acquire), 1);
    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\direct_err.bin", &stored));
    EXPECT_TRUE(AllBytesEqual(stored, 0x10u));
  }
  fs->ClearHooks();
  EXPECT_EQ(flag_mismatch->load(std::memory_order_acquire), 0);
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
    auto bad_nocache = std::make_shared<std::atomic<int>>(0);
    const NTSTATUS injected = tc.status;
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kWrite, [injected, key, injected_hits, bad_nocache](
                                  const OpContext &ctx, NTSTATUS *st) {
      if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
          ctx.normalized_path == key) {
        if (ctx.file_info->Nocache == FALSE) {
          bad_nocache->fetch_add(1, std::memory_order_acq_rel);
        }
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

    EXPECT_EQ(bad_nocache->load(std::memory_order_acquire), 0);
    EXPECT_GE(injected_hits->load(std::memory_order_acquire), 1);
    EXPECT_EQ(flushed, FALSE);
    EXPECT_EQ(err, tc.win32_error) << fstest::core::FormatWin32Error(err);

    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\" + rel, &stored));
    EXPECT_EQ(stored.size(), kFileSize);
    EXPECT_TRUE(AllBytesEqual(stored, 0x20u));

    // Clear fault injection, re-dirty the view in case Mm cleared dirty PTEs on
    // the failed write, and verify recovery FlushViewOfFile persists 0x99u.
    fs->ClearHooks();
    std::memset(view.get(), 0x99u, kFileSize);
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_NE(::FlushViewOfFile(view.get(), kFileSize), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    stored.clear();
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\" + rel, &stored));
    EXPECT_EQ(stored.size(), kFileSize);
    EXPECT_TRUE(AllBytesEqual(stored, 0x99u));

    view.reset();
    sec.reset();
    mh.reset();
  }
}

bool ExtractCreateEventKey(const EVENT_CONTEXT *ev, ULONG_PTR bytes_received,
                           std::wstring *key_out) {
  key_out->clear();
  const size_t total = static_cast<size_t>(bytes_received);
  const size_t hdr_size = ev->HeaderSize;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  const ULONG name_bytes = ev->Operation.Create.FileNameLength;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > total ||
      (name_bytes % sizeof(wchar_t)) != 0) {
    return false;
  }
  const size_t wchar_count = name_bytes / sizeof(wchar_t);
  std::wstring name(wchar_count, L'\0');
  if (name_bytes == 0) {
    if (name_off != 0) {
      return false;
    }
  } else {
    if (name_off < hdr_size || name_off > total ||
        name_bytes > total - name_off) {
      return false;
    }
    const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
    std::memcpy(name.data(), src, name_bytes);
  }
  while (!name.empty() && name.back() == L'\0') {
    name.pop_back();
  }
  *key_out = ControllableFs::NormalizeKey(name);
  return true;
}

bool CreateEventMatchesKey(const EVENT_CONTEXT *ev, ULONG_PTR bytes_received,
                           std::wstring_view want_key) {
  std::wstring key;
  return ExtractCreateEventKey(ev, bytes_received, &key) && key == want_key;
}

bool IsProperDescendantKey(std::wstring_view candidate_key,
                           std::wstring_view dir_key) noexcept {
  if (dir_key.empty() || candidate_key.size() <= dir_key.size() ||
      candidate_key.compare(0, dir_key.size(), dir_key) != 0) {
    return false;
  }
  if (dir_key.back() == L'\\') {
    return candidate_key[dir_key.size()] != L':';
  }
  return candidate_key[dir_key.size()] == L'\\';
}

struct CleanupAckChannel {
  fstest::core::UniqueHandle done;
  std::atomic<bool> injected{false};
  std::atomic<NTSTATUS> ack_status{STATUS_UNSUCCESSFUL};
  std::atomic<bool> ack_timed_out{false};
};

struct RawCleanupPumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  fstest::core::UniqueHandle dispatch_ready;
  CleanupAckChannel share_cleanup;
  CleanupAckChannel lock_cleanup;
  std::atomic<bool> stop{false};
  std::atomic<bool> share_holder_assigned{false};
  std::atomic<bool> lock_holder_assigned{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<NTSTATUS> trailing_status{STATUS_SUCCESS};
  std::atomic<bool> trailing_timed_out{false};
  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
};

void InjectFailingCleanupReply(HANDLE disk, EVENT_INFORMATION *reply,
                               DWORD timeout_ms, CleanupAckChannel *channel) {
  reply->Status = STATUS_IO_DEVICE_ERROR;
  const FsctlOutcome ack =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply, sizeof(*reply),
                       nullptr, 0, timeout_ms);
  channel->ack_status.store(ack.status, std::memory_order_release);
  channel->ack_timed_out.store(ack.timed_out, std::memory_order_release);
  if (ack.ok()) {
    channel->injected.store(true, std::memory_order_release);
  }
  ::SetEvent(channel->done.get());
}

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
    constexpr ULONG64 kDefaultContext = 1;
    constexpr ULONG64 kShareCleanupContext = 2;
    constexpr ULONG64 kLockCleanupContext = 3;
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_buf.data());
    reply = EVENT_INFORMATION{};
    reply.Length = sizeof(reply);
    reply.SerialNumber = ev->SerialNumber;
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      // No-reply events do not register a pending IRP entry to complete.
      continue;
    }
    if (ev->MajorFunction == kIrpMjCreate) {
      reply.Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
      ::SetEvent(st->dispatch_ready.get());
      constexpr ACCESS_MASK kRwAccess = FILE_READ_DATA | FILE_WRITE_DATA;
      const bool is_self_rw =
          ev->ProcessId == st->self_pid &&
          (ev->Operation.Create.SecurityContext.DesiredAccess & kRwAccess) ==
              kRwAccess;
      if (is_self_rw && ev->Operation.Create.ShareAccess == 0 &&
          CreateEventMatchesKey(ev, res.information, L"\\CLEANUP.BIN") &&
          !st->share_holder_assigned.exchange(true,
                                              std::memory_order_acq_rel)) {
        reply.Context = kShareCleanupContext;
      } else if (is_self_rw &&
                 CreateEventMatchesKey(ev, res.information,
                                       L"\\CLEANUP_LOCK.BIN") &&
                 !st->lock_holder_assigned.exchange(
                     true, std::memory_order_acq_rel)) {
        reply.Context = kLockCleanupContext;
      } else {
        reply.Context = kDefaultContext;
      }
      reply.Status = STATUS_SUCCESS;
      reply.Operation.Create.Information =
          static_cast<ULONG>(fstest::nt::kFileOpened);
    } else if (ev->MajorFunction == kIrpMjCleanup &&
               ev->Context == kShareCleanupContext &&
               !st->share_cleanup.injected.load(std::memory_order_acquire)) {
      InjectFailingCleanupReply(st->disk.get(), &reply, st->timeout_ms,
                                &st->share_cleanup);
      continue;
    } else if (ev->MajorFunction == kIrpMjCleanup &&
               ev->Context == kLockCleanupContext &&
               !st->lock_cleanup.injected.load(std::memory_order_acquire)) {
      InjectFailingCleanupReply(st->disk.get(), &reply, st->timeout_ms,
                                &st->lock_cleanup);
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
    reply.Flags |= DOKAN_EVENT_INFO_NO_PULL;
    EVENT_CONTEXT orphan_out{};
    const bool needs_orphan_buf =
        (reply.Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
        fstest::nt::NtSuccess(reply.Status);
    const FsctlOutcome trailing = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        needs_orphan_buf ? &orphan_out : nullptr,
        needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, st->timeout_ms);
    st->trailing_status.store(trailing.status, std::memory_order_release);
    st->trailing_timed_out.store(trailing.timed_out, std::memory_order_release);
  }
}

void CloseHandleExpectSuccess(fstest::core::UniqueHandle *handle,
                              const char *label) {
  SCOPED_TRACE(label);
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtClose, nullptr);
  const NTSTATUS st = ntdll.NtClose(handle->release());
  EXPECT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
}

// Injects a failing NTSTATUS directly into DokanCompleteCleanup (in
// sys/cleanup.c) via RawDriverSession, because DOKAN_OPERATIONS::Cleanup has a
// void return type, and verifies share-access and byte-range-lock teardown
// still execute (DokanCompleteCleanup normalizes Irp->IoStatus.Status to
// STATUS_SUCCESS after accounting while treating non-success replies as
// unconfirmed user-mode cleanup).
void RunRawCleanupStatusSubcase(DWORD timeout_ms) {
  ASSERT_NE(fstest::core::Ntdll().NtClose, nullptr);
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
  st->dispatch_ready.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                          /*bInitialState=*/FALSE, nullptr));
  st->share_cleanup.done.reset(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  st->lock_cleanup.done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                             /*bInitialState=*/FALSE, nullptr));
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  ASSERT_TRUE(st->pump_ready.valid() && st->dispatch_ready.valid() &&
              st->share_cleanup.done.valid() && st->lock_cleanup.done.valid());

  ScopedWorker pump(timeout_ms);
  // Stop and release the session before ~ScopedWorker() joins so an early
  // ASSERT return unblocks FSCTL_EVENT_PROCESS_N_PULL immediately.
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawCleanupPump(st); }));

  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0 &&
         ::GetTickCount64() < deadline) {
    auto probe = OpenNtObject(nt_prefix + L"cleanup_probe.bin",
                              FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                              FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(probe.ok()) << fstest::core::FormatNtStatus(probe.status);
    ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*probe.value, "probe"));
    if (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0) {
      WaitBoundedMs(10);
    }
  }
  ASSERT_EQ(::WaitForSingleObject(st->dispatch_ready.get(), timeout_ms),
            WAIT_OBJECT_0)
      << "Raw pump did not observe IRP_MJ_CREATE before timeout";

  // 1. Exclusive-share handle: failing cleanup reply must still remove share
  // access so a subsequent exclusive open succeeds. Hold a metadata-only
  // sibling handle open across h1 -> h_after so fcb->OpenCount stays >= 1 and
  // DokanDispatchCreate invokes DokanCheckShareAccess rather than overwriting
  // fcb->ShareAccess via IoSetShareAccess on a zero-count FCB.
  const std::wstring nt_file = nt_prefix + L"cleanup.bin";
  auto share_pin =
      OpenNtObject(nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(share_pin.ok()) << fstest::core::FormatNtStatus(share_pin.status);
  auto h1 =
      OpenNtObject(nt_file, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                   /*share_access=*/0,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h1.ok()) << fstest::core::FormatNtStatus(h1.status);
  auto h_conflict =
      OpenNtObject(nt_file, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_EQ(h_conflict.status, STATUS_SHARING_VIOLATION)
      << fstest::core::FormatNtStatus(h_conflict.status);
  if (h_conflict.ok()) {
    h_conflict.value->reset();
  }
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*h1.value, "cleanup h1"));
  ASSERT_EQ(::WaitForSingleObject(st->share_cleanup.done.get(), timeout_ms),
            WAIT_OBJECT_0);
  EXPECT_FALSE(st->share_cleanup.ack_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->share_cleanup.ack_status.load(std::memory_order_acquire),
            STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->share_cleanup.ack_status.load(std::memory_order_acquire));
  EXPECT_TRUE(st->share_cleanup.injected.load(std::memory_order_acquire));

  auto h_after =
      OpenNtObject(nt_file, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                   /*share_access=*/0,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_EQ(h_after.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(h_after.status);
  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(&*h_after.value, "cleanup h_after"));
  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(&*share_pin.value, "cleanup share_pin"));

  // 2. Exclusive byte-range lock: failing cleanup reply must still invoke
  // FsRtlFastUnlockAll so another handle can acquire the range immediately.
  const std::wstring nt_lock_file = nt_prefix + L"cleanup_lock.bin";
  auto l1 = OpenNtObject(
      nt_lock_file, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(l1.ok()) << fstest::core::FormatNtStatus(l1.status);
  OVERLAPPED lock_ov{};
  constexpr DWORD kLockLen = 64u;
  ASSERT_NE(::LockFileEx(l1.value->get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLockLen,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  auto l2 = OpenNtObject(
      nt_lock_file, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(l2.ok()) << fstest::core::FormatNtStatus(l2.status);
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(::LockFileEx(l2.value->get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLockLen,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_LOCK_VIOLATION));
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*l1.value, "lock l1"));
  ASSERT_EQ(::WaitForSingleObject(st->lock_cleanup.done.get(), timeout_ms),
            WAIT_OBJECT_0);
  EXPECT_FALSE(st->lock_cleanup.ack_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->lock_cleanup.ack_status.load(std::memory_order_acquire),
            STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->lock_cleanup.ack_status.load(std::memory_order_acquire));
  EXPECT_TRUE(st->lock_cleanup.injected.load(std::memory_order_acquire));
  EXPECT_NE(::LockFileEx(l2.value->get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLockLen,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_NE(::UnlockFileEx(l2.value->get(), /*dwReserved=*/0, kLockLen,
                           /*nNumberOfBytesToUnlockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*l2.value, "lock l2"));

  EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st->last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->last_status.load(std::memory_order_acquire));
  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->last_timed_out.load(std::memory_order_acquire));
  EXPECT_FALSE(st->trailing_timed_out.load(std::memory_order_acquire));
  const NTSTATUS trailing_st =
      st->trailing_status.load(std::memory_order_acquire);
  EXPECT_TRUE(trailing_st == STATUS_SUCCESS ||
              trailing_st == STATUS_NO_SUCH_DEVICE ||
              trailing_st == STATUS_DEVICE_REMOVED)
      << fstest::core::FormatNtStatus(trailing_st);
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

struct RootAliasCase {
  const char *name;
  const wchar_t *child_suffix;
  const wchar_t *suffix;
  bool relative_to_root;
};

fstest::core::NtResult<fstest::core::UniqueHandle> OpenRootAlias(
    const std::wstring &root_nt, HANDLE root_pin, const RootAliasCase &tc,
    ACCESS_MASK access, ULONG create_options) {
  if (tc.relative_to_root) {
    return fstest::core::NtCreateFilePath(tc.suffix, access,
                                          FILE_ATTRIBUTE_NORMAL, kShareAll,
                                          FILE_OPEN, create_options, root_pin);
  }
  return OpenNtObject(root_nt + tc.suffix, access, kShareAll, create_options);
}

void RunRootDeleteOnCloseCases(const std::vector<RootAliasCase> &cases) {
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

  const std::wstring root_nt =
      fstest::core::VerbatimToNtPath(mount.mount_point());
  ASSERT_TRUE(root_nt.ends_with(L'\\')) << fstest::core::WideToUtf8(root_nt);

  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    fs->ClearCleanupRecords();
    const bool is_distinct_alias = (tc.suffix[0] != L'\0');

    // Hold a sibling FILE_READ_ATTRIBUTES handle on the root (and on the
    // specific alias when distinct) so the kernel FCB stays pinned across close
    // instead of resetting OpenCount to 0.
    auto root_pin =
        OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(root_pin.ok()) << fstest::core::FormatNtStatus(root_pin.status);
    fstest::core::UniqueHandle alias_pin;
    if (is_distinct_alias) {
      auto pin =
          OpenRootAlias(root_nt, root_pin.value->get(), tc,
                        FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      ASSERT_TRUE(pin.ok()) << fstest::core::FormatNtStatus(pin.status);
      alias_pin = std::move(*pin.value);
    }

    auto doc_open = OpenRootAlias(root_nt, root_pin.value->get(), tc,
                                  DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE |
                                      FILE_SYNCHRONOUS_IO_NONALERT);
    // Match NTFS (verified on Windows 10 19045 and Windows 11 26200): root
    // FILE_DELETE_ON_CLOSE returns STATUS_SUCCESS without setting
    // DeletePending on the root FCB.
    ASSERT_EQ(doc_open.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(doc_open.status);
    doc_open.value->reset();

    const auto root_std =
        fstest::core::QueryStandardInfo(root_pin.value->get());
    EXPECT_EQ(root_std.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(root_std.status);
    if (root_std.ok()) {
      EXPECT_EQ(root_std.value->delete_pending, FALSE);
    }
    if (alias_pin.valid()) {
      const auto alias_std = fstest::core::QueryStandardInfo(alias_pin.get());
      EXPECT_EQ(alias_std.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(alias_std.status);
      if (alias_std.ok()) {
        EXPECT_EQ(alias_std.value->delete_pending, FALSE);
      }
    }

    auto reopen_alias = OpenRootAlias(
        root_nt, root_pin.value->get(), tc, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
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

    const std::wstring child_path = mount.Path(
        std::wstring(L"after_root_doc_") + tc.child_suffix + L".txt");
    fstest::core::UniqueHandle child(
        ::CreateFileW(child_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(child.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    child.reset();

    alias_pin.reset();
    root_pin.value->reset();

    size_t root_cleanups = 0;
    for (const auto &rec : fs->SnapshotCleanupRecords()) {
      if (rec.node_id == ControllableFs::kRootNodeId ||
          ControllableFs::IsVolumeRootPath(rec.path)) {
        ++root_cleanups;
        EXPECT_FALSE(rec.delete_pending)
            << "Cleanup reported DeletePending == TRUE for root path '"
            << fstest::core::WideToUtf8(rec.path) << "'";
      }
    }
    const size_t expected_cleanups = is_distinct_alias ? 3u : 2u;
    EXPECT_GE(root_cleanups, expected_cleanups);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite,
     VolumeRootIndexAllocationAliasesOpenAndCreateChild) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RootAliasVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_ALT_STREAM;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring root_nt =
      fstest::core::VerbatimToNtPath(mount.mount_point());
  auto root_pin =
      OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(root_pin.ok()) << fstest::core::FormatNtStatus(root_pin.status);

  const std::array<RootAliasCase, 5> cases = {{
      {"root", L"root", L"", false},
      {"abs_idx", L"abs_idx", L"::$INDEX_ALLOCATION", false},
      {"abs_i30", L"abs_i30", L":$I30:$INDEX_ALLOCATION", false},
      {"rel_idx", L"rel_idx", L"::$INDEX_ALLOCATION", true},
      {"rel_i30", L"rel_i30", L":$I30:$INDEX_ALLOCATION", true},
  }};
  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    auto h = OpenRootAlias(root_nt, root_pin.value->get(), tc,
                           FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(h.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(h.status);
    if (h.ok()) {
      h.value->reset();
    }
    const std::wstring child_path =
        mount.Path(std::wstring(L"alias_smoke_") + tc.child_suffix + L".txt");
    fstest::core::UniqueHandle child(
        ::CreateFileW(child_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    EXPECT_TRUE(child.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }
  root_pin.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Regression guards (#1459): FILE_DELETE_ON_CLOSE on the volume root (`\` or
// its `$INDEX_ALLOCATION` aliases, absolute or root-relative) succeeds without
// setting DOKAN_DELETE_ON_CLOSE on the CCB or poisoning the root FCB with
// DOKAN_FCB_STATE_DELETE_PENDING.
TEST(PagingAndFcbLockSuite, VolumeRootDeleteOnCloseDoesNotPoisonRootFcb) {
  RunRootDeleteOnCloseCases({{"root", L"root", L"", false}});
}

TEST(PagingAndFcbLockSuite,
     VolumeRootIndexAllocationDeleteOnCloseDoesNotPoisonRootFcb) {
  RunRootDeleteOnCloseCases({
      {"root_index_allocation", L"abs_idx", L"::$INDEX_ALLOCATION", false},
      {"root_i30_index_allocation", L"abs_i30", L":$I30:$INDEX_ALLOCATION",
       false},
  });
}

TEST(PagingAndFcbLockSuite,
     VolumeRootRelativeIndexAllocationDeleteOnCloseDoesNotPoisonRootFcb) {
  RunRootDeleteOnCloseCases({
      {"rel_index_allocation", L"rel_idx", L"::$INDEX_ALLOCATION", true},
      {"rel_i30_index_allocation", L"rel_i30", L":$I30:$INDEX_ALLOCATION",
       true},
  });
}

// Companion guard (#1459): suppressing FILE_DELETE_ON_CLOSE on the volume root
// and its `$INDEX_ALLOCATION` aliases must not suppress deletion of named
// alternate data streams attached to the root (`\:ads`).
TEST(PagingAndFcbLockSuite,
     VolumeRootNamedStreamDeleteOnCloseStillSetsDeletePending) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RootAdsDocVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_ALT_STREAM;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring root_nt =
      fstest::core::VerbatimToNtPath(mount.mount_point());
  ASSERT_TRUE(root_nt.ends_with(L'\\')) << fstest::core::WideToUtf8(root_nt);

  fs->ClearCleanupRecords();
  auto ads_open = fstest::core::NtCreateFilePath(
      root_nt + L":rootads",
      DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, fstest::nt::kFileOpenIf,
      fstest::nt::kFileNonDirectoryFile | fstest::nt::kFileDeleteOnClose |
          fstest::nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(ads_open.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ads_open.status);
  ads_open.value->reset();

  bool saw_ads_delete_pending = false;
  for (const auto &rec : fs->SnapshotCleanupRecords()) {
    if (ControllableFs::NormalizeKey(rec.path) == L"\\:ROOTADS") {
      EXPECT_TRUE(rec.delete_pending);
      saw_ads_delete_pending = rec.delete_pending;
    } else if (rec.node_id == ControllableFs::kRootNodeId ||
               ControllableFs::IsVolumeRootPath(rec.path)) {
      EXPECT_FALSE(rec.delete_pending);
    }
  }
  EXPECT_TRUE(saw_ads_delete_pending);

  auto root_check =
      OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_EQ(root_check.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(root_check.status);
  const auto root_std =
      fstest::core::QueryStandardInfo(root_check.value->get());
  ASSERT_EQ(root_std.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(root_std.status);
  EXPECT_EQ(root_std.value->delete_pending, FALSE);
  root_check.value->reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr DWORD kXfailOplockWaitMs = 5000u;

void AssertPlaceholderSizesForClass(HANDLE h,
                                    fstest::nt::FileInfoClass info_class) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);
  if (info_class == fstest::nt::FileInfoClass::FileStandardInformation) {
    const auto info = fstest::core::QueryStandardInfo(h);
    ASSERT_EQ(info.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(info.status);
    ASSERT_EQ(info.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(kFileSize));
    ASSERT_EQ(info.value->allocation_size.QuadPart, 0);
  } else if (info_class == fstest::nt::FileInfoClass::FileAllInformation) {
    std::array<uint64_t, 128> buf{};
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryInformationFile(
        h, &iosb, buf.data(), static_cast<ULONG>(sizeof(buf)), info_class);
    ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
    ASSERT_GE(iosb.information, sizeof(fstest::nt::FileAllInfo));
    const auto *info =
        reinterpret_cast<const fstest::nt::FileAllInfo *>(buf.data());
    ASSERT_EQ(info->standard_information.end_of_file.QuadPart,
              static_cast<LONGLONG>(kFileSize));
    ASSERT_EQ(info->standard_information.allocation_size.QuadPart, 0);
  } else if (info_class ==
             fstest::nt::FileInfoClass::FileNetworkOpenInformation) {
    const auto info =
        fstest::core::QueryFixedFileInfo<fstest::nt::FileNetworkOpenInfo>(
            h, info_class);
    ASSERT_EQ(info.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(info.status);
    ASSERT_EQ(info.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(kFileSize));
    ASSERT_EQ(info.value->allocation_size.QuadPart, 0);
  } else {
    FAIL() << "Unsupported FileInfoClass: " << static_cast<int>(info_class);
  }
}

void RunPlaceholderOplockBreakCase(const char *label, const wchar_t *rel_name,
                                   fstest::nt::FileInfoClass prime_class,
                                   DWORD break_wait_ms, DWORD timeout_ms) {
  SCOPED_TRACE(label);
  auto fs = ControllableFs::Create(L"PlaceholderVol");
  const std::wstring key = std::wstring(L"\\") + rel_name;
  fs->SeedFile(key, std::vector<uint8_t>(kFileSize, 0x7Eu));
  ASSERT_TRUE(fs->SetNodeAllocationSize(key, DOKAN_ALLOCATION_SIZE_ZERO));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(rel_name);
  fstest::core::UniqueHandle h1(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_NO_FATAL_FAILURE(
      AssertPlaceholderSizesForClass(h1.get(), prime_class));

  AsyncRequestGuard oplock_guard;
  ASSERT_TRUE(StartPendingOplockRequest(h1.get(), OPLOCK_LEVEL_CACHE_READ,
                                        &oplock_guard));

  fstest::core::UniqueHandle h2(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h2.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(::WaitForSingleObject(oplock_guard.req->event.get(),
                                  GetTestConfig().negative_wait_ms),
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

  DWORD break_err = ERROR_SUCCESS;
  DWORD out_bytes = 0;
  const auto break_wait = WaitOverlappedError(
      h1.get(), oplock_guard.req.get(), break_wait_ms, &break_err, &out_bytes);
  if (break_wait) {
    EXPECT_EQ(break_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(break_err);
    if (break_err == ERROR_SUCCESS) {
      EXPECT_GE(out_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
      if (out_bytes >= sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)) {
        const auto *out =
            reinterpret_cast<const REQUEST_OPLOCK_OUTPUT_BUFFER *>(
                oplock_guard.req->buf.ptr);
        EXPECT_EQ(out->OriginalOplockLevel,
                  static_cast<DWORD>(OPLOCK_LEVEL_CACHE_READ));
        EXPECT_EQ(out->NewOplockLevel, 0u);
        EXPECT_EQ(out->Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);
      }
    }
  }
  EXPECT_TRUE(break_wait)
      << "Read oplock did not break on byte-range lock when AllocationSize == "
         "0";

  EXPECT_NE(::UnlockFileEx(h2.get(), /*dwReserved=*/0, kLockLength,
                           /*nNumberOfBytesToUnlockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  h2.reset();
  oplock_guard.CancelAndDrain();
  h1.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite,
     PlaceholderZeroAllocationSizeReportsZeroAcrossInfoClasses) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PlaceholderInfoVol");
  fs->SeedFile(L"\\placeholder.bin", std::vector<uint8_t>(kFileSize, 0x7Eu));
  ASSERT_TRUE(fs->SetNodeAllocationSize(L"\\placeholder.bin",
                                        DOKAN_ALLOCATION_SIZE_ZERO));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"placeholder.bin");
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(AssertPlaceholderSizesForClass(
      h.get(), fstest::nt::FileInfoClass::FileStandardInformation));
  ASSERT_NO_FATAL_FAILURE(AssertPlaceholderSizesForClass(
      h.get(), fstest::nt::FileInfoClass::FileAllInformation));
  ASSERT_NO_FATAL_FAILURE(AssertPlaceholderSizesForClass(
      h.get(), fstest::nt::FileInfoClass::FileNetworkOpenInformation));
  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Known dokan3.sys FCB AllocationSize clamp gap tracked as GAP-11 (#1411) in
// baselines/dokan_driver.json: DokanCompleteQueryInformation copies
// AllocationSize = 0 verbatim into AdvancedFCBHeader.AllocationSize, causing
// DokanCommonLockControl to skip oplock breaks for byte-range locks past offset
// 0 on zero-allocated placeholder files.
TEST(PagingAndFcbLockSuite,
     PlaceholderZeroAllocationSizeStillBreaksReadOplock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::min<DWORD>(timeout_ms, kXfailOplockWaitMs);
  RunPlaceholderOplockBreakCase(
      "FileStandardInformation", L"placeholder.bin",
      fstest::nt::FileInfoClass::FileStandardInformation, wait_ms, timeout_ms);
}

TEST(PagingAndFcbLockSuite,
     PlaceholderZeroAllocationSizeBreaksReadOplockAfterAllAndNetworkOpenQuery) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = std::min<DWORD>(timeout_ms, kXfailOplockWaitMs);
  RunPlaceholderOplockBreakCase("FileAllInformation", L"placeholder_all.bin",
                                fstest::nt::FileInfoClass::FileAllInformation,
                                wait_ms, timeout_ms);
  RunPlaceholderOplockBreakCase(
      "FileNetworkOpenInformation", L"placeholder_net.bin",
      fstest::nt::FileInfoClass::FileNetworkOpenInformation, wait_ms,
      timeout_ms);
}

TEST(PagingAndFcbLockSuite,
     PlaceholderZeroAllocationSizeRejectsReadOplockWhileLocked) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PlaceholderRevVol");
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
  fstest::core::UniqueHandle h2(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h1.valid() && h2.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_NO_FATAL_FAILURE(AssertPlaceholderSizesForClass(
      h1.get(), fstest::nt::FileInfoClass::FileStandardInformation));
  constexpr DWORD kLockLength = 64u;
  OVERLAPPED lock_ov{};
  lock_ov.Offset = kBlockSize;
  ASSERT_NE(::LockFileEx(h2.get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLockLength,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = OPLOCK_LEVEL_CACHE_READ;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  const IoctlOutcome res = SendIoctlBounded(
      h1.get(), FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf), &out_buf,
      sizeof(out_buf), std::min<DWORD>(timeout_ms, kXfailOplockWaitMs));
  EXPECT_FALSE(res.timed_out);
  EXPECT_FALSE(res.succeeded);
  EXPECT_EQ(res.win32_error, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
      << fstest::core::FormatWin32Error(res.win32_error);

  EXPECT_NE(::UnlockFileEx(h2.get(), /*dwReserved=*/0, kLockLength,
                           /*nNumberOfBytesToUnlockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  h2.reset();
  h1.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite,
     PlaceholderZeroAllocationSizeRejectsMappedAllocationTruncation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PlaceholderMapVol");
  fs->SeedFile(L"\\placeholder.bin", std::vector<uint8_t>(kFileSize, 0x7Eu));
  ASSERT_TRUE(fs->SetNodeAllocationSize(L"\\placeholder.bin",
                                        DOKAN_ALLOCATION_SIZE_ZERO));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"placeholder.bin");
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle sec(::CreateFileMappingW(
      h.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(sec.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(view.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  // Re-prime AdvancedFCBHeader.AllocationSize to 0 after section creation.
  ASSERT_NO_FATAL_FAILURE(AssertPlaceholderSizesForClass(
      h.get(), fstest::nt::FileInfoClass::FileStandardInformation));
  const auto trunc = fstest::core::SetAllocationSizeNt(h.get(), 0);
  EXPECT_EQ(trunc.status, STATUS_USER_MAPPED_FILE)
      << fstest::core::FormatNtStatus(trunc.status);

  view.reset();
  sec.reset();
  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Exercises FCB allocation, inline MainResource, kernel FILE_LOCK init and
// teardown, and STATUS_FILE_LOCK_CONFLICT read cleanup across distinct files so
// pool leaks surface under Driver Verifier and pool-delta checks.
TEST(PagingAndFcbLockSuite, ByteRangeLockFcbChurn) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int file_count = std::max(GetTestConfig().iterations, 2);
  auto fs = ControllableFs::Create(L"LockChurnVol");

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

  constexpr DWORD kLockLength = 64u;
  std::array<uint8_t, kLockLength> write_buf{};
  write_buf.fill(0x3Cu);
  std::array<uint8_t, kLockLength> read_buf{};

  for (int i = 0; i < file_count; ++i) {
    const std::wstring path =
        mount.Path(L"lock_churn_" + std::to_wstring(i) + L".bin");
    fstest::core::UniqueHandle h1(
        ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                      nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h1.valid()) << "i=" << i << ": "
                            << fstest::core::FormatWin32Error(::GetLastError());

    DWORD written = 0;
    ASSERT_NE(
        ::WriteFile(h1.get(), write_buf.data(), kLockLength, &written, nullptr),
        FALSE)
        << "i=" << i << ": "
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(written, kLockLength) << "i=" << i;

    OVERLAPPED lock_ov{};
    ASSERT_NE(::LockFileEx(h1.get(),
                           LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                           /*dwReserved=*/0, kLockLength,
                           /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
              FALSE)
        << "i=" << i << ": "
        << fstest::core::FormatWin32Error(::GetLastError());

    fstest::core::UniqueHandle h2(
        ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h2.valid()) << "i=" << i << ": "
                            << fstest::core::FormatWin32Error(::GetLastError());

    constexpr uint8_t kSentinel = 0xA5u;
    read_buf.fill(kSentinel);
    DWORD bytes_read = 0xDEADBEEFu;
    ::SetLastError(ERROR_SUCCESS);
    EXPECT_EQ(::ReadFile(h2.get(), read_buf.data(), kLockLength, &bytes_read,
                         nullptr),
              FALSE)
        << "i=" << i;
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_LOCK_VIOLATION))
        << "i=" << i;
    EXPECT_EQ(bytes_read, 0u) << "i=" << i;
    EXPECT_TRUE(std::all_of(read_buf.begin(), read_buf.end(),
                            [](uint8_t b) { return b == kSentinel; }))
        << "i=" << i;

    if ((i % 2) == 0) {
      ASSERT_NE(::UnlockFileEx(h1.get(), /*dwReserved=*/0, kLockLength,
                               /*nNumberOfBytesToUnlockHigh=*/0, &lock_ov),
                FALSE)
          << "i=" << i << ": "
          << fstest::core::FormatWin32Error(::GetLastError());
    } else {
      // Close without explicit unlock to verify FsRtlFastUnlockAll on cleanup.
      h1.reset();
    }

    LARGE_INTEGER zero{};
    ASSERT_NE(::SetFilePointerEx(h2.get(), zero, nullptr, FILE_BEGIN), FALSE);
    bytes_read = 0;
    EXPECT_NE(::ReadFile(h2.get(), read_buf.data(), kLockLength, &bytes_read,
                         nullptr),
              FALSE)
        << "i=" << i << ": "
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(bytes_read, kLockLength) << "i=" << i;
    EXPECT_EQ(read_buf, write_buf) << "i=" << i;
    h2.reset();
    h1.reset();
  }

  const uint64_t expected_count = static_cast<uint64_t>(file_count);
  const uint64_t live_before = LiveFcbCount(before_metrics);
  constexpr uint64_t kAllowedLiveSlack = 8;
  VolumeMetricsSnapshot after_metrics{};
  EXPECT_TRUE(PollForFcbReclamation(
      device_name, before_metrics.fcb_deletions + expected_count - 1,
      live_before + kAllowedLiveSlack, timeout_ms, &after_metrics, &error))
      << error;
  EXPECT_GE(after_metrics.fcb_allocations,
            before_metrics.fcb_allocations + expected_count);
  EXPECT_GE(after_metrics.fcb_deletions,
            before_metrics.fcb_deletions + expected_count);
  EXPECT_GE(after_metrics.fcb_allocations, after_metrics.fcb_deletions);
  EXPECT_LE(LiveFcbCount(after_metrics), live_before + kAllowedLiveSlack);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies non-paging inline and large writes fail with ERROR_LOCK_VIOLATION
// when overlapping another handle's exclusive or shared byte-range lock (#894).
TEST(PagingAndFcbLockSuite,
     ExclusiveAndSharedByteRangeLockRejectsConflictingWrite) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr DWORD kLockLength = 64u;
  auto fs = ControllableFs::Create(L"WriteLockVol");
  fs->SeedFile(L"\\locked.bin", std::vector<uint8_t>(kLockLength, 0x3Cu));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"locked.bin");
  fstest::core::UniqueHandle h1(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle h2(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h1.valid() && h2.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto write_at_zero = [](HANDLE h, uint8_t fill, DWORD len,
                          DWORD *written_out) {
    std::vector<uint8_t> buf(len, fill);
    LARGE_INTEGER zero{};
    if (::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) == FALSE) {
      return FALSE;
    }
    ::SetLastError(ERROR_SUCCESS);
    return ::WriteFile(h, buf.data(), len, written_out, nullptr);
  };
  auto expect_rejected_write = [&](uint8_t fill, DWORD len,
                                   uint8_t expected_byte) {
    DWORD rejected_written = 0xDEADBEEFu;
    EXPECT_EQ(write_at_zero(h2.get(), fill, len, &rejected_written), FALSE);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_LOCK_VIOLATION));
    EXPECT_EQ(rejected_written, 0u);
    std::vector<uint8_t> current;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\locked.bin", &current));
    EXPECT_EQ(current.size(), kLockLength);
    EXPECT_TRUE(AllBytesEqual(current, expected_byte));
  };
  // Exceed EVENT_CONTEXT_MAX_SIZE so DokanDispatchWrite's large-write branch
  // is exercised alongside the inline branch.
  constexpr DWORD kLargeWriteLength = DWORD{EVENT_CONTEXT_MAX_SIZE};

  OVERLAPPED lock_ov{};
  ASSERT_NE(::LockFileEx(h1.get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLockLength,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  expect_rejected_write(0x5Au, kLockLength, 0x3Cu);
  expect_rejected_write(0x5Bu, kLargeWriteLength, 0x3Cu);

  ASSERT_NE(::UnlockFileEx(h1.get(), /*dwReserved=*/0, kLockLength,
                           /*nNumberOfBytesToUnlockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  DWORD written = 0;
  ASSERT_NE(write_at_zero(h2.get(), 0x5Au, kLockLength, &written), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(written, kLockLength);
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\locked.bin", &stored));
  EXPECT_TRUE(AllBytesEqual(stored, 0x5Au));

  // Shared lock allows concurrent reads while still rejecting writes.
  ASSERT_NE(::LockFileEx(h1.get(), LOCKFILE_FAIL_IMMEDIATELY, /*dwReserved=*/0,
                         kLockLength, /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  LARGE_INTEGER zero{};
  ASSERT_NE(::SetFilePointerEx(h2.get(), zero, nullptr, FILE_BEGIN), FALSE);
  std::array<uint8_t, kLockLength> read_buf{};
  DWORD read_bytes = 0;
  EXPECT_NE(
      ::ReadFile(h2.get(), read_buf.data(), kLockLength, &read_bytes, nullptr),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(read_bytes, kLockLength);
  EXPECT_TRUE(std::all_of(read_buf.begin(), read_buf.end(),
                          [](uint8_t b) { return b == 0x5Au; }));

  expect_rejected_write(0x7Bu, kLockLength, 0x5Au);
  expect_rejected_write(0x7Cu, kLargeWriteLength, 0x5Au);

  h1.reset();
  written = 0;
  EXPECT_NE(write_at_zero(h2.get(), 0x7Bu, kLockLength, &written), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(written, kLockLength);
  h2.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Pins the end-to-end DOKAN_OPTION_FILELOCK_USER_MODE delegation contract:
// DokanDispatchLock skips FsRtlProcessFileLock in this mode (leaving
// Fcb->FileLock empty), so write-lock enforcement stays in user mode.
TEST(PagingAndFcbLockSuite, UserModeFileLockDelegatesWriteLockCheck) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  constexpr DWORD kLen = 64u;
  auto fs = ControllableFs::Create(L"UserWriteLock");
  fs->SeedFile(L"\\user_locked.bin", std::vector<uint8_t>(kLen, 0x11u));

  auto lock_calls = std::make_shared<std::atomic<int>>(0);
  auto write_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kLockFile, [lock_calls, self_pid](const OpContext &ctx,
                                                      NTSTATUS *st) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\USER_LOCKED.BIN") {
      lock_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    *st = STATUS_SUCCESS;
    return true;
  });
  fs->SetHook(FsOp::kUnlockFile, [](const OpContext &, NTSTATUS *st) {
    *st = STATUS_SUCCESS;
    return true;
  });
  fs->SetHook(
      FsOp::kWrite, [write_calls, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\USER_LOCKED.BIN") {
          write_calls->fetch_add(1, std::memory_order_acq_rel);
        }
        return false;
      });

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_FILELOCK_USER_MODE;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"user_locked.bin");
  fstest::core::UniqueHandle h1(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle h2(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h1.valid() && h2.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  OVERLAPPED lock_ov{};
  ASSERT_NE(::LockFileEx(h1.get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kLen,
                         /*nNumberOfBytesToLockHigh=*/0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_GE(lock_calls->load(std::memory_order_acquire), 1);

  std::vector<uint8_t> buf(kLen, 0x22u);
  DWORD written = 0;
  EXPECT_NE(::WriteFile(h2.get(), buf.data(), kLen, &written, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(written, kLen);
  EXPECT_GE(write_calls->load(std::memory_order_acquire), 1);

  h1.reset();
  h2.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

ULONG64 CaptureHandleNodeContext(const std::shared_ptr<ControllableFs> &fs,
                                 HANDLE handle,
                                 std::wstring_view expected_key) {
  auto captured = std::make_shared<std::atomic<ULONG64>>(0);
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring key(expected_key);
  fs->SetHook(FsOp::kGetFileInfo, [captured, self_pid, key](
                                      const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->Context != 0 &&
        ctx.file_info->ProcessId == self_pid && ctx.normalized_path == key) {
      ULONG64 expected = 0;
      captured->compare_exchange_strong(expected, ctx.file_info->Context,
                                        std::memory_order_acq_rel);
    }
    return false;
  });
  BY_HANDLE_FILE_INFORMATION info{};
  EXPECT_NE(::GetFileInformationByHandle(handle, &info), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  fs->ClearHooks();
  return captured->load(std::memory_order_acquire);
}

void ExpectAllPathsEqual(const std::vector<std::wstring> &paths,
                         std::wstring_view expected, const char *label) {
  ASSERT_FALSE(paths.empty()) << label << " callback was not observed";
  for (const std::wstring &p : paths) {
    EXPECT_EQ(p, expected) << label;
  }
}

TEST(PagingAndFcbLockSuite, SiblingHandleSeesRenamedFileName) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenameSibVol");
  fs->SeedFile(L"\\rename_sib.txt", std::vector<uint8_t>(64, 0x5Au));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  ScopedClearHooks clear_hooks(fs);

  const std::wstring old_path = mount.Path(L"rename_sib.txt");
  const std::wstring nt_new =
      fstest::core::VerbatimToNtPath(mount.Path(L"rename_sib_new.txt"));
  fstest::core::UniqueHandle ha(
      ::CreateFileW(old_path.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle hb(::CreateFileW(old_path.c_str(), GENERIC_READ,
                                              kShareAll, nullptr, OPEN_EXISTING,
                                              FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(ha.valid() && hb.valid());

  const ULONG64 target_ctx =
      CaptureHandleNodeContext(fs, hb.get(), L"\\RENAME_SIB.TXT");
  ASSERT_NE(target_ctx, 0u);

  const auto rn = fstest::core::SetRenameInfo(ha.get(), nt_new, nullptr, false);
  ASSERT_EQ(rn.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rn.status);

  struct RecordedPaths {
    std::mutex mu;
    std::vector<std::wstring> read;
    std::vector<std::wstring> info;
    std::vector<std::wstring> cleanup;
    std::vector<std::wstring> close;
    fstest::core::UniqueHandle close_ev;
  };
  auto rec = std::make_shared<RecordedPaths>();
  rec->close_ev.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                     /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(rec->close_ev.valid());

  auto install = [&fs, rec, target_ctx](
                     FsOp op, std::vector<std::wstring> RecordedPaths::*field,
                     bool signal_close) {
    fs->SetHook(op, [rec, target_ctx, field, signal_close](const OpContext &ctx,
                                                           NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->Context == target_ctx) {
        {
          std::lock_guard<std::mutex> lock(rec->mu);
          (rec.get()->*field).push_back(ctx.normalized_path);
        }
        if (signal_close) {
          ::SetEvent(rec->close_ev.get());
        }
      }
      return false;
    });
  };
  install(FsOp::kRead, &RecordedPaths::read, false);
  install(FsOp::kGetFileInfo, &RecordedPaths::info, false);
  install(FsOp::kCleanup, &RecordedPaths::cleanup, false);
  install(FsOp::kClose, &RecordedPaths::close, true);

  std::array<uint8_t, 64> buf{};
  DWORD bytes_read = 0;
  ASSERT_NE(::ReadFile(hb.get(), buf.data(), static_cast<DWORD>(buf.size()),
                       &bytes_read, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(bytes_read, buf.size());

  BY_HANDLE_FILE_INFORMATION file_info{};
  ASSERT_NE(::GetFileInformationByHandle(hb.get(), &file_info), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  hb.reset();
  EXPECT_EQ(::WaitForSingleObject(rec->close_ev.get(), timeout_ms),
            WAIT_OBJECT_0);
  fs->ClearHooks();
  ha.reset();

  const std::wstring want = L"\\RENAME_SIB_NEW.TXT";
  std::lock_guard<std::mutex> lock(rec->mu);
  ExpectAllPathsEqual(rec->read, want, "ReadFile");
  ExpectAllPathsEqual(rec->info, want, "GetFileInformation");
  ExpectAllPathsEqual(rec->cleanup, want, "Cleanup");
  ExpectAllPathsEqual(rec->close, want, "CloseFile");

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, OpenChildHandleBlocksParentDirectoryRename) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RenameDirVol");
  fs->SeedDirectory(L"\\rename_dir");
  fs->SeedFile(L"\\rename_dir\\child.txt", std::vector<uint8_t>(64, 0x6Bu));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  ScopedClearHooks clear_hooks(fs);

  const std::wstring dir_path = mount.Path(L"rename_dir");
  const std::wstring child_path = mount.Path(L"rename_dir\\child.txt");
  const std::wstring nt_new_dir =
      fstest::core::VerbatimToNtPath(mount.Path(L"rename_dir_new"));
  fstest::core::UniqueHandle hdir(
      ::CreateFileW(dir_path.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  fstest::core::UniqueHandle hchild(
      ::CreateFileW(child_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(hdir.valid() && hchild.valid());

  const ULONG64 child_ctx =
      CaptureHandleNodeContext(fs, hchild.get(), L"\\RENAME_DIR\\CHILD.TXT");
  ASSERT_NE(child_ctx, 0u);

  const auto rn =
      fstest::core::SetRenameInfo(hdir.get(), nt_new_dir, nullptr, false);
  ASSERT_EQ(rn.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(rn.status);

  struct RecordedPaths {
    std::mutex mu;
    std::vector<std::wstring> read;
    std::vector<std::wstring> cleanup;
    std::vector<std::wstring> close;
    fstest::core::UniqueHandle close_ev;
  };
  auto rec = std::make_shared<RecordedPaths>();
  rec->close_ev.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                     /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(rec->close_ev.valid());

  auto install = [&fs, rec, child_ctx](
                     FsOp op, std::vector<std::wstring> RecordedPaths::*field,
                     bool signal_close) {
    fs->SetHook(op, [rec, child_ctx, field, signal_close](const OpContext &ctx,
                                                          NTSTATUS *) {
      if (ctx.file_info != nullptr && ctx.file_info->Context == child_ctx) {
        {
          std::lock_guard<std::mutex> lock(rec->mu);
          (rec.get()->*field).push_back(ctx.normalized_path);
        }
        if (signal_close) {
          ::SetEvent(rec->close_ev.get());
        }
      }
      return false;
    });
  };
  install(FsOp::kRead, &RecordedPaths::read, false);
  install(FsOp::kCleanup, &RecordedPaths::cleanup, false);
  install(FsOp::kClose, &RecordedPaths::close, true);

  std::array<uint8_t, 64> buf{};
  DWORD bytes_read = 0;
  ASSERT_NE(::ReadFile(hchild.get(), buf.data(), static_cast<DWORD>(buf.size()),
                       &bytes_read, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(bytes_read, buf.size());

  hchild.reset();
  EXPECT_EQ(::WaitForSingleObject(rec->close_ev.get(), timeout_ms),
            WAIT_OBJECT_0);
  fs->ClearHooks();

  {
    const std::wstring want = L"\\RENAME_DIR\\CHILD.TXT";
    std::lock_guard<std::mutex> lock(rec->mu);
    ExpectAllPathsEqual(rec->read, want, "ReadFile");
    ExpectAllPathsEqual(rec->cleanup, want, "Cleanup");
    ExpectAllPathsEqual(rec->close, want, "CloseFile");
  }

  // Once the descendant handle closes, renaming the parent directory succeeds
  // and moves the child with it.
  const auto rn_after =
      fstest::core::SetRenameInfo(hdir.get(), nt_new_dir, nullptr, false);
  ASSERT_EQ(rn_after.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rn_after.status);
  const auto dir_name = fstest::core::QueryFileNameInfo(hdir.get());
  ASSERT_EQ(dir_name.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(dir_name.status);
  ASSERT_TRUE(dir_name.value.has_value());
  EXPECT_EQ(*dir_name.value, L"\\rename_dir_new");
  hdir.reset();

  std::vector<uint8_t> moved_bytes;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\rename_dir_new\\child.txt", &moved_bytes));
  EXPECT_EQ(moved_bytes.size(), 64u);
  EXPECT_TRUE(AllBytesEqual(moved_bytes, 0x6Bu));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, ConcurrentRenameWithHandleAndPagingIo) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int iters = GetTestConfig().rename_iters;
  auto fs = ControllableFs::Create(L"ConcRenameIoVol");
  fs->SeedFile(L"\\conc_rn_a.bin", std::vector<uint8_t>(kFileSize, 0x41u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  ScopedClearHooks clear_hooks(fs);

  const std::wstring path_a = mount.Path(L"conc_rn_a.bin");
  const std::wstring nt_a = fstest::core::VerbatimToNtPath(path_a);
  const std::wstring nt_b =
      fstest::core::VerbatimToNtPath(mount.Path(L"conc_rn_b.bin"));
  fstest::core::UniqueHandle ha(
      ::CreateFileW(path_a.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle hb(
      ::CreateFileW(path_a.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(ha.valid() && hb.valid());

  const ULONG64 target_ctx =
      CaptureHandleNodeContext(fs, hb.get(), L"\\CONC_RN_A.BIN");
  ASSERT_NE(target_ctx, 0u);

  struct AuditState {
    std::mutex mu;
    std::vector<std::wstring> bad_paths;
    std::atomic<int> observed{0};
  };
  auto audit = std::make_shared<AuditState>();
  const OpHook audit_hook = [audit, target_ctx](const OpContext &ctx,
                                                NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->Context == target_ctx) {
      audit->observed.fetch_add(1, std::memory_order_relaxed);
      if (ctx.normalized_path != L"\\CONC_RN_A.BIN" &&
          ctx.normalized_path != L"\\CONC_RN_B.BIN") {
        std::lock_guard<std::mutex> lock(audit->mu);
        if (audit->bad_paths.size() < 16) {
          audit->bad_paths.push_back(ctx.normalized_path);
        }
      }
    }
    return false;
  };
  for (FsOp op : {FsOp::kRead, FsOp::kWrite, FsOp::kFlush, FsOp::kGetFileInfo,
                  FsOp::kCleanup, FsOp::kClose}) {
    fs->SetHook(op, audit_hook);
  }

  fstest::core::UniqueHandle sec(::CreateFileMappingW(
      hb.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(sec.valid());
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(view.valid());

  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto io_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  HANDLE hb_raw = hb.get();
  void *view_ptr = view.get();
  ScopedWorker io_worker(timeout_ms);
  RaceStopGuard stop_guard{nullptr, stop};
  ASSERT_TRUE(io_worker.Start([hb_raw, view_ptr, stop, io_err]() {
    std::vector<uint8_t> rd_buf(kBlockSize, 0);
    auto *mapped = static_cast<volatile uint8_t *>(view_ptr);
    uint8_t tick = 1;
    while (!stop->load(std::memory_order_acquire)) {
      const uint8_t sample = mapped[0];
      mapped[0] = static_cast<uint8_t>(sample ^ tick);
      if (::FlushViewOfFile(view_ptr, kBlockSize) == FALSE) {
        io_err->store(::GetLastError(), std::memory_order_release);
        return;
      }
      LARGE_INTEGER zero{};
      DWORD bytes_read = 0;
      if (::SetFilePointerEx(hb_raw, zero, nullptr, FILE_BEGIN) == FALSE ||
          ::ReadFile(hb_raw, rd_buf.data(), kBlockSize, &bytes_read, nullptr) ==
              FALSE) {
        io_err->store(::GetLastError(), std::memory_order_release);
        return;
      }
      ++tick;
    }
  }));

  for (int i = 0; i < iters; ++i) {
    const std::wstring &target = (i % 2 == 0) ? nt_b : nt_a;
    const auto rn =
        fstest::core::SetRenameInfo(ha.get(), target, nullptr, false);
    ASSERT_EQ(rn.status, STATUS_SUCCESS)
        << "iter=" << i << ": " << fstest::core::FormatNtStatus(rn.status);
  }
  stop->store(true, std::memory_order_release);
  ASSERT_TRUE(io_worker.Join(timeout_ms));
  EXPECT_EQ(io_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS));

  view.reset();
  sec.reset();
  hb.reset();
  ha.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  fs->ClearHooks();

  EXPECT_GT(audit->observed.load(std::memory_order_acquire), 0);
  std::lock_guard<std::mutex> lock(audit->mu);
  EXPECT_TRUE(audit->bad_paths.empty());
}

bool ReadSystemVersionDll(std::vector<uint8_t> *out, std::string *error) {
  std::array<wchar_t, MAX_PATH> sys_dir{};
  const UINT dir_len =
      ::GetSystemDirectoryW(sys_dir.data(), static_cast<UINT>(sys_dir.size()));
  if (dir_len == 0 || dir_len >= sys_dir.size()) {
    *error = "GetSystemDirectoryW failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const std::wstring dll_path =
      std::wstring(sys_dir.data(), dir_len) + L"\\version.dll";
  fstest::core::UniqueHandle file(::CreateFileW(
      dll_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file.valid()) {
    *error = "CreateFileW(version.dll) failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  LARGE_INTEGER size{};
  constexpr LONGLONG kMaxDllBytes = 4LL * 1024LL * 1024LL;
  if (::GetFileSizeEx(file.get(), &size) == FALSE || size.QuadPart <= 0 ||
      size.QuadPart > kMaxDllBytes) {
    *error = "Unexpected version.dll size";
    return false;
  }
  out->resize(static_cast<size_t>(size.QuadPart));
  size_t offset = 0;
  while (offset < out->size()) {
    DWORD read_now = 0;
    const DWORD chunk = static_cast<DWORD>(out->size() - offset);
    if (::ReadFile(file.get(), out->data() + offset, chunk, &read_now,
                   nullptr) == FALSE ||
        read_now == 0) {
      *error = "ReadFile(version.dll) failed: " +
               fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    offset += read_now;
  }
  return true;
}

TEST(PagingAndFcbLockSuite, MappedAndExecutableFlushConcurrentRename) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int iters = GetTestConfig().rename_iters;
  std::vector<uint8_t> pe_bytes;
  std::string error;
  ASSERT_TRUE(ReadSystemVersionDll(&pe_bytes, &error)) << error;

  auto fs = ControllableFs::Create(L"CcFlushLockVol");
  fs->SeedFile(L"\\data_flush_a.bin", std::vector<uint8_t>(kFileSize, 0x33u));
  fs->SeedFile(L"\\exec_flush_a.dll", pe_bytes);

  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring data_a = mount.Path(L"data_flush_a.bin");
  const std::wstring data_b = mount.Path(L"data_flush_b.bin");
  const std::wstring nt_data_a = fstest::core::VerbatimToNtPath(data_a);
  const std::wstring nt_data_b = fstest::core::VerbatimToNtPath(data_b);
  const std::wstring exec_a = mount.Path(L"exec_flush_a.dll");
  const std::wstring exec_b = mount.Path(L"exec_flush_b.dll");
  const std::wstring nt_exec_a = fstest::core::VerbatimToNtPath(exec_a);
  const std::wstring nt_exec_b = fstest::core::VerbatimToNtPath(exec_b);

  fstest::core::UniqueHandle h_data_rename(
      ::CreateFileW(data_a.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle h_data(
      ::CreateFileW(data_a.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_data_rename.valid() && h_data.valid());

  fstest::core::UniqueHandle data_sec(::CreateFileMappingW(
      h_data.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(data_sec.valid());
  fstest::core::UniqueViewOfFile data_view(::MapViewOfFile(
      data_sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(data_view.valid());

  fstest::core::UniqueHandle h_exec_rename(
      ::CreateFileW(exec_a.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  fstest::core::UniqueHandle h_exec(
      ::CreateFileW(exec_a.c_str(), GENERIC_READ | GENERIC_EXECUTE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_exec_rename.valid() && h_exec.valid());

  // Populate both DataSectionObject (via a read-only data mapping, since Dokan
  // does not call CcInitializeCacheMap on ReadFile) and ImageSectionObject
  // (SEC_IMAGE mapping) so rename flushes hit MmFlushImageSection and the
  // MainResource-locked CcFlushCache/CcPurgeCacheSection path together.
  const size_t exec_map_len = std::min<size_t>(pe_bytes.size(), kBlockSize);
  fstest::core::UniqueHandle exec_data_sec(::CreateFileMappingW(
      h_exec.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
  ASSERT_TRUE(exec_data_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile exec_data_view(
      ::MapViewOfFile(exec_data_sec.get(), FILE_MAP_READ, 0, 0, exec_map_len));
  ASSERT_TRUE(exec_data_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const uint8_t exec_data_mz =
      *static_cast<const volatile uint8_t *>(exec_data_view.get());
  EXPECT_EQ(exec_data_mz, static_cast<uint8_t>('M'));

  fstest::core::UniqueHandle exec_sec(::CreateFileMappingW(
      h_exec.get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
  ASSERT_TRUE(exec_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile exec_view(
      ::MapViewOfFile(exec_sec.get(), FILE_MAP_READ, 0, 0, 0));
  ASSERT_TRUE(exec_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const uint8_t mz_byte =
      *static_cast<const volatile uint8_t *>(exec_view.get());
  EXPECT_EQ(mz_byte, static_cast<uint8_t>('M'));

  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto worker_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto flush_ops = std::make_shared<std::atomic<int>>(0);
  auto cleanup_ops = std::make_shared<std::atomic<int>>(0);
  HANDLE h_data_raw = h_data.get();
  void *data_view_ptr = data_view.get();

  ScopedWorker data_worker(timeout_ms);
  ScopedWorker reopen_worker(timeout_ms);
  RaceStopGuard stop_guard{nullptr, stop};
  ASSERT_TRUE(data_worker.Start(
      [h_data_raw, data_view_ptr, stop, worker_err, flush_ops]() {
        std::vector<uint8_t> wr_buf(kBlockSize, 0x5Au);
        auto *mapped = static_cast<volatile uint8_t *>(data_view_ptr);
        uint8_t tick = 1;
        while (!stop->load(std::memory_order_acquire)) {
          mapped[0] = tick;
          if (::FlushViewOfFile(data_view_ptr, kBlockSize) == FALSE) {
            worker_err->store(::GetLastError(), std::memory_order_release);
            return;
          }
          LARGE_INTEGER offset{};
          offset.QuadPart = kBlockSize;
          wr_buf[0] = tick;
          DWORD written = 0;
          if (::SetFilePointerEx(h_data_raw, offset, nullptr, FILE_BEGIN) ==
                  FALSE ||
              ::WriteFile(h_data_raw, wr_buf.data(), kBlockSize, &written,
                          nullptr) == FALSE ||
              ::FlushFileBuffers(h_data_raw) == FALSE) {
            worker_err->store(::GetLastError(), std::memory_order_release);
            return;
          }
          if (written != kBlockSize) {
            worker_err->store(ERROR_WRITE_FAULT, std::memory_order_release);
            return;
          }
          flush_ops->fetch_add(1, std::memory_order_relaxed);
          ++tick;
        }
      }));

  // On 2-vCPU hosts, a rename completion holds Vcb->Resource RW while waiting
  // on data_flush's MainResource RW, so a second worker hitting a missing-file
  // create teardown (DokanFreeFCB -> Vcb->Resource RW) could occupy the last
  // pull thread and starve paging writes until IrpTimeout.
  const bool run_reopen = ComputePullThreadCount() >= 3;
  if (run_reopen) {
    ASSERT_TRUE(reopen_worker.Start(
        [data_a, data_b, exec_a, exec_b, stop, worker_err, cleanup_ops]() {
          std::vector<uint8_t> rd_buf(kBlockSize, 0);
          int step = 0;
          while (!stop->load(std::memory_order_acquire)) {
            const std::wstring &dp = (step % 2 == 0) ? data_a : data_b;
            fstest::core::UniqueHandle hd(
                ::CreateFileW(dp.c_str(), GENERIC_READ, kShareAll, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (hd.valid()) {
              DWORD bytes_read = 0;
              if (::ReadFile(hd.get(), rd_buf.data(), kBlockSize, &bytes_read,
                             nullptr) == FALSE) {
                worker_err->store(::GetLastError(), std::memory_order_release);
                return;
              }
              cleanup_ops->fetch_add(1, std::memory_order_relaxed);
            } else {
              const DWORD err = ::GetLastError();
              if (err != ERROR_FILE_NOT_FOUND) {
                worker_err->store(err, std::memory_order_release);
                return;
              }
            }

            const std::wstring &ep = (step % 2 == 0) ? exec_a : exec_b;
            fstest::core::UniqueHandle he(::CreateFileW(
                ep.c_str(), GENERIC_READ | GENERIC_EXECUTE, kShareAll, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (he.valid()) {
              fstest::core::UniqueHandle sec(::CreateFileMappingW(
                  he.get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
              if (!sec.valid()) {
                worker_err->store(::GetLastError(), std::memory_order_release);
                return;
              }
              cleanup_ops->fetch_add(1, std::memory_order_relaxed);
            } else {
              const DWORD err = ::GetLastError();
              if (err != ERROR_FILE_NOT_FOUND) {
                worker_err->store(err, std::memory_order_release);
                return;
              }
            }
            ++step;
          }
        }));
  }

  const ULONGLONG warmup_deadline = ::GetTickCount64() + timeout_ms;
  while ((flush_ops->load(std::memory_order_relaxed) == 0 ||
          (run_reopen && cleanup_ops->load(std::memory_order_relaxed) == 0)) &&
         worker_err->load(std::memory_order_acquire) == ERROR_SUCCESS &&
         ::GetTickCount64() < warmup_deadline) {
    WaitBoundedMs(5);
  }
  const DWORD warmup_err = worker_err->load(std::memory_order_acquire);
  ASSERT_EQ(warmup_err, static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(warmup_err);
  ASSERT_GT(flush_ops->load(std::memory_order_relaxed), 0);
  if (run_reopen) {
    ASSERT_GT(cleanup_ops->load(std::memory_order_relaxed), 0);
  }

  for (int i = 0; i < iters; ++i) {
    const std::wstring &data_target = (i % 2 == 0) ? nt_data_b : nt_data_a;
    const auto rn_data = fstest::core::SetRenameInfo(
        h_data_rename.get(), data_target, nullptr, false);
    ASSERT_EQ(rn_data.status, STATUS_SUCCESS)
        << "data iter=" << i << ": "
        << fstest::core::FormatNtStatus(rn_data.status);

    const std::wstring &exec_target = (i % 2 == 0) ? nt_exec_b : nt_exec_a;
    const auto rn_exec = fstest::core::SetRenameInfo(
        h_exec_rename.get(), exec_target, nullptr, false);
    ASSERT_EQ(rn_exec.status, STATUS_SUCCESS)
        << "exec iter=" << i << ": "
        << fstest::core::FormatNtStatus(rn_exec.status);
  }

  stop->store(true, std::memory_order_release);
  ASSERT_TRUE(data_worker.Join(timeout_ms));
  if (run_reopen) {
    ASSERT_TRUE(reopen_worker.Join(timeout_ms));
  }
  const DWORD err = worker_err->load(std::memory_order_acquire);
  EXPECT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(err);
  EXPECT_GT(flush_ops->load(std::memory_order_relaxed), 0);
  if (run_reopen) {
    EXPECT_GT(cleanup_ops->load(std::memory_order_relaxed), 0);
  }

  exec_view.reset();
  exec_sec.reset();
  exec_data_view.reset();
  exec_data_sec.reset();
  h_exec.reset();
  h_exec_rename.reset();
  data_view.reset();
  data_sec.reset();
  h_data.reset();
  h_data_rename.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, UnmountCompletesWhileCreateAndMappedFlushOverlap) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"UnmountFlushVol");
  fs->SeedFile(L"\\unmount_flush.bin", std::vector<uint8_t>(kFileSize, 0x22u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  ScopedClearHooks clear_hooks(fs);

  const std::wstring path = mount.Path(L"unmount_flush.bin");
  const std::wstring mount_path = mount.mount_point();
  fstest::core::UniqueHandle h_map(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_map.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle sec(::CreateFileMappingW(
      h_map.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(sec.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(view.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  static_cast<volatile uint8_t *>(view.get())[0] = 0x77u;

  auto create_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  auto write_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(create_gate->valid() && write_gate->valid());
  fs->TrackGate(create_gate);
  fs->TrackGate(write_gate);

  const DWORD self_pid = ::GetCurrentProcessId();
  auto parked_create = std::make_shared<std::atomic<bool>>(false);
  auto parked_write = std::make_shared<std::atomic<bool>>(false);
  auto bad_nocache = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kCreate, [create_gate, parked_create, self_pid](
                                 const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\UNMOUNT_FLUSH.BIN" &&
        !parked_create->exchange(true, std::memory_order_acq_rel)) {
      create_gate->Enter();
    }
    return false;
  });
  fs->SetHook(FsOp::kWrite, [write_gate, parked_write, bad_nocache](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->PagingIo != 0 &&
        ctx.normalized_path == L"\\UNMOUNT_FLUSH.BIN") {
      if (ctx.file_info->Nocache == FALSE) {
        bad_nocache->fetch_add(1, std::memory_order_acq_rel);
      }
      if (!parked_write->exchange(true, std::memory_order_acq_rel)) {
        write_gate->Enter();
      }
    }
    return false;
  });

  auto create_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto flush_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(create_done->valid() && flush_done->valid());

  ScopedWorker create_worker(timeout_ms);
  ScopedWorker flush_worker(timeout_ms);
  RaceStopGuard release_create{create_gate, nullptr};
  RaceStopGuard release_write{write_gate, nullptr};

  ASSERT_TRUE(create_worker.Start([path, create_done]() {
    fstest::core::UniqueHandle h(
        ::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ::SetEvent(create_done->get());
  }));
  // Wait so IRP_MJ_CREATE sits ahead of the paging write in Dcb->PendingIrp.
  ASSERT_TRUE(create_gate->WaitForEntries(1, timeout_ms));

  void *view_ptr = view.get();
  ASSERT_TRUE(flush_worker.Start([view_ptr, flush_done]() {
    (void)::FlushViewOfFile(view_ptr, kBlockSize);
    ::SetEvent(flush_done->get());
  }));
  ASSERT_TRUE(write_gate->WaitForEntries(1, timeout_ms));

  // Unmount must drain the paging write ahead of the earlier CREATE (and defer
  // CREATE cancel off-thread) while both user-mode callbacks stay parked.
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_path.c_str()), FALSE);
  const DWORD flush_rc = ::WaitForSingleObject(flush_done->get(), timeout_ms);
  const DWORD create_rc = ::WaitForSingleObject(create_done->get(), timeout_ms);

  write_gate->ReleaseAll();
  create_gate->ReleaseAll();
  EXPECT_TRUE(write_gate->WaitForDrain(timeout_ms));
  EXPECT_TRUE(create_gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(write_gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(create_gate->SafetyTimeoutCount(), 0);
  fs->ClearHooks();
  EXPECT_EQ(bad_nocache->load(std::memory_order_acquire), 0);
  EXPECT_EQ(flush_rc, WAIT_OBJECT_0)
      << "FlushViewOfFile stayed blocked after DokanRemoveMountPoint";
  EXPECT_EQ(create_rc, WAIT_OBJECT_0)
      << "CreateFileW stayed blocked after DokanRemoveMountPoint";
  EXPECT_TRUE(flush_worker.Join(timeout_ms));
  EXPECT_TRUE(create_worker.Join(timeout_ms));

  view.reset();
  sec.reset();
  h_map.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr DWORD kBatchWorkerTeardownMs = 500u;

struct WorkerErrorCounts {
  std::atomic<int> timeouts{0};
  std::atomic<int> other{0};
  std::atomic<DWORD> first_other{ERROR_SUCCESS};

  void Record(DWORD err) noexcept {
    if (err == ERROR_NO_SYSTEM_RESOURCES || err == ERROR_SEM_TIMEOUT) {
      timeouts.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    other.fetch_add(1, std::memory_order_relaxed);
    DWORD expected = ERROR_SUCCESS;
    first_other.compare_exchange_strong(expected, err,
                                        std::memory_order_relaxed);
  }
};

// Waits for `extra` (if non-null) and every worker in `workers` against one
// shared deadline so a wedged batch does not wait sequentially per worker.
// Cancels synchronous I/O on all workers if any fail to join.
bool JoinWorkersByDeadline(std::vector<ScopedWorker> *workers,
                           ScopedWorker *extra, ULONGLONG deadline_ms) {
  auto join_one = [deadline_ms](ScopedWorker *w) {
    const ULONGLONG now = ::GetTickCount64();
    const DWORD remaining =
        (now < deadline_ms)
            ? static_cast<DWORD>(
                  (std::min<ULONGLONG>)(deadline_ms - now, MAXDWORD))
            : 0u;
    return w->Join(remaining);
  };
  bool all_joined = true;
  if (extra != nullptr && !join_one(extra)) {
    all_joined = false;
  }
  for (auto &worker : *workers) {
    if (!join_one(&worker)) {
      all_joined = false;
    }
  }
  if (!all_joined) {
    if (extra != nullptr) {
      extra->CancelSyncIo();
    }
    for (auto &worker : *workers) {
      worker.CancelSyncIo();
    }
  }
  return all_joined;
}

void RunParallelCreateSetEofAndFileMapping(bool single_thread) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr int kIters = 25;
  SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
  auto fs = ControllableFs::Create(L"MmapDeadlockVol");
  fs->SeedFile(L"\\shared.bin", std::vector<uint8_t>(4096, 0x11u));

  // Leave cfg.timeout_ms at the default (sys/event.c clamps values below the
  // 15000 ms DOKAN_IRP_PENDING_TIMEOUT floor).
  MountConfig cfg;
  cfg.single_thread = single_thread;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const int worker_count =
      single_thread ? 4 : (std::min)(ComputePullThreadCount() + 4, 12);
  const std::wstring target = mount.Path(L"shared.bin");
  auto barrier = std::make_shared<SyncBarrier>(worker_count);
  auto errors = std::make_shared<WorkerErrorCounts>();

  std::vector<ScopedWorker> workers;
  workers.reserve(static_cast<size_t>(worker_count));
  BarrierAbortGuard barrier_guard(barrier);
  for (int w = 0; w < worker_count; ++w) {
    workers.emplace_back(kBatchWorkerTeardownMs);
    ASSERT_TRUE(workers.back().Start([w, target, barrier, errors] {
      if (!barrier->ArriveAndWait()) {
        return;
      }
      for (int i = 0; i < kIters; ++i) {
        fstest::core::UniqueHandle h(::CreateFileW(
            target.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!h.valid()) {
          errors->Record(::GetLastError());
          continue;
        }
        LARGE_INTEGER pos{};
        pos.QuadPart = ((w + i) % 2 == 0) ? 4096 : 8192;
        if (::SetFilePointerEx(h.get(), pos, nullptr, FILE_BEGIN) == FALSE) {
          errors->Record(::GetLastError());
        } else if (::SetEndOfFile(h.get()) == FALSE) {
          errors->Record(::GetLastError());
        }
        fstest::core::UniqueHandle sec(::CreateFileMappingW(
            h.get(), nullptr, PAGE_READWRITE, 0, 4096, nullptr));
        if (!sec.valid()) {
          errors->Record(::GetLastError());
          continue;
        }
        fstest::core::UniqueViewOfFile view(
            ::MapViewOfFile(sec.get(), FILE_MAP_READ, 0, 0, 1));
        if (view.get() == nullptr) {
          errors->Record(::GetLastError());
          continue;
        }
        volatile uint8_t b = *static_cast<const uint8_t *>(view.get());
        (void)b;
      }
    }));
  }

  ASSERT_TRUE(JoinWorkersByDeadline(
      &workers, nullptr,
      ::GetTickCount64() + static_cast<ULONGLONG>(timeout_ms) * 2u));
  EXPECT_EQ(errors->timeouts.load(std::memory_order_acquire), 0);
  EXPECT_EQ(errors->other.load(std::memory_order_acquire), 0)
      << "first_err="
      << fstest::core::FormatWin32Error(
             errors->first_other.load(std::memory_order_acquire));
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies concurrent CreateFile + SetEndOfFile + CreateFileMappingW loops on
// the same file do not deadlock or hit the driver's IrpTimeout under
// single_thread (#759).
TEST(PagingAndFcbLockSuite,
     ParallelCreateSetEofAndFileMappingNoTimeoutSingleThread) {
  RunParallelCreateSetEofAndFileMapping(/*single_thread=*/true);
}

// Verifies concurrent CreateFile + SetEndOfFile + CreateFileMappingW loops on
// the same file do not deadlock or hit the driver's IrpTimeout when caller
// count exceeds the pull-thread pool (#759).
TEST(PagingAndFcbLockSuite,
     ParallelCreateSetEofAndFileMappingNoTimeoutMultiThread) {
  RunParallelCreateSetEofAndFileMapping(/*single_thread=*/false);
}

void RunImageSectionContendRound(
    const std::wstring &dll_path, int contend_count, DWORD timeout_ms,
    const std::shared_ptr<CallbackGate> &create_gate,
    const std::shared_ptr<std::atomic<bool>> &arm_gate) {
  constexpr DWORD kCreateGateWaitMs = 3000u;
  auto h_img = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(dll_path.c_str(), GENERIC_READ | GENERIC_EXECUTE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_img->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_TRUE(create_gate->Reset());
  arm_gate->store(true, std::memory_order_release);

  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto errors = std::make_shared<WorkerErrorCounts>();
  auto barrier = std::make_shared<SyncBarrier>(contend_count + 1);

  std::vector<ScopedWorker> workers;
  workers.reserve(static_cast<size_t>(contend_count));
  ScopedWorker map_worker(kBatchWorkerTeardownMs);
  BarrierAbortGuard barrier_guard(barrier);
  GateReleaseGuard release_guard(create_gate);
  for (int i = 0; i < contend_count; ++i) {
    workers.emplace_back(kBatchWorkerTeardownMs);
    ASSERT_TRUE(workers.back().Start([barrier, dll_path, errors] {
      if (!barrier->ArriveAndWait()) {
        return;
      }
      fstest::core::UniqueHandle h(::CreateFileW(
          dll_path.c_str(), GENERIC_READ | GENERIC_EXECUTE, kShareAll, nullptr,
          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        errors->Record(::GetLastError());
      }
    }));
  }

  ASSERT_TRUE(map_worker.Start([barrier, h_img, map_err] {
    if (!barrier->ArriveAndWait()) {
      return;
    }
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h_img->get(), nullptr, SEC_IMAGE | PAGE_READONLY, 0, 0, nullptr));
    if (!sec.valid()) {
      map_err->store(::GetLastError(), std::memory_order_release);
    }
  }));

  // Release once at least one contending create enters so MainResource
  // acquisition for SEC_IMAGE races live create/cleanup completions.
  static_cast<void>(create_gate->WaitForEntries(1, kCreateGateWaitMs));
  WaitBoundedMs(25);
  arm_gate->store(false, std::memory_order_release);
  create_gate->ReleaseAll();

  ASSERT_TRUE(JoinWorkersByDeadline(
      &workers, &map_worker,
      ::GetTickCount64() + static_cast<ULONGLONG>(timeout_ms) * 2u));
  EXPECT_TRUE(create_gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(create_gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(
             map_err->load(std::memory_order_acquire));
  EXPECT_EQ(errors->timeouts.load(std::memory_order_acquire), 0);
  EXPECT_EQ(errors->other.load(std::memory_order_acquire), 0)
      << "first_err="
      << fstest::core::FormatWin32Error(
             errors->first_other.load(std::memory_order_acquire));
  h_img->reset();
}

// Verifies SEC_IMAGE section creation while concurrent CreateFile calls contend
// for the same DLL completes before the driver's IrpTimeout under single_thread
// and saturated pull-thread pools (#1119).
TEST(PagingAndFcbLockSuite, ImageSectionCreateWithContendedCreatesNoTimeout) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::vector<uint8_t> pe_bytes;
  std::string error;
  ASSERT_TRUE(ReadSystemVersionDll(&pe_bytes, &error)) << error;

  for (bool single_thread : {true, false}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create(L"ImgSecDeadlockVol");
    fs->SeedFile(L"\\img.dll", pe_bytes);

    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring dll_path = mount.Path(L"img.dll");
    const int pull_count = single_thread ? 1 : ComputePullThreadCount();
    const int contend_count = (std::min)(pull_count + 2, 10);
    auto create_gate =
        CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
    fs->TrackGate(create_gate);
    auto arm_gate = std::make_shared<std::atomic<bool>>(false);
    fs->SetHook(FsOp::kCreate,
                [create_gate, arm_gate](const OpContext &ctx, NTSTATUS *) {
                  if (arm_gate->load(std::memory_order_acquire) &&
                      ctx.normalized_path == L"\\IMG.DLL") {
                    create_gate->Enter();
                  }
                  return false;
                });
    ScopedClearHooks clear_hooks(fs);

    for (int round = 0; round < 3; ++round) {
      SCOPED_TRACE("round=" + std::to_string(round));
      ASSERT_NO_FATAL_FAILURE(RunImageSectionContendRound(
          dll_path, contend_count, timeout_ms, create_gate, arm_gate));
    }

    fs->ClearHooks();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

void AssertExclusiveOplocksRejectedWithTwoHandles(HANDLE h1, DWORD timeout_ms) {
  const DWORD wait_ms = (std::min)(timeout_ms, kXfailOplockWaitMs);

  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel =
      OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  const IoctlOutcome rw_res =
      SendIoctlBounded(h1, FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf),
                       &out_buf, sizeof(out_buf), wait_ms);
  EXPECT_FALSE(rw_res.timed_out);
  EXPECT_FALSE(rw_res.succeeded);
  EXPECT_EQ(rw_res.win32_error, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
      << fstest::core::FormatWin32Error(rw_res.win32_error);

  const IoctlOutcome l1_res = SendIoctlBounded(h1, FSCTL_REQUEST_OPLOCK_LEVEL_1,
                                               nullptr, 0, nullptr, 0, wait_ms);
  EXPECT_FALSE(l1_res.timed_out);
  EXPECT_FALSE(l1_res.succeeded);
  EXPECT_EQ(l1_res.win32_error, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
      << fstest::core::FormatWin32Error(l1_res.win32_error);
}

void AssertLevel1OplockGrantedOnSingleHandle(const std::wstring &path) {
  fstest::core::UniqueHandle h1(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard l1_guard;
  l1_guard.handle = h1.get();
  l1_guard.req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(l1_guard.req->valid());
  DWORD bytes = 0;
  const BOOL ok =
      ::DeviceIoControl(h1.get(), FSCTL_REQUEST_OPLOCK_LEVEL_1, nullptr, 0,
                        nullptr, 0, &bytes, &l1_guard.req->ov);
  ASSERT_FALSE(ok);
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  l1_guard.req->pending = true;
}

TEST(PagingAndFcbLockSuite, ExclusiveOplockHonorsOpenCountWithUserModeLocks) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  for (bool user_mode_locks : {false, true}) {
    SCOPED_TRACE(user_mode_locks ? "user_mode_locks" : "kernel_locks");
    auto fs = ControllableFs::Create(L"OplockCountVol");
    fs->SeedFile(L"\\oplock_count.bin", std::vector<uint8_t>(kBlockSize, 0x33));

    MountConfig cfg;
    cfg.extra_options = user_mode_locks ? DOKAN_OPTION_FILELOCK_USER_MODE : 0;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(L"oplock_count.bin");

    // Single handle: exclusive R|W and legacy Level 1 oplocks must succeed.
    {
      fstest::core::UniqueHandle h1(
          ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                        nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
      ASSERT_TRUE(h1.valid())
          << fstest::core::FormatWin32Error(::GetLastError());
      AsyncRequestGuard rw_guard;
      ASSERT_TRUE(StartPendingOplockRequest(
          h1.get(), OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE,
          &rw_guard));
    }
    ASSERT_NO_FATAL_FAILURE(AssertLevel1OplockGrantedOnSingleHandle(path));

    // Two open handles: exclusive R|W and Level 1 oplocks must be rejected.
    {
      fstest::core::UniqueHandle h1(
          ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                        nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
      fstest::core::UniqueHandle h2(::CreateFileW(
          path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      ASSERT_TRUE(h1.valid() && h2.valid())
          << fstest::core::FormatWin32Error(::GetLastError());
      ASSERT_NO_FATAL_FAILURE(
          AssertExclusiveOplocksRejectedWithTwoHandles(h1.get(), timeout_ms));
    }

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

struct UserModeRangeLockTable {
  struct Range {
    int64_t offset = 0;
    uint32_t length = 0;
  };

  std::mutex mu;
  std::vector<Range> held;
  std::atomic<int> lock_calls{0};
  std::atomic<int> unlock_calls{0};

  NTSTATUS Lock(int64_t offset, uint32_t length) {
    lock_calls.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> guard(mu);
    const uint64_t start = static_cast<uint64_t>(offset);
    const uint64_t end = start + static_cast<uint64_t>(length);
    for (const Range &r : held) {
      const uint64_t r_start = static_cast<uint64_t>(r.offset);
      const uint64_t r_end = r_start + static_cast<uint64_t>(r.length);
      if (start < r_end && r_start < end) {
        return STATUS_LOCK_NOT_GRANTED;
      }
    }
    held.push_back(Range{offset, length});
    return STATUS_SUCCESS;
  }

  NTSTATUS Unlock(int64_t offset, uint32_t length) {
    unlock_calls.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> guard(mu);
    for (auto it = held.begin(); it != held.end(); ++it) {
      if (it->offset == offset && it->length == length) {
        held.erase(it);
        return STATUS_SUCCESS;
      }
    }
    return STATUS_RANGE_NOT_LOCKED;
  }
};

void AssertSharedFileOplocksDeclined(HANDLE handle, DWORD wait_ms) {
  const std::array<DWORD, 2> levels = {
      OPLOCK_LEVEL_CACHE_READ,
      OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE,
  };
  for (DWORD level : levels) {
    REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
    in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
    in_buf.StructureLength = sizeof(in_buf);
    in_buf.RequestedOplockLevel = level;
    in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
    REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
    const IoctlOutcome res =
        SendIoctlBounded(handle, FSCTL_REQUEST_OPLOCK, &in_buf, sizeof(in_buf),
                         &out_buf, sizeof(out_buf), wait_ms);
    EXPECT_FALSE(res.timed_out);
    EXPECT_FALSE(res.succeeded);
    EXPECT_EQ(res.win32_error, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
        << fstest::core::FormatWin32Error(res.win32_error);
  }

  const IoctlOutcome l2_res = SendIoctlBounded(
      handle, FSCTL_REQUEST_OPLOCK_LEVEL_2, nullptr, 0, nullptr, 0, wait_ms);
  EXPECT_FALSE(l2_res.timed_out);
  EXPECT_FALSE(l2_res.succeeded);
  EXPECT_EQ(l2_res.win32_error, static_cast<DWORD>(ERROR_OPLOCK_NOT_GRANTED))
      << fstest::core::FormatWin32Error(l2_res.win32_error);
}

void AssertDirectoryLockRejectedInKernel(const std::wstring &dir_path,
                                         UserModeRangeLockTable *table) {
  fstest::core::UniqueHandle dir_h(
      ::CreateFileW(dir_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(dir_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  OVERLAPPED ov{};
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_FALSE(::LockFileEx(dir_h.get(),
                            LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                            /*dwReserved=*/0, kBlockSize, 0, &ov));
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER))
      << fstest::core::FormatWin32Error(::GetLastError());

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_FALSE(
      ::UnlockFileEx(dir_h.get(), /*dwReserved=*/0, kBlockSize, 0, &ov));
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER))
      << fstest::core::FormatWin32Error(::GetLastError());

  EXPECT_EQ(table->lock_calls.load(std::memory_order_acquire), 0);
  EXPECT_EQ(table->unlock_calls.load(std::memory_order_acquire), 0);
}

void AssertDirectorySharedOplocksAllowed(const std::wstring &dir_path) {
  fstest::core::UniqueHandle d1(::CreateFileW(
      dir_path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  fstest::core::UniqueHandle d2(::CreateFileW(
      dir_path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(d1.valid() && d2.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard r_guard;
  ASSERT_TRUE(
      StartPendingOplockRequest(d1.get(), OPLOCK_LEVEL_CACHE_READ, &r_guard));
  AsyncRequestGuard rh_guard;
  ASSERT_TRUE(StartPendingOplockRequest(
      d2.get(), OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE,
      &rh_guard));
}

void AssertExclusiveOplockDowngradeBrokenByUserModeLockAbove4KiB(
    const std::wstring &file_path, UserModeRangeLockTable *table,
    DWORD timeout_ms) {
  fstest::core::UniqueHandle h1(::CreateFileW(
      file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard rw_guard;
  ASSERT_TRUE(StartPendingOplockRequest(
      h1.get(), OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE, &rw_guard));

  // Same-handle user-mode locks at offsets 0 and 4096 must succeed without
  // breaking the holder's own exclusive R|W oplock.
  ASSERT_TRUE(RunByteRangeLockOverlappedSync(
      h1.get(), /*lock=*/true, /*offset=*/0, kBlockSize, timeout_ms));
  ASSERT_TRUE(RunByteRangeLockOverlappedSync(
      h1.get(), /*lock=*/true, /*offset=*/kBlockSize, kBlockSize, timeout_ms));
  EXPECT_EQ(::WaitForSingleObject(rw_guard.req->event.get(), 0), WAIT_TIMEOUT);
  ASSERT_TRUE(RunByteRangeLockOverlappedSync(
      h1.get(), /*lock=*/false, /*offset=*/0, kBlockSize, timeout_ms));
  ASSERT_TRUE(RunByteRangeLockOverlappedSync(
      h1.get(), /*lock=*/false, /*offset=*/kBlockSize, kBlockSize, timeout_ms));
  EXPECT_EQ(::WaitForSingleObject(rw_guard.req->event.get(), 0), WAIT_TIMEOUT);

  // Opening a peer handle breaks R|W -> R (ack required); acknowledge down to
  // R so the holder retains a pending downgraded Read oplock.
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(file_path);
  auto h2 = OpenNtObject(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
          fstest::nt::kFileCompleteIfOplocked);
  ASSERT_TRUE(h2.ok()) << fstest::core::FormatNtStatus(h2.status);

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(h1.get(), rw_guard.req.get(), timeout_ms,
                                  &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_GE(break_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER break_out{};
  std::memcpy(&break_out, rw_guard.req->buf.ptr, sizeof(break_out));
  EXPECT_EQ(
      break_out.OriginalOplockLevel,
      static_cast<DWORD>(OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE));
  EXPECT_EQ(break_out.NewOplockLevel,
            static_cast<DWORD>(OPLOCK_LEVEL_CACHE_READ));
  EXPECT_NE(break_out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);

  AsyncRequestGuard ack_guard;
  ack_guard.handle = h1.get();
  ack_guard.req = std::make_unique<AsyncRequest>(
      static_cast<DWORD>(sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)));
  ASSERT_TRUE(ack_guard.req->valid());
  REQUEST_OPLOCK_INPUT_BUFFER ack_in{};
  ack_in.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  ack_in.StructureLength = sizeof(ack_in);
  ack_in.RequestedOplockLevel = OPLOCK_LEVEL_CACHE_READ;
  ack_in.Flags = REQUEST_OPLOCK_INPUT_FLAG_ACK;
  DWORD ack_bytes = 0;
  ASSERT_FALSE(::DeviceIoControl(h1.get(), FSCTL_REQUEST_OPLOCK, &ack_in,
                                 sizeof(ack_in), ack_guard.req->buf.ptr,
                                 ack_guard.req->size(), &ack_bytes,
                                 &ack_guard.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
      << fstest::core::FormatWin32Error(::GetLastError());
  ack_guard.req->pending = true;

  // Peer user-mode lock at offset 4096 (>= initial AllocationSize) must break
  // the downgraded Read oplock to None and invoke user-mode LockFile.
  OVERLAPPED peer_ov{};
  peer_ov.Offset = kBlockSize;
  ASSERT_NE(::LockFileEx(h2.value->get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                         /*dwReserved=*/0, kBlockSize, 0, &peer_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  // Duplicate overlapping lock must fail through the real user-mode handler.
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_FALSE(::LockFileEx(h2.value->get(),
                            LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                            /*dwReserved=*/0, kBlockSize, 0, &peer_ov));
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_LOCK_VIOLATION))
      << fstest::core::FormatWin32Error(::GetLastError());

  DWORD r_break_err = ERROR_SUCCESS;
  DWORD r_break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(h1.get(), ack_guard.req.get(), timeout_ms,
                                  &r_break_err, &r_break_bytes));
  ASSERT_EQ(r_break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(r_break_err);
  ASSERT_GE(r_break_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER r_out{};
  std::memcpy(&r_out, ack_guard.req->buf.ptr, sizeof(r_out));
  EXPECT_EQ(r_out.OriginalOplockLevel,
            static_cast<DWORD>(OPLOCK_LEVEL_CACHE_READ));
  EXPECT_EQ(r_out.NewOplockLevel, 0u);
  EXPECT_EQ(r_out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);

  ASSERT_NE(::UnlockFileEx(h2.value->get(), /*dwReserved=*/0, kBlockSize, 0,
                           &peer_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(table->lock_calls.load(std::memory_order_acquire), 4);
  EXPECT_EQ(table->unlock_calls.load(std::memory_order_acquire), 3);
}

TEST(PagingAndFcbLockSuite, UserModeLocksEnforcePreChecksAndOplockPolicy) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::min)(timeout_ms, kXfailOplockWaitMs);
  auto fs = ControllableFs::Create(L"UserLockPolicyVol");
  fs->SeedFile(L"\\policy.bin", std::vector<uint8_t>(kBlockSize * 2, 0x5Au));
  fs->SeedDirectory(L"\\policy_dir");

  const DWORD self_pid = ::GetCurrentProcessId();
  auto lock_table = std::make_shared<UserModeRangeLockTable>();
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kLockFile, [lock_table, self_pid](const OpContext &ctx,
                                                      NTSTATUS *st) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        (ctx.normalized_path != L"\\POLICY.BIN" &&
         ctx.normalized_path != L"\\POLICY_DIR")) {
      return false;
    }
    *st = lock_table->Lock(ctx.offset, ctx.length);
    return true;
  });
  fs->SetHook(FsOp::kUnlockFile, [lock_table, self_pid](const OpContext &ctx,
                                                        NTSTATUS *st) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        (ctx.normalized_path != L"\\POLICY.BIN" &&
         ctx.normalized_path != L"\\POLICY_DIR")) {
      return false;
    }
    *st = lock_table->Unlock(ctx.offset, ctx.length);
    return true;
  });

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_FILELOCK_USER_MODE;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_path = mount.Path(L"policy.bin");
  const std::wstring dir_path = mount.Path(L"policy_dir");

  ASSERT_NO_FATAL_FAILURE(
      AssertDirectoryLockRejectedInKernel(dir_path, lock_table.get()));

  {
    fstest::core::UniqueHandle h1(::CreateFileW(
        file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(h1.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(AssertSharedFileOplocksDeclined(h1.get(), wait_ms));
  }

  ASSERT_NO_FATAL_FAILURE(
      AssertExclusiveOplockDowngradeBrokenByUserModeLockAbove4KiB(
          file_path, lock_table.get(), timeout_ms));
  ASSERT_NO_FATAL_FAILURE(AssertDirectorySharedOplocksAllowed(dir_path));

  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct PendingNtLock {
  fstest::nt::IoStatusBlock iosb{};
  fstest::core::UniqueHandle event;
  bool pending = false;

  PendingNtLock()
      : event(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                             /*bInitialState=*/FALSE, nullptr)) {}
  bool valid() const noexcept { return event.valid(); }
};

// RAII guard for an async NtLockFile whose handle may be closed before the IRP
// completes. If `cancel_handle` is still valid on unwind, issues CancelIoEx
// before waiting; abandons the heap IoStatusBlock on timeout to avoid UAF.
struct PendingNtLockGuard {
  std::unique_ptr<PendingNtLock> state;
  HANDLE cancel_handle = INVALID_HANDLE_VALUE;
  DWORD drain_timeout_ms = 0;

  explicit PendingNtLockGuard(DWORD timeout_ms)
      : state(std::make_unique<PendingNtLock>()),
        drain_timeout_ms(timeout_ms) {}
  ~PendingNtLockGuard() { DrainOrAbandon(); }

  PendingNtLockGuard(const PendingNtLockGuard &) = delete;
  PendingNtLockGuard &operator=(const PendingNtLockGuard &) = delete;

  bool WaitAndDisarm(DWORD timeout_ms, NTSTATUS *status_out,
                     ULONG_PTR *info_out = nullptr) noexcept {
    if (state == nullptr || !state->pending || !state->valid()) {
      return false;
    }
    if (::WaitForSingleObject(state->event.get(), timeout_ms) !=
        WAIT_OBJECT_0) {
      return false;
    }
    if (state->iosb.status == STATUS_PENDING) {
      return false;
    }
    state->pending = false;
    if (status_out != nullptr) {
      *status_out = state->iosb.status;
    }
    if (info_out != nullptr) {
      *info_out = state->iosb.information;
    }
    return true;
  }

  void DrainOrAbandon() noexcept {
    if (state == nullptr || !state->pending) {
      return;
    }
    if (cancel_handle != INVALID_HANDLE_VALUE && cancel_handle != nullptr) {
      static_cast<void>(::CancelIoEx(cancel_handle, nullptr));
    }
    if (state->valid() &&
        ::WaitForSingleObject(state->event.get(), drain_timeout_ms) ==
            WAIT_OBJECT_0 &&
        state->iosb.status != STATUS_PENDING) {
      state->pending = false;
      return;
    }
    MarkHarnessLeaked();
    RecordFatalTeardownFailure();
    static_cast<void>(state.release());
  }
};

struct RawUserLockPeerRecord {
  ULONG64 context = 0;
  uint32_t lock_count = 0;
  uint32_t cleanup_count = 0;
  ULONG64 lock_serial = 0;
  ULONG64 cleanup_serial = 0;
  uint64_t lock_pull_seq = 0;
  uint64_t cleanup_pull_seq = 0;
  bool lock_after_cleanup = false;
};

struct RawUserLockPumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  fstest::core::UniqueHandle held_lock_ready;
  std::atomic<bool> stop{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<NTSTATUS> reply_error{STATUS_SUCCESS};
  std::atomic<bool> reply_timed_out{false};

  std::atomic<NTSTATUS> next_lock_status{STATUS_SUCCESS};
  std::atomic<NTSTATUS> next_unlock_status{STATUS_SUCCESS};
  std::atomic<ULONG> next_lock_inline_len{0u};
  std::atomic<uint32_t> injected_locks{0u};
  std::atomic<uint32_t> injected_unlocks{0u};

  // When true, the pump leaves the next tracked IRP_MN_LOCK unanswered, stores
  // its serial in held_lock_serial, signals held_lock_ready, and keeps pulling.
  std::atomic<bool> hold_next_lock{false};
  std::atomic<ULONG64> held_lock_serial{0u};

  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
  std::wstring isolated_prefix_key;

  std::mutex mu;
  std::wstring tracked_key;
  bool track_only_complete_if_oplocked = false;
  ULONG64 next_context = 0x1000u;
  uint64_t pull_seq = 0;
  RawUserLockPeerRecord current_peer{};

  void BeginTracking(std::wstring_view key, bool only_complete_if_oplocked) {
    std::lock_guard<std::mutex> guard(mu);
    tracked_key = ControllableFs::NormalizeKey(key);
    track_only_complete_if_oplocked = only_complete_if_oplocked;
    current_peer = RawUserLockPeerRecord{};
  }

  RawUserLockPeerRecord SnapshotPeer() {
    std::lock_guard<std::mutex> guard(mu);
    return current_peer;
  }
};

struct HeldLockReplyGuard {
  HANDLE disk = INVALID_HANDLE_VALUE;
  RawUserLockPumpState *st = nullptr;
  DWORD timeout_ms = 0;
  bool armed = true;

  ~HeldLockReplyGuard() {
    if (st != nullptr) {
      st->hold_next_lock.store(false, std::memory_order_release);
    }
    if (!armed || st == nullptr || disk == INVALID_HANDLE_VALUE ||
        disk == nullptr) {
      return;
    }
    const ULONG64 serial = st->held_lock_serial.load(std::memory_order_acquire);
    if (serial != 0u) {
      EVENT_INFORMATION reply{};
      reply.Length = sizeof(reply);
      reply.Flags = DOKAN_EVENT_INFO_NO_PULL;
      reply.SerialNumber = serial;
      reply.Status = STATUS_CANCELLED;
      static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL,
                                         &reply, sizeof(reply), nullptr, 0,
                                         timeout_ms));
    }
  }
};

bool SendRawUserLockReply(HANDLE disk, EVENT_INFORMATION reply,
                          DWORD timeout_ms, RawUserLockPumpState *st) {
  reply.Flags |= DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT orphan_out{};
  const bool needs_orphan_buf =
      (reply.Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
      fstest::nt::NtSuccess(reply.Status);
  const FsctlOutcome out = SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, &reply, sizeof(reply),
      needs_orphan_buf ? &orphan_out : nullptr,
      needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, timeout_ms);
  if (out.succeeded_strict()) {
    return true;
  }
  if (!st->stop.load(std::memory_order_acquire)) {
    if (out.timed_out) {
      st->reply_timed_out.store(true, std::memory_order_release);
    }
    st->reply_error.store(out.status, std::memory_order_release);
  }
  return false;
}

void FillRawUserLockCreateReply(const EVENT_CONTEXT *ev, ULONG ev_len,
                                RawUserLockPumpState *st,
                                EVENT_INFORMATION *reply) {
  constexpr ULONG64 kDefaultContext = 1u;
  constexpr ACCESS_MASK kRwAccess = FILE_READ_DATA | FILE_WRITE_DATA;
  reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;

  std::wstring key;
  const bool has_key = ExtractCreateEventKey(ev, ev_len, &key);
  const bool in_isolated = has_key && !st->isolated_prefix_key.empty() &&
                           key.compare(0, st->isolated_prefix_key.size(),
                                       st->isolated_prefix_key) == 0;
  // Reject external-process opens on isolated test files so background scanners
  // do not interfere with exclusive R|W oplock grants.
  if (in_isolated && ev->ProcessId != st->self_pid) {
    reply->Status = STATUS_ACCESS_DENIED;
    reply->Context = 0;
    return;
  }

  const ULONG create_opts = ev->Operation.Create.CreateOptions;
  const ACCESS_MASK desired =
      ev->Operation.Create.SecurityContext.DesiredAccess;
  const bool is_self_rw =
      ev->ProcessId == st->self_pid && (desired & kRwAccess) == kRwAccess &&
      (create_opts & fstest::nt::kFileOpenForBackupIntent) == 0u;
  const bool has_complete_if_oplocked =
      (create_opts & fstest::nt::kFileCompleteIfOplocked) != 0u;

  ULONG64 assigned_ctx = kDefaultContext;
  if (is_self_rw && has_key) {
    std::lock_guard<std::mutex> guard(st->mu);
    const bool matches_mode =
        (has_complete_if_oplocked == st->track_only_complete_if_oplocked);
    if (key == st->tracked_key && matches_mode &&
        st->current_peer.context == 0) {
      assigned_ctx = st->next_context++;
      st->current_peer = RawUserLockPeerRecord{};
      st->current_peer.context = assigned_ctx;
    }
  }
  reply->Context = assigned_ctx;
  reply->Status = STATUS_SUCCESS;
  reply->Operation.Create.Information =
      static_cast<ULONG>(fstest::nt::kFileOpened);
}

void ApplyOptionalLockInlinePayload(const RawUserLockPumpState *st,
                                    EVENT_INFORMATION *reply) {
  const ULONG inline_len =
      st->next_lock_inline_len.load(std::memory_order_acquire);
  if (inline_len > 0u && inline_len <= sizeof(reply->Buffer)) {
    reply->BufferLength = inline_len;
    std::memset(reinterpret_cast<uint8_t *>(reply) +
                    offsetof(EVENT_INFORMATION, Buffer),
                0x5A, inline_len);
  }
}

bool RecordRawUserLockPeerEvent(const EVENT_CONTEXT *ev,
                                RawUserLockPumpState *st) {
  std::lock_guard<std::mutex> guard(st->mu);
  const uint64_t seq = ++st->pull_seq;
  if (ev->Context == 0u || ev->Context != st->current_peer.context) {
    return false;
  }
  if (ev->MajorFunction == kIrpMjLockControl &&
      ev->MinorFunction == kIrpMnLock) {
    ++st->current_peer.lock_count;
    st->current_peer.lock_serial = ev->SerialNumber;
    st->current_peer.lock_pull_seq = seq;
    if (st->current_peer.cleanup_count > 0u) {
      st->current_peer.lock_after_cleanup = true;
    }
  } else if (ev->MajorFunction == kIrpMjCleanup) {
    ++st->current_peer.cleanup_count;
    st->current_peer.cleanup_serial = ev->SerialNumber;
    st->current_peer.cleanup_pull_seq = seq;
  }
  return true;
}

// Returns false when the tracked IRP_MN_LOCK is intentionally held open for the
// caller to reply to later.
bool FillRawUserLockControlReply(const EVENT_CONTEXT *ev, bool is_tracked,
                                 RawUserLockPumpState *st,
                                 EVENT_INFORMATION *reply) {
  if (is_tracked && ev->MinorFunction == kIrpMnLock) {
    if (st->hold_next_lock.exchange(false, std::memory_order_acq_rel)) {
      st->held_lock_serial.store(ev->SerialNumber, std::memory_order_release);
      ::SetEvent(st->held_lock_ready.get());
      return false;
    }
    reply->Status = st->next_lock_status.load(std::memory_order_acquire);
    ApplyOptionalLockInlinePayload(st, reply);
    st->injected_locks.fetch_add(1u, std::memory_order_acq_rel);
    return true;
  }
  if (is_tracked && ev->MinorFunction == kIrpMnUnlockSingle) {
    reply->Status = st->next_unlock_status.load(std::memory_order_acquire);
    ApplyOptionalLockInlinePayload(st, reply);
    st->injected_unlocks.fetch_add(1u, std::memory_order_acq_rel);
    return true;
  }
  reply->Status = STATUS_SUCCESS;
  return true;
}

bool HandleRawUserLockEvent(const EVENT_CONTEXT *ev, ULONG ev_len,
                            RawUserLockPumpState *st) {
  if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
      ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return true;
  }

  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = ev->SerialNumber;

  if (ev->MajorFunction == kIrpMjCreate) {
    FillRawUserLockCreateReply(ev, ev_len, st, &reply);
    return SendRawUserLockReply(st->disk.get(), reply, st->timeout_ms, st);
  }

  const bool is_tracked = RecordRawUserLockPeerEvent(ev, st);
  if (ev->MajorFunction == kIrpMjLockControl) {
    if (!FillRawUserLockControlReply(ev, is_tracked, st, &reply)) {
      return true;
    }
  } else if (ev->MajorFunction == kIrpMjCleanup) {
    reply.Status = STATUS_SUCCESS;
  } else {
    reply.Status = STATUS_NOT_IMPLEMENTED;
  }

  return SendRawUserLockReply(st->disk.get(), reply, st->timeout_ms, st);
}

void RunRawUserLockPump(const std::shared_ptr<RawUserLockPumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0u);
  std::vector<uint64_t> aligned_words;
  ::SetEvent(st->pump_ready.get());
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0u, out_buf.data(),
        static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->last_status.store(res.status, std::memory_order_release);
        st->last_timed_out.store(res.timed_out, std::memory_order_release);
      }
      return;
    }
    size_t off = 0;
    const size_t total = static_cast<size_t>(res.information);
    while (off < total && total - off >= sizeof(EVENT_CONTEXT)) {
      ULONG ev_len = 0;
      std::memcpy(&ev_len,
                  out_buf.data() + off + offsetof(EVENT_CONTEXT, Length),
                  sizeof(ev_len));
      if (ev_len < sizeof(EVENT_CONTEXT) || ev_len > total - off) {
        break;
      }
      aligned_words.resize((static_cast<size_t>(ev_len) + 7u) / 8u);
      std::memcpy(aligned_words.data(), out_buf.data() + off, ev_len);
      const auto *ev =
          reinterpret_cast<const EVENT_CONTEXT *>(aligned_words.data());
      if (!HandleRawUserLockEvent(ev, ev_len, st.get())) {
        return;
      }
      off += ev_len;
    }
  }
}

void StartRawUserLockSession(DWORD timeout_ms, std::wstring_view isolated_key,
                             MountSlot *slot, RawDriverSession *session,
                             std::shared_ptr<RawUserLockPumpState> *st_out,
                             ScopedWorker *pump, std::wstring *nt_prefix_out) {
  std::string error;
  ASSERT_TRUE(session->Start(slot->mount_point(),
                             DOKAN_EVENT_FILELOCK_USER_MODE,
                             /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session->OpenDiskDevice(&error)) << error;

  // Give the blocking pull thread its own overlapped disk-device handle so the
  // main thread can submit held-lock replies and release without sharing it.
  const std::wstring disk_nt =
      KernelDeviceToNtPath(session->info().device_name);
  auto opened_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok())
      << fstest::core::FormatNtStatus(opened_disk.status);

  auto st = std::make_shared<RawUserLockPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->pump_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->held_lock_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  st->isolated_prefix_key = std::wstring(isolated_key);
  ASSERT_TRUE(st->pump_ready.valid() && st->held_lock_ready.valid());

  // Arm Vcb->HasEventWait before opening files on the volume.
  EVENT_INFORMATION arm{};
  arm.Length = sizeof(arm);
  arm.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  ASSERT_TRUE(SendFsctlBounded(session->disk_handle(),
                               FSCTL_EVENT_PROCESS_N_PULL, &arm, sizeof(arm),
                               nullptr, 0u, timeout_ms)
                  .ok());

  ASSERT_TRUE(pump->Start([st] { RunRawUserLockPump(st); }));
  if (::WaitForSingleObject(st->pump_ready.get(), timeout_ms) !=
      WAIT_OBJECT_0) {
    // Release before returning so the caller's ~ScopedWorker() does not wait on
    // a blocking pull before ~RawDriverSession() runs.
    st->stop.store(true, std::memory_order_release);
    static_cast<void>(session->Release(timeout_ms));
    FAIL() << "Raw user-mode lock pump did not signal ready before timeout";
  }
  *nt_prefix_out = L"\\??\\" + std::wstring(1, slot->drive_letter()) + L":\\";
  *st_out = std::move(st);
}

void AssertRawUserLockPumpHealthy(const RawUserLockPumpState &st) {
  EXPECT_FALSE(st.last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st.last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st.last_status.load(std::memory_order_acquire));
  EXPECT_FALSE(st.reply_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st.reply_error.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st.reply_error.load(std::memory_order_acquire));
}

FsctlOutcome AckRawOplockToNone(HANDLE holder, DWORD timeout_ms) {
  REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
  in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  in_buf.StructureLength = sizeof(in_buf);
  in_buf.RequestedOplockLevel = 0;
  in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_ACK;
  REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  return SendFsctlBounded(holder, FSCTL_REQUEST_OPLOCK, &in_buf,
                          static_cast<ULONG>(sizeof(in_buf)), &out_buf,
                          static_cast<ULONG>(sizeof(out_buf)), timeout_ms);
}

void OpenRawRwOplockBreakAndParkLock(const std::wstring &nt_path,
                                     std::wstring_view key,
                                     RawUserLockPumpState *st, DWORD timeout_ms,
                                     fstest::core::UniqueHandle *holder_out,
                                     AsyncRequestGuard *break_guard,
                                     fstest::core::UniqueHandle *peer_out,
                                     PendingNtLockGuard *lock_guard) {
  st->BeginTracking(key, /*only_complete_if_oplocked=*/true);

  auto holder = OpenNtObject(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(holder.ok()) << fstest::core::FormatNtStatus(holder.status);
  *holder_out = std::move(*holder.value);

  ASSERT_TRUE(StartPendingOplockRequest(
      holder_out->get(), OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE,
      break_guard));

  auto peer = OpenNtObject(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
      kShareAll, FILE_NON_DIRECTORY_FILE | fstest::nt::kFileCompleteIfOplocked);
  ASSERT_TRUE(peer.ok()) << fstest::core::FormatNtStatus(peer.status);
  *peer_out = std::move(*peer.value);
  ASSERT_NE(st->SnapshotPeer().context, 0u);

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder_out->get(), break_guard->req.get(),
                                  timeout_ms, &break_err, &break_bytes));
  ASSERT_EQ(break_err, static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_GE(break_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER break_out{};
  std::memcpy(&break_out, break_guard->req->buf.ptr, sizeof(break_out));
  ASSERT_NE(break_out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);

  LARGE_INTEGER off{};
  LARGE_INTEGER len{};
  len.QuadPart = 64;
  lock_guard->state->iosb.status = STATUS_PENDING;
  lock_guard->state->iosb.information = 0x1234u;
  const NTSTATUS lock_st = fstest::core::Ntdll().NtLockFile(
      peer_out->get(), lock_guard->state->event.get(), nullptr, nullptr,
      &lock_guard->state->iosb, &off, &len, /*Key=*/0u,
      /*FailImmediately=*/TRUE, /*ExclusiveLock=*/TRUE);
  ASSERT_EQ(lock_st, STATUS_PENDING) << fstest::core::FormatNtStatus(lock_st);
  lock_guard->state->pending = true;
}

// Bypasses dokan/lock.c's DokanNormalizeLockStatus via RawDriverSession so
// DokanCompleteLock (sys/lock.c) is exercised directly.
TEST(PagingAndFcbLockSuite, UserModeLockCompletionRejectsNonZeroNtSuccess) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtLockFile, nullptr);
  ASSERT_NE(ntdll.NtUnlockFile, nullptr);
  ASSERT_NE(ntdll.NtClose, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  std::shared_ptr<RawUserLockPumpState> st;
  ScopedWorker pump(timeout_ms);
  std::wstring nt_prefix;
  ASSERT_NO_FATAL_FAILURE(StartRawUserLockSession(
      timeout_ms, L"\\UMLOCK_ST_", &slot, &session, &st, &pump, &nt_prefix));
  // Declare h before release_guard so an early ASSERT return unmounts before
  // ~UniqueHandle() sends IRP_MJ_CLEANUP against a possibly stopped pump.
  fstest::core::UniqueHandle h;
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};

  st->BeginTracking(L"\\umlock_st_target.bin",
                    /*only_complete_if_oplocked=*/false);
  auto opened =
      OpenNtObject(nt_prefix + L"umlock_st_target.bin",
                   FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
                   kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(opened.ok()) << fstest::core::FormatNtStatus(opened.status);
  h = std::move(*opened.value);
  ASSERT_NE(st->SnapshotPeer().context, 0u);

  struct LockStatusCase {
    const char *name;
    NTSTATUS reply_status;
    ULONG inline_len;
    NTSTATUS expected_status;
  };
  constexpr LockStatusCase kLockCases[] = {
      {"success", STATUS_SUCCESS, 0u, STATUS_SUCCESS},
      {"success_with_inline_bytes", STATUS_SUCCESS, 4u, STATUS_SUCCESS},
      {"wait_1", static_cast<NTSTATUS>(0x00000001L), 0u,
       STATUS_INVALID_PARAMETER},
      {"timeout", STATUS_TIMEOUT, 0u, STATUS_INVALID_PARAMETER},
      {"pending", STATUS_PENDING, 0u, STATUS_INVALID_PARAMETER},
      {"reparse", static_cast<NTSTATUS>(0x00000104L), 4u,
       STATUS_INVALID_PARAMETER},
      {"info_name_exists", static_cast<NTSTATUS>(0x40000000L), 0u,
       STATUS_INVALID_PARAMETER},
      {"max_positive", static_cast<NTSTATUS>(0x7FFFFFFFL), 0u,
       STATUS_INVALID_PARAMETER},
      {"warning_overflow", STATUS_BUFFER_OVERFLOW, 0u, STATUS_BUFFER_OVERFLOW},
      {"lock_not_granted", STATUS_LOCK_NOT_GRANTED, 0u,
       STATUS_LOCK_NOT_GRANTED},
      {"success_after_reject", STATUS_SUCCESS, 0u, STATUS_SUCCESS},
  };

  uint32_t expected_locks = 0;
  for (const auto &tc : kLockCases) {
    SCOPED_TRACE(std::string("lock:") + tc.name);
    st->next_lock_status.store(tc.reply_status, std::memory_order_release);
    st->next_lock_inline_len.store(tc.inline_len, std::memory_order_release);

    PendingNtLockGuard lock_guard(timeout_ms);
    ASSERT_TRUE(lock_guard.state->valid());
    lock_guard.cancel_handle = h.get();
    lock_guard.state->iosb.status = STATUS_PENDING;
    lock_guard.state->iosb.information = 0x1234u;

    LARGE_INTEGER off{};
    LARGE_INTEGER len{};
    len.QuadPart = 64;
    NTSTATUS got = ntdll.NtLockFile(
        h.get(), lock_guard.state->event.get(), nullptr, nullptr,
        &lock_guard.state->iosb, &off, &len, /*Key=*/0x11u,
        /*FailImmediately=*/TRUE, /*ExclusiveLock=*/TRUE);
    ULONG_PTR info = 0u;
    bool check_info = false;
    if (got == STATUS_PENDING) {
      lock_guard.state->pending = true;
      ASSERT_TRUE(lock_guard.WaitAndDisarm(timeout_ms, &got, &info));
      check_info = true;
    } else if (!fstest::nt::NtError(got)) {
      // On a synchronous NT_ERROR return the I/O Manager skips copying
      // UserIosb, leaving the sentinel untouched; read only on non-error.
      info = lock_guard.state->iosb.information;
      check_info = true;
    }
    ++expected_locks;
    ASSERT_EQ(st->injected_locks.load(std::memory_order_acquire),
              expected_locks);
    EXPECT_EQ(got, tc.expected_status) << fstest::core::FormatNtStatus(got);
    if (check_info) {
      EXPECT_EQ(info, 0u);
    }
  }

  constexpr LockStatusCase kUnlockCases[] = {
      {"success", STATUS_SUCCESS, 0u, STATUS_SUCCESS},
      {"success_with_inline_bytes", STATUS_SUCCESS, 4u, STATUS_SUCCESS},
      {"wait_1", static_cast<NTSTATUS>(0x00000001L), 0u,
       STATUS_INVALID_PARAMETER},
      {"timeout", STATUS_TIMEOUT, 0u, STATUS_INVALID_PARAMETER},
      {"pending", STATUS_PENDING, 0u, STATUS_INVALID_PARAMETER},
      {"reparse", static_cast<NTSTATUS>(0x00000104L), 0u,
       STATUS_INVALID_PARAMETER},
      {"info_name_exists", static_cast<NTSTATUS>(0x40000000L), 0u,
       STATUS_INVALID_PARAMETER},
      {"max_positive", static_cast<NTSTATUS>(0x7FFFFFFFL), 0u,
       STATUS_INVALID_PARAMETER},
      {"warning_overflow", STATUS_BUFFER_OVERFLOW, 0u, STATUS_BUFFER_OVERFLOW},
      {"range_not_locked", STATUS_RANGE_NOT_LOCKED, 0u,
       STATUS_RANGE_NOT_LOCKED},
      {"success_after_reject", STATUS_SUCCESS, 0u, STATUS_SUCCESS},
  };

  uint32_t expected_unlocks = 0;
  for (const auto &tc : kUnlockCases) {
    SCOPED_TRACE(std::string("unlock:") + tc.name);
    st->next_unlock_status.store(tc.reply_status, std::memory_order_release);
    st->next_lock_inline_len.store(tc.inline_len, std::memory_order_release);

    LARGE_INTEGER off{};
    LARGE_INTEGER len{};
    len.QuadPart = 64;
    fstest::nt::IoStatusBlock iosb{};
    // NtUnlockFile writes IoStatusBlock on success; on NT_ERROR the kernel may
    // skip copying its local IoStatusBlock back to user mode.
    iosb.information = (tc.expected_status == STATUS_SUCCESS) ? 0x1234u : 0u;
    const NTSTATUS got =
        ntdll.NtUnlockFile(h.get(), &iosb, &off, &len, /*Key=*/0x11u);
    ++expected_unlocks;
    ASSERT_EQ(st->injected_unlocks.load(std::memory_order_acquire),
              expected_unlocks);
    EXPECT_EQ(got, tc.expected_status) << fstest::core::FormatNtStatus(got);
    EXPECT_EQ(iosb.information, 0u);
  }

  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&h, "umlock_st_target"));
  AssertRawUserLockPumpHealthy(*st);
  release_guard.ReleaseNow();
  EXPECT_TRUE(release_guard.released);
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void RunUserModeLockHeldAcrossCleanupSubcase(const std::wstring &nt_prefix,
                                             HANDLE reply_disk,
                                             RawUserLockPumpState *st,
                                             DWORD timeout_ms) {
  SCOPED_TRACE("held_lock_before_cleanup");
  st->BeginTracking(L"\\umlock_ord_held.bin",
                    /*only_complete_if_oplocked=*/false);
  ::ResetEvent(st->held_lock_ready.get());
  st->held_lock_serial.store(0u, std::memory_order_release);

  struct ClosePeerState {
    fstest::core::UniqueHandle handle;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
  };
  PendingNtLockGuard lock_guard(timeout_ms);
  ASSERT_TRUE(lock_guard.state->valid());
  // Unwind order: held_guard cancels the held IRP_MN_LOCK first so a blocked
  // close_worker unblocks before ~ScopedWorker() joins it, then close_state
  // drops any unstarted handle, then lock_guard drains the lock IRP.
  auto close_state = std::make_shared<ClosePeerState>();
  ScopedWorker close_worker(timeout_ms);
  HeldLockReplyGuard held_guard{reply_disk, st, timeout_ms, true};
  st->hold_next_lock.store(true, std::memory_order_release);

  auto opened =
      OpenNtObject(nt_prefix + L"umlock_ord_held.bin",
                   FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
                   kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(opened.ok()) << fstest::core::FormatNtStatus(opened.status);
  fstest::core::UniqueHandle peer = std::move(*opened.value);
  ASSERT_NE(st->SnapshotPeer().context, 0u);

  LARGE_INTEGER off{};
  LARGE_INTEGER len{};
  len.QuadPart = 64;
  lock_guard.state->iosb.status = STATUS_PENDING;
  lock_guard.state->iosb.information = 0x1234u;
  const NTSTATUS start_st = fstest::core::Ntdll().NtLockFile(
      peer.get(), lock_guard.state->event.get(), nullptr, nullptr,
      &lock_guard.state->iosb, &off, &len, /*Key=*/0u,
      /*FailImmediately=*/TRUE, /*ExclusiveLock=*/TRUE);
  ASSERT_EQ(start_st, STATUS_PENDING) << fstest::core::FormatNtStatus(start_st);
  lock_guard.state->pending = true;

  if (::WaitForSingleObject(st->held_lock_ready.get(), timeout_ms) !=
      WAIT_OBJECT_0) {
    static_cast<void>(::CancelIoEx(peer.get(), nullptr));
    FAIL() << "Timed out waiting for raw pump to pull held IRP_MN_LOCK";
  }
  const ULONG64 held_serial =
      st->held_lock_serial.load(std::memory_order_acquire);
  ASSERT_NE(held_serial, 0u);

  // Close peer on a worker with a bounded join while IRP_MN_LOCK is still
  // unanswered, confirming Fcb->MainResource RO is released right after
  // registration without stalling the thread that holds the lock reply.
  close_state->handle = std::move(peer);
  const auto close_fn = fstest::core::Ntdll().NtClose;
  ASSERT_TRUE(close_worker.Start([close_state, close_fn] {
    close_state->status = close_fn(close_state->handle.release());
  }));
  ASSERT_TRUE(close_worker.Join(timeout_ms))
      << "NtClose(peer) did not finish while IRP_MN_LOCK remained unanswered";
  EXPECT_EQ(close_state->status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(close_state->status);

  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.Flags = DOKAN_EVENT_INFO_NO_PULL;
  reply.SerialNumber = held_serial;
  reply.Status = STATUS_SUCCESS;
  const FsctlOutcome sent =
      SendFsctlBounded(reply_disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                       sizeof(reply), nullptr, 0u, timeout_ms);
  ASSERT_TRUE(sent.succeeded_strict())
      << fstest::core::FormatNtStatus(sent.status);
  held_guard.armed = false;

  NTSTATUS lock_status = STATUS_PENDING;
  ULONG_PTR lock_info = 0x1234u;
  ASSERT_TRUE(lock_guard.WaitAndDisarm(timeout_ms, &lock_status, &lock_info));
  EXPECT_EQ(lock_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(lock_status);
  EXPECT_EQ(lock_info, 0u);

  const RawUserLockPeerRecord rec = st->SnapshotPeer();
  EXPECT_EQ(rec.lock_count, 1u);
  EXPECT_EQ(rec.cleanup_count, 1u);
  EXPECT_FALSE(rec.lock_after_cleanup);
  EXPECT_LT(rec.lock_serial, rec.cleanup_serial);
  EXPECT_LT(rec.lock_pull_seq, rec.cleanup_pull_seq);
}

void RunUserModeLockCleanupBeforeRetrySubcase(const std::wstring &nt_prefix,
                                              RawUserLockPumpState *st,
                                              DWORD timeout_ms) {
  SCOPED_TRACE("cleanup_before_retry");
  PendingNtLockGuard lock_guard(timeout_ms);
  ASSERT_TRUE(lock_guard.state->valid());
  fstest::core::UniqueHandle holder;
  AsyncRequestGuard break_guard;
  fstest::core::UniqueHandle peer;
  ASSERT_NO_FATAL_FAILURE(OpenRawRwOplockBreakAndParkLock(
      nt_prefix + L"umlock_ord_post.bin", L"\\umlock_ord_post.bin", st,
      timeout_ms, &holder, &break_guard, &peer, &lock_guard));

  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&peer, "post_cleanup_peer"));
  const FsctlOutcome ack = AckRawOplockToNone(holder.get(), timeout_ms);
  ASSERT_TRUE(ack.succeeded_strict())
      << fstest::core::FormatNtStatus(ack.status);

  NTSTATUS lock_status = STATUS_PENDING;
  ULONG_PTR lock_info = 0x1234u;
  ASSERT_TRUE(lock_guard.WaitAndDisarm(timeout_ms, &lock_status, &lock_info));
  EXPECT_EQ(lock_status, STATUS_FILE_CLOSED)
      << fstest::core::FormatNtStatus(lock_status);
  EXPECT_EQ(lock_info, 0u);

  const RawUserLockPeerRecord rec = st->SnapshotPeer();
  EXPECT_EQ(rec.lock_count, 0u);
  EXPECT_EQ(rec.cleanup_count, 1u);
  EXPECT_FALSE(rec.lock_after_cleanup);
  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(&holder, "post_cleanup_holder"));
}

void RunUserModeLockRetryVsCleanupIteration(const std::wstring &nt_prefix,
                                            RawUserLockPumpState *st, int iter,
                                            DWORD timeout_ms, int *lock_won,
                                            int *cleanup_won) {
  SCOPED_TRACE("iter=" + std::to_string(iter));
  const std::wstring name =
      L"umlock_ord_race_" + std::to_wstring(iter) + L".bin";
  const std::wstring key = L"\\" + name;

  // Unwind order: abort barrier -> join ack_worker -> close peer -> drain
  // break_guard -> close holder (waking any still-parked lock) -> drain lock.
  PendingNtLockGuard lock_guard(timeout_ms);
  ASSERT_TRUE(lock_guard.state->valid());
  auto holder = std::make_shared<fstest::core::UniqueHandle>();
  AsyncRequestGuard break_guard;
  fstest::core::UniqueHandle peer;
  ASSERT_NO_FATAL_FAILURE(OpenRawRwOplockBreakAndParkLock(
      nt_prefix + name, key, st, timeout_ms, holder.get(), &break_guard, &peer,
      &lock_guard));

  auto barrier = std::make_shared<SyncBarrier>(2);
  auto ack_outcome = std::make_shared<FsctlOutcome>();
  const bool yield_closer = (iter % 3) == 1;
  const bool yield_acker = (iter % 3) == 2;
  {
    ScopedWorker ack_worker(timeout_ms);
    BarrierAbortGuard barrier_guard(barrier);
    ASSERT_TRUE(ack_worker.Start(
        [barrier, holder, ack_outcome, timeout_ms, yield_acker] {
          if (!barrier->ArriveAndWait()) {
            return;
          }
          if (yield_acker) {
            ::SwitchToThread();
          }
          *ack_outcome = AckRawOplockToNone(holder->get(), timeout_ms);
        }));
    ASSERT_TRUE(barrier->ArriveAndWait());
    if (yield_closer) {
      ::SwitchToThread();
    }
    // Race IRP_MJ_CLEANUP on peer against the oplock-break retry of the
    // already-referenced parked IRP_MN_LOCK (no handle-table reuse race).
    const NTSTATUS close_st = fstest::core::Ntdll().NtClose(peer.release());
    EXPECT_EQ(close_st, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(close_st);
    ASSERT_TRUE(ack_worker.Join(timeout_ms));
  }
  ASSERT_TRUE(ack_outcome->succeeded_strict())
      << fstest::core::FormatNtStatus(ack_outcome->status);

  NTSTATUS lock_status = STATUS_PENDING;
  ULONG_PTR lock_info = 0x1234u;
  ASSERT_TRUE(lock_guard.WaitAndDisarm(timeout_ms, &lock_status, &lock_info));
  EXPECT_EQ(lock_info, 0u);

  const RawUserLockPeerRecord rec = st->SnapshotPeer();
  EXPECT_EQ(rec.cleanup_count, 1u);
  EXPECT_FALSE(rec.lock_after_cleanup);
  if (rec.lock_count > 0u) {
    EXPECT_EQ(rec.lock_count, 1u);
    EXPECT_LT(rec.lock_serial, rec.cleanup_serial);
    EXPECT_LT(rec.lock_pull_seq, rec.cleanup_pull_seq);
    EXPECT_EQ(lock_status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(lock_status);
    ++(*lock_won);
  } else {
    EXPECT_EQ(lock_status, STATUS_FILE_CLOSED)
        << fstest::core::FormatNtStatus(lock_status);
    ++(*cleanup_won);
  }

  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(holder.get(), "race_holder"));
}

// Exercises IRP_MN_LOCK vs IRP_MJ_CLEANUP ordering in
// DOKAN_EVENT_FILELOCK_USER_MODE. The two fixed subcases deterministically pin
// both boundary orderings and confirm Fcb->MainResource is released after
// DokanRegisterPendingIrp without waiting on the user-mode reply; the
// oplock-retry-vs-close loop adds best-effort stress coverage for the
// check-to-registration window (no deterministic user-mode hook exists there).
TEST(PagingAndFcbLockSuite,
     UserModeLockAndCleanupOrderingNeverEnqueuesLockAfterCleanup) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtLockFile, nullptr);
  ASSERT_NE(ntdll.NtClose, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  std::shared_ptr<RawUserLockPumpState> st;
  ScopedWorker pump(timeout_ms);
  std::wstring nt_prefix;
  ASSERT_NO_FATAL_FAILURE(StartRawUserLockSession(
      timeout_ms, L"\\UMLOCK_ORD_", &slot, &session, &st, &pump, &nt_prefix));
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};

  ASSERT_NO_FATAL_FAILURE(RunUserModeLockHeldAcrossCleanupSubcase(
      nt_prefix, session.disk_handle(), st.get(), timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunUserModeLockCleanupBeforeRetrySubcase(
      nt_prefix, st.get(), timeout_ms));

  const int target_iters = std::clamp(GetTestConfig().iterations, 1, 50);
  const DWORD wall_cap_ms = (std::min)(timeout_ms, DWORD{10000});
  const ULONGLONG deadline = ::GetTickCount64() + wall_cap_ms;
  int completed = 0;
  int lock_won = 0;
  int cleanup_won = 0;
  for (int i = 0; i < target_iters; ++i) {
    if (i > 0 && ::GetTickCount64() >= deadline) {
      break;
    }
    ASSERT_NO_FATAL_FAILURE(RunUserModeLockRetryVsCleanupIteration(
        nt_prefix, st.get(), i, timeout_ms, &lock_won, &cleanup_won));
    ++completed;
  }
  EXPECT_GE(completed, 1) << "lock_won=" << lock_won
                          << " cleanup_won=" << cleanup_won;
  EXPECT_EQ(lock_won + cleanup_won, completed);

  AssertRawUserLockPumpHealthy(*st);
  release_guard.ReleaseNow();
  EXPECT_TRUE(release_guard.released);
  ASSERT_TRUE(pump.Join(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

bool IsDestructiveCreateDisposition(ULONG disposition) noexcept {
  return disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF ||
         disposition == FILE_SUPERSEDE;
}

// Isolates a mapped test file from external-process creates (such as
// MsMpEng.exe) from before seeding through the post-unmap recovery open.
// Records only external creates that can trigger STATUS_CANNOT_BREAK_OPLOCK,
// STATUS_SHARING_VIOLATION / ERROR_SHARING_VIOLATION, or
// ERROR_OPLOCK_NOT_GRANTED on FSCTL_REQUEST_OPLOCK(RWH). Plain attribute-only
// opens are not recorded, so they alone never trigger a retry.
struct MappedOverwriteCreateFilter {
  std::atomic<bool> allow_self_non_destructive{true};
  std::atomic<int> self_destructive_count{0};
  std::atomic<int> external_conflicting_count{0};
  std::atomic<ULONGLONG> last_external_conflicting_tick{0};
};

bool IsConflictingExternalCreate(const OpContext &ctx) noexcept {
  constexpr ACCESS_MASK kAttributeOnlyMask =
      FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
  // Match DokanGetEffectiveCreateAccess (sys/create.c) so privilege-granted
  // rights stripped from DesiredAccess (such as ACCESS_SYSTEM_SECURITY) stay
  // classified as non-attribute-only.
  ACCESS_MASK effective_access = ctx.desired_access;
  if (ctx.security_context != nullptr) {
    const DOKAN_ACCESS_STATE &access_state = ctx.security_context->AccessState;
    effective_access |= access_state.RemainingDesiredAccess |
                        access_state.PreviouslyGrantedAccess |
                        access_state.OriginalDesiredAccess;
  }
  const bool requires_oplock =
      (ctx.create_options & fstest::nt::kFileOpenRequiringOplock) != 0;
  const bool non_attribute_only =
      effective_access == 0 || (effective_access & ~kAttributeOnlyMask) != 0;
  return requires_oplock || non_attribute_only ||
         IsDestructiveCreateDisposition(ctx.create_disposition);
}

std::shared_ptr<MappedOverwriteCreateFilter> InstallMappedOverwriteCreateFilter(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &node_key) {
  auto filter = std::make_shared<MappedOverwriteCreateFilter>();
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_key);
  fs->SetHook(FsOp::kCreate, [filter, norm_key, self_pid](const OpContext &ctx,
                                                          NTSTATUS *st) {
    if (ctx.normalized_path != norm_key) {
      return false;
    }
    const bool is_self =
        ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid;
    if (!is_self) {
      if (IsConflictingExternalCreate(ctx)) {
        filter->last_external_conflicting_tick.store(::GetTickCount64(),
                                                     std::memory_order_release);
        filter->external_conflicting_count.fetch_add(1,
                                                     std::memory_order_acq_rel);
      }
      *st = STATUS_ACCESS_DENIED;
      return true;
    }
    if (!IsDestructiveCreateDisposition(ctx.create_disposition)) {
      if (filter->allow_self_non_destructive.load(std::memory_order_acquire)) {
        return false;
      }
      // Reject non-destructive same-PID minifilter probes (such as
      // fileinfo.sys) during the destructive-create phase.
      *st = STATUS_ACCESS_DENIED;
      return true;
    }
    filter->self_destructive_count.fetch_add(1, std::memory_order_acq_rel);
    return false;
  });
  return filter;
}

bool ObservedConflictingExternalCreate(
    const MappedOverwriteCreateFilter &filter, int before_count,
    ULONGLONG attempt_tick, ULONGLONG deadline) {
  // Cover both an already-rejected external create still unwinding in
  // DokanCompleteCreate and an admitted one still queued for FsOp::kCreate.
  constexpr ULONGLONG kUnwindGraceMs = 500;
  constexpr ULONGLONG kDispatchPollMs = 250;
  const ULONGLONG now = ::GetTickCount64();
  if (now >= deadline) {
    return false;
  }
  const ULONGLONG last =
      filter.last_external_conflicting_tick.load(std::memory_order_acquire);
  if (last != 0 && attempt_tick >= last &&
      attempt_tick - last <= kUnwindGraceMs) {
    ::Sleep(5);
    return ::GetTickCount64() < deadline;
  }
  const ULONGLONG poll_deadline = std::min(deadline, now + kDispatchPollMs);
  while (filter.external_conflicting_count.load(std::memory_order_acquire) ==
         before_count) {
    const ULONGLONG tick = ::GetTickCount64();
    if (tick >= poll_deadline) {
      // Re-read after preemption past poll_deadline, but stay inside deadline.
      return tick < deadline && filter.external_conflicting_count.load(
                                    std::memory_order_acquire) != before_count;
    }
    ::Sleep(5);
  }
  return ::GetTickCount64() < deadline;
}

template <typename Fn>
void RetryWhileConflictingExternalCreate(
    const MappedOverwriteCreateFilter &filter, ULONGLONG deadline,
    Fn &&attempt_and_should_retry) {
  for (;;) {
    const int before_ext =
        filter.external_conflicting_count.load(std::memory_order_acquire);
    const ULONGLONG attempt_tick = ::GetTickCount64();
    if (!attempt_and_should_retry() ||
        !ObservedConflictingExternalCreate(filter, before_ext, attempt_tick,
                                           deadline)) {
      return;
    }
  }
}

struct DestructiveCreateAttempt {
  const char *label;
  ACCESS_MASK access;
  ULONG disposition;
  ULONG extra_options;
};

fstest::core::NtResult<fstest::core::UniqueHandle> RunDestructiveCreateAttempt(
    const std::wstring &nt_path, const DestructiveCreateAttempt &attempt,
    const MappedOverwriteCreateFilter &filter, NTSTATUS expected_status,
    DWORD timeout_ms) {
  constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  const bool is_atomic_oplock =
      (attempt.extra_options & fstest::nt::kFileOpenRequiringOplock) != 0;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  fstest::core::NtResult<fstest::core::UniqueHandle> res;
  RetryWhileConflictingExternalCreate(filter, deadline, [&] {
    res = fstest::core::NtCreateFilePath(
        nt_path, attempt.access, FILE_ATTRIBUTE_NORMAL, kShareAll,
        attempt.disposition, kSyncFile | attempt.extra_options);
    // An admitted external create (such as MsMpEng.exe) reserves ShareAccess
    // and any FILE_OPEN_REQUIRING_OPLOCK atomic oplock before reaching
    // FsOp::kCreate, so retry only transient conflicts that differ from
    // expected_status.
    if (res.status == expected_status) {
      return false;
    }
    const bool atomic_conflict =
        is_atomic_oplock && res.status == fstest::nt::kStatusCannotBreakOplock;
    return atomic_conflict || res.status == STATUS_SHARING_VIOLATION;
  });
  return res;
}

void AssertDestructiveCreatesRejected(const std::wstring &nt_path,
                                      const MappedOverwriteCreateFilter &filter,
                                      NTSTATUS expected_status,
                                      bool include_atomic_oplock,
                                      DWORD timeout_ms,
                                      NTSTATUS alt_atomic_oplock_status = 0) {
  const std::array<DestructiveCreateAttempt, 4> attempts = {{
      {"FILE_OVERWRITE", FILE_WRITE_DATA | SYNCHRONIZE,
       fstest::nt::kFileOverwrite, 0u},
      {"FILE_OVERWRITE_IF", FILE_WRITE_DATA | SYNCHRONIZE,
       fstest::nt::kFileOverwriteIf, 0u},
      {"FILE_SUPERSEDE", DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
       fstest::nt::kFileSupersede, 0u},
      {"FILE_OVERWRITE_IF|REQUIRING_OPLOCK", FILE_WRITE_DATA | SYNCHRONIZE,
       fstest::nt::kFileOverwriteIf, fstest::nt::kFileOpenRequiringOplock},
  }};
  const size_t count = include_atomic_oplock ? attempts.size() : 3u;
  for (size_t i = 0; i < count; ++i) {
    const auto &attempt = attempts[i];
    SCOPED_TRACE(attempt.label);
    const int before =
        filter.self_destructive_count.load(std::memory_order_acquire);
    auto res = RunDestructiveCreateAttempt(nt_path, attempt, filter,
                                           expected_status, timeout_ms);
    const bool is_atomic_oplock =
        (attempt.extra_options & fstest::nt::kFileOpenRequiringOplock) != 0;
    if (is_atomic_oplock && alt_atomic_oplock_status != 0) {
      EXPECT_TRUE(res.status == expected_status ||
                  res.status == alt_atomic_oplock_status)
          << fstest::core::FormatNtStatus(res.status);
    } else {
      EXPECT_EQ(res.status, expected_status)
          << fstest::core::FormatNtStatus(res.status);
    }
    EXPECT_EQ(filter.self_destructive_count.load(std::memory_order_acquire),
              before);
  }
}

// Probes the same live FCB (still pinned by an active mapping with zero open
// handles) to verify rejected destructive creates left no leaked ShareAccess
// or AtomicOplockRequestPending state. FsRtlOplockFsctrl denies exclusive RWH
// oplocks while a writable user mapping exists, so request RWH when only a
// read-only or SEC_IMAGE section pins the FCB.
void AssertLiveFcbCleanUnwind(const std::wstring &path,
                              bool has_writable_mapping,
                              const MappedOverwriteCreateFilter &filter,
                              DWORD timeout_ms) {
  const DWORD probe_share = has_writable_mapping ? FILE_SHARE_WRITE : 0u;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  fstest::core::UniqueHandle probe;
  DWORD open_err = ERROR_SUCCESS;
  RetryWhileConflictingExternalCreate(filter, deadline, [&] {
    probe.reset(::CreateFileW(
        path.c_str(), GENERIC_READ, probe_share, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    if (probe.valid()) {
      return false;
    }
    open_err = ::GetLastError();
    return open_err == ERROR_SHARING_VIOLATION;
  });
  ASSERT_TRUE(probe.valid()) << "Live-FCB unwind probe open failed: "
                             << fstest::core::FormatWin32Error(open_err);

  if (has_writable_mapping) {
    return;
  }
  constexpr DWORD kRwh = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE |
                         OPLOCK_LEVEL_CACHE_HANDLE;
  ::testing::AssertionResult oplock_res = ::testing::AssertionFailure();
  RetryWhileConflictingExternalCreate(filter, deadline, [&] {
    AsyncRequestGuard oplock_guard;
    DWORD err = ERROR_SUCCESS;
    oplock_res =
        StartPendingOplockRequest(probe.get(), kRwh, &oplock_guard, &err);
    if (oplock_res) {
      oplock_guard.CancelAndDrain();
      return false;
    }
    return err == ERROR_OPLOCK_NOT_GRANTED;
  });
  ASSERT_TRUE(oplock_res);
}

void AssertUserMappedOverwriteBlockedAndRecovers(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &path,
    const std::wstring &node_key, DWORD open_access, DWORD fl_protect,
    DWORD map_access, DWORD timeout_ms) {
  const std::vector<uint8_t> seed(kFileSize, 0x4Du);
  ScopedClearHooks clear_hooks(fs);
  auto filter = InstallMappedOverwriteCreateFilter(fs, node_key);
  fs->SeedFile(node_key, seed);

  fstest::core::UniqueHandle mapping;
  fstest::core::UniqueViewOfFile view;
  {
    fstest::core::UniqueHandle h_map(
        ::CreateFileW(path.c_str(), open_access, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h_map.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    mapping.reset(
        ::CreateFileMappingW(h_map.get(), nullptr, fl_protect, 0, 0, nullptr));
    ASSERT_TRUE(mapping.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    view.reset(::MapViewOfFile(mapping.get(), map_access, 0, 0, 0));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  filter->allow_self_non_destructive.store(false, std::memory_order_release);

  // With PAGE_READWRITE, FsRtlOplockFsctrl grants FILE_OPEN_REQUIRING_OPLOCK
  // on Server 2016-2022 (so DokanPrepareOverwriteOrSupersedeCreate rejects and
  // unwinds with STATUS_USER_MAPPED_FILE), whereas newer Windows 11 builds
  // decline it with STATUS_OPLOCK_NOT_GRANTED ahead of section checks while
  // writable user references exist. With PAGE_READONLY, all OS builds reserve
  // the atomic oplock and unwind on STATUS_USER_MAPPED_FILE.
  const NTSTATUS alt_atomic_status =
      (fl_protect == PAGE_READWRITE) ? STATUS_OPLOCK_NOT_GRANTED : 0;
  AssertDestructiveCreatesRejected(
      fstest::core::VerbatimToNtPath(path), *filter, STATUS_USER_MAPPED_FILE,
      /*include_atomic_oplock=*/true, timeout_ms, alt_atomic_status);

  // Verify zero leaked share-access or atomic-oplock reservations on the same
  // live FCB while the mapping still pins it. Keep external creates blocked
  // through the recovery open below until clear_hooks runs on return.
  filter->allow_self_non_destructive.store(true, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(AssertLiveFcbCleanUnwind(
      path, fl_protect == PAGE_READWRITE, *filter, timeout_ms));

  view.reset();
  mapping.reset();

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
  EXPECT_EQ(stored, seed);

  ::SetLastError(ERROR_SUCCESS);
  fstest::core::UniqueHandle after_unmap(
      ::CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(after_unmap.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ALREADY_EXISTS));
  after_unmap.reset();

  ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
  EXPECT_TRUE(stored.empty());
}

void AssertImageMappedOverwriteBlockedAndRecovers(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &path,
    const std::wstring &node_key, const std::vector<uint8_t> &pe_bytes,
    DWORD timeout_ms) {
  ScopedClearHooks clear_hooks(fs);
  auto filter = InstallMappedOverwriteCreateFilter(fs, node_key);
  fs->SeedFile(node_key, pe_bytes);

  fstest::core::UniqueHandle h_exec(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_EXECUTE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_exec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle exec_sec(::CreateFileMappingW(
      h_exec.get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
  ASSERT_TRUE(exec_sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile exec_view(
      ::MapViewOfFile(exec_sec.get(), FILE_MAP_READ, 0, 0, 0));
  ASSERT_TRUE(exec_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(*static_cast<const volatile uint8_t *>(exec_view.get()),
            static_cast<uint8_t>('M'));

  filter->allow_self_non_destructive.store(false, std::memory_order_release);

  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
  {
    // Keep this phase focused on plain destructive creates while h_exec is
    // open; open-handle SEC_IMAGE ordering with FILE_OPEN_REQUIRING_OPLOCK is
    // covered by LocksOplocksTest.ImageMappedOverwriteOplockOrdering.
    SCOPED_TRACE("with_handle_open");
    AssertDestructiveCreatesRejected(nt_path, *filter, STATUS_SHARING_VIOLATION,
                                     /*include_atomic_oplock=*/false,
                                     timeout_ms);
  }
  h_exec.reset();
  {
    SCOPED_TRACE("with_only_sec_image_mapping");
    AssertDestructiveCreatesRejected(nt_path, *filter, STATUS_SHARING_VIOLATION,
                                     /*include_atomic_oplock=*/true,
                                     timeout_ms);
  }

  // Verify zero leaked share-access or atomic-oplock reservations on the same
  // live FCB while the SEC_IMAGE view still pins it. Keep external creates
  // blocked through the recovery open below until clear_hooks runs on return.
  filter->allow_self_non_destructive.store(true, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(AssertLiveFcbCleanUnwind(
      path, /*has_writable_mapping=*/false, *filter, timeout_ms));

  exec_view.reset();
  exec_sec.reset();

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
  EXPECT_EQ(stored, pe_bytes);

  fstest::core::UniqueHandle truncated(
      ::CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(truncated.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  truncated.reset();

  ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
  EXPECT_TRUE(stored.empty());
}

void ArmSingleDirWatch(const std::wstring &dir_path, DWORD notify_filter,
                       fstest::core::UniqueHandle *dir_out,
                       AsyncRequestGuard *guard_out) {
  dir_out->reset(::CreateFileW(
      dir_path.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(dir_out->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  guard_out->handle = dir_out->get();
  guard_out->req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(guard_out->req->valid());
  ASSERT_NE(::ReadDirectoryChangesW(dir_out->get(), guard_out->req->buf.ptr,
                                    guard_out->req->size(),
                                    /*bWatchSubtree=*/FALSE, notify_filter,
                                    nullptr, &guard_out->req->ov, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  guard_out->req->pending = true;
}

void ExpectModifiedWatchEvent(HANDLE dir_handle, AsyncRequestGuard *guard,
                              DWORD timeout_ms, std::wstring_view leaf_name,
                              const char *label) {
  const std::wstring want_key = ControllableFs::NormalizeKey(leaf_name);
  DWORD watch_err = ERROR_SUCCESS;
  DWORD watch_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(dir_handle, guard->req.get(), timeout_ms,
                                  &watch_err, &watch_bytes))
      << label;
  EXPECT_EQ(watch_err, static_cast<DWORD>(ERROR_SUCCESS))
      << label << ": " << fstest::core::FormatWin32Error(watch_err);
  EXPECT_GT(watch_bytes, 0u) << label;
  if (watch_err == ERROR_SUCCESS && watch_bytes > 0u) {
    EXPECT_TRUE(BufferHasNotifyAction(guard->req->bytes(), watch_bytes,
                                      FILE_ACTION_MODIFIED, want_key))
        << label;
    EXPECT_FALSE(BufferHasNotifyAction(guard->req->bytes(), watch_bytes,
                                       FILE_ACTION_ADDED, want_key))
        << label;
  }
  guard->CancelAndDrain();
}

void AssertPinnedOverwritePurgedInteriorPages(HANDLE h_new, uint8_t new_fill,
                                              DWORD short_write_len) {
  constexpr DWORD kTailOffset = 8192u;
  constexpr DWORD kTailLen = 512u;
  constexpr uint8_t kTailFill = 0xEEu;
  LARGE_INTEGER seek_pos{};
  seek_pos.QuadPart = kTailOffset;
  ASSERT_NE(::SetFilePointerEx(h_new, seek_pos, nullptr, FILE_BEGIN), FALSE);
  const std::vector<uint8_t> tail_payload(kTailLen, kTailFill);
  DWORD tail_written = 0;
  ASSERT_NE(
      ::WriteFile(h_new, tail_payload.data(), kTailLen, &tail_written, nullptr),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(tail_written, kTailLen);

  // Map while both pre-overwrite and overwrite handles remain open (before any
  // IRP_MJ_CLEANUP purge) and confirm the untouched interior page [4096, 8192)
  // is zero-filled rather than exposing stale pre-overwrite cached bytes.
  const DWORD mapped_size = kTailOffset + kTailLen;
  fstest::core::UniqueHandle map_live(
      ::CreateFileMappingW(h_new, nullptr, PAGE_READONLY, 0, 0, nullptr));
  ASSERT_TRUE(map_live.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile view_live(
      ::MapViewOfFile(map_live.get(), FILE_MAP_READ, 0, 0, mapped_size));
  ASSERT_TRUE(view_live.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const auto *bytes = static_cast<const uint8_t *>(view_live.get());
  EXPECT_TRUE(AllBytesEqual(
      std::vector<uint8_t>(bytes, bytes + short_write_len), new_fill));
  EXPECT_TRUE(AllBytesEqual(
      std::vector<uint8_t>(bytes + kBlockSize, bytes + kTailOffset), 0x00u));
  EXPECT_TRUE(AllBytesEqual(
      std::vector<uint8_t>(bytes + kTailOffset, bytes + mapped_size),
      kTailFill));
}

void VerifyShortWriteAfterOverwriteCoherency(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &watch_dir,
    const std::wstring &file_path, const std::wstring &node_key,
    std::wstring_view leaf_name, bool close_before_overwrite,
    uint8_t dirty_fill, uint8_t new_fill, DWORD timeout_ms) {
  constexpr DWORD kShortWriteLen = 512u;
  fs->SeedFile(node_key, std::vector<uint8_t>(kFileSize, 0x11u));

  fstest::core::UniqueHandle pin_h;
  ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(file_path, dirty_fill, &pin_h));
  if (close_before_overwrite) {
    pin_h.reset();
  }

  // In the pinned case, snapshot user-mode bytes on entry to FsOp::kCreate
  // before ControllableFs truncates to prove CcFlushCache wrote back dirty
  // pages prior to truncation.
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_key);
  auto pre_truncate_bytes = std::make_shared<std::vector<uint8_t>>();
  auto snapshot_taken = std::make_shared<std::atomic<bool>>(false);
  ScopedClearHooks clear_hooks(fs);
  if (!close_before_overwrite) {
    fs->SetHook(FsOp::kCreate, [fs, node_key, norm_key, self_pid,
                                pre_truncate_bytes, snapshot_taken](
                                   const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path != norm_key) {
        return false;
      }
      if (!IsDestructiveCreateDisposition(ctx.create_disposition)) {
        // Reject PreCreate minifilter FILE_OPEN probes so their cleanup does
        // not flush cached_open.dat ahead of CREATE_ALWAYS.
        *st = STATUS_ACCESS_DENIED;
        return true;
      }
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          !snapshot_taken->exchange(true, std::memory_order_acq_rel)) {
        fs->ReadNodeBytes(node_key, pre_truncate_bytes.get());
      }
      return false;
    });
  }

  fstest::core::UniqueHandle overwrite_watch_dir;
  AsyncRequestGuard overwrite_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(watch_dir, FILE_NOTIFY_CHANGE_SIZE,
                                            &overwrite_watch_dir,
                                            &overwrite_watch));

  ::SetLastError(ERROR_SUCCESS);
  fstest::core::UniqueHandle h_new(
      ::CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_new.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ALREADY_EXISTS));
  fs->ClearHooks();

  if (!close_before_overwrite) {
    ASSERT_TRUE(snapshot_taken->load(std::memory_order_acquire));
    EXPECT_EQ(pre_truncate_bytes->size(), kFileSize);
    EXPECT_TRUE(AllBytesEqual(*pre_truncate_bytes, dirty_fill));
  }

  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      overwrite_watch_dir.get(), &overwrite_watch, timeout_ms, leaf_name,
      "CREATE_ALWAYS size notify"));

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
  EXPECT_TRUE(stored.empty());

  // Arm a fresh FILE_NOTIFY_CHANGE_SIZE watch before issuing any size query.
  // Because DokanCompleteCreate reset AdvancedFCBHeader.FileSize to 0, a
  // sub-4KiB write must still emit FILE_NOTIFY_CHANGE_SIZE.
  fstest::core::UniqueHandle write_watch_dir;
  AsyncRequestGuard write_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(watch_dir, FILE_NOTIFY_CHANGE_SIZE,
                                            &write_watch_dir, &write_watch));

  const std::vector<uint8_t> short_payload(kShortWriteLen, new_fill);
  DWORD written = 0;
  {
    // Omit GROWTH_KNOWN/HAS_SIZES so this probe tests cached
    // AdvancedFCBHeader.FileSize rather than ControllableFs's empty buffer.
    ScopedWriteGrowthAndSizes omit_growth(fs, false);
    ASSERT_NE(::WriteFile(h_new.get(), short_payload.data(), kShortWriteLen,
                          &written, nullptr),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }
  ASSERT_EQ(written, kShortWriteLen);

  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      write_watch_dir.get(), &write_watch, timeout_ms, leaf_name,
      "post-overwrite short write size notify"));

  if (!close_before_overwrite) {
    ASSERT_NO_FATAL_FAILURE(AssertPinnedOverwritePurgedInteriorPages(
        h_new.get(), new_fill, kShortWriteLen));
    pin_h.reset();
    h_new.reset();
    // Confirm closing both handles does not flush stale pre-overwrite pages
    // over the 8704-byte stream.
    ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
    ASSERT_EQ(stored.size(), 8192u + 512u);
    EXPECT_TRUE(AllBytesEqual(
        std::vector<uint8_t>(stored.begin(), stored.begin() + kShortWriteLen),
        new_fill));
    EXPECT_TRUE(AllBytesEqual(std::vector<uint8_t>(stored.begin() + kBlockSize,
                                                   stored.begin() + 8192u),
                              0x00u));
    EXPECT_TRUE(AllBytesEqual(
        std::vector<uint8_t>(stored.begin() + 8192u, stored.end()), 0xEEu));
    return;
  }

  h_new.reset();
  ASSERT_TRUE(fs->ReadNodeBytes(node_key, &stored));
  EXPECT_EQ(stored, short_payload);

  // Verify both ReadFile and a fresh memory mapping see only the shorter EOF
  // and fresh bytes with no stale cached tail.
  fstest::core::UniqueHandle h_verify(
      ::CreateFileW(file_path.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_verify.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  LARGE_INTEGER eof{};
  ASSERT_NE(::GetFileSizeEx(h_verify.get(), &eof), FALSE);
  EXPECT_EQ(eof.QuadPart, static_cast<LONGLONG>(kShortWriteLen));

  std::vector<uint8_t> read_back(kShortWriteLen + 64u, 0xFFu);
  DWORD read_bytes = 0;
  ASSERT_NE(
      ::ReadFile(h_verify.get(), read_back.data(),
                 static_cast<DWORD>(read_back.size()), &read_bytes, nullptr),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(read_bytes, kShortWriteLen);
  read_back.resize(read_bytes);
  EXPECT_EQ(read_back, short_payload);

  fstest::core::UniqueHandle map_verify(::CreateFileMappingW(
      h_verify.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
  ASSERT_TRUE(map_verify.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile view_verify(
      ::MapViewOfFile(map_verify.get(), FILE_MAP_READ, 0, 0, kShortWriteLen));
  ASSERT_TRUE(view_verify.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(
      std::memcmp(view_verify.get(), short_payload.data(), kShortWriteLen), 0);
}

void VerifyOverwriteNotifyFilters(const std::shared_ptr<ControllableFs> &fs,
                                  const std::wstring &watch_dir,
                                  const std::wstring &file_path,
                                  const std::wstring &node_key,
                                  std::wstring_view leaf_name,
                                  const char *label, ACCESS_MASK access,
                                  ULONG disposition, ULONG_PTR expected_info,
                                  DWORD timeout_ms, DWORD neg_ms) {
  SCOPED_TRACE(label);
  fs->SeedFile(node_key, std::vector<uint8_t>(kBlockSize * 2, 0x22u));

  fstest::core::UniqueHandle size_dir;
  fstest::core::UniqueHandle lw_dir;
  fstest::core::UniqueHandle attr_dir;
  fstest::core::UniqueHandle name_dir;
  AsyncRequestGuard size_watch;
  AsyncRequestGuard lw_watch;
  AsyncRequestGuard attr_watch;
  AsyncRequestGuard name_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(watch_dir, FILE_NOTIFY_CHANGE_SIZE,
                                            &size_dir, &size_watch));
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(
      watch_dir, FILE_NOTIFY_CHANGE_LAST_WRITE, &lw_dir, &lw_watch));
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(
      watch_dir, FILE_NOTIFY_CHANGE_ATTRIBUTES, &attr_dir, &attr_watch));
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(
      watch_dir, FILE_NOTIFY_CHANGE_FILE_NAME, &name_dir, &name_watch));

  constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  auto opened = fstest::core::NtCreateFilePath(
      fstest::core::VerbatimToNtPath(file_path), access, FILE_ATTRIBUTE_NORMAL,
      kShareAll, disposition, kSyncFile);
  ASSERT_EQ(opened.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(opened.status);
  EXPECT_EQ(opened.information, expected_info);
  opened.value->reset();

  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir.get(), &size_watch, timeout_ms, leaf_name, "SIZE"));
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      lw_dir.get(), &lw_watch, timeout_ms, leaf_name, "LAST_WRITE"));
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      attr_dir.get(), &attr_watch, timeout_ms, leaf_name, "ATTRIBUTES"));
  EXPECT_EQ(::WaitForSingleObject(name_watch.req->event.get(), neg_ms),
            WAIT_TIMEOUT)
      << label << " must not emit FILE_NOTIFY_CHANGE_FILE_NAME";
  name_watch.CancelAndDrain();
}

TEST(PagingAndFcbLockSuite,
     OverwriteAndSupersedeRejectActiveUserAndImageSections) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  std::vector<uint8_t> pe_bytes;
  std::string error;
  ASSERT_TRUE(ReadSystemVersionDll(&pe_bytes, &error)) << error;

  for (bool single_thread : {false, true}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create(L"OverwriteSectionVol");
    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    {
      SCOPED_TRACE("read_write_data_mapping");
      ASSERT_NO_FATAL_FAILURE(AssertUserMappedOverwriteBlockedAndRecovers(
          fs, mount.Path(L"mapped_rw.dat"), L"\\mapped_rw.dat",
          GENERIC_READ | GENERIC_WRITE, PAGE_READWRITE,
          FILE_MAP_READ | FILE_MAP_WRITE, timeout_ms));
    }
    {
      SCOPED_TRACE("read_only_data_mapping");
      ASSERT_NO_FATAL_FAILURE(AssertUserMappedOverwriteBlockedAndRecovers(
          fs, mount.Path(L"mapped_ro.dat"), L"\\mapped_ro.dat", GENERIC_READ,
          PAGE_READONLY, FILE_MAP_READ, timeout_ms));
    }
    {
      SCOPED_TRACE("sec_image_mapping");
      ASSERT_NO_FATAL_FAILURE(AssertImageMappedOverwriteBlockedAndRecovers(
          fs, mount.Path(L"mapped_img.dll"), L"\\mapped_img.dll", pe_bytes,
          timeout_ms));
    }

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

TEST(PagingAndFcbLockSuite, OverwritePurgesCachedDataResetsEofAndNotifies) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  for (bool single_thread : {false, true}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create(L"OverwriteCacheVol");
    fs->SeedDirectory(L"\\watch");
    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring watch_dir = mount.Path(L"watch");
    {
      SCOPED_TRACE("dirty_unmapped_section_open_handle");
      ASSERT_NO_FATAL_FAILURE(VerifyShortWriteAfterOverwriteCoherency(
          fs, watch_dir, mount.Path(L"watch\\cached_open.dat"),
          L"\\watch\\cached_open.dat", L"cached_open.dat",
          /*close_before_overwrite=*/false, 0xAAu, 0xBBu, timeout_ms));
    }
    {
      SCOPED_TRACE("closed_handle_before_overwrite");
      ASSERT_NO_FATAL_FAILURE(VerifyShortWriteAfterOverwriteCoherency(
          fs, watch_dir, mount.Path(L"watch\\cached_closed.dat"),
          L"\\watch\\cached_closed.dat", L"cached_closed.dat",
          /*close_before_overwrite=*/true, 0xDDu, 0xCCu, timeout_ms));
    }

    const std::wstring notify_path = mount.Path(L"watch\\notify.dat");
    ASSERT_NO_FATAL_FAILURE(VerifyOverwriteNotifyFilters(
        fs, watch_dir, notify_path, L"\\watch\\notify.dat", L"notify.dat",
        "FILE_OVERWRITE", FILE_WRITE_DATA | SYNCHRONIZE,
        fstest::nt::kFileOverwrite, fstest::nt::kFileOverwritten, timeout_ms,
        neg_ms));
    ASSERT_NO_FATAL_FAILURE(VerifyOverwriteNotifyFilters(
        fs, watch_dir, notify_path, L"\\watch\\notify.dat", L"notify.dat",
        "FILE_OVERWRITE_IF", FILE_WRITE_DATA | SYNCHRONIZE,
        fstest::nt::kFileOverwriteIf, fstest::nt::kFileOverwritten, timeout_ms,
        neg_ms));
    ASSERT_NO_FATAL_FAILURE(VerifyOverwriteNotifyFilters(
        fs, watch_dir, notify_path, L"\\watch\\notify.dat", L"notify.dat",
        "FILE_SUPERSEDE", DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
        fstest::nt::kFileSupersede, fstest::nt::kFileSuperseded, timeout_ms,
        neg_ms));

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

void RunOverlapSectionCreationCase(const std::shared_ptr<ControllableFs> &fs,
                                   const std::wstring &file_path,
                                   const std::wstring &node_key,
                                   bool fail_create, DWORD timeout_ms,
                                   DWORD neg_ms) {
  const std::vector<uint8_t> seed(kFileSize, 0x4Du);
  fs->SeedFile(node_key, seed);

  auto h_existing = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_existing->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_key);
  auto destructive_hits = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kCreate, [gate, destructive_hits, norm_key, self_pid,
                              fail_create](const OpContext &ctx, NTSTATUS *st) {
    if (ctx.normalized_path != norm_key) {
      return false;
    }
    if (!IsDestructiveCreateDisposition(ctx.create_disposition)) {
      // Do not let PreCreate minifilter FILE_OPEN probes steal the gate or
      // interfere with SyncTypeCreateSection ordering.
      *st = STATUS_ACCESS_DENIED;
      return true;
    }
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      if (destructive_hits->fetch_add(1, std::memory_order_acq_rel) == 0) {
        gate->Enter();
      }
      if (fail_create) {
        // On non-removable local disk volumes, fileinfo.sys reissues
        // destructive creates failing with STATUS_ACCESS_DENIED via
        // FltReissueSynchronousIo. That retry can race the unblocked
        // CreateFileMappingW into STATUS_USER_MAPPED_FILE. fileinfo.sys skips
        // STATUS_OBJECT_NAME_INVALID, and it stays distinct from
        // DokanCoreNormalizeCreateReply's STATUS_INVALID_PARAMETER fallback.
        *st = STATUS_OBJECT_NAME_INVALID;
        return true;
      }
    }
    return false;
  });

  auto create_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto map_ok = std::make_shared<std::atomic<bool>>(false);
  auto map_entered = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(map_entered->valid());
  ScopedWorker create_worker(timeout_ms);
  ScopedWorker map_worker(timeout_ms);
  GateReleaseGuard release_guard{gate};

  ASSERT_TRUE(create_worker.Start([file_path, create_err]() {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(
        ::CreateFileW(file_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      create_err->store(::GetLastError(), std::memory_order_release);
    }
  }));
  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));

  // Capture h_existing by shared_ptr so a timed-out detached ScopedWorker
  // cannot touch a closed handle.
  ASSERT_TRUE(map_worker.Start([h_existing, map_entered, map_err, map_ok]() {
    ::SetEvent(map_entered->get());
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h_existing->get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
    if (sec.valid()) {
      map_ok->store(true, std::memory_order_release);
    } else {
      map_err->store(::GetLastError(), std::memory_order_release);
    }
  }));
  ASSERT_EQ(::WaitForSingleObject(map_entered->get(), timeout_ms),
            WAIT_OBJECT_0);

  // CreateFileMappingW must wait on SyncTypeCreateSection until the in-flight
  // destructive create completes rather than mapping pre-truncation bytes.
  EXPECT_EQ(::WaitForSingleObject(map_worker.native_handle(), neg_ms),
            WAIT_TIMEOUT);

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(create_worker.Join(timeout_ms));
  ASSERT_TRUE(map_worker.Join(timeout_ms));
  fs->ClearHooks();

  EXPECT_EQ(destructive_hits->load(std::memory_order_acquire), 1);
  if (fail_create) {
    EXPECT_EQ(create_err->load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_INVALID_NAME));
    EXPECT_TRUE(map_ok->load(std::memory_order_acquire));
  } else {
    EXPECT_EQ(create_err->load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_SUCCESS));
    EXPECT_FALSE(map_ok->load(std::memory_order_acquire));
    EXPECT_EQ(map_err->load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_FILE_INVALID));
  }
}

TEST(PagingAndFcbLockSuite, OverwriteSerializesConcurrentSectionCreation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs = ControllableFs::Create(L"OverwriteSecSyncVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    SCOPED_TRACE("overwrite_succeeds_blocks_stale_mapping");
    ASSERT_NO_FATAL_FAILURE(RunOverlapSectionCreationCase(
        fs, mount.Path(L"overlap_ok.dat"), L"\\overlap_ok.dat",
        /*fail_create=*/false, timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("overwrite_fails_unblocks_mapping");
    ASSERT_NO_FATAL_FAILURE(RunOverlapSectionCreationCase(
        fs, mount.Path(L"overlap_fail.dat"), L"\\overlap_fail.dat",
        /*fail_create=*/true, timeout_ms, neg_ms));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, OverwriteCompletionPreservesConcurrentWriteEof) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs = ControllableFs::Create(L"OverwriteEofOrderVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\overlap_eof.dat",
               std::vector<uint8_t>(kBlockSize * 2, 0x33u));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring watch_dir = mount.Path(L"watch");
  const std::wstring file_path = mount.Path(L"watch\\overlap_eof.dat");
  fstest::core::UniqueHandle h_existing(
      ::CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_existing.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring norm_key =
      ControllableFs::NormalizeKey(L"\\watch\\overlap_eof.dat");
  auto parked = std::make_shared<std::atomic<bool>>(false);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kPostCreate, [gate, parked, norm_key, self_pid](
                                     const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == norm_key &&
        IsDestructiveCreateDisposition(ctx.create_disposition) &&
        !parked->exchange(true, std::memory_order_acq_rel)) {
      gate->Enter();
    }
    return false;
  });

  auto create_ok = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker create_worker(timeout_ms);
  GateReleaseGuard release_guard{gate};
  ASSERT_TRUE(create_worker.Start([file_path, create_ok]() {
    fstest::core::UniqueHandle h(
        ::CreateFileW(file_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    create_ok->store(h.valid(), std::memory_order_release);
  }));
  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));

  // The backing file is now 0 bytes while CREATE_ALWAYS is parked in
  // kPostCreate. Write 8 KiB via h_existing so DokanTryCompleteWrite records
  // the concurrent EOF before DokanCompleteCreate runs.
  const DWORD kConcurrentWriteLen = kBlockSize * 2;
  const std::vector<uint8_t> concurrent_buf(kConcurrentWriteLen, 0x55u);
  DWORD written = 0;
  ASSERT_NE(::WriteFile(h_existing.get(), concurrent_buf.data(),
                        kConcurrentWriteLen, &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, kConcurrentWriteLen);

  // An overlapping second destructive create that fails in user mode must not
  // wipe OverwriteConcurrentWriteEnd for the already-pending first create.
  fs->SetHook(
      FsOp::kCreate, [norm_key, self_pid](const OpContext &ctx, NTSTATUS *st) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == norm_key &&
            IsDestructiveCreateDisposition(ctx.create_disposition)) {
          *st = STATUS_ACCESS_DENIED;
          return true;
        }
        return false;
      });
  ::SetLastError(ERROR_SUCCESS);
  fstest::core::UniqueHandle denied_overlap(
      ::CreateFileW(file_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  EXPECT_FALSE(denied_overlap.valid());
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ACCESS_DENIED));

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(create_worker.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_TRUE(create_ok->load(std::memory_order_acquire));

  // Arm a FILE_NOTIFY_CHANGE_SIZE watcher before any size query. Because
  // DokanCompleteCreate preserved EOF = 8192 instead of clobbering it to 0, an
  // in-place 512-byte write at offset 0 must not emit a spurious SIZE event,
  // while extending past 8192 must emit one.
  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(watch_dir, FILE_NOTIFY_CHANGE_SIZE,
                                            &size_dir, &size_watch));

  LARGE_INTEGER zero{};
  ASSERT_NE(::SetFilePointerEx(h_existing.get(), zero, nullptr, FILE_BEGIN),
            FALSE);
  const std::vector<uint8_t> inplace_buf(512u, 0x66u);
  {
    // Omit GROWTH_KNOWN/HAS_SIZES so both probes observe cached
    // AdvancedFCBHeader.FileSize instead of ControllableFs's node size.
    ScopedWriteGrowthAndSizes omit_growth(fs, false);
    ASSERT_NE(
        ::WriteFile(h_existing.get(), inplace_buf.data(),
                    static_cast<DWORD>(inplace_buf.size()), &written, nullptr),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(written, static_cast<DWORD>(inplace_buf.size()));

    EXPECT_EQ(::WaitForSingleObject(size_watch.req->event.get(), neg_ms),
              WAIT_TIMEOUT)
        << "In-place write below concurrent EOF must not emit SIZE notify";

    LARGE_INTEGER extend_pos{};
    extend_pos.QuadPart = kConcurrentWriteLen;
    ASSERT_NE(
        ::SetFilePointerEx(h_existing.get(), extend_pos, nullptr, FILE_BEGIN),
        FALSE);
    ASSERT_NE(
        ::WriteFile(h_existing.get(), inplace_buf.data(),
                    static_cast<DWORD>(inplace_buf.size()), &written, nullptr),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(written, static_cast<DWORD>(inplace_buf.size()));
  }

  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir.get(), &size_watch, timeout_ms, L"overlap_eof.dat",
      "growth past concurrent EOF emits SIZE"));

  h_existing.reset();

  // Case 2: When a second destructive create starts *after* the concurrent
  // 8 KiB write completed and *succeeds*, its truncation supersedes that
  // earlier write; releasing the older parked create must not resurrect 8192
  // as cached FileSize (so a subsequent 512-byte write must emit SIZE).
  const std::wstring file2_path = mount.Path(L"watch\\overlap_eof_succ.dat");
  const std::wstring norm2_key =
      ControllableFs::NormalizeKey(L"\\watch\\overlap_eof_succ.dat");
  fs->SeedFile(L"\\watch\\overlap_eof_succ.dat",
               std::vector<uint8_t>(kBlockSize * 2, 0x44u));

  fstest::core::UniqueHandle h_existing2(
      ::CreateFileW(file2_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_existing2.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto gate2 = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate2->valid());
  fs->TrackGate(gate2);
  auto parked2 = std::make_shared<std::atomic<bool>>(false);
  fs->SetHook(FsOp::kPostCreate, [gate2, parked2, norm2_key, self_pid](
                                     const OpContext &ctx, NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == norm2_key &&
        IsDestructiveCreateDisposition(ctx.create_disposition) &&
        !parked2->exchange(true, std::memory_order_acq_rel)) {
      gate2->Enter();
    }
    return false;
  });

  auto create2_ok = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker create_worker2(timeout_ms);
  GateReleaseGuard release_guard2{gate2};
  ASSERT_TRUE(create_worker2.Start([file2_path, create2_ok]() {
    fstest::core::UniqueHandle h(
        ::CreateFileW(file2_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    create2_ok->store(h.valid(), std::memory_order_release);
  }));
  ASSERT_TRUE(gate2->WaitForEntries(1, timeout_ms));

  ASSERT_NE(::WriteFile(h_existing2.get(), concurrent_buf.data(),
                        kConcurrentWriteLen, &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, kConcurrentWriteLen);

  // Second CREATE_ALWAYS starts after the 8 KiB write finished and succeeds,
  // truncating the file back to 0 and capping the older parked create's
  // recorded write end to 0.
  fstest::core::UniqueHandle second_overwrite(
      ::CreateFileW(file2_path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(second_overwrite.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  second_overwrite.reset();

  gate2->ReleaseAll();
  EXPECT_TRUE(gate2->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate2->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(create_worker2.Join(timeout_ms));
  fs->ClearHooks();
  EXPECT_TRUE(create2_ok->load(std::memory_order_acquire));

  fstest::core::UniqueHandle size_dir2;
  AsyncRequestGuard size_watch2;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(watch_dir, FILE_NOTIFY_CHANGE_SIZE,
                                            &size_dir2, &size_watch2));

  ASSERT_NE(::SetFilePointerEx(h_existing2.get(), zero, nullptr, FILE_BEGIN),
            FALSE);
  {
    ScopedWriteGrowthAndSizes omit_growth(fs, false);
    ASSERT_NE(
        ::WriteFile(h_existing2.get(), inplace_buf.data(),
                    static_cast<DWORD>(inplace_buf.size()), &written, nullptr),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }
  ASSERT_EQ(written, static_cast<DWORD>(inplace_buf.size()));

  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir2.get(), &size_watch2, timeout_ms, L"overlap_eof_succ.dat",
      "512-byte write after superseding second overwrite emits SIZE"));

  h_existing2.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite,
     OverwritePropagatesFlushErrorWithoutLosingDirtyData) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  for (bool single_thread : {false, true}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create(L"OverwriteFlushErrVol");
    const std::vector<uint8_t> seed(kFileSize, 0x20u);
    fs->SeedFile(L"\\flush_err.dat", seed);
    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring path = mount.Path(L"flush_err.dat");
    const DWORD self_pid = ::GetCurrentProcessId();
    const std::wstring norm_key =
        ControllableFs::NormalizeKey(L"\\flush_err.dat");
    auto paging_err_hits = std::make_shared<std::atomic<int>>(0);
    auto create_hits = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks(fs);

    // Install the paging-write fault hook before dirtying the section so the
    // modified page writer cannot silently flush 0x77u to backing storage
    // ahead of CREATE_ALWAYS.
    fs->SetHook(FsOp::kWrite, [norm_key, paging_err_hits](const OpContext &ctx,
                                                          NTSTATUS *st) {
      if (ctx.file_info != nullptr && ctx.file_info->PagingIo != FALSE &&
          ctx.normalized_path == norm_key) {
        paging_err_hits->fetch_add(1, std::memory_order_acq_rel);
        *st = STATUS_DISK_FULL;
        return true;
      }
      return false;
    });

    fstest::core::UniqueHandle pin_h;
    ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(path, 0x77u, &pin_h));

    fs->SetHook(FsOp::kCreate, [norm_key, self_pid, create_hits](
                                   const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path != norm_key) {
        return false;
      }
      if (!IsDestructiveCreateDisposition(ctx.create_disposition)) {
        // Reject non-destructive PreCreate minifilter probes (e.g., WdFilter)
        // so their handle cleanup cannot prematurely invoke
        // DokanFlushAndPurgeFcb ahead of CREATE_ALWAYS.
        *st = STATUS_ACCESS_DENIED;
        return true;
      }
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
        create_hits->fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    });

    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle failed_create(
        ::CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    const DWORD err = ::GetLastError();
    EXPECT_FALSE(failed_create.valid());
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_DISK_FULL))
        << fstest::core::FormatWin32Error(err);
    EXPECT_GE(paging_err_hits->load(std::memory_order_acquire), 1);
    EXPECT_EQ(create_hits->load(std::memory_order_acquire), 0);

    // Verify backing storage was neither overwritten nor truncated while fault
    // injection is still active, then verify the 0x77u pages remain resident
    // in DataSectionObject (not discarded by CcPurgeCacheSection on flush
    // error).
    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\flush_err.dat", &stored));
    EXPECT_EQ(stored, seed);

    fs->ClearHooks();
    {
      fstest::core::UniqueHandle check_map(::CreateFileMappingW(
          pin_h.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
      ASSERT_TRUE(check_map.valid())
          << fstest::core::FormatWin32Error(::GetLastError());
      fstest::core::UniqueViewOfFile check_view(
          ::MapViewOfFile(check_map.get(), FILE_MAP_READ, 0, 0, kFileSize));
      ASSERT_TRUE(check_view.valid())
          << fstest::core::FormatWin32Error(::GetLastError());
      const auto *mapped = static_cast<const uint8_t *>(check_view.get());
      EXPECT_TRUE(AllBytesEqual(
          std::vector<uint8_t>(mapped, mapped + kFileSize), 0x77u));
    }

    // After clearing fault injection, CREATE_ALWAYS succeeds and truncates.
    fstest::core::UniqueHandle recovered(
        ::CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(recovered.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    recovered.reset();
    pin_h.reset();

    ASSERT_TRUE(fs->ReadNodeBytes(L"\\flush_err.dat", &stored));
    EXPECT_TRUE(stored.empty());

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

constexpr UCHAR kIrpMjRead = 0x03;
constexpr UCHAR kIrpMjWrite = 0x04;
constexpr UCHAR kIrpMjQueryInformation = 0x05;
constexpr UCHAR kIrpMjSetInformation = 0x06;
constexpr UCHAR kIrpMjQueryVolumeInformation = 0x0A;

constexpr ULONG kFileBasicInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileBasicInformation);
constexpr ULONG kFileStandardInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileStandardInformation);
constexpr ULONG kFileAllocationInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileAllocationInformation);
constexpr ULONG kFileEndOfFileInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileEndOfFileInformation);
constexpr ULONG kFileAttributeTagInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileAttributeTagInformation);
constexpr ULONG kFileRenameInfoClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileRenameInformation);
constexpr ULONG kFileRenameInfoExClass =
    static_cast<ULONG>(fstest::nt::FileInfoClass::FileRenameInformationEx);
constexpr ULONG kFileFsAttributeInfoClass =
    static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);

constexpr ULONG64 kRawFcbDefaultCtx = 1;
constexpr ULONG64 kRawFcbRenameCtx = 2;
constexpr ULONG64 kRawFcbMapCtx = 3;
constexpr ULONG64 kRawFcbDirCtx = 4;
constexpr ULONG64 kRawFcbDirRenameCtx = 5;
constexpr ULONG64 kRawFcbTargetCtxBase = 100;

struct RawFcbReplyBuffer {
  std::vector<uint64_t> words;
  ULONG byte_size = 0;

  EVENT_INFORMATION *Reset(ULONG64 serial_number, ULONG64 context,
                           ULONG payload_bytes = 0) {
    constexpr size_t kBufOffset = offsetof(EVENT_INFORMATION, Buffer);
    const size_t total =
        (std::max)(sizeof(EVENT_INFORMATION),
                   kBufOffset + static_cast<size_t>(payload_bytes));
    const size_t word_count =
        (total + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
    words.assign(word_count, 0u);
    byte_size = static_cast<ULONG>(total);
    auto *reply = reinterpret_cast<EVENT_INFORMATION *>(words.data());
    reply->Length = byte_size;
    reply->SerialNumber = serial_number;
    reply->Context = context;
    reply->BufferLength = payload_bytes;
    return reply;
  }

  uint8_t *payload() noexcept {
    return reinterpret_cast<uint8_t *>(words.data()) +
           offsetof(EVENT_INFORMATION, Buffer);
  }

  EVENT_INFORMATION *header() noexcept {
    return reinterpret_cast<EVENT_INFORMATION *>(words.data());
  }

  const void *data() const noexcept { return words.data(); }
};

FsctlOutcome SendRawFcbReplyNoPull(HANDLE disk, RawFcbReplyBuffer *reply_buf,
                                   DWORD timeout_ms) {
  EVENT_INFORMATION *hdr = reply_buf->header();
  hdr->Flags |= DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT orphan_out{};
  const bool needs_orphan_buf =
      (hdr->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
      fstest::nt::NtSuccess(hdr->Status);
  return SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, reply_buf->data(), reply_buf->byte_size,
      needs_orphan_buf ? &orphan_out : nullptr,
      needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, timeout_ms);
}

struct HeldRawEvent {
  bool valid = false;
  ULONG64 serial = 0;
  ULONG64 context = 0;
  std::vector<uint8_t> payload;
};

struct HeldRawWrite {
  HeldRawEvent ev;
  LONGLONG end_offset = 0;
};

struct RawIoReplyPlan {
  bool armed = false;
  ULONG expected_request_len = 0;
  NTSTATUS status = STATUS_SUCCESS;
  ULONG buffer_length = 0;  // inline bytes for read; BytesWritten for write
  ULONG flags = 0;
  ULONG direct_length = 0;  // read only
  LONGLONG end_offset = 0;  // write only
  LONGLONG end_of_file = 0;
  LONGLONG allocation_size = 0;
  uint8_t fill_byte = 0x5Au;
};

struct RawFcbPumpState {
  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle pump_ready;
  fstest::core::UniqueHandle dispatch_ready;
  fstest::core::UniqueHandle target_closed;
  fstest::core::UniqueHandle create_held;
  fstest::core::UniqueHandle rename_held;
  fstest::core::UniqueHandle std_info_held;
  fstest::core::UniqueHandle write_held;
  DWORD self_pid = 0;
  DWORD timeout_ms = 15000;
  bool advertise_named_streams = false;
  std::atomic<bool> stop{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
  std::atomic<NTSTATUS> trailing_status{STATUS_SUCCESS};
  std::atomic<bool> trailing_timed_out{false};
  std::atomic<uint64_t> total_creates_seen{0};
  std::atomic<uint64_t> self_creates_seen{0};

  std::mutex mu;
  bool hold_target_create = false;
  bool hold_rename = false;
  bool hold_std_info = false;
  size_t hold_write_count = 0;
  bool src_is_directory = false;
  bool suppress_map_size_queries = false;
  bool suppress_map_size_queries_on_set_eof = false;
  bool allow_map_set_size = false;
  bool enable_map_reads = false;
  bool clamp_map_paging_writes = false;
  ULONG map_paging_write_extra_flags = 0;
  LONGLONG map_paging_write_eof = 0;
  LONGLONG map_paging_write_alloc = 0;
  uint8_t map_read_fill = 0x3Cu;
  LONGLONG map_std_info_eof = kBlockSize;
  LONGLONG map_std_info_alloc = -1;
  int map_paging_writes_seen = 0;
  LONGLONG map_max_paging_write_end = 0;
  int map_short_paging_reads_seen = 0;
  int map_set_eof_seen = 0;
  int injected_writes_consumed = 0;
  int injected_reads_consumed = 0;
  LONGLONG last_write_raw_offset = 0;
  ULONG last_write_flags = 0;
  ULONG last_write_request_length = 0;
  RawIoReplyPlan write_reply_plan{};
  RawIoReplyPlan read_reply_plan{};
  std::wstring tracked_src_key;
  std::wstring tracked_target_key;
  ULONG64 last_src_fcb_id = 0;
  ULONG64 last_target_fcb_id = 0;
  ULONG last_target_file_name_offset = 0;
  ULONG64 active_target_ctx = 0;
  ULONG64 next_target_ctx = kRawFcbTargetCtxBase;
  int target_open_count = 0;
  int target_creates_seen = 0;
  int external_src_descendant_creates_seen = 0;
  int rename_events_seen = 0;
  bool track_target_closes = false;
  HeldRawEvent held_create_ev;
  HeldRawEvent held_rename_ev;
  HeldRawEvent held_std_info_ev;
  std::vector<HeldRawWrite> held_write_evs;
};

bool InitRawFcbPumpState(RawFcbPumpState *st, fstest::core::UniqueHandle disk,
                         DWORD timeout_ms) {
  st->disk = std::move(disk);
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;
  st->pump_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->dispatch_ready.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->target_closed.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->create_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->rename_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->std_info_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->write_held.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  return st->pump_ready.valid() && st->dispatch_ready.valid() &&
         st->target_closed.valid() && st->create_held.valid() &&
         st->rename_held.valid() && st->std_info_held.valid() &&
         st->write_held.valid();
}

void FillRawFixedQueryReply(const EVENT_CONTEXT *ev, const void *payload,
                            ULONG payload_bytes, RawFcbReplyBuffer *reply_buf) {
  if (ev->Operation.File.BufferLength < payload_bytes) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status =
        STATUS_INFO_LENGTH_MISMATCH;
    return;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, 0u, payload_bytes);
  std::memcpy(reply_buf->payload(), payload, payload_bytes);
  reply->Status = STATUS_SUCCESS;
}

ULONG64 SelectRawSrcCreateContext(ACCESS_MASK desired, bool is_dir) noexcept {
  if ((desired & DELETE) != 0u) {
    return is_dir ? kRawFcbDirRenameCtx : kRawFcbRenameCtx;
  }
  if (is_dir) {
    return kRawFcbDirCtx;
  }
  if ((desired & FILE_READ_DATA) != 0u) {
    return kRawFcbMapCtx;
  }
  return kRawFcbDefaultCtx;
}

// Always report the volume root as a directory so a background open without
// FILE_DIRECTORY_FILE cannot leave the root FCB open as a regular file. Returns
// false when the volume root is requested with FILE_NON_DIRECTORY_FILE.
bool ClassifyRawFcbCreateDir(bool has_key, std::wstring_view ev_key,
                             ULONG create_opts, bool *is_dir_out) {
  const bool is_root = has_key && ev_key == L"\\";
  if (is_root && (create_opts & FILE_NON_DIRECTORY_FILE) != 0u) {
    return false;
  }
  *is_dir_out = is_root || (create_opts & FILE_DIRECTORY_FILE) != 0u;
  return true;
}

bool HandleRawFcbCreate(RawFcbPumpState *st, const EVENT_CONTEXT *ev,
                        ULONG_PTR bytes_received,
                        RawFcbReplyBuffer *reply_buf) {
  ::SetEvent(st->dispatch_ready.get());
  const ACCESS_MASK desired =
      ev->Operation.Create.SecurityContext.DesiredAccess;
  const bool is_self = ev->ProcessId == st->self_pid;
  st->total_creates_seen.fetch_add(1u, std::memory_order_release);
  st->self_creates_seen.fetch_add(static_cast<uint64_t>(is_self),
                                  std::memory_order_release);
  std::wstring ev_key;
  const bool has_key = ExtractCreateEventKey(ev, bytes_received, &ev_key);
  bool is_dir = false;
  if (!ClassifyRawFcbCreateDir(has_key, ev_key,
                               ev->Operation.Create.CreateOptions, &is_dir)) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_FILE_IS_A_DIRECTORY;
    return true;
  }
  ULONG64 ctx = is_dir ? kRawFcbDirCtx : kRawFcbDefaultCtx;
  bool reject_external = false;
  bool held = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    const bool is_src = has_key && !st->tracked_src_key.empty() &&
                        ev_key == st->tracked_src_key;
    const bool is_target = has_key && !st->tracked_target_key.empty() &&
                           ev_key == st->tracked_target_key;
    const bool is_ext_src_desc =
        !is_self && has_key && st->src_is_directory &&
        IsProperDescendantKey(ev_key, st->tracked_src_key);
    if (is_src && st->src_is_directory) {
      is_dir = true;
    }
    if (is_target) {
      ++st->target_creates_seen;
    }
    if (is_ext_src_desc) {
      ++st->external_src_descendant_creates_seen;
    }
    if (((is_src || is_target) && !is_self) || is_ext_src_desc) {
      // Prevent unrelated background scanners from pinning a tracked FCB or
      // holding a descendant open under a tracked source directory while the
      // test checks GC-queue eviction or lock-debug contention.
      reject_external = true;
    } else if (is_src) {
      st->last_src_fcb_id = ev->Operation.Create.FcbId;
      ctx = SelectRawSrcCreateContext(desired, is_dir);
    } else if (is_target) {
      st->last_target_fcb_id = ev->Operation.Create.FcbId;
      st->last_target_file_name_offset = ev->Operation.Create.FileNameOffset;
      if (st->track_target_closes) {
        ctx = st->active_target_ctx;
        ++st->target_open_count;
        ::ResetEvent(st->target_closed.get());
      }
      if (st->hold_target_create) {
        st->hold_target_create = false;
        st->held_create_ev = HeldRawEvent{true, ev->SerialNumber, ctx, {}};
        held = true;
      }
    }
  }
  if (held) {
    ::SetEvent(st->create_held.get());
    return false;
  }
  if (reject_external) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_ACCESS_DENIED;
    return true;
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, ctx);
  reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
  reply->Status = STATUS_SUCCESS;
  reply->Operation.Create.Information =
      static_cast<ULONG>(fstest::nt::kFileOpened);
  if (is_dir) {
    reply->Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
  }
  return true;
}

bool HandleRawFcbQueryInfo(RawFcbPumpState *st, const EVENT_CONTEXT *ev,
                           RawFcbReplyBuffer *reply_buf) {
  const ULONG info_class = ev->Operation.File.FileInformationClass;
  const bool is_dir =
      ev->Context == kRawFcbDirCtx || ev->Context == kRawFcbDirRenameCtx;
  const ULONG attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
  if (info_class == kFileBasicInfoClass) {
    fstest::nt::FileBasicInfo info{};
    info.file_attributes = attrs;
    FillRawFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)),
                           reply_buf);
    return true;
  }
  if (info_class == kFileStandardInfoClass) {
    LONGLONG eof = is_dir ? 0 : kBlockSize;
    LONGLONG alloc = eof;
    if (ev->Context == kRawFcbMapCtx &&
        ev->Operation.File.BufferLength >=
            static_cast<ULONG>(sizeof(fstest::nt::FileStandardInfo))) {
      bool suppress = false;
      bool held = false;
      {
        std::lock_guard<std::mutex> lock(st->mu);
        suppress = st->suppress_map_size_queries;
        eof = st->map_std_info_eof;
        alloc = (st->map_std_info_alloc >= 0) ? st->map_std_info_alloc : eof;
        if (!suppress && st->hold_std_info) {
          st->hold_std_info = false;
          st->held_std_info_ev =
              HeldRawEvent{true, ev->SerialNumber, ev->Context, {}};
          held = true;
        }
      }
      if (suppress) {
        reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
        return true;
      }
      if (held) {
        ::SetEvent(st->std_info_held.get());
        return false;
      }
    }
    fstest::nt::FileStandardInfo info{};
    info.allocation_size.QuadPart = alloc;
    info.end_of_file.QuadPart = eof;
    info.number_of_links = 1;
    info.directory = static_cast<BOOLEAN>(is_dir);
    FillRawFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)),
                           reply_buf);
    return true;
  }
  if (info_class == kFileAttributeTagInfoClass) {
    fstest::nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    FillRawFixedQueryReply(ev, &info, static_cast<ULONG>(sizeof(info)),
                           reply_buf);
    return true;
  }
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

void HandleRawFcbQueryVolumeInfo(const RawFcbPumpState *st,
                                 const EVENT_CONTEXT *ev,
                                 RawFcbReplyBuffer *reply_buf) {
  if (ev->Operation.Volume.FsInformationClass != kFileFsAttributeInfoClass) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kFsNameBytes =
      static_cast<ULONG>((std::size(kFsName) - 1u) * sizeof(wchar_t));
  constexpr size_t kNameOffset =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  constexpr ULONG kRequired = static_cast<ULONG>(kNameOffset + kFsNameBytes);
  if (ev->Operation.Volume.BufferLength < kRequired) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_BUFFER_TOO_SMALL;
    return;
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u, kRequired);
  fstest::nt::FileFsAttributeInfo header{};
  header.file_system_attributes =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
      (st->advertise_named_streams ? FILE_NAMED_STREAMS : 0u);
  header.maximum_component_name_length = 255;
  header.file_system_name_length = kFsNameBytes;
  uint8_t *out = reply_buf->payload();
  std::memcpy(out, &header, kNameOffset);
  std::memcpy(out + kNameOffset, kFsName, kFsNameBytes);
  reply->Status = STATUS_SUCCESS;
}

bool HandleRawFcbRename(RawFcbPumpState *st, const uint8_t *buf,
                        ULONG_PTR bytes_received, const EVENT_CONTEXT *ev,
                        RawFcbReplyBuffer *reply_buf) {
  const size_t offset = ev->Operation.SetFile.BufferOffset;
  constexpr size_t kMinRenameBytes =
      offsetof(DOKAN_RENAME_INFORMATION, FileName);
  if (offset > bytes_received || bytes_received - offset < kMinRenameBytes) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_INVALID_PARAMETER;
    return true;
  }
  DOKAN_RENAME_INFORMATION wire{};
  std::memcpy(&wire, buf + offset, kMinRenameBytes);
  const size_t remaining = bytes_received - offset - kMinRenameBytes;
  if (wire.FileNameLength == 0u || wire.FileNameLength > remaining ||
      wire.FileNameLength > UINT16_MAX - sizeof(WCHAR) ||
      (wire.FileNameLength % sizeof(WCHAR)) != 0u) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_INVALID_PARAMETER;
    return true;
  }
  const uint8_t *name_ptr = buf + offset + kMinRenameBytes;
  bool held = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    ++st->rename_events_seen;
    if (st->hold_rename) {
      st->hold_rename = false;
      st->held_rename_ev = HeldRawEvent{
          true, ev->SerialNumber, ev->Context,
          std::vector<uint8_t>(name_ptr, name_ptr + wire.FileNameLength)};
      held = true;
    }
  }
  if (held) {
    ::SetEvent(st->rename_held.get());
    return false;
  }
  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, 0u, wire.FileNameLength);
  std::memcpy(reply_buf->payload(), name_ptr, wire.FileNameLength);
  reply->Status = STATUS_SUCCESS;
  return true;
}

void HandleRawFcbRead(RawFcbPumpState *st, const EVENT_CONTEXT *ev,
                      RawFcbReplyBuffer *reply_buf) {
  if (ev->Context != kRawFcbMapCtx) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }
  const bool is_paging = (ev->FileFlags & DOKAN_PAGING_IO) != 0u;
  const ULONG req_len = ev->Operation.Read.BufferLength;
  const LONGLONG offset = ev->Operation.Read.ByteOffset.QuadPart;
  RawIoReplyPlan plan{};
  bool use_plan = false;
  bool enabled = false;
  LONGLONG eof = 0;
  uint8_t fill = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    const bool len_matches =
        st->read_reply_plan.expected_request_len == 0u ||
        st->read_reply_plan.expected_request_len == req_len;
    if (!is_paging && ev->ProcessId == st->self_pid &&
        st->read_reply_plan.armed && len_matches) {
      plan = st->read_reply_plan;
      st->read_reply_plan.armed = false;
      ++st->injected_reads_consumed;
      use_plan = true;
    } else {
      enabled = st->enable_map_reads;
      eof = st->map_std_info_eof;
      fill = st->map_read_fill;
    }
  }
  if (use_plan) {
    EVENT_INFORMATION *reply =
        reply_buf->Reset(ev->SerialNumber, 0u, plan.buffer_length);
    if (plan.buffer_length > 0u) {
      std::memset(reply_buf->payload(), plan.fill_byte, plan.buffer_length);
    }
    reply->Status = plan.status;
    reply->Operation.Read.Flags = plan.flags;
    reply->Operation.Read.DirectLength = plan.direct_length;
    return;
  }
  if (!enabled) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }
  if (offset < 0 || offset >= eof) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_END_OF_FILE;
    return;
  }
  constexpr ULONG kMaxRawReadBytes = 65536u;
  const LONGLONG avail = eof - offset;
  ULONG to_read = (std::min)(req_len, kMaxRawReadBytes);
  if (static_cast<LONGLONG>(to_read) > avail) {
    to_read = static_cast<ULONG>(avail);
  }
  if (is_paging && to_read < req_len) {
    std::lock_guard<std::mutex> lock(st->mu);
    ++st->map_short_paging_reads_seen;
  }
  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u, to_read);
  if (to_read > 0u) {
    std::memset(reply_buf->payload(), fill, to_read);
  }
  reply->Status = STATUS_SUCCESS;
}

ULONG ClampRawPagingWriteLength(LONGLONG base, ULONG req_len,
                                LONGLONG eof) noexcept {
  if (base >= eof) {
    return 0u;
  }
  const LONGLONG avail = eof - base;
  if (static_cast<LONGLONG>(req_len) > avail) {
    return static_cast<ULONG>(avail);
  }
  return req_len;
}

bool HandleRawFcbWrite(RawFcbPumpState *st, const EVENT_CONTEXT *ev,
                       RawFcbReplyBuffer *reply_buf) {
  // For IRP_MJ_WRITE, BufferLength stays 0 and Operation.Write.BytesWritten
  // reports bytes written (Length stays sizeof(EVENT_INFORMATION)).
  const LONGLONG raw_offset = ev->Operation.Write.ByteOffset.QuadPart;
  const LONGLONG base = (raw_offset >= 0) ? raw_offset : 0;
  const ULONG req_len = ev->Operation.Write.BufferLength;
  const bool is_paging = (ev->FileFlags & DOKAN_PAGING_IO) != 0u;
  NTSTATUS status = STATUS_SUCCESS;
  ULONG written = req_len;
  ULONG write_flags = (raw_offset >= 0) ? DOKAN_WRITE_REPLY_HAS_END_OFFSET : 0u;
  LONGLONG end_offset =
      (raw_offset >= 0) ? (raw_offset + static_cast<LONGLONG>(req_len)) : 0;
  LONGLONG reply_eof = 0;
  LONGLONG reply_alloc = 0;
  bool held = false;
  bool signal_write_held = false;

  if (ev->Context == kRawFcbMapCtx) {
    std::lock_guard<std::mutex> lock(st->mu);
    const bool len_matches =
        st->write_reply_plan.expected_request_len == 0u ||
        st->write_reply_plan.expected_request_len == req_len;
    if (!is_paging && ev->ProcessId == st->self_pid &&
        st->hold_write_count > 0u) {
      --st->hold_write_count;
      st->held_write_evs.push_back(HeldRawWrite{
          HeldRawEvent{true, ev->SerialNumber, ev->Context, {}}, end_offset});
      held = true;
      signal_write_held = (st->hold_write_count == 0u);
    } else if (!is_paging && ev->ProcessId == st->self_pid &&
               st->write_reply_plan.armed && len_matches) {
      status = st->write_reply_plan.status;
      written = st->write_reply_plan.buffer_length;
      write_flags = st->write_reply_plan.flags;
      end_offset = st->write_reply_plan.end_offset;
      reply_eof = st->write_reply_plan.end_of_file;
      reply_alloc = st->write_reply_plan.allocation_size;
      st->write_reply_plan.armed = false;
      ++st->injected_writes_consumed;
      st->last_write_raw_offset = raw_offset;
      st->last_write_flags = ev->FileFlags;
      st->last_write_request_length = ev->Operation.Write.RequestLength;
    } else if (is_paging) {
      if (st->clamp_map_paging_writes) {
        written =
            ClampRawPagingWriteLength(base, req_len, st->map_std_info_eof);
      }
      end_offset = base + static_cast<LONGLONG>(written);
      write_flags =
          DOKAN_WRITE_REPLY_HAS_END_OFFSET | st->map_paging_write_extra_flags;
      reply_eof = st->map_paging_write_eof;
      reply_alloc = st->map_paging_write_alloc;
      ++st->map_paging_writes_seen;
      if (end_offset > st->map_max_paging_write_end) {
        st->map_max_paging_write_end = end_offset;
      }
    }
  }

  if (held) {
    if (signal_write_held) {
      ::SetEvent(st->write_held.get());
    }
    return false;
  }

  EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
  reply->Status = status;
  reply->BufferLength = 0u;
  reply->Operation.Write.BytesWritten = written;
  reply->Operation.Write.Flags = write_flags;
  reply->Operation.Write.EndOffset.QuadPart = end_offset;
  reply->Operation.Write.EndOfFile.QuadPart = reply_eof;
  reply->Operation.Write.AllocationSize.QuadPart = reply_alloc;
  return true;
}

bool HandleRawFcbSetSize(RawFcbPumpState *st, const EVENT_CONTEXT *ev,
                         RawFcbReplyBuffer *reply_buf) {
  const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
  if (ev->Context != kRawFcbMapCtx ||
      (info_class != kFileEndOfFileInfoClass &&
       info_class != kFileAllocationInfoClass)) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (!st->allow_map_set_size) {
      return false;
    }
    if (info_class == kFileEndOfFileInfoClass) {
      ++st->map_set_eof_seen;
      if (st->suppress_map_size_queries_on_set_eof) {
        st->suppress_map_size_queries = true;
        st->suppress_map_size_queries_on_set_eof = false;
      }
    }
  }
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
  return true;
}

bool DispatchRawFcbEvent(RawFcbPumpState *st, const uint8_t *buf,
                         ULONG_PTR bytes_received, const EVENT_CONTEXT *ev,
                         RawFcbReplyBuffer *reply_buf) {
  if (ev->MajorFunction == kIrpMjClose) {
    if (ev->Context >= kRawFcbTargetCtxBase) {
      std::lock_guard<std::mutex> lock(st->mu);
      if (ev->Context == st->active_target_ctx && st->target_open_count > 0 &&
          --st->target_open_count == 0) {
        ::SetEvent(st->target_closed.get());
      }
    }
    return false;
  }
  if (ev->SerialNumber == 0u || ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return false;
  }
  if (ev->MajorFunction == kIrpMjCreate) {
    return HandleRawFcbCreate(st, ev, bytes_received, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
    return true;
  }
  if (ev->MajorFunction == kIrpMjRead) {
    HandleRawFcbRead(st, ev, reply_buf);
    return true;
  }
  if (ev->MajorFunction == kIrpMjWrite) {
    return HandleRawFcbWrite(st, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjQueryInformation) {
    return HandleRawFcbQueryInfo(st, ev, reply_buf);
  }
  if (ev->MajorFunction == kIrpMjQueryVolumeInformation) {
    HandleRawFcbQueryVolumeInfo(st, ev, reply_buf);
    return true;
  }
  if (ev->MajorFunction == kIrpMjSetInformation &&
      HandleRawFcbSetSize(st, ev, reply_buf)) {
    return true;
  }
  const bool is_rename_ctx =
      ev->Context == kRawFcbRenameCtx || ev->Context == kRawFcbDirRenameCtx;
  if (ev->MajorFunction == kIrpMjSetInformation &&
      ev->ProcessId == st->self_pid && is_rename_ctx) {
    const ULONG info_class = ev->Operation.SetFile.FileInformationClass;
    if (info_class == kFileRenameInfoClass ||
        info_class == kFileRenameInfoExClass) {
      return HandleRawFcbRename(st, buf, bytes_received, ev, reply_buf);
    }
  }
  reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
  return true;
}

void RecordRawFcbPumpFailure(RawFcbPumpState *st, const FsctlOutcome &res) {
  if (!st->stop.load(std::memory_order_acquire)) {
    st->last_status.store(res.status, std::memory_order_release);
  }
  if (res.timed_out) {
    st->last_timed_out.store(true, std::memory_order_release);
  }
}

bool ProcessRawFcbPullBuffer(RawFcbPumpState *st, const uint8_t *buf,
                             size_t total_bytes, RawFcbReplyBuffer *reply_buf,
                             bool *has_reply) {
  *has_reply = false;
  std::vector<uint64_t> aligned_words;
  size_t offset = 0;
  while (offset + sizeof(EVENT_CONTEXT) <= total_bytes) {
    ULONG ev_len = 0;
    std::memcpy(&ev_len, buf + offset + offsetof(EVENT_CONTEXT, Length),
                sizeof(ev_len));
    if (ev_len < sizeof(EVENT_CONTEXT) ||
        static_cast<size_t>(ev_len) > total_bytes - offset) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->last_status.store(STATUS_INVALID_BUFFER_SIZE,
                              std::memory_order_release);
      }
      return false;
    }
    const uint8_t *frame_ptr = buf + offset;
    if (offset > 0u) {
      const size_t words =
          (static_cast<size_t>(ev_len) + sizeof(uint64_t) - 1u) /
          sizeof(uint64_t);
      aligned_words.resize(words);
      std::memcpy(aligned_words.data(), frame_ptr, ev_len);
      frame_ptr = reinterpret_cast<const uint8_t *>(aligned_words.data());
    }
    if (*has_reply) {
      const FsctlOutcome flush =
          SendRawFcbReplyNoPull(st->disk.get(), reply_buf, st->timeout_ms);
      *has_reply = false;
      if (!flush.ok()) {
        RecordRawFcbPumpFailure(st, flush);
        return false;
      }
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(frame_ptr);
    *has_reply = DispatchRawFcbEvent(st, frame_ptr, ev_len, ev, reply_buf);
    offset += static_cast<size_t>(ev_len);
  }
  return true;
}

void RunRawFcbPump(const std::shared_ptr<RawFcbPumpState> &st) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0u);
  RawFcbReplyBuffer reply_buf;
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
      RecordRawFcbPumpFailure(st.get(), res);
      return;
    }
    bool has_reply = false;
    if (!ProcessRawFcbPullBuffer(st.get(), out_buf.data(),
                                 static_cast<size_t>(res.information),
                                 &reply_buf, &has_reply)) {
      return;
    }
    if (has_reply) {
      in_ptr = reply_buf.data();
      in_size = reply_buf.byte_size;
    }
  }
  if (in_ptr != nullptr) {
    const FsctlOutcome trailing =
        SendRawFcbReplyNoPull(st->disk.get(), &reply_buf, st->timeout_ms);
    st->trailing_status.store(trailing.status, std::memory_order_release);
    st->trailing_timed_out.store(trailing.timed_out, std::memory_order_release);
  }
}

void WaitForRawFcbDispatch(const std::shared_ptr<RawFcbPumpState> &st,
                           const std::wstring &nt_prefix,
                           std::wstring_view probe_name, DWORD timeout_ms) {
  ASSERT_EQ(::WaitForSingleObject(st->pump_ready.get(), timeout_ms),
            WAIT_OBJECT_0);
  const std::wstring probe_path = nt_prefix + std::wstring(probe_name);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  NTSTATUS last_status = STATUS_UNSUCCESSFUL;
  while (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0 &&
         ::GetTickCount64() < deadline) {
    auto probe = OpenNtObject(probe_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    last_status = probe.status;
    if (probe.ok()) {
      probe.value->reset();
    }
    if (::WaitForSingleObject(st->dispatch_ready.get(), 0) != WAIT_OBJECT_0) {
      WaitBoundedMs(10);
    }
  }
  ASSERT_EQ(::WaitForSingleObject(st->dispatch_ready.get(), 0), WAIT_OBJECT_0)
      << "Raw pump did not observe IRP_MJ_CREATE before timeout; last probe="
      << fstest::core::FormatNtStatus(last_status);
}

void ExpectRawFcbPumpClean(const RawFcbPumpState &st) {
  EXPECT_FALSE(st.last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(st.last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st.last_status.load(std::memory_order_acquire));
  EXPECT_FALSE(st.trailing_timed_out.load(std::memory_order_acquire));
  const NTSTATUS trailing_st =
      st.trailing_status.load(std::memory_order_acquire);
  EXPECT_TRUE(trailing_st == STATUS_SUCCESS ||
              trailing_st == STATUS_NO_SUCH_DEVICE ||
              trailing_st == STATUS_DEVICE_REMOVED)
      << fstest::core::FormatNtStatus(trailing_st);
}

bool WaitForGcPassCount(std::wstring_view device_name, uint64_t min_passes,
                        DWORD timeout_ms, std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  VolumeMetricsSnapshot snap{};
  for (;;) {
    if (!QueryVolumeMetricsRaw(device_name, &snap, timeout_ms, error_out)) {
      return false;
    }
    if (snap.normal_gc_passes >= min_passes) {
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      *error_out = "Timed out waiting for normal_gc_passes >= " +
                   std::to_string(min_passes) + " (got " +
                   std::to_string(snap.normal_gc_passes) + ")";
      return false;
    }
    WaitBoundedMs(static_cast<DWORD>(std::min<ULONGLONG>(25, deadline - now)));
  }
}

// Runs one rename A -> B where B was opened and closed into
// Vcb->FcbGarbageList. Sets *observed_clean_window = false when the periodic or
// forced GC ran across the observation window, or when a concurrent open may
// have resurrected B via DokanGetFCB before rename, so the caller can retry.
void RunGcTargetRenameAttempt(const std::shared_ptr<RawFcbPumpState> &st,
                              std::wstring_view device_name,
                              const std::wstring &nt_prefix,
                              const std::wstring &src_leaf,
                              const std::wstring &target_leaf,
                              const std::wstring &rename_leaf, DWORD timeout_ms,
                              bool *observed_clean_window) {
  *observed_clean_window = false;
  std::string error;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + src_leaf);
    st->tracked_target_key = ControllableFs::NormalizeKey(L"\\" + target_leaf);
    st->last_src_fcb_id = 0;
    st->last_target_fcb_id = 0;
    st->active_target_ctx = st->next_target_ctx++;
    st->target_open_count = 0;
    st->target_creates_seen = 0;
    st->track_target_closes = true;
    ::ResetEvent(st->target_closed.get());
  }

  auto ha = OpenNtObject(
      nt_prefix + src_leaf, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(ha.ok()) << fstest::core::FormatNtStatus(ha.status);

  VolumeMetricsSnapshot before_b{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(device_name, &before_b, timeout_ms, &error))
      << error;

  auto hb = OpenNtObject(
      nt_prefix + target_leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(hb.ok()) << fstest::core::FormatNtStatus(hb.status);

  ULONG64 fcb_id_a = 0;
  ULONG64 fcb_id_b = 0;
  int target_creates_before_close = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    fcb_id_a = st->last_src_fcb_id;
    fcb_id_b = st->last_target_fcb_id;
    target_creates_before_close = st->target_creates_seen;
  }
  ASSERT_NE(fcb_id_a, 0u);
  ASSERT_NE(fcb_id_b, 0u);
  ASSERT_NE(fcb_id_a, fcb_id_b);

  // DokanDispatchClose calls DokanFreeFCB (scheduling B onto FcbGarbageList)
  // before queueing the IRP_MJ_CLOSE notification to user mode.
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*hb.value, "gc target B"));
  ASSERT_EQ(::WaitForSingleObject(st->target_closed.get(), timeout_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->track_target_closes = false;
  }
  // Allow the GC thread's immediate grace-period-marking pass (Pass 1) to
  // settle if it was parked in WaitForNewFcbGarbage before snapshotting.
  WaitBoundedMs(25);

  VolumeMetricsSnapshot before_rename{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(device_name, &before_rename, timeout_ms, &error))
      << error;
  if (before_rename.fcb_deletions != before_b.fcb_deletions) {
    ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*ha.value, "gc src A"));
    return;
  }

  const auto rn =
      fstest::core::SetRenameInfo(ha.value->get(), rename_leaf, nullptr,
                                  /*replace_if_exists=*/true);
  ASSERT_EQ(rn.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rn.status);

  VolumeMetricsSnapshot after_rename{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(device_name, &after_rename, timeout_ms, &error))
      << error;

  const auto queried_name = fstest::core::QueryFileNameInfo(ha.value->get());
  ASSERT_EQ(queried_name.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(queried_name.status);
  ASSERT_TRUE(queried_name.value.has_value());
  EXPECT_EQ(*queried_name.value, L"\\" + rename_leaf);

  // Re-open the destination while A stays open to confirm A replaced B in
  // Vcb->FcbTable rather than resurrecting B or leaving a stale slot.
  bool target_create_raced = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    target_create_raced =
        st->target_creates_seen != target_creates_before_close;
    st->last_target_fcb_id = 0;
  }
  auto h_reopen = OpenNtObject(
      nt_prefix + rename_leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h_reopen.ok()) << fstest::core::FormatNtStatus(h_reopen.status);
  ULONG64 reopen_fcb_id = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    reopen_fcb_id = st->last_target_fcb_id;
  }
  EXPECT_EQ(reopen_fcb_id, fcb_id_a);
  EXPECT_NE(reopen_fcb_id, fcb_id_b);

  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(&*h_reopen.value, "gc reopen"));
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*ha.value, "gc src A"));

  // Even rejected external opens call DokanGetFCB (cancelling B's GC entry)
  // before reaching user mode; retry if any target create was pulled after hb
  // started closing, or if an unpulled DokanGetFCB cancelled GC before rename.
  if (after_rename.normal_gc_passes != before_rename.normal_gc_passes ||
      after_rename.forced_gc_passes != before_rename.forced_gc_passes ||
      target_create_raced ||
      (after_rename.fcb_deletions == before_rename.fcb_deletions &&
       after_rename.fcb_gc_cancellations != before_b.fcb_gc_cancellations)) {
    return;
  }
  EXPECT_GE(after_rename.fcb_deletions, before_rename.fcb_deletions + 1u);
  *observed_clean_window = true;
}

// Verifies renaming A -> B over a closed target B queued in Vcb->FcbGarbageList
// (FcbGarbageCollectionIntervalMs = 5000) synchronously evicts B
// (RemoveFromTable=TRUE), updates FileNameInformation (including a
// case-differing target), and installs A at B's FcbTable slot. On Release
// (!DBG) builds these post-rename checks verify the functional contract only;
// the pre-SourceFcb->MainResource single-FCB lock ordering is enforced on
// Debug (DBG) drivers by the ASSERTs in
// DokanDetachConflictingRenameTargetLocked and DokanRenameFcb (Driver Verifier
// Deadlock Detection 0x00000020 does not monitor ERESOURCE, and no reverse B ->
// A edge exists here).
TEST(PagingAndFcbLockSuite, RenameOverGcQueuedTargetEvictsImmediately) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/5000, timeout_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto pump_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                /*create_options=*/0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);

  auto st = std::make_shared<RawFcbPumpState>();
  ASSERT_TRUE(
      InitRawFcbPumpState(st.get(), std::move(*pump_disk.value), timeout_ms));

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawFcbPump(st); }));

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  ASSERT_NO_FATAL_FAILURE(
      WaitForRawFcbDispatch(st, nt_prefix, L"gc_probe.bin", timeout_ms));
  // Open and close a dedicated warmup file in case an incidental background
  // IRP_MJ_CREATE signaled dispatch_ready before WaitForRawFcbDispatch opened
  // gc_probe.bin and kept its handle open. FcbGarbageCollectorThread starts its
  // periodic SynchronizationTimer with a zero initial due time; wait for two
  // passes to consume that initial signal so subsequent targets get the full
  // 5000 ms GC window.
  {
    auto warmup = OpenNtObject(
        nt_prefix + L"gc_warmup.bin", FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        kShareAll, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(warmup.ok()) << fstest::core::FormatNtStatus(warmup.status);
    ASSERT_NO_FATAL_FAILURE(
        CloseHandleExpectSuccess(&*warmup.value, "gc warmup"));
  }
  ASSERT_TRUE(
      WaitForGcPassCount(session.info().device_name, 2u, timeout_ms, &error))
      << error;

  for (int round = 0; round < 3; ++round) {
    bool observed = false;
    for (int attempt = 0; attempt < 4 && !observed; ++attempt) {
      const std::wstring tag =
          std::to_wstring(round) + L"_" + std::to_wstring(attempt);
      SCOPED_TRACE("round=" + std::to_string(round) +
                   " attempt=" + std::to_string(attempt));
      const std::wstring src_leaf = L"gc_src_" + tag + L".bin";
      const std::wstring target_leaf = L"gc_target_" + tag + L".bin";
      const std::wstring rename_leaf =
          (round == 1) ? (L"GC_TARGET_" + tag + L".BIN") : target_leaf;
      ASSERT_NO_FATAL_FAILURE(RunGcTargetRenameAttempt(
          st, session.info().device_name, nt_prefix, src_leaf, target_leaf,
          rename_leaf, timeout_ms, &observed));
    }
    EXPECT_TRUE(observed)
        << "Did not observe a clean GC-eviction rename window in round "
        << round;
  }

  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  ExpectRawFcbPumpClean(*st);
  ASSERT_TRUE(release_guard.released);
  slot_guard.Disarm();
}

constexpr wchar_t kDokanEventLogSource[] = L"dokan" DOKAN_MAJOR_API_VERSION;
// DOKANFS_INFO_MSG from sys/dokanfs_msg.mc (Severity=Informational 0x1,
// Facility=Dokanfs 0x6, MessageId=0x0001; compiled by mc without -c).
constexpr DWORD kDokanfsInfoEventId = 0x40060001u;
constexpr std::wstring_view kEventReleaseDoneMsg = L"Finished event release.";

struct LockWarnScanSummary {
  bool saw_no_name = false;
  bool saw_leaked_name = false;
  bool saw_resolved = false;
  bool saw_missing_site = false;
  bool saw_hex_address = false;
  bool saw_release_done = false;
};

bool IsAsciiHexDigit(wchar_t ch) noexcept {
  return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'F') ||
         (ch >= L'a' && ch <= L'f');
}

bool IsAsciiAlnum(wchar_t ch) noexcept {
  return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') ||
         (ch >= L'a' && ch <= L'z');
}

// Detects 64-bit kernel pointer formatting (%p, %I64x, %llx -> 16 contiguous
// hex digits, or standalone 0x-prefixed hex tokens) in System Event Log text.
// GUIDs inside device names have at most 12 contiguous hex digits.
bool ContainsHexAddressToken(std::wstring_view text) noexcept {
  size_t hex_run = 0u;
  for (size_t i = 0u; i < text.size(); ++i) {
    const wchar_t ch = text[i];
    if (ch == L'0' && i + 2u < text.size() &&
        (text[i + 1u] == L'x' || text[i + 1u] == L'X') &&
        IsAsciiHexDigit(text[i + 2u]) &&
        (i == 0u || !IsAsciiAlnum(text[i - 1u]))) {
      return true;
    }
    if (IsAsciiHexDigit(ch)) {
      ++hex_run;
      if (hex_run >= 16u) {
        return true;
      }
    } else {
      hex_run = 0u;
    }
  }
  return false;
}

// Reads dokan3 DOKANFS_INFO_MSG payload strings (%2) after after_record in
// ascending RecordNumber order.
bool ReadDokanInfoEventStringsAfter(DWORD after_record,
                                    std::vector<std::wstring> *out,
                                    DWORD *error_out) {
  out->clear();
  std::vector<std::pair<DWORD, std::wstring>> records;
  const bool ok = ScanSystemEventLogStringsAfter(
      after_record,
      [&](const EVENTLOGRECORD &rec, std::wstring_view text) {
        if (rec.EventType != EVENTLOG_INFORMATION_TYPE ||
            rec.EventID != kDokanfsInfoEventId) {
          return;
        }
        // IoWriteErrorLogEntry emits %1 (device name, empty for DriverObject)
        // followed by %2 (the formatted message chunk); keep the final string.
        if (!records.empty() && records.back().first == rec.RecordNumber) {
          records.back().second.assign(text);
        } else {
          records.emplace_back(rec.RecordNumber, std::wstring(text));
        }
      },
      error_out, kDokanEventLogSource);
  if (!ok) {
    return false;
  }
  std::sort(records.begin(), records.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  out->reserve(records.size());
  for (auto &entry : records) {
    out->push_back(std::move(entry.second));
  }
  return true;
}

bool WaitForDokanMountStartFence(DWORD pre_start_record, ULONG mount_id,
                                 DWORD timeout_ms, DWORD *baseline_out,
                                 DWORD *error_out) {
  *baseline_out = 0u;
  *error_out = ERROR_SUCCESS;
  const std::wstring marker = L"Event start using mount ID: " +
                              std::to_wstring(static_cast<int>(mount_id)) +
                              L";";
  const ULONGLONG deadline =
      ::GetTickCount64() + (std::min)(timeout_ms, DWORD{10000});
  for (;;) {
    std::vector<std::wstring> chunks;
    const bool ok =
        ReadDokanInfoEventStringsAfter(pre_start_record, &chunks, error_out);
    const bool saw_marker =
        ok && std::any_of(chunks.begin(), chunks.end(),
                          [&](const std::wstring &text) {
                            return text.find(marker) != std::wstring::npos;
                          });
    if (saw_marker) {
      return QueryLatestSystemEventRecord(baseline_out, error_out);
    }
    if (::GetTickCount64() >= deadline) {
      if (ok) {
        *error_out = ERROR_TIMEOUT;
      }
      return false;
    }
    WaitBoundedMs(50u);
  }
}

bool IsEventReleaseBoundaryLog(std::wstring_view str) noexcept {
  return str == L"Entered event release." ||
         str.starts_with(L"Starting unmount for device ") ||
         str == kEventReleaseDoneMsg;
}

bool ScanSystemEventLogForLockWarn(DWORD after_record,
                                   LockWarnScanSummary *summary,
                                   DWORD *error_out) {
  constexpr std::wstring_view kNoNamePrefix =
      L"Stuck trying to lock \"<no name>\"";
  constexpr std::wstring_view kWarnPrefix = L"Stuck trying to lock \"";
  constexpr std::wstring_view kTestNameMarker = L"lock_warn_";
  constexpr std::wstring_view kResolvedPrefix = L"Blocking on ERESOURCE ";
  constexpr std::wstring_view kResolvedMid = L" has resolved on thread ";
  constexpr std::wstring_view kPreStartCreatePrefix =
      L"Handle created before IOCTL_EVENT_WAIT";
  *summary = LockWarnScanSummary{};
  std::vector<std::wstring> chunks;
  if (!ReadDokanInfoEventStringsAfter(after_record, &chunks, error_out)) {
    return false;
  }
  bool in_warn_window = false;
  std::wstring joined;
  for (const std::wstring &str : chunks) {
    if (str.find(kNoNamePrefix) != std::wstring::npos) {
      summary->saw_no_name = true;
    }
    if (str.find(kWarnPrefix) != std::wstring::npos &&
        str.find(kTestNameMarker) != std::wstring::npos) {
      summary->saw_leaked_name = true;
    }
    const bool is_resolved = str.starts_with(kResolvedPrefix) &&
                             str.find(kResolvedMid) != std::wstring::npos;
    if (is_resolved) {
      summary->saw_resolved = true;
      if (ContainsHexAddressToken(str)) {
        summary->saw_hex_address = true;
      }
    }
    if (str == kEventReleaseDoneMsg && summary->saw_no_name &&
        summary->saw_resolved) {
      summary->saw_release_done = true;
    }
    if (str.starts_with(kWarnPrefix)) {
      in_warn_window = true;
    } else if (IsEventReleaseBoundaryLog(str)) {
      in_warn_window = false;
    }
    // Scope joined text to lock-warning chunks (excluding pre-start open logs
    // whose empty NULL-buffer %wZ may format as "(null)" and standalone
    // resolved lines that would split a waiter's continuation packets).
    if (in_warn_window && !str.starts_with(kResolvedPrefix) &&
        !str.starts_with(kPreStartCreatePrefix)) {
      joined += str;
    }
  }
  // Joining adjacent chunks catches "(null)" / "<unknown>" split across a
  // DokanPrintToSysLog packet boundary when packets do not interleave; with
  // multiple concurrent waiters this check is best-effort, while
  // DebugLockWarnAndResolvedLogCoherentOwnerAndThreadIds strictly reassembles
  // and parses a single waiter's message.
  summary->saw_missing_site = joined.find(L"(null)") != std::wstring::npos ||
                              joined.find(L"<unknown>") != std::wstring::npos;
  if (ContainsHexAddressToken(joined)) {
    summary->saw_hex_address = true;
  }
  return true;
}

FsctlOutcome SendHeldStdInfoReply(HANDLE disk, const HeldRawEvent &held,
                                  LONGLONG end_of_file, DWORD timeout_ms) {
  RawFcbReplyBuffer reply_buf;
  fstest::nt::FileStandardInfo info{};
  info.allocation_size.QuadPart = end_of_file;
  info.end_of_file.QuadPart = end_of_file;
  info.number_of_links = 1;
  EVENT_INFORMATION *reply = reply_buf.Reset(held.serial, /*context=*/0u,
                                             static_cast<ULONG>(sizeof(info)));
  std::memcpy(reply_buf.payload(), &info, sizeof(info));
  reply->Status = STATUS_SUCCESS;
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
                          reply_buf.byte_size, nullptr, 0, timeout_ms);
}

FsctlOutcome SendHeldCreateReply(HANDLE disk, const HeldRawEvent &held,
                                 NTSTATUS status, DWORD timeout_ms) {
  RawFcbReplyBuffer reply_buf;
  const bool ok = fstest::nt::NtSuccess(status);
  EVENT_INFORMATION *reply =
      reply_buf.Reset(held.serial, ok ? held.context : 0u);
  reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
  reply->Status = status;
  if (ok) {
    reply->Operation.Create.Information =
        static_cast<ULONG>(fstest::nt::kFileOpened);
  }
  return SendRawFcbReplyNoPull(disk, &reply_buf, timeout_ms);
}

FsctlOutcome SendHeldRenameReply(HANDLE disk, const HeldRawEvent &held,
                                 DWORD timeout_ms,
                                 NTSTATUS status = STATUS_SUCCESS) {
  RawFcbReplyBuffer reply_buf;
  ULONG payload_bytes = 0;
  if (fstest::nt::NtSuccess(status)) {
    payload_bytes = static_cast<ULONG>(held.payload.size());
  }
  EVENT_INFORMATION *reply =
      reply_buf.Reset(held.serial, /*context=*/0u, payload_bytes);
  if (payload_bytes > 0u) {
    std::memcpy(reply_buf.payload(), held.payload.data(), payload_bytes);
  }
  reply->Status = status;
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
                          reply_buf.byte_size, nullptr, 0, timeout_ms);
}

FsctlOutcome SendHeldWriteReply(HANDLE disk, const HeldRawEvent &held,
                                NTSTATUS status, ULONG bytes_written,
                                LONGLONG end_offset, DWORD timeout_ms,
                                ULONG flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET,
                                LONGLONG end_of_file = 0,
                                LONGLONG allocation_size = 0) {
  RawFcbReplyBuffer reply_buf;
  EVENT_INFORMATION *reply = reply_buf.Reset(held.serial, /*context=*/0u);
  reply->Status = status;
  reply->BufferLength = 0u;
  reply->Operation.Write.BytesWritten = bytes_written;
  reply->Operation.Write.Flags = flags;
  reply->Operation.Write.EndOffset.QuadPart = end_offset;
  reply->Operation.Write.EndOfFile.QuadPart = end_of_file;
  reply->Operation.Write.AllocationSize.QuadPart = allocation_size;
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply_buf.data(),
                          reply_buf.byte_size, nullptr, 0, timeout_ms);
}

struct QueryWaitResult {
  fstest::core::UniqueHandle started;
  fstest::core::UniqueHandle done;
  std::atomic<DWORD> thread_id{0};
  std::atomic<NTSTATUS> status{STATUS_UNSUCCESSFUL};
  std::atomic<ULONGLONG> elapsed_ms{0};
  std::mutex mu;
  std::wstring name;

  bool Init() {
    started.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return started.valid() && done.valid();
  }
};

void RunTimedNameQuery(const std::shared_ptr<fstest::core::UniqueHandle> &h,
                       const std::shared_ptr<QueryWaitResult> &out) {
  const ULONGLONG t0 = ::GetTickCount64();
  out->thread_id.store(::GetCurrentThreadId(), std::memory_order_release);
  ::SetEvent(out->started.get());
  const auto res = fstest::core::QueryFileNameInfo(h->get());
  out->elapsed_ms.store(::GetTickCount64() - t0, std::memory_order_release);
  if (res.value.has_value()) {
    std::lock_guard<std::mutex> lock(out->mu);
    out->name = *res.value;
  }
  out->status.store(res.status, std::memory_order_release);
  ::SetEvent(out->done.get());
}

struct DebugLockHandles {
  std::shared_ptr<fstest::core::UniqueHandle> map_h;
  std::shared_ptr<fstest::core::UniqueHandle> rename_h;
  std::shared_ptr<fstest::core::UniqueHandle> query1_h;
  std::shared_ptr<fstest::core::UniqueHandle> query2_h;
  std::shared_ptr<fstest::core::UniqueHandle> rename_disk;
  std::shared_ptr<fstest::core::UniqueHandle> reply_disk;
};

void CancelHeldWriteReplies(HANDLE disk,
                            const std::vector<HeldRawWrite> &writes,
                            DWORD timeout_ms) {
  for (const HeldRawWrite &w : writes) {
    if (w.ev.valid) {
      static_cast<void>(
          SendHeldWriteReply(disk, w.ev, STATUS_CANCELLED, 0u, 0, timeout_ms));
    }
  }
}

struct HeldRepliesGuard {
  std::shared_ptr<RawFcbPumpState> st;
  HANDLE reply_disk = nullptr;
  DWORD timeout_ms = 0;
  bool std_info_pending = false;
  bool rename_pending = false;
  bool create_pending = false;
  HeldRawEvent std_info_ev;
  HeldRawEvent rename_ev;
  HeldRawEvent create_ev;
  std::vector<HeldRawWrite> write_evs;

  HeldRepliesGuard(std::shared_ptr<RawFcbPumpState> state, HANDLE disk,
                   DWORD timeout) noexcept
      : st(std::move(state)), reply_disk(disk), timeout_ms(timeout) {}
  HeldRepliesGuard(const HeldRepliesGuard &) = delete;
  HeldRepliesGuard &operator=(const HeldRepliesGuard &) = delete;

  ~HeldRepliesGuard() {
    HeldRawEvent extra_std_info;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->hold_std_info = false;
      st->hold_rename = false;
      st->hold_target_create = false;
      st->hold_write_count = 0u;
      st->map_std_info_eof = 0;
      if (st->held_std_info_ev.valid) {
        if (!std_info_pending) {
          std_info_ev = std::move(st->held_std_info_ev);
          std_info_pending = true;
        } else {
          extra_std_info = std::move(st->held_std_info_ev);
        }
        st->held_std_info_ev = HeldRawEvent{};
      }
      if (!rename_pending && st->held_rename_ev.valid) {
        rename_ev = std::move(st->held_rename_ev);
        st->held_rename_ev = HeldRawEvent{};
        rename_pending = true;
      }
      if (!create_pending && st->held_create_ev.valid) {
        create_ev = std::move(st->held_create_ev);
        st->held_create_ev = HeldRawEvent{};
        create_pending = true;
      }
      if (!st->held_write_evs.empty()) {
        write_evs.insert(write_evs.end(),
                         std::make_move_iterator(st->held_write_evs.begin()),
                         std::make_move_iterator(st->held_write_evs.end()));
        st->held_write_evs.clear();
      }
    }
    // Always complete held FileStandardInformation first so NtCreateSection
    // drops Fcb->MainResource before any waiting rename completion or unmount.
    // Unwind any unsubmitted rename with STATUS_CANCELLED so
    // DokanCompleteSetInformation returns before acquiring Vcb/Fcb locks even
    // if the FileStandardInformation reply could not be delivered.
    if (std_info_pending && std_info_ev.valid) {
      static_cast<void>(
          SendHeldStdInfoReply(reply_disk, std_info_ev, 0, timeout_ms));
    }
    if (extra_std_info.valid) {
      static_cast<void>(
          SendHeldStdInfoReply(reply_disk, extra_std_info, 0, timeout_ms));
    }
    if (rename_pending && rename_ev.valid) {
      static_cast<void>(SendHeldRenameReply(reply_disk, rename_ev, timeout_ms,
                                            STATUS_CANCELLED));
    }
    if (create_pending && create_ev.valid) {
      static_cast<void>(SendHeldCreateReply(reply_disk, create_ev,
                                            STATUS_CANCELLED, timeout_ms));
    }
    CancelHeldWriteReplies(reply_disk, write_evs, timeout_ms);
  }
};

bool WaitForLockedStdInfoHold(const std::shared_ptr<RawFcbPumpState> &st,
                              const DebugLockHandles &handles, HANDLE map_done,
                              DWORD wait_ms, HeldRepliesGuard *guard,
                              ScopedWorker *query1_worker,
                              std::shared_ptr<QueryWaitResult> *q1_out) {
  constexpr DWORD kProbeBlockMs = 150u;
  for (int attempt = 0; attempt < 3; ++attempt) {
    HANDLE waits[2] = {st->std_info_held.get(), map_done};
    if (::WaitForMultipleObjects(2, waits, FALSE, wait_ms) != WAIT_OBJECT_0) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      guard->std_info_ev = st->held_std_info_ev;
      st->held_std_info_ev = HeldRawEvent{};
    }
    guard->std_info_pending = guard->std_info_ev.valid;
    if (!guard->std_info_pending) {
      return false;
    }
    auto q1 = std::make_shared<QueryWaitResult>();
    if (!q1->Init() || !query1_worker->Start([h = handles.query1_h, q1] {
          RunTimedNameQuery(h, q1);
        }) ||
        ::WaitForSingleObject(q1->started.get(), wait_ms) != WAIT_OBJECT_0) {
      return false;
    }
    if (::WaitForSingleObject(q1->done.get(), kProbeBlockMs) == WAIT_TIMEOUT) {
      *q1_out = std::move(q1);
      return true;
    }
    // A minifilter queried FileStandardInformation before
    // DokanFilterCallbackAcquireForCreateSection took MainResource; release it
    // with a non-zero size and catch the section-creation query under the lock.
    if (!query1_worker->Join(wait_ms)) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      ::ResetEvent(st->std_info_held.get());
      st->hold_std_info = true;
    }
    const FsctlOutcome rel = SendHeldStdInfoReply(
        handles.reply_disk->get(), guard->std_info_ev, kBlockSize, wait_ms);
    if (!rel.succeeded_strict()) {
      return false;
    }
    guard->std_info_pending = false;
  }
  return false;
}

void RunDebugLockContentionRound(const std::shared_ptr<RawFcbPumpState> &st,
                                 const DebugLockHandles &handles,
                                 const std::wstring &src_leaf,
                                 const std::wstring &dst_leaf, DWORD wait_ms) {
  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_ack_status =
      std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_ack_timeout = std::make_shared<std::atomic<bool>>(false);
  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto rename_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto q2 = std::make_shared<QueryWaitResult>();
  ASSERT_TRUE(rename_done->valid() && map_done->valid() && q2->Init());

  ScopedWorker rename_worker(wait_ms);
  ScopedWorker map_worker(wait_ms);
  ScopedWorker rename_complete_worker(wait_ms);
  ScopedWorker query1_worker(wait_ms);
  ScopedWorker query2_worker(wait_ms);
  HeldRepliesGuard guard(st, handles.reply_disk->get(), wait_ms);

  // 1. Dispatch rename first and hold its reply so DokanDispatchSetInformation
  // releases MainResource RO before NtCreateSection takes MainResource RW.
  {
    std::lock_guard<std::mutex> lock(st->mu);
    ::ResetEvent(st->rename_held.get());
    st->hold_rename = true;
  }
  ASSERT_TRUE(rename_worker.Start([h = handles.rename_h, dst_leaf,
                                   rename_status, rename_done] {
    const auto res = fstest::core::SetRenameInfo(h->get(), dst_leaf, nullptr,
                                                 /*replace_if_exists=*/true);
    rename_status->store(res.status, std::memory_order_release);
    ::SetEvent(rename_done->get());
  }));
  HANDLE rename_waits[2] = {st->rename_held.get(), rename_done->get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, rename_waits, FALSE, wait_ms),
            WAIT_OBJECT_0)
      << "rename completed before pump held it; status="
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(st->mu);
    guard.rename_ev = std::move(st->held_rename_ev);
    st->held_rename_ev = HeldRawEvent{};
  }
  ASSERT_TRUE(guard.rename_ev.valid);
  guard.rename_pending = true;

  // 2. Hold Fcb->MainResource RW inside NtCreateSection by deferring its
  // FileStandardInformation query, and confirm query1 blocks on DokanFCBLockRO.
  {
    std::lock_guard<std::mutex> lock(st->mu);
    ::ResetEvent(st->std_info_held.get());
    st->map_std_info_eof = kBlockSize;
    st->hold_std_info = true;
  }
  ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_err, map_done] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle sec(
        ::CreateFileMappingW(h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!sec.valid()) {
      map_err->store(::GetLastError(), std::memory_order_release);
    }
    ::SetEvent(map_done->get());
  }));
  std::shared_ptr<QueryWaitResult> q1;
  ASSERT_TRUE(WaitForLockedStdInfoHold(st, handles, map_done->get(), wait_ms,
                                       &guard, &query1_worker, &q1))
      << "CreateFileMappingW did not hold Fcb->MainResource across "
         "FileStandardInformation; map_err="
      << fstest::core::FormatWin32Error(
             map_err->load(std::memory_order_acquire));

  // 3. Submit the rename completion on a separate disk handle so
  // DokanCompleteSetInformation blocks on DokanFCBLockRW(fcb) (and swaps/frees
  // Fcb->FileName.Buffer immediately once MainResource is released).
  HeldRawEvent rename_ev = guard.rename_ev;
  const bool rename_complete_started = rename_complete_worker.Start(
      [disk = handles.rename_disk, rename_ev, wait_ms, rename_ack_status,
       rename_ack_timeout] {
        const FsctlOutcome ack =
            SendHeldRenameReply(disk->get(), rename_ev, wait_ms);
        rename_ack_timeout->store(ack.timed_out, std::memory_order_release);
        rename_ack_status->store(ack.status, std::memory_order_release);
      });
  if (rename_complete_started) {
    guard.rename_pending = false;
  }
  ASSERT_TRUE(rename_complete_started);

  // 4. Stagger query2 so its 1000 ms DokanLockWarn threshold aligns with the
  // lock release and concurrent Fcb->FileName.Buffer replacement/free, while
  // query1 (~1400 ms) and rename_complete (~1250 ms) exceed 1.2 s.
  WaitBoundedMs(250);
  ASSERT_TRUE(query2_worker.Start(
      [h = handles.query2_h, q2] { RunTimedNameQuery(h, q2); }));
  ASSERT_EQ(::WaitForSingleObject(q2->started.get(), wait_ms), WAIT_OBJECT_0);
  WaitBoundedMs(1000);
  EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0), WAIT_TIMEOUT);

  // 5. Release FileStandardInformation with EOF=0 so NtCreateSection cleanly
  // drops MainResource RW with STATUS_MAPPED_FILE_SIZE_ZERO without leaving a
  // DataSectionObject behind for the next round (also latch map_std_info_eof=0
  // in case a post-acquire filter consumed the held query ahead of Mm).
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->map_std_info_eof = 0;
  }
  const FsctlOutcome rel = SendHeldStdInfoReply(
      handles.reply_disk->get(), guard.std_info_ev, /*end_of_file=*/0, wait_ms);
  if (rel.succeeded_strict()) {
    guard.std_info_pending = false;
  }
  ASSERT_TRUE(rel.succeeded_strict())
      << fstest::core::FormatNtStatus(rel.status);

  ASSERT_TRUE(map_worker.Join(wait_ms));
  ASSERT_TRUE(rename_complete_worker.Join(wait_ms));
  ASSERT_TRUE(rename_worker.Join(wait_ms));
  ASSERT_TRUE(query1_worker.Join(wait_ms));
  ASSERT_TRUE(query2_worker.Join(wait_ms));

  EXPECT_EQ(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_FILE_INVALID));
  EXPECT_FALSE(rename_ack_timeout->load(std::memory_order_acquire));
  EXPECT_EQ(rename_ack_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_ack_status->load(std::memory_order_acquire));
  EXPECT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  EXPECT_GE(q1->elapsed_ms.load(std::memory_order_acquire), 1200u);

  const std::wstring want_src = L"\\" + src_leaf;
  const std::wstring want_dst = L"\\" + dst_leaf;
  for (const auto &qr : {q1, q2}) {
    EXPECT_EQ(qr->status.load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               qr->status.load(std::memory_order_acquire));
    std::lock_guard<std::mutex> lock(qr->mu);
    EXPECT_TRUE(qr->name == want_src || qr->name == want_dst)
        << "unexpected name: " << fstest::core::WideToUtf8(qr->name);
  }
}

void RunDebugLockRenameBurst(const DebugLockHandles &handles,
                             const std::wstring &short_leaf,
                             const std::wstring &long_leaf, DWORD wait_ms) {
  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto bad_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_SUCCESS);
  auto bad_name = std::make_shared<std::atomic<bool>>(false);
  auto saw_long = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto saw_short_after_long = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto reader_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(saw_long->valid() && saw_short_after_long->valid() &&
              reader_done->valid());
  const std::wstring want_short = L"\\" + short_leaf;
  const std::wstring want_long = L"\\" + long_leaf;

  ScopedWorker reader(wait_ms);
  RaceStopGuard stop_guard{nullptr, stop};
  ASSERT_TRUE(
      reader.Start([h = handles.query1_h, stop, bad_status, bad_name, saw_long,
                    saw_short_after_long, reader_done, want_short, want_long] {
        bool observed_long = false;
        while (!stop->load(std::memory_order_acquire)) {
          const auto res = fstest::core::QueryFileNameInfo(h->get());
          if (res.status != STATUS_SUCCESS || !res.value.has_value()) {
            NTSTATUS err = res.status;
            if (err == STATUS_SUCCESS) {
              err = STATUS_INFO_LENGTH_MISMATCH;
            }
            bad_status->store(err, std::memory_order_release);
            break;
          }
          if (*res.value == want_long) {
            observed_long = true;
            ::SetEvent(saw_long->get());
          } else if (*res.value != want_short) {
            bad_name->store(true, std::memory_order_release);
            break;
          } else if (observed_long) {
            ::SetEvent(saw_short_after_long->get());
          }
        }
        ::SetEvent(reader_done->get());
      }));

  for (int i = 0; i < 16; ++i) {
    const std::wstring &dst = ((i % 2) == 0) ? long_leaf : short_leaf;
    const auto rn =
        fstest::core::SetRenameInfo(handles.rename_h->get(), dst, nullptr,
                                    /*replace_if_exists=*/true);
    ASSERT_EQ(rn.status, STATUS_SUCCESS)
        << "iter=" << i << " " << fstest::core::FormatNtStatus(rn.status);
    // Confirm the reader is actively observing both name transitions before
    // letting the remaining burst iterations run freely.
    if (i == 0 || i == 1) {
      HANDLE waits[2] = {
          (i == 0) ? saw_long->get() : saw_short_after_long->get(),
          reader_done->get()};
      ASSERT_EQ(::WaitForMultipleObjects(2, waits, FALSE, wait_ms),
                WAIT_OBJECT_0)
          << "reader did not observe renamed path at iter=" << i << " status="
          << fstest::core::FormatNtStatus(
                 bad_status->load(std::memory_order_acquire))
          << " bad_name=" << bad_name->load(std::memory_order_acquire);
    }
  }
  stop->store(true, std::memory_order_release);
  ASSERT_TRUE(reader.Join(wait_ms));
  EXPECT_EQ(bad_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             bad_status->load(std::memory_order_acquire));
  EXPECT_FALSE(bad_name->load(std::memory_order_acquire));
}

// Verifies DOKAN_EVENT_DEBUG_LOCK contention (> 1.2 s) on Fcb->MainResource
// racing concurrent renames that replace and free Fcb->FileName.Buffer invokes
// DokanLockWarn safely with "<no name>" instead of reading mutable FileName.
TEST(PagingAndFcbLockSuite, DebugLockContentionRacesConcurrentRename) {
  // Keep >= 5 s of headroom above the 10 s mount-start Event Log fence so the
  // idle raw pump's SendFsctlBounded wait cannot time out while fencing.
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{15000});
  const DWORD fence_timeout_ms =
      (std::min)(wait_ms - DWORD{5000}, DWORD{10000});
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  DWORD pre_start_record = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start_record, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_DEBUG_LOCK,
                            /*gc_interval_ms=*/0, wait_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto open_disk = [&disk_nt]() {
    return OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0);
  };
  auto pump_disk = open_disk();
  auto rename_disk = open_disk();
  auto reply_disk = open_disk();
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);
  ASSERT_TRUE(rename_disk.ok())
      << fstest::core::FormatNtStatus(rename_disk.status);
  ASSERT_TRUE(reply_disk.ok())
      << fstest::core::FormatNtStatus(reply_disk.status);

  auto st = std::make_shared<RawFcbPumpState>();
  ASSERT_TRUE(
      InitRawFcbPumpState(st.get(), std::move(*pump_disk.value), wait_ms));

  ScopedWorker pump(wait_ms);
  RawSessionStopGuard release_guard{
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), wait_ms};
  ASSERT_TRUE(pump.Start([st] { RunRawFcbPump(st); }));

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  ASSERT_NO_FATAL_FAILURE(
      WaitForRawFcbDispatch(st, nt_prefix, L"lock_probe.bin", wait_ms));

  DWORD baseline_record = 0u;
  ASSERT_TRUE(
      WaitForDokanMountStartFence(pre_start_record, session.info().mount_id,
                                  fence_timeout_ms, &baseline_record, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  const std::wstring short_leaf = L"lock_warn_a.bin";
  const std::wstring long_leaf =
      L"lock_warn_b_extended_name_for_buffer_reallocation_0123456789.bin";
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + short_leaf);
    st->tracked_target_key = ControllableFs::NormalizeKey(L"\\" + long_leaf);
  }
  const std::wstring nt_file = nt_prefix + short_leaf;
  constexpr ULONG kFileOpts =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  auto h_map =
      OpenNtObject(nt_file, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   kShareAll, kFileOpts);
  auto h_rename =
      OpenNtObject(nt_file, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   kShareAll, kFileOpts);
  auto h_q1 = OpenNtObject(nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, kFileOpts);
  auto h_q2 = OpenNtObject(nt_file, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, kFileOpts);
  ASSERT_TRUE(h_map.ok()) << fstest::core::FormatNtStatus(h_map.status);
  ASSERT_TRUE(h_rename.ok()) << fstest::core::FormatNtStatus(h_rename.status);
  ASSERT_TRUE(h_q1.ok()) << fstest::core::FormatNtStatus(h_q1.status);
  ASSERT_TRUE(h_q2.ok()) << fstest::core::FormatNtStatus(h_q2.status);

  DebugLockHandles handles{
      std::make_shared<fstest::core::UniqueHandle>(std::move(*h_map.value)),
      std::make_shared<fstest::core::UniqueHandle>(std::move(*h_rename.value)),
      std::make_shared<fstest::core::UniqueHandle>(std::move(*h_q1.value)),
      std::make_shared<fstest::core::UniqueHandle>(std::move(*h_q2.value)),
      std::make_shared<fstest::core::UniqueHandle>(
          std::move(*rename_disk.value)),
      std::make_shared<fstest::core::UniqueHandle>(
          std::move(*reply_disk.value)),
  };

  {
    SCOPED_TRACE("short_to_long");
    ASSERT_NO_FATAL_FAILURE(RunDebugLockContentionRound(st, handles, short_leaf,
                                                        long_leaf, wait_ms));
  }
  {
    SCOPED_TRACE("long_to_short");
    ASSERT_NO_FATAL_FAILURE(RunDebugLockContentionRound(st, handles, long_leaf,
                                                        short_leaf, wait_ms));
  }
  ASSERT_NO_FATAL_FAILURE(
      RunDebugLockRenameBurst(handles, short_leaf, long_leaf, wait_ms));

  // Close handles and release the mount before polling the System Event Log so
  // an Event Log read stall cannot leave the raw pump idling into timeout_ms.
  handles.query2_h->reset();
  handles.query1_h->reset();
  handles.rename_h->reset();
  handles.map_h->reset();
  handles.rename_disk->reset();
  handles.reply_disk->reset();

  release_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(wait_ms));
  ExpectRawFcbPumpClean(*st);
  ASSERT_TRUE(release_guard.released);
  slot_guard.Disarm();

  LockWarnScanSummary summary;
  bool last_scan_ok = false;
  DWORD scan_err = ERROR_SUCCESS;
  const ULONGLONG log_deadline =
      ::GetTickCount64() + (std::min)(wait_ms, DWORD{10000});
  for (;;) {
    last_scan_ok =
        ScanSystemEventLogForLockWarn(baseline_record, &summary, &scan_err);
    const bool drained =
        summary.saw_no_name && summary.saw_resolved && summary.saw_release_done;
    if ((last_scan_ok && drained) || ::GetTickCount64() >= log_deadline) {
      break;
    }
    WaitBoundedMs(50);
  }
  ASSERT_TRUE(last_scan_ok) << fstest::core::FormatWin32Error(scan_err);
  EXPECT_TRUE(summary.saw_no_name)
      << "Expected DokanLockWarn System event with \"<no name>\" after >1.2 s "
         "FCB lock contention";
  EXPECT_TRUE(summary.saw_resolved)
      << "Expected DokanLockNotifyResolved System event after lock contention "
         "cleared";
  EXPECT_TRUE(summary.saw_release_done)
      << "Expected Finished event release. fence after lock-debug events";
  EXPECT_FALSE(summary.saw_leaked_name)
      << "DokanLockWarn logged mutable FCB FileName instead of \"<no name>\"";
  EXPECT_FALSE(summary.saw_missing_site)
      << "DokanLockWarn logged a missing or NULL owner call site";
  EXPECT_FALSE(summary.saw_hex_address)
      << "Lock-debug System Event Log entry contained a hex address token";
}

struct RawFcbMountHarness {
  MountSlot slot;
  std::unique_ptr<SlotAbandonGuard> slot_guard;
  RawDriverSession session;
  std::shared_ptr<RawFcbPumpState> st;
  std::unique_ptr<ScopedWorker> pump;
  std::unique_ptr<RawSessionStopGuard> release_guard;
  std::wstring disk_nt;
  std::wstring nt_prefix;
  std::wstring win32_prefix;
  DWORD timeout_ms = 10000;

  void Start(ULONG64 event_flags, ULONG gc_interval_ms,
             std::wstring_view probe_name, DWORD wait_ms) {
    timeout_ms = wait_ms;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    slot_guard = std::make_unique<SlotAbandonGuard>(&slot);
    ASSERT_TRUE(session.Start(slot.mount_point(), event_flags, gc_interval_ms,
                              timeout_ms, &error))
        << error;
    disk_nt = KernelDeviceToNtPath(session.info().device_name);
    auto pump_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  /*create_options=*/0);
    ASSERT_TRUE(pump_disk.ok())
        << fstest::core::FormatNtStatus(pump_disk.status);
    st = std::make_shared<RawFcbPumpState>();
    ASSERT_TRUE(
        InitRawFcbPumpState(st.get(), std::move(*pump_disk.value), timeout_ms));
    st->advertise_named_streams =
        (event_flags & DOKAN_EVENT_ALTERNATIVE_STREAM_ON) != 0u;

    pump = std::make_unique<ScopedWorker>(timeout_ms);
    release_guard = std::make_unique<RawSessionStopGuard>(
        &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop),
        timeout_ms);
    ASSERT_TRUE(pump->Start([state = st] { RunRawFcbPump(state); }));

    const std::wstring drive(1, slot.drive_letter());
    nt_prefix = L"\\??\\" + drive + L":\\";
    win32_prefix = drive + L":\\";
    ASSERT_NO_FATAL_FAILURE(
        WaitForRawFcbDispatch(st, nt_prefix, probe_name, timeout_ms));
    if (gc_interval_ms >= MIN_FCB_GARBAGE_COLLECTION_INTERVAL) {
      // Consume the GC thread's zero-due-time initial timer signal so
      // subsequent probes receive the full gc_interval_ms window (values below
      // MIN_FCB_GARBAGE_COLLECTION_INTERVAL disable GC per sys/public.h).
      auto warmup = OpenNtObject(
          nt_prefix + L"gc_warmup.bin", FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          kShareAll, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      ASSERT_TRUE(warmup.ok()) << fstest::core::FormatNtStatus(warmup.status);
      ASSERT_NO_FATAL_FAILURE(
          CloseHandleExpectSuccess(&*warmup.value, "gc warmup"));
      ASSERT_TRUE(WaitForGcPassCount(session.info().device_name, 2u, timeout_ms,
                                     &error))
          << error;
    }
  }

  void Stop() {
    release_guard->ReleaseNow();
    ASSERT_TRUE(pump->Join(timeout_ms));
    ExpectRawFcbPumpClean(*st);
    ASSERT_TRUE(release_guard->released);
    slot_guard->Disarm();
  }
};

// Matches MAX_FCB_GARBAGE_COLLECTION_INTERVAL in kernel-only sys/dokan.h.
constexpr ULONG kExpectedMaxFcbGcIntervalMs = 300000u;

bool ContainsOrderedSubstrings(const std::vector<std::wstring> &chunks,
                               const std::vector<std::wstring> &needles,
                               size_t *first_match_index_out = nullptr) {
  auto it = chunks.begin();
  for (size_t i = 0u; i < needles.size(); ++i) {
    const std::wstring &needle = needles[i];
    it = std::find_if(it, chunks.end(), [&needle](const std::wstring &chunk) {
      return chunk.find(needle) != std::wstring::npos;
    });
    if (it == chunks.end()) {
      return false;
    }
    if (i == 0u && first_match_index_out != nullptr) {
      *first_match_index_out = static_cast<size_t>(it - chunks.begin());
    }
    ++it;
  }
  return true;
}

bool WaitForOrderedDokanInfoLogs(DWORD after_record,
                                 const std::vector<std::wstring> &needles,
                                 DWORD timeout_ms,
                                 std::vector<std::wstring> *chunks_out,
                                 size_t *first_match_index_out,
                                 DWORD *error_out) {
  *error_out = ERROR_SUCCESS;
  const ULONGLONG deadline =
      ::GetTickCount64() + (std::min)(timeout_ms, DWORD{10000});
  for (;;) {
    std::vector<std::wstring> chunks;
    const bool ok =
        ReadDokanInfoEventStringsAfter(after_record, &chunks, error_out);
    size_t first_idx = 0u;
    if (ok && ContainsOrderedSubstrings(chunks, needles, &first_idx)) {
      if (chunks_out != nullptr) {
        *chunks_out = std::move(chunks);
      }
      if (first_match_index_out != nullptr) {
        *first_match_index_out = first_idx;
      }
      return true;
    }
    if (::GetTickCount64() >= deadline) {
      if (ok) {
        *error_out = ERROR_TIMEOUT;
      }
      return false;
    }
    WaitBoundedMs(50u);
  }
}

void OpenAndCloseTrackedRawTarget(const RawFcbMountHarness &env,
                                  const std::wstring &rel_path,
                                  ULONG64 *fcb_id_out) {
  *fcb_id_out = 0;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_target_key = ControllableFs::NormalizeKey(L"\\" + rel_path);
    env.st->last_target_fcb_id = 0;
    env.st->active_target_ctx = env.st->next_target_ctx++;
    env.st->target_open_count = 0;
    env.st->track_target_closes = true;
    ::ResetEvent(env.st->target_closed.get());
  }
  auto h = OpenNtObject(env.nt_prefix + rel_path,
                        FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h.ok()) << fstest::core::FormatNtStatus(h.status);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    *fcb_id_out = env.st->last_target_fcb_id;
  }
  ASSERT_NE(*fcb_id_out, 0u);
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*h.value, "gc target"));
  ASSERT_EQ(::WaitForSingleObject(env.st->target_closed.get(), env.timeout_ms),
            WAIT_OBJECT_0);
  std::lock_guard<std::mutex> lock(env.st->mu);
  env.st->track_target_closes = false;
}

void RunClampedGcIntervalCase(ULONG interval_ms, DWORD timeout_ms) {
  SCOPED_TRACE("gc_interval_ms=" + std::to_string(interval_ms));
  DWORD pre_start = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0u, interval_ms,
                                    L"gc_clamp_probe.bin", timeout_ms));

  const std::wstring clamp_msg =
      L"Clamping FCB garbage collection interval from " +
      std::to_wstring(interval_ms) + L" ms to " +
      std::to_wstring(kExpectedMaxFcbGcIntervalMs) + L" ms.";
  const std::wstring start_msg = L"Starting FCB garbage collector with " +
                                 std::to_wstring(kExpectedMaxFcbGcIntervalMs) +
                                 L" ms interval.";
  ASSERT_TRUE(WaitForOrderedDokanInfoLogs(
      pre_start, {clamp_msg, start_msg}, timeout_ms, nullptr, nullptr, &ev_err))
      << "Expected clamped GC startup logs; err="
      << fstest::core::FormatWin32Error(ev_err);

  // Open/close a file, confirm the GC timer does not spin immediately, and
  // reopen it to verify retention on Vcb->FcbGarbageList.
  ULONG64 first_fcb_id = 0u;
  ASSERT_NO_FATAL_FAILURE(OpenAndCloseTrackedRawTarget(
      env, L"gc_clamp_retained.bin", &first_fcb_id));
  std::string error;
  VolumeMetricsSnapshot before_reopen{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env.session.info().device_name,
                                    &before_reopen, timeout_ms, &error))
      << error;
  WaitBoundedMs(100u);
  VolumeMetricsSnapshot after_wait{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env.session.info().device_name, &after_wait,
                                    timeout_ms, &error))
      << error;
  EXPECT_LE(after_wait.normal_gc_passes, before_reopen.normal_gc_passes + 1u);

  ULONG64 second_fcb_id = 0u;
  ASSERT_NO_FATAL_FAILURE(OpenAndCloseTrackedRawTarget(
      env, L"gc_clamp_retained.bin", &second_fcb_id));
  EXPECT_EQ(second_fcb_id, first_fcb_id);
  VolumeMetricsSnapshot after_reopen{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env.session.info().device_name,
                                    &after_reopen, timeout_ms, &error))
      << error;
  EXPECT_GE(after_reopen.fcb_gc_cancellations,
            before_reopen.fcb_gc_cancellations + 1u);

  DWORD pre_stop = 0u;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_stop, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);
  ASSERT_NO_FATAL_FAILURE(env.Stop());
  EXPECT_TRUE(WaitForOrderedDokanInfoLogs(
      pre_stop,
      {L"Stopping FCB garbage collector.", std::wstring(kEventReleaseDoneMsg)},
      timeout_ms, nullptr, nullptr, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);
}

void RunSubMinGcIntervalCase(ULONG interval_ms, DWORD timeout_ms) {
  SCOPED_TRACE("submin gc_interval_ms=" + std::to_string(interval_ms));
  DWORD pre_start = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0u, interval_ms,
                                    L"gc_submin_probe.bin", timeout_ms));
  const ULONG mount_id = env.session.info().mount_id;

  ULONG64 first_fcb_id = 0u;
  ULONG64 second_fcb_id = 0u;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndCloseTrackedRawTarget(env, L"gc_submin_file.bin", &first_fcb_id));
  ASSERT_NO_FATAL_FAILURE(
      OpenAndCloseTrackedRawTarget(env, L"gc_submin_file.bin", &second_fcb_id));
  EXPECT_NE(second_fcb_id, first_fcb_id);
  std::string error;
  VolumeMetricsSnapshot metrics{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env.session.info().device_name, &metrics,
                                    timeout_ms, &error))
      << error;
  EXPECT_EQ(metrics.normal_gc_cycles, 0u);
  EXPECT_EQ(metrics.normal_gc_passes, 0u);
  EXPECT_EQ(metrics.fcb_gc_cancellations, 0u);

  ASSERT_NO_FATAL_FAILURE(env.Stop());
  const std::wstring mount_marker =
      L"Event start using mount ID: " +
      std::to_wstring(static_cast<int>(mount_id)) + L";";
  std::vector<std::wstring> chunks;
  size_t first_idx = 0u;
  ASSERT_TRUE(WaitForOrderedDokanInfoLogs(
      pre_start,
      {L"Not using FCB garbage collection", mount_marker,
       std::wstring(kEventReleaseDoneMsg)},
      timeout_ms, &chunks, &first_idx, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);
  for (size_t i = first_idx; i < chunks.size(); ++i) {
    EXPECT_EQ(chunks[i].find(L"Starting FCB garbage collector"),
              std::wstring::npos)
        << fstest::core::WideToUtf8(chunks[i]);
  }
}

// Verifies EVENT_START.FcbGarbageCollectionIntervalMs values above
// MAX_FCB_GARBAGE_COLLECTION_INTERVAL (including values with bit 31 set that
// would become negative if cast directly to KeSetTimerEx's signed LONG Period)
// clamp to 300,000 ms, start the GC timer, retain closed FCBs, and unmount
// cleanly, while non-zero values below MIN_FCB_GARBAGE_COLLECTION_INTERVAL
// continue to disable GC per sys/public.h.
TEST(PagingAndFcbLockSuite, FcbGcIntervalUpperBoundClampedAndSubMinDisabled) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  const ULONG kOversizedIntervals[] = {
      kExpectedMaxFcbGcIntervalMs + 1u,
      0x7FFFFFFFu,
      0x80000000u,
      0xFFFFFFFFu,
  };
  for (const ULONG interval_ms : kOversizedIntervals) {
    ASSERT_NO_FATAL_FAILURE(RunClampedGcIntervalCase(interval_ms, timeout_ms));
  }
  ASSERT_NO_FATAL_FAILURE(RunSubMinGcIntervalCase(
      static_cast<ULONG>(MIN_FCB_GARBAGE_COLLECTION_INTERVAL - 1u),
      timeout_ms));
}

// Builds a rooted volume-relative path of exact length total_chars ending with
// suffix, keeping every component <= 255 WCHARs (for suffix.size() <= 55) with
// no consecutive or trailing backslashes and at least one fill WCHAR preceding
// suffix so stream suffixes such as "::$DATA" always attach to a non-empty
// leaf.
std::wstring MakeExactSegmentedPath(size_t total_chars, wchar_t fill,
                                    std::wstring_view suffix) {
  constexpr size_t kMaxFillPerComponent = 200u;
  const size_t base_chars = total_chars - suffix.size();
  std::wstring path;
  path.reserve(total_chars);
  while (path.size() < base_chars) {
    const size_t remaining = base_chars - path.size();
    size_t chunk = 0u;
    if (remaining <= kMaxFillPerComponent + 1u) {
      chunk = remaining - 1u;
    } else if (remaining == kMaxFillPerComponent + 2u) {
      // Avoid leaving a 1-WCHAR remainder that would produce a trailing '\'.
      chunk = kMaxFillPerComponent / 2u;
    } else {
      chunk = kMaxFillPerComponent;
    }
    path.push_back(L'\\');
    path.append(chunk, fill);
  }
  path.append(suffix);
  return path;
}

std::wstring FormatFourDigitTag(size_t index) {
  std::wstring tag(4u, L'0');
  for (size_t i = 4u; i > 0u; --i) {
    tag[i - 1u] = static_cast<wchar_t>(L'0' + (index % 10u));
    index /= 10u;
  }
  return tag;
}

void MeasureRawCreateFileNameOffset(RawFcbMountHarness *env,
                                    const std::wstring &nt_root,
                                    const std::wstring &vol_rel_path,
                                    ULONG *offset_out) {
  *offset_out = 0u;
  {
    std::lock_guard<std::mutex> lock(env->st->mu);
    env->st->tracked_target_key = ControllableFs::NormalizeKey(vol_rel_path);
    env->st->last_target_file_name_offset = 0u;
  }
  auto h = OpenNtObject(nt_root + vol_rel_path,
                        FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h.ok()) << fstest::core::FormatNtStatus(h.status);
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*h.value, "offset probe"));
  std::lock_guard<std::mutex> lock(env->st->mu);
  *offset_out = env->st->last_target_file_name_offset;
  env->st->tracked_target_key.clear();
  ASSERT_GE(*offset_out, static_cast<ULONG>(sizeof(EVENT_CONTEXT)));
}

void FindMaxFittingCreatePathChars(RawFcbMountHarness *env,
                                   const std::wstring &nt_root,
                                   size_t max_chars, size_t *fit_chars_out,
                                   bool *fixed_offset_out) {
  *fit_chars_out = 0u;
  *fixed_offset_out = false;
  ULONG offset_1 = 0u;
  ULONG offset_5 = 0u;
  ASSERT_NO_FATAL_FAILURE(MeasureRawCreateFileNameOffset(
      env, nt_root, MakeExactSegmentedPath(256u, L'p', L"1"), &offset_1));
  ASSERT_NO_FATAL_FAILURE(MeasureRawCreateFileNameOffset(
      env, nt_root, MakeExactSegmentedPath(1280u, L'p', L"5"), &offset_5));
  if (offset_5 == offset_1) {
    ASSERT_LT(static_cast<size_t>(offset_1) + sizeof(WCHAR),
              static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE));
    const size_t fit_bytes = static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE) -
                             static_cast<size_t>(offset_1) - sizeof(WCHAR);
    *fit_chars_out = fit_bytes / sizeof(WCHAR);
    *fixed_offset_out = true;
    ASSERT_LE(*fit_chars_out, max_chars);
    return;
  }
  // If AccessState.ObjectName grows with the path on this OS configuration,
  // locate the exact largest fitting volume-relative length via binary search.
  size_t lo = 1280u;
  size_t hi = max_chars;
  size_t seq = 0u;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo + 1u) / 2u;
    const std::wstring rel =
        MakeExactSegmentedPath(mid, L'q', FormatFourDigitTag(seq++));
    auto res = OpenNtObject(
        nt_root + rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    if (res.ok()) {
      res.value->reset();
      lo = mid;
    } else {
      ASSERT_EQ(res.status, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(res.status);
      hi = mid - 1u;
    }
  }
  *fit_chars_out = lo;
}

void ExpectOversizedCreateBurstPrechecked(
    RawFcbMountHarness *env, const std::wstring &nt_root,
    const std::vector<std::wstring> &vol_rel_paths, const char *label) {
  SCOPED_TRACE(label);
  std::string error;
  const uint64_t total_before =
      env->st->total_creates_seen.load(std::memory_order_acquire);
  const uint64_t self_before =
      env->st->self_creates_seen.load(std::memory_order_acquire);
  VolumeMetricsSnapshot before{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env->session.info().device_name, &before,
                                    env->timeout_ms, &error))
      << error;

  for (const std::wstring &rel : vol_rel_paths) {
    auto res = OpenNtObject(
        nt_root + rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << "len=" << rel.size() << " "
        << fstest::core::FormatNtStatus(res.status);
  }

  VolumeMetricsSnapshot after{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env->session.info().device_name, &after,
                                    env->timeout_ms, &error))
      << error;
  const uint64_t total_after =
      env->st->total_creates_seen.load(std::memory_order_acquire);
  const uint64_t self_after =
      env->st->self_creates_seen.load(std::memory_order_acquire);
  const uint64_t pump_delta = total_after - total_before;
  const uint64_t alloc_delta = after.fcb_allocations - before.fcb_allocations;
  EXPECT_EQ(self_after, self_before);
  EXPECT_GE(
      after.large_irp_canceled,
      before.large_irp_canceled + static_cast<uint64_t>(vol_rel_paths.size()));
  // Allow tiny slack only for unrelated background opens that fail prior to
  // reaching the raw pump; none of the oversized creates should allocate FCBs.
  EXPECT_LE(alloc_delta, pump_delta + 2u)
      << "alloc_delta=" << alloc_delta << " pump_delta=" << pump_delta;
}

void ExpectSdOverflowCreatesRejectedWithoutRetention(
    RawFcbMountHarness *env, const std::wstring &nt_root, size_t fit_chars) {
  auto sd_res = fstest::core::SddlToSecurityDescriptor(
      L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;WD)(A;;FR;;;BU)(A;;FR;;;AU)"
      L"(A;;FR;;;IU)(A;;FR;;;SU)(A;;FR;;;NU)"
      L"(A;;FR;;;S-1-5-21-1-2-3-1001)(A;;FR;;;S-1-5-21-1-2-3-1002)");
  ASSERT_TRUE(sd_res.ok()) << fstest::core::FormatWin32Error(sd_res.error);
  void *sd = sd_res.value->get();
  ASSERT_GE(::GetSecurityDescriptorLength(sd), DWORD{128});

  constexpr size_t kBurst = 16u;
  ASSERT_GT(fit_chars, 64u);
  const size_t path_chars = fit_chars - 8u;
  std::string error;
  const uint64_t self_before =
      env->st->self_creates_seen.load(std::memory_order_acquire);
  VolumeMetricsSnapshot before{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env->session.info().device_name, &before,
                                    env->timeout_ms, &error))
      << error;

  for (size_t i = 0u; i < kBurst; ++i) {
    const std::wstring rel =
        MakeExactSegmentedPath(path_chars, L's', FormatFourDigitTag(i));
    auto res = fstest::core::NtCreateFilePath(
        nt_root + rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, fstest::nt::kFileCreate,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
        /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0u,
        /*allocation_size=*/nullptr, fstest::nt::kObjCaseInsensitive, sd);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(res.status);
  }

  VolumeMetricsSnapshot after{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env->session.info().device_name, &after,
                                    env->timeout_ms, &error))
      << error;
  EXPECT_EQ(env->st->self_creates_seen.load(std::memory_order_acquire),
            self_before);
  EXPECT_GE(after.large_irp_canceled, before.large_irp_canceled + kBurst);
  // Positive control: these paths pass the sd_len == 0 pre-check, enter
  // DokanBuildCreateEventContext, fail after SeAssignSecurity, and immediately
  // delete their never-opened FCBs instead of retaining them for GC.
  EXPECT_GE(after.fcb_allocations, before.fcb_allocations + kBurst);
  EXPECT_GE(after.fcb_deletions, before.fcb_deletions + kBurst);
}

void WaitAndExpectNoDokanCreateBoundsErrors(DWORD baseline_record,
                                            DWORD timeout_ms) {
  const ULONGLONG deadline =
      ::GetTickCount64() + (std::min)(timeout_ms, DWORD{10000});
  bool saw_release_done = false;
  bool last_ok = false;
  DWORD last_err = ERROR_SUCCESS;
  size_t error_count = 0u;
  size_t bounds_error_count = 0u;
  std::wstring first_error;
  for (;;) {
    saw_release_done = false;
    error_count = 0u;
    bounds_error_count = 0u;
    first_error.clear();
    last_ok = ScanSystemEventLogStringsAfter(
        baseline_record,
        [&](const EVENTLOGRECORD &rec, std::wstring_view text) {
          if (rec.EventType == EVENTLOG_INFORMATION_TYPE &&
              rec.EventID == kDokanfsInfoEventId &&
              text == kEventReleaseDoneMsg) {
            saw_release_done = true;
            return;
          }
          if (rec.EventType != EVENTLOG_ERROR_TYPE) {
            return;
          }
          ++error_count;
          if (first_error.empty() && !text.empty()) {
            first_error.assign(text);
          }
          if (text.find(L"Create event frame failed bounds validation") !=
              std::wstring_view::npos) {
            ++bounds_error_count;
          }
        },
        &last_err, kDokanEventLogSource);
    if ((last_ok && saw_release_done) || ::GetTickCount64() >= deadline) {
      break;
    }
    WaitBoundedMs(50u);
  }
  ASSERT_TRUE(last_ok) << fstest::core::FormatWin32Error(last_err);
  ASSERT_TRUE(saw_release_done)
      << "Timed out waiting for unmount System Event Log fence";
  EXPECT_EQ(bounds_error_count, 0u);
  EXPECT_EQ(error_count, 0u) << "Unexpected dokan3 System Event Log error: "
                             << fstest::core::WideToUtf8(first_error);
}

// Verifies IRP_MJ_CREATE pre-checks the outbound EVENT_CONTEXT frame budget
// before allocating an FCB/CCB (including the trailing UTF-16 NUL boundary and
// untrimmed :$DATA / ::$DATA paths whose lookup key alone would fit), accepts
// exact-fit paths (including :$DATA / ::$DATA and a stripped trailing '\'),
// and emits no System Event Log errors on either pre-check or
// security-descriptor-driven frame overflows.
TEST(PagingAndFcbLockSuite,
     OversizedCreateFramePrecheckedWithoutEventLogError) {
  constexpr size_t kMaxCreateFileNameBytes =
      static_cast<size_t>(EVENT_CONTEXT_MAX_SIZE) - sizeof(EVENT_CONTEXT) -
      sizeof(WCHAR);
  static_assert((kMaxCreateFileNameBytes % sizeof(WCHAR)) == 0u);
  constexpr size_t kMaxCreateFileNameChars =
      kMaxCreateFileNameBytes / sizeof(WCHAR);

  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  DWORD pre_start = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(DOKAN_EVENT_ALTERNATIVE_STREAM_ON,
                                    kExpectedMaxFcbGcIntervalMs,
                                    L"oversize_probe.bin", timeout_ms));
  DWORD baseline_record = 0u;
  ASSERT_TRUE(
      WaitForDokanMountStartFence(pre_start, env.session.info().mount_id,
                                  timeout_ms, &baseline_record, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  const std::wstring nt_root =
      L"\\??\\" + std::wstring(1, env.slot.drive_letter()) + L":";
  size_t fit_chars = 0u;
  bool fixed_offset = false;
  ASSERT_NO_FATAL_FAILURE(FindMaxFittingCreatePathChars(
      &env, nt_root, kMaxCreateFileNameChars, &fit_chars, &fixed_offset));
  ASSERT_GT(fit_chars, 64u);
  ::testing::Test::RecordProperty("max_fit_create_chars",
                                  std::to_string(fit_chars));

  // Subcase A: exact-fit paths (plain, ::$DATA, :s:$DATA, and trailing '\').
  std::string error;
  VolumeMetricsSnapshot before_fit{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env.session.info().device_name, &before_fit,
                                    timeout_ms, &error))
      << error;
  const std::wstring fit_paths[] = {
      MakeExactSegmentedPath(fit_chars, L'a', L""),
      MakeExactSegmentedPath(fit_chars, L'b', L"::$DATA"),
      MakeExactSegmentedPath(fit_chars, L'c', L":s:$DATA"),
  };
  for (const std::wstring &rel : fit_paths) {
    ASSERT_EQ(rel.size(), fit_chars);
    auto res = OpenNtObject(
        nt_root + rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_TRUE(res.ok()) << fstest::core::FormatNtStatus(res.status);
  }
  if (fixed_offset) {
    const std::wstring dir_with_slash =
        MakeExactSegmentedPath(fit_chars, L'd', L"") + L"\\";
    auto res = OpenNtObject(nt_root + dir_with_slash,
                            FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                            FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    EXPECT_TRUE(res.ok()) << fstest::core::FormatNtStatus(res.status);
  }
  VolumeMetricsSnapshot after_fit{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(env.session.info().device_name, &after_fit,
                                    timeout_ms, &error))
      << error;
  EXPECT_EQ(after_fit.large_irp_canceled, before_fit.large_irp_canceled);

  // Subcase B: oversized plain names. Burst kBurst distinct paths at the exact
  // measured fit_chars + 1 boundary (exceeding the +2 allocation slack in
  // ExpectOversizedCreateBurstPrechecked so a missing trailing UTF-16 NUL or
  // omitted AccessState name length cannot slip through), plus larger paths
  // stepping past kMaxCreateFileNameChars.
  constexpr size_t kBurst = 16u;
  std::vector<std::wstring> oversized_boundary;
  oversized_boundary.reserve(kBurst);
  for (size_t i = 0u; i < kBurst; ++i) {
    oversized_boundary.push_back(
        MakeExactSegmentedPath(fit_chars + 1u, L'e', FormatFourDigitTag(i)));
  }
  ASSERT_NO_FATAL_FAILURE(ExpectOversizedCreateBurstPrechecked(
      &env, nt_root, oversized_boundary, "oversized_plain_boundary"));

  std::vector<std::wstring> oversized_larger;
  oversized_larger.reserve(kBurst / 2u);
  for (size_t i = 0u; i < kBurst / 2u; ++i) {
    oversized_larger.push_back(MakeExactSegmentedPath(
        kMaxCreateFileNameChars + 1u + i, L'o', FormatFourDigitTag(i)));
  }
  ASSERT_NO_FATAL_FAILURE(ExpectOversizedCreateBurstPrechecked(
      &env, nt_root, oversized_larger, "oversized_plain_larger"));

  // Subcase C: borderline ::$DATA / :s:$DATA paths anchored to fit_chars + 1
  // whose trimmed FCB lookup key (fit_chars - 6 and fit_chars - 5 WCHARs,
  // saving 12 and 10 bytes vs. at most 8 bytes of 8-byte-aligned ObjectName
  // slot growth even when !fixed_offset) fits while the untrimmed wire name
  // overflows (DokanComputeCreateLookupKey forwards the untrimmed name in
  // EVENT_CONTEXT). Each suffix sends kBurst / 2 (> 2 slack) distinct paths.
  std::vector<std::wstring> oversized_streams;
  oversized_streams.reserve(kBurst);
  for (size_t i = 0u; i < kBurst / 2u; ++i) {
    const std::wstring tag = FormatFourDigitTag(i);
    oversized_streams.push_back(
        MakeExactSegmentedPath(fit_chars + 1u, L'u', tag + L"::$DATA"));
    oversized_streams.push_back(
        MakeExactSegmentedPath(fit_chars + 1u, L'v', tag + L":s:$DATA"));
  }
  ASSERT_NO_FATAL_FAILURE(ExpectOversizedCreateBurstPrechecked(
      &env, nt_root, oversized_streams, "oversized_data_stream"));

  // Subcase D: security-descriptor-driven overflow inside
  // DokanBuildCreateEventContext (passes the sd_len == 0 pre-check).
  ASSERT_NO_FATAL_FAILURE(ExpectSdOverflowCreatesRejectedWithoutRetention(
      &env, nt_root, fit_chars));

  ASSERT_NO_FATAL_FAILURE(env.Stop());
  ASSERT_NO_FATAL_FAILURE(
      WaitAndExpectNoDokanCreateBoundsErrors(baseline_record, timeout_ms));
}

void WriteRawPattern(HANDLE handle, DWORD byte_count) {
  const std::vector<uint8_t> buf(byte_count, 0x5Au);
  DWORD written = 0;
  ASSERT_NE(::WriteFile(handle, buf.data(), byte_count, &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, byte_count);
}

fstest::core::UniqueHandle OpenTrackedRawFile(const RawFcbMountHarness &env,
                                              const std::wstring &rel_path,
                                              ACCESS_MASK access,
                                              ULONG64 *fcb_id_out) {
  *fcb_id_out = 0;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_target_key = ControllableFs::NormalizeKey(L"\\" + rel_path);
    env.st->last_target_fcb_id = 0;
    env.st->track_target_closes = false;
  }
  auto res =
      OpenNtObject(env.nt_prefix + rel_path, access, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  if (!res.ok()) {
    ADD_FAILURE() << "OpenNtObject(" << fstest::core::WideToUtf8(rel_path)
                  << ") failed: " << fstest::core::FormatNtStatus(res.status);
    return {};
  }
  std::lock_guard<std::mutex> lock(env.st->mu);
  *fcb_id_out = env.st->last_target_fcb_id;
  return std::move(*res.value);
}

fstest::core::UniqueHandle OpenTrackedRawRenameSrc(
    const RawFcbMountHarness &env, const std::wstring &rel_path, bool is_dir) {
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + rel_path);
    env.st->src_is_directory = is_dir;
    env.st->last_src_fcb_id = 0;
  }
  const ULONG opts = (is_dir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
                     FILE_SYNCHRONOUS_IO_NONALERT;
  auto res = OpenNtObject(env.nt_prefix + rel_path,
                          DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          kShareAll, opts);
  if (!res.ok()) {
    ADD_FAILURE() << "OpenNtObject(src " << fstest::core::WideToUtf8(rel_path)
                  << ") failed: " << fstest::core::FormatNtStatus(res.status);
    return {};
  }
  return std::move(*res.value);
}

struct GcRelatedRenameCase {
  std::wstring src_rel;
  bool src_is_dir = false;
  std::wstring tracked_rel;
  std::wstring rename_leaf;
  bool replace_if_exists = false;
  bool expect_evicted = true;
  bool check_size_reset = false;
  std::wstring notify_leaf;
};

void RunGcRelatedRenameAttempt(const RawFcbMountHarness &env,
                               const GcRelatedRenameCase &tc,
                               bool *observed_clean_window) {
  *observed_clean_window = false;
  const std::wstring_view dev = env.session.info().device_name;
  std::string error;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + tc.src_rel);
    env.st->src_is_directory = tc.src_is_dir;
    env.st->tracked_target_key =
        ControllableFs::NormalizeKey(L"\\" + tc.tracked_rel);
    env.st->last_src_fcb_id = 0;
    env.st->last_target_fcb_id = 0;
    env.st->active_target_ctx = env.st->next_target_ctx++;
    env.st->target_open_count = 0;
    env.st->target_creates_seen = 0;
    env.st->external_src_descendant_creates_seen = 0;
    env.st->track_target_closes = true;
    ::ResetEvent(env.st->target_closed.get());
  }

  const ULONG src_opts =
      (tc.src_is_dir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
      FILE_SYNCHRONOUS_IO_NONALERT;
  auto h_src = OpenNtObject(env.nt_prefix + tc.src_rel,
                            DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, src_opts);
  ASSERT_TRUE(h_src.ok()) << fstest::core::FormatNtStatus(h_src.status);

  VolumeMetricsSnapshot before_target{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(dev, &before_target, env.timeout_ms, &error))
      << error;

  const ACCESS_MASK target_access =
      (tc.check_size_reset ? FILE_WRITE_DATA : FILE_READ_ATTRIBUTES) |
      SYNCHRONIZE;
  auto h_target =
      OpenNtObject(env.nt_prefix + tc.tracked_rel, target_access, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h_target.ok()) << fstest::core::FormatNtStatus(h_target.status);
  if (tc.check_size_reset) {
    // Advance cached AdvancedFCBHeader.FileSize to 16 KiB (past the 4 KiB
    // initial value and the 8 KiB post-rename probe write).
    ASSERT_NO_FATAL_FAILURE(
        WriteRawPattern(h_target.value->get(), 4 * kBlockSize));
  }

  ULONG64 old_fcb_id = 0;
  int creates_before_close = 0;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    old_fcb_id = env.st->last_target_fcb_id;
    creates_before_close = env.st->target_creates_seen;
  }
  ASSERT_NE(old_fcb_id, 0u);

  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(&*h_target.value, "gc related target"));
  ASSERT_EQ(::WaitForSingleObject(env.st->target_closed.get(), env.timeout_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->track_target_closes = false;
  }
  WaitBoundedMs(25);

  VolumeMetricsSnapshot before_rename{};
  ASSERT_TRUE(
      QueryVolumeMetricsRaw(dev, &before_rename, env.timeout_ms, &error))
      << error;
  if (before_rename.fcb_deletions != before_target.fcb_deletions) {
    ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*h_src.value, "gc src"));
    return;
  }

  const auto rn = fstest::core::SetRenameInfo(
      h_src.value->get(), tc.rename_leaf, nullptr, tc.replace_if_exists);
  if (tc.src_is_dir && rn.status == STATUS_ACCESS_DENIED) {
    // Allow the pump to pull and count an already-admitted external scanner
    // create (PendingCreateCount > 0) before classifying the rejection.
    WaitBoundedMs(50);
  }

  VolumeMetricsSnapshot after_rename{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(dev, &after_rename, env.timeout_ms, &error))
      << error;

  bool target_create_raced = false;
  bool ext_desc_raced = false;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    target_create_raced = env.st->target_creates_seen != creates_before_close;
    ext_desc_raced = env.st->external_src_descendant_creates_seen > 0;
    env.st->last_target_fcb_id = 0;
  }
  const bool gc_cancel_raced =
      after_rename.fcb_gc_cancellations != before_target.fcb_gc_cancellations;
  if (tc.src_is_dir && rn.status == STATUS_ACCESS_DENIED &&
      (target_create_raced || ext_desc_raced || gc_cancel_raced)) {
    ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*h_src.value, "gc src"));
    return;
  }
  ASSERT_EQ(rn.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rn.status);

  fstest::core::UniqueHandle watch_dir;
  AsyncRequestGuard watch_guard;
  if (tc.check_size_reset) {
    ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(env.win32_prefix + tc.src_rel,
                                              FILE_NOTIFY_CHANGE_SIZE,
                                              &watch_dir, &watch_guard));
  }

  auto h_reopen =
      OpenNtObject(env.nt_prefix + tc.tracked_rel, target_access, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h_reopen.ok()) << fstest::core::FormatNtStatus(h_reopen.status);
  ULONG64 reopen_fcb_id = 0;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    reopen_fcb_id = env.st->last_target_fcb_id;
  }
  ASSERT_NE(reopen_fcb_id, 0u);

  VolumeMetricsSnapshot after_reopen{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(dev, &after_reopen, env.timeout_ms, &error))
      << error;

  if (tc.check_size_reset) {
    // An 8 KiB write emits FILE_NOTIFY_CHANGE_SIZE on a fresh FCB (initial
    // cached FileSize 4 KiB) but would be suppressed on a stale 16 KiB FCB.
    ASSERT_NO_FATAL_FAILURE(
        WriteRawPattern(h_reopen.value->get(), 2 * kBlockSize));
    ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
        watch_dir.get(), &watch_guard, env.timeout_ms, tc.notify_leaf,
        "fresh descendant FCB size notify"));
    watch_dir.reset();
  }

  ASSERT_NO_FATAL_FAILURE(
      CloseHandleExpectSuccess(&*h_reopen.value, "gc related reopen"));
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&*h_src.value, "gc src"));

  if (after_reopen.normal_gc_passes != before_rename.normal_gc_passes ||
      after_reopen.forced_gc_passes != before_rename.forced_gc_passes ||
      target_create_raced) {
    return;
  }
  if (tc.expect_evicted) {
    if (after_rename.fcb_deletions == before_rename.fcb_deletions &&
        after_rename.fcb_gc_cancellations !=
            before_target.fcb_gc_cancellations) {
      return;
    }
    EXPECT_GE(after_rename.fcb_deletions, before_rename.fcb_deletions + 1u);
    EXPECT_GT(reopen_fcb_id, old_fcb_id);
  } else {
    EXPECT_EQ(after_rename.fcb_deletions, before_rename.fcb_deletions);
    EXPECT_EQ(reopen_fcb_id, old_fcb_id);
  }
  *observed_clean_window = true;
}

template <typename MakeCaseFn>
void ExpectGcRelatedRenameWindow(const RawFcbMountHarness &env,
                                 const char *label, MakeCaseFn make_case) {
  bool observed = false;
  for (int attempt = 0; attempt < 4 && !observed; ++attempt) {
    SCOPED_TRACE(std::string(label) + " attempt=" + std::to_string(attempt));
    const GcRelatedRenameCase tc = make_case(std::to_wstring(attempt));
    ASSERT_NO_FATAL_FAILURE(RunGcRelatedRenameAttempt(env, tc, &observed));
  }
  EXPECT_TRUE(observed) << "Did not observe clean GC window for " << label;
}

// Verifies renaming a directory with FcbGarbageCollectionIntervalMs = 5000
// synchronously evicts closed GC-queued descendant FCBs (same-case and
// mixed-case nested, giving recreated files a fresh FcbId and cached FileSize)
// while leaving lexical-sibling descendants and case-only renames on a
// case-insensitive mount intact.
TEST(PagingAndFcbLockSuite, RenameDirectoryEvictsGcQueuedDescendants) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/5000,
                                    L"gc_desc_probe.bin", timeout_ms));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "direct_child_with_size_reset", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"gc_dir_" + tag;
        tc.src_is_dir = true;
        tc.tracked_rel = tc.src_rel + L"\\child.txt";
        tc.rename_leaf = L"gc_dir_moved_" + tag;
        tc.expect_evicted = true;
        tc.check_size_reset = true;
        tc.notify_leaf = L"child.txt";
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "mixed_case_nested_child", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"gc_mdir_" + tag;
        tc.src_is_dir = true;
        tc.tracked_rel = L"GC_MDIR_" + tag + L"\\sub\\deep.txt";
        tc.rename_leaf = L"gc_mdir_moved_" + tag;
        tc.expect_evicted = true;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "lexical_sibling_preserved", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"gc_sib_" + tag;
        tc.src_is_dir = true;
        tc.tracked_rel = L"gc_sib_" + tag + L"2\\keep.txt";
        tc.rename_leaf = L"gc_sib_moved_" + tag;
        tc.expect_evicted = false;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "case_only_rename_preserved", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"gc_cdir_" + tag;
        tc.src_is_dir = true;
        tc.tracked_rel = tc.src_rel + L"\\keep.txt";
        tc.rename_leaf = L"GC_CDIR_" + tag;
        tc.expect_evicted = false;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void VerifyLiveAdsMultiBatchDetach(const RawFcbMountHarness &env) {
  // Exceed DOKAN_RENAME_DETACH_BATCH_SIZE (16) to exercise the outer
  // re-enumeration loop in DokanEvictStaleRenameDescendantFcbsLocked.
  constexpr size_t kStreamCount = 20;
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  auto h_base = OpenTrackedRawRenameSrc(env, L"live_ads.txt", /*is_dir=*/false);
  ASSERT_TRUE(h_base.valid());

  std::vector<fstest::core::UniqueHandle> old_handles(kStreamCount);
  std::vector<ULONG64> old_ids(kStreamCount, 0);
  for (size_t i = 0; i < kStreamCount; ++i) {
    const std::wstring rel = L"live_ads.txt:s" + std::to_wstring(i);
    old_handles[i] = OpenTrackedRawFile(env, rel, kAttrAccess, &old_ids[i]);
    ASSERT_TRUE(old_handles[i].valid());
    ASSERT_NE(old_ids[i], 0u);
  }

  const auto rn = fstest::core::SetRenameInfo(h_base.get(), L"live_moved.txt",
                                              nullptr, false);
  ASSERT_EQ(rn.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rn.status);

  std::vector<fstest::core::UniqueHandle> new_handles(kStreamCount);
  std::vector<ULONG64> new_ids(kStreamCount, 0);
  for (size_t i = 0; i < kStreamCount; ++i) {
    const std::wstring rel = L"live_ads.txt:s" + std::to_wstring(i);
    new_handles[i] = OpenTrackedRawFile(env, rel, kAttrAccess, &new_ids[i]);
    ASSERT_TRUE(new_handles[i].valid());
    EXPECT_GT(new_ids[i], old_ids[i]) << "stream index=" << i;
  }

  // Closing detached old handles must free them with RemoveFromTable=FALSE and
  // leave the newly inserted FCBs intact in Vcb->FcbTable.
  for (size_t i = 0; i < kStreamCount; ++i) {
    ASSERT_NO_FATAL_FAILURE(
        CloseHandleExpectSuccess(&old_handles[i], "detached old ads"));
  }
  const size_t kCheckIndices[] = {0u, 15u, 16u, 19u};
  for (const size_t idx : kCheckIndices) {
    ULONG64 check_id = 0;
    const std::wstring rel = L"live_ads.txt:s" + std::to_wstring(idx);
    auto h_check = OpenTrackedRawFile(env, rel, kAttrAccess, &check_id);
    ASSERT_TRUE(h_check.valid());
    EXPECT_EQ(check_id, new_ids[idx]) << "stream index=" << idx;
    ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&h_check, "check ads"));
  }
  for (size_t i = 0; i < kStreamCount; ++i) {
    ASSERT_NO_FATAL_FAILURE(
        CloseHandleExpectSuccess(&new_handles[i], "new ads"));
  }
  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&h_base, "live ads base"));
}

void VerifyStreamRenameAndDisplacedSourceAds(const RawFcbMountHarness &env) {
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  // Default-stream rename ("\def.txt" -> ":moved") and reverse rename back onto
  // "::$DATA" must preserve live sibling stream "\def.txt:keep".
  {
    auto h_def = OpenTrackedRawRenameSrc(env, L"def.txt", /*is_dir=*/false);
    ASSERT_TRUE(h_def.valid());
    ULONG64 keep_id = 0;
    auto h_keep =
        OpenTrackedRawFile(env, L"def.txt:keep", kAttrAccess, &keep_id);
    ASSERT_TRUE(h_keep.valid());
    ASSERT_NE(keep_id, 0u);

    const auto rn_to_named =
        fstest::core::SetRenameInfo(h_def.get(), L":moved", nullptr, false);
    ASSERT_EQ(rn_to_named.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(rn_to_named.status);
    ULONG64 after_named_id = 0;
    auto h_after_named =
        OpenTrackedRawFile(env, L"def.txt:keep", kAttrAccess, &after_named_id);
    ASSERT_TRUE(h_after_named.valid());
    EXPECT_EQ(after_named_id, keep_id);

    const auto rn_to_default =
        fstest::core::SetRenameInfo(h_def.get(), L"::$DATA", nullptr, true);
    ASSERT_EQ(rn_to_default.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(rn_to_default.status);
    ULONG64 after_default_id = 0;
    auto h_after_default = OpenTrackedRawFile(env, L"def.txt:keep", kAttrAccess,
                                              &after_default_id);
    ASSERT_TRUE(h_after_default.valid());
    EXPECT_EQ(after_default_id, keep_id);
  }

  // Renaming an already-displaced FCB (ReplacedByRename == TRUE) must not
  // detach the replacement file's live alternate stream.
  {
    auto h_a = OpenTrackedRawRenameSrc(env, L"disp_a.txt", /*is_dir=*/false);
    auto h_b = OpenTrackedRawRenameSrc(env, L"disp_b.txt", /*is_dir=*/false);
    ASSERT_TRUE(h_a.valid() && h_b.valid());
    const auto displace =
        fstest::core::SetRenameInfo(h_b.get(), L"disp_a.txt", nullptr, true);
    ASSERT_EQ(displace.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(displace.status);

    ULONG64 repl_ads_id = 0;
    auto h_ads =
        OpenTrackedRawFile(env, L"disp_a.txt:keep", kAttrAccess, &repl_ads_id);
    ASSERT_TRUE(h_ads.valid());
    ASSERT_NE(repl_ads_id, 0u);

    const auto rn_displaced =
        fstest::core::SetRenameInfo(h_a.get(), L"disp_c.txt", nullptr, false);
    ASSERT_EQ(rn_displaced.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(rn_displaced.status);

    ULONG64 check_id = 0;
    auto h_check =
        OpenTrackedRawFile(env, L"disp_a.txt:keep", kAttrAccess, &check_id);
    ASSERT_TRUE(h_check.valid());
    EXPECT_EQ(check_id, repl_ads_id);
  }

  // An open ADS on a directory itself does not block renaming the directory and
  // is detached from the old directory key on rename completion.
  {
    auto h_dir = OpenTrackedRawRenameSrc(env, L"dir_ads", /*is_dir=*/true);
    ASSERT_TRUE(h_dir.valid());
    ULONG64 old_id = 0;
    auto h_ads = OpenTrackedRawFile(env, L"dir_ads:meta", kAttrAccess, &old_id);
    ASSERT_TRUE(h_ads.valid());
    ASSERT_NE(old_id, 0u);
    const auto rn = fstest::core::SetRenameInfo(h_dir.get(), L"dir_ads_moved",
                                                nullptr, false);
    ASSERT_EQ(rn.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(rn.status);
    ULONG64 new_id = 0;
    auto h_new = OpenTrackedRawFile(env, L"dir_ads:meta", kAttrAccess, &new_id);
    ASSERT_TRUE(h_new.valid());
    EXPECT_GT(new_id, old_id);
  }
}

// Verifies renaming a base file (or directory) evicts closed GC-queued
// alternate-stream FCBs on both source and replaced destination paths, detaches
// live sibling ADS FCBs across multiple fixed stack batches without corrupting
// Vcb->FcbTable on close, and preserves lexical siblings, same-file stream
// renames, and streams owned by a replacement of a displaced source FCB.
TEST(PagingAndFcbLockSuite, RenameBaseFileEvictsGcQueuedAndLiveAdsFcbs) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(DOKAN_EVENT_ALTERNATIVE_STREAM_ON,
                                    /*gc_interval_ms=*/5000,
                                    L"gc_ads_probe.bin", timeout_ms));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "source_gc_ads", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"ads_a_" + tag + L".txt";
        tc.tracked_rel = tc.src_rel + L":ads";
        tc.rename_leaf = L"ads_b_" + tag + L".txt";
        tc.expect_evicted = true;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "source_gc_ads_mixed_case", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"ads_ma_" + tag + L".txt";
        tc.tracked_rel = L"ADS_MA_" + tag + L".TXT:ads";
        tc.rename_leaf = L"ads_mb_" + tag + L".txt";
        tc.expect_evicted = true;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "replaced_dest_gc_ads", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"ads_rsrc_" + tag + L".txt";
        tc.rename_leaf = L"ads_rdst_" + tag + L".txt";
        tc.tracked_rel = tc.rename_leaf + L":ads";
        tc.replace_if_exists = true;
        tc.expect_evicted = true;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "lexical_sibling_ads_preserved", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"ads_sib_" + tag + L".txt";
        tc.tracked_rel = L"ads_sib_" + tag + L".txt2:ads";
        tc.rename_leaf = L"ads_sib_moved_" + tag + L".txt";
        tc.expect_evicted = false;
        return tc;
      }));

  // 'A' (0x41) sorts above ':' (0x3A) while '2' (0x32) sorts below it,
  // exercising both sides of the AVL prefix-seek boundary.
  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "lexical_sibling_ads_above_colon_preserved",
      [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = L"ads_siba_" + tag + L".txt";
        tc.tracked_rel = L"ads_siba_" + tag + L".txta:ads";
        tc.rename_leaf = L"ads_siba_moved_" + tag + L".txt";
        tc.expect_evicted = false;
        return tc;
      }));

  // Exceeds DOKAN_RENAME_SEEK_STACK_CHARS (128 WCHARs) to exercise the heap
  // seek-prefix allocation path under Driver Verifier Pool Tracking.
  ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
      env, "long_path_source_gc_ads", [](const std::wstring &tag) {
        GcRelatedRenameCase tc;
        tc.src_rel = std::wstring(140, L'l') + L"_" + tag + L".txt";
        tc.tracked_rel = tc.src_rel + L":ads";
        tc.rename_leaf = L"ads_long_moved_" + tag + L".txt";
        tc.expect_evicted = true;
        return tc;
      }));

  ASSERT_NO_FATAL_FAILURE(VerifyLiveAdsMultiBatchDetach(env));
  ASSERT_NO_FATAL_FAILURE(VerifyStreamRenameAndDisplacedSourceAds(env));
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void VerifyPendingCreateBlocksDirectoryRename(const RawFcbMountHarness &env,
                                              HANDLE reply_disk,
                                              const std::wstring &dir_name,
                                              bool overlap_existing_handle) {
  const std::wstring child_rel = dir_name + L"\\child.txt";
  const std::wstring moved_leaf = dir_name + L"_moved";
  auto h_dir = OpenTrackedRawRenameSrc(env, dir_name, /*is_dir=*/true);
  ASSERT_TRUE(h_dir.valid());
  fstest::core::UniqueHandle h_existing;
  if (overlap_existing_handle) {
    ULONG64 existing_id = 0;
    h_existing = OpenTrackedRawFile(
        env, child_rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &existing_id);
    ASSERT_TRUE(h_existing.valid());
    ASSERT_NE(existing_id, 0u);
  }
  int renames_before = 0;
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_target_key =
        ControllableFs::NormalizeKey(L"\\" + child_rel);
    env.st->track_target_closes = false;
    ::ResetEvent(env.st->create_held.get());
    env.st->hold_target_create = true;
    renames_before = env.st->rename_events_seen;
  }

  auto create_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto create_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(create_done->valid());
  const std::wstring child_nt = env.nt_prefix + child_rel;

  ScopedWorker create_worker(env.timeout_ms);
  HeldRepliesGuard guard(env.st, reply_disk, env.timeout_ms);
  ASSERT_TRUE(create_worker.Start([child_nt, create_status, create_done] {
    auto res =
        OpenNtObject(child_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    create_status->store(res.status, std::memory_order_release);
    if (res.ok()) {
      res.value->reset();
    }
    ::SetEvent(create_done->get());
  }));

  HANDLE waits[2] = {env.st->create_held.get(), create_done->get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, waits, FALSE, env.timeout_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard.create_ev = std::move(env.st->held_create_ev);
    env.st->held_create_ev = HeldRawEvent{};
  }
  ASSERT_TRUE(guard.create_ev.valid);
  guard.create_pending = true;

  if (overlap_existing_handle) {
    // Transition (PendingCreateCount, UncleanCount) from (1, 1) to (1, 0):
    // DokanExecuteCleanup must keep HasOpenOrPendingCreate TRUE while the
    // overlapping admitted create remains pending.
    ASSERT_NO_FATAL_FAILURE(
        CloseHandleExpectSuccess(&h_existing, "overlapping existing child"));
  }

  // PendingCreateCount == 1 (UncleanCount == 0) must reject the rename in the
  // kernel before dispatching to user mode.
  const auto blocked =
      fstest::core::SetRenameInfo(h_dir.get(), moved_leaf, nullptr, false);
  EXPECT_EQ(blocked.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(blocked.status);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->rename_events_seen, renames_before);
  }

  const FsctlOutcome rel =
      SendHeldCreateReply(reply_disk, guard.create_ev,
                          STATUS_OBJECT_NAME_NOT_FOUND, env.timeout_ms);
  if (rel.succeeded_strict()) {
    guard.create_pending = false;
  }
  ASSERT_TRUE(rel.succeeded_strict())
      << fstest::core::FormatNtStatus(rel.status);
  ASSERT_TRUE(create_worker.Join(env.timeout_ms));
  EXPECT_EQ(create_status->load(std::memory_order_acquire),
            STATUS_OBJECT_NAME_NOT_FOUND)
      << fstest::core::FormatNtStatus(
             create_status->load(std::memory_order_acquire));

  const auto ok =
      fstest::core::SetRenameInfo(h_dir.get(), moved_leaf, nullptr, false);
  EXPECT_EQ(ok.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(ok.status);
}

void VerifyRacedOpenDescendantDetached(const RawFcbMountHarness &env,
                                       HANDLE reply_disk) {
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  auto h_dir = std::make_shared<fstest::core::UniqueHandle>(
      OpenTrackedRawRenameSrc(env, L"rdir", /*is_dir=*/true));
  ASSERT_TRUE(h_dir->valid());
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->rename_held.get());
    env.st->hold_rename = true;
  }

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(rename_done->valid());

  ScopedWorker rename_worker(env.timeout_ms);
  HeldRepliesGuard guard(env.st, reply_disk, env.timeout_ms);
  ASSERT_TRUE(rename_worker.Start([h_dir, rename_status, rename_done] {
    const auto res = fstest::core::SetRenameInfo(h_dir->get(), L"rdir_moved",
                                                 nullptr, false);
    rename_status->store(res.status, std::memory_order_release);
    ::SetEvent(rename_done->get());
  }));

  HANDLE waits[2] = {env.st->rename_held.get(), rename_done->get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, waits, FALSE, env.timeout_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard.rename_ev = std::move(env.st->held_rename_ev);
    env.st->held_rename_ev = HeldRawEvent{};
  }
  ASSERT_TRUE(guard.rename_ev.valid);
  guard.rename_pending = true;

  // Open a descendant in the TOCTOU window after dispatch-time
  // DokanHasOpenDescendantFcb passed and before rename completion runs.
  ULONG64 raced_id = 0;
  auto h_raced =
      OpenTrackedRawFile(env, L"rdir\\raced.txt", kAttrAccess, &raced_id);
  ASSERT_TRUE(h_raced.valid());
  ASSERT_NE(raced_id, 0u);

  const FsctlOutcome ack =
      SendHeldRenameReply(reply_disk, guard.rename_ev, env.timeout_ms);
  if (ack.succeeded_strict()) {
    guard.rename_pending = false;
  }
  ASSERT_TRUE(ack.succeeded_strict())
      << fstest::core::FormatNtStatus(ack.status);
  ASSERT_TRUE(rename_worker.Join(env.timeout_ms));
  ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));

  ULONG64 fresh_id = 0;
  auto h_fresh =
      OpenTrackedRawFile(env, L"rdir\\raced.txt", kAttrAccess, &fresh_id);
  ASSERT_TRUE(h_fresh.valid());
  EXPECT_GT(fresh_id, raced_id);

  ASSERT_NO_FATAL_FAILURE(CloseHandleExpectSuccess(&h_raced, "raced child"));
  ULONG64 verify_id = 0;
  auto h_verify =
      OpenTrackedRawFile(env, L"rdir\\raced.txt", kAttrAccess, &verify_id);
  ASSERT_TRUE(h_verify.valid());
  EXPECT_EQ(verify_id, fresh_id);
}

// Verifies DokanHasOpenDescendantFcb rejects directory renames for admitted
// in-flight descendant creates (PendingCreateCount > 0) and mixed-case open
// descendants on case-insensitive mounts while allowing lexical siblings and
// honoring DOKAN_EVENT_CASE_SENSITIVE, and verifies completion-time detachment
// of a descendant that raced open while the rename was in flight.
TEST(PagingAndFcbLockSuite,
     RenameDirectoryRejectsPendingCreateAndDetachesRacedDescendant) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  constexpr ACCESS_MASK kAttrAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;

  {
    RawFcbMountHarness env;
    ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                      L"desc_policy_probe.bin", timeout_ms));
    auto reply_disk =
        OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
    ASSERT_TRUE(reply_disk.ok())
        << fstest::core::FormatNtStatus(reply_disk.status);

    ASSERT_NO_FATAL_FAILURE(VerifyPendingCreateBlocksDirectoryRename(
        env, reply_disk.value->get(), L"pdir",
        /*overlap_existing_handle=*/false));
    ASSERT_NO_FATAL_FAILURE(VerifyPendingCreateBlocksDirectoryRename(
        env, reply_disk.value->get(), L"pdir_ov",
        /*overlap_existing_handle=*/true));

    // Mixed-case open descendant blocks; lexical sibling does not.
    {
      ULONG64 unused_id = 0;
      auto h_mixed =
          OpenTrackedRawFile(env, L"MDIR\\open.txt", kAttrAccess, &unused_id);
      auto h_mdir = OpenTrackedRawRenameSrc(env, L"mdir", /*is_dir=*/true);
      ASSERT_TRUE(h_mixed.valid() && h_mdir.valid());
      const auto rn_mixed = fstest::core::SetRenameInfo(
          h_mdir.get(), L"mdir_moved", nullptr, false);
      EXPECT_EQ(rn_mixed.status, STATUS_ACCESS_DENIED)
          << fstest::core::FormatNtStatus(rn_mixed.status);
      const auto rn_mixed_ex = fstest::core::SetRenameInfoEx(
          h_mdir.get(), L"mdir_moved", nullptr, 0u);
      EXPECT_EQ(rn_mixed_ex.status, STATUS_ACCESS_DENIED)
          << fstest::core::FormatNtStatus(rn_mixed_ex.status);

      auto h_sib_child =
          OpenTrackedRawFile(env, L"sib2\\open.txt", kAttrAccess, &unused_id);
      auto h_sib = OpenTrackedRawRenameSrc(env, L"sib", /*is_dir=*/true);
      ASSERT_TRUE(h_sib_child.valid() && h_sib.valid());
      const auto rn_sib = fstest::core::SetRenameInfo(h_sib.get(), L"sib_moved",
                                                      nullptr, false);
      EXPECT_EQ(rn_sib.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(rn_sib.status);
    }

    ASSERT_NO_FATAL_FAILURE(
        VerifyRacedOpenDescendantDetached(env, reply_disk.value->get()));
    reply_disk.value->reset();
    ASSERT_NO_FATAL_FAILURE(env.Stop());
  }

  // Case-sensitive mount: differing-case descendant does not block, exact-case
  // descendant blocks, and case-only rename evicts GC-queued old-case children.
  {
    RawFcbMountHarness cs_env;
    ASSERT_NO_FATAL_FAILURE(cs_env.Start(DOKAN_EVENT_CASE_SENSITIVE,
                                         /*gc_interval_ms=*/5000,
                                         L"cs_desc_probe.bin", timeout_ms));
    {
      ULONG64 unused_id = 0;
      auto h_upper = OpenTrackedRawFile(cs_env, L"CSDIR\\open.txt", kAttrAccess,
                                        &unused_id);
      auto h_lower = OpenTrackedRawRenameSrc(cs_env, L"csdir", /*is_dir=*/true);
      ASSERT_TRUE(h_upper.valid() && h_lower.valid());
      const auto rn_ok = fstest::core::SetRenameInfo(
          h_lower.get(), L"csdir_moved", nullptr, false);
      EXPECT_EQ(rn_ok.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(rn_ok.status);

      auto h_same = OpenTrackedRawFile(cs_env, L"csdir2\\open.txt", kAttrAccess,
                                       &unused_id);
      auto h_dir2 = OpenTrackedRawRenameSrc(cs_env, L"csdir2", /*is_dir=*/true);
      ASSERT_TRUE(h_same.valid() && h_dir2.valid());
      const auto rn_denied = fstest::core::SetRenameInfo(
          h_dir2.get(), L"csdir2_moved", nullptr, false);
      EXPECT_EQ(rn_denied.status, STATUS_ACCESS_DENIED)
          << fstest::core::FormatNtStatus(rn_denied.status);
    }

    ASSERT_NO_FATAL_FAILURE(ExpectGcRelatedRenameWindow(
        cs_env, "case_sensitive_case_only_evicts", [](const std::wstring &tag) {
          GcRelatedRenameCase tc;
          tc.src_rel = L"cs_cdir_" + tag;
          tc.src_is_dir = true;
          tc.tracked_rel = tc.src_rel + L"\\child.txt";
          tc.rename_leaf = L"CS_CDIR_" + tag;
          tc.expect_evicted = true;
          return tc;
        }));
    ASSERT_NO_FATAL_FAILURE(cs_env.Stop());
  }
}

FsctlOutcome SendBatchedRenameAndStdInfoReply(HANDLE disk,
                                              const HeldRawEvent &rename_ev,
                                              const HeldRawEvent &std_info_ev,
                                              LONGLONG end_of_file,
                                              DWORD timeout_ms) {
  RawFcbReplyBuffer r1;
  const auto rename_bytes = static_cast<ULONG>(rename_ev.payload.size());
  EVENT_INFORMATION *rep1 =
      r1.Reset(rename_ev.serial, /*context=*/0u, rename_bytes);
  if (rename_bytes > 0u) {
    std::memcpy(r1.payload(), rename_ev.payload.data(), rename_bytes);
  }
  rep1->Status = STATUS_SUCCESS;

  RawFcbReplyBuffer r2;
  fstest::nt::FileStandardInfo info{};
  info.allocation_size.QuadPart = end_of_file;
  info.end_of_file.QuadPart = end_of_file;
  info.number_of_links = 1;
  EVENT_INFORMATION *rep2 = r2.Reset(std_info_ev.serial, /*context=*/0u,
                                     static_cast<ULONG>(sizeof(info)));
  std::memcpy(r2.payload(), &info, sizeof(info));
  rep2->Status = STATUS_SUCCESS;

  // Match DokanCoreValidateReplyFrame: 8-byte-align each non-final frame.
  const ULONG aligned1 = (r1.byte_size + 7u) & ~7u;
  const ULONG total_bytes = aligned1 + r2.byte_size;
  const size_t total_words =
      (static_cast<size_t>(total_bytes) + sizeof(uint64_t) - 1u) /
      sizeof(uint64_t);
  std::vector<uint64_t> batch(total_words, 0u);
  auto *dst = reinterpret_cast<uint8_t *>(batch.data());
  std::memcpy(dst, r1.data(), r1.byte_size);
  std::memcpy(dst + aligned1, r2.data(), r2.byte_size);
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, batch.data(),
                          total_bytes, nullptr, 0, timeout_ms);
}

void OpenLockedLiveAdsHandles(const RawFcbMountHarness &env,
                              const std::wstring &src_leaf,
                              const std::wstring &ads_rel,
                              DebugLockHandles *handles,
                              ULONG64 *old_ads_id_out,
                              ULONG64 *src_id_out = nullptr) {
  *old_ads_id_out = 0;
  if (src_id_out != nullptr) {
    *src_id_out = 0;
  }
  auto h_src = OpenTrackedRawRenameSrc(env, src_leaf, /*is_dir=*/false);
  ASSERT_TRUE(h_src.valid());
  if (src_id_out != nullptr) {
    std::lock_guard<std::mutex> lock(env.st->mu);
    *src_id_out = env.st->last_src_fcb_id;
    ASSERT_NE(*src_id_out, 0u);
  }
  handles->rename_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(h_src));

  // Temporarily track the ADS as tracked_src_key so SelectRawSrcCreateContext
  // assigns kRawFcbMapCtx to the FILE_READ_DATA handle for std_info holding.
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_target_key.clear();
    env.st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + ads_rel);
    env.st->src_is_directory = false;
    env.st->last_src_fcb_id = 0;
  }
  auto map_res = OpenNtObject(
      env.nt_prefix + ads_rel,
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(map_res.ok()) << fstest::core::FormatNtStatus(map_res.status);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    *old_ads_id_out = env.st->last_src_fcb_id;
  }
  ASSERT_NE(*old_ads_id_out, 0u);
  handles->map_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*map_res.value));

  auto q1_res = OpenNtObject(
      env.nt_prefix + ads_rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(q1_res.ok()) << fstest::core::FormatNtStatus(q1_res.status);
  handles->query1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*q1_res.value));

  // Restore tracked_src_key to the base file so later OpenTrackedRawFile calls
  // on ads_rel match tracked_target_key.
  std::lock_guard<std::mutex> lock(env.st->mu);
  env.st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + src_leaf);
}

void RunLockedLiveAdsRenameCase(const RawFcbMountHarness &env,
                                const std::wstring &src_leaf,
                                const std::wstring &dst_leaf,
                                bool batched_reply) {
  const DWORD wait_ms = env.timeout_ms;
  const std::wstring ads_rel = src_leaf + L":ads";
  auto rename_disk =
      OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  auto reply_disk =
      OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(rename_disk.ok() && reply_disk.ok());

  DebugLockHandles handles;
  handles.rename_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*rename_disk.value));
  handles.reply_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*reply_disk.value));
  ULONG64 old_ads_id = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenLockedLiveAdsHandles(env, src_leaf, ads_rel, &handles, &old_ads_id));

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_ack_status =
      std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_ack_timeout = std::make_shared<std::atomic<bool>>(false);
  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto rename_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto rename_ack_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(rename_done->valid() && rename_ack_done->valid() &&
              map_done->valid());

  ScopedWorker rename_worker(wait_ms);
  ScopedWorker map_worker(wait_ms);
  ScopedWorker query1_worker(wait_ms);
  ScopedWorker rename_complete_worker(wait_ms);
  HeldRepliesGuard guard(env.st, handles.reply_disk->get(), wait_ms);

  // 1. Dispatch and hold the non-replacing base-file rename first so its
  //    SerialNumber strictly precedes the ADS FileStandardInformation query.
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->rename_held.get());
    env.st->hold_rename = true;
  }
  ASSERT_TRUE(rename_worker.Start(
      [h = handles.rename_h, dst_leaf, rename_status, rename_done] {
        const auto res =
            fstest::core::SetRenameInfo(h->get(), dst_leaf, nullptr, false);
        rename_status->store(res.status, std::memory_order_release);
        ::SetEvent(rename_done->get());
      }));
  HANDLE rename_waits[2] = {env.st->rename_held.get(), rename_done->get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, rename_waits, FALSE, wait_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard.rename_ev = std::move(env.st->held_rename_ev);
    env.st->held_rename_ev = HeldRawEvent{};
  }
  ASSERT_TRUE(guard.rename_ev.valid);
  guard.rename_pending = true;

  // 2. Hold the live ADS FCB's MainResource RW inside NtCreateSection across
  //    its pending FileStandardInformation query.
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->std_info_held.get());
    env.st->map_std_info_eof = kBlockSize;
    env.st->hold_std_info = true;
  }
  ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_err, map_done] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle sec(
        ::CreateFileMappingW(h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!sec.valid()) {
      map_err->store(::GetLastError(), std::memory_order_release);
    }
    ::SetEvent(map_done->get());
  }));
  std::shared_ptr<QueryWaitResult> q1;
  ASSERT_TRUE(WaitForLockedStdInfoHold(env.st, handles, map_done->get(),
                                       wait_ms, &guard, &query1_worker, &q1))
      << "CreateFileMappingW did not hold ADS MainResource across "
         "FileStandardInformation; map_err="
      << fstest::core::FormatWin32Error(
             map_err->load(std::memory_order_acquire));

  ULONG64 new_ads_id = 0;
  if (!batched_reply) {
    // 3a. Complete the rename BEFORE releasing FileStandardInformation (same
    //     ordering as a single-pull-thread mount). If a regression ever blocks
    //     on ADS MainResource, the bounded wait fails and ~HeldRepliesGuard
    //     releases FileStandardInformation on reply_disk before joining.
    const HeldRawEvent rename_ev = guard.rename_ev;
    const bool started = rename_complete_worker.Start(
        [disk = handles.rename_disk, rename_ev, wait_ms, rename_ack_status,
         rename_ack_timeout, rename_ack_done] {
          const FsctlOutcome ack =
              SendHeldRenameReply(disk->get(), rename_ev, wait_ms);
          rename_ack_timeout->store(ack.timed_out, std::memory_order_release);
          rename_ack_status->store(ack.status, std::memory_order_release);
          ::SetEvent(rename_ack_done->get());
        });
    if (started) {
      guard.rename_pending = false;
    }
    ASSERT_TRUE(started);
    const DWORD probe_ms = (std::min)(wait_ms, DWORD{5000});
    ASSERT_EQ(::WaitForSingleObject(rename_ack_done->get(), probe_ms),
              WAIT_OBJECT_0)
        << "Base-file rename completion blocked on locked live ADS FCB";
    EXPECT_FALSE(rename_ack_timeout->load(std::memory_order_acquire));
    EXPECT_EQ(rename_ack_status->load(std::memory_order_acquire),
              STATUS_SUCCESS);
    ASSERT_EQ(::WaitForSingleObject(rename_done->get(), wait_ms),
              WAIT_OBJECT_0);
    EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0), WAIT_TIMEOUT);

    // The ADS FCB is already detached while its MainResource remains held.
    auto h_new = OpenTrackedRawFile(
        env, ads_rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &new_ads_id);
    ASSERT_TRUE(h_new.valid());
    EXPECT_GT(new_ads_id, old_ads_id);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->map_std_info_eof = 0;
    }
    const FsctlOutcome rel =
        SendHeldStdInfoReply(handles.reply_disk->get(), guard.std_info_ev,
                             /*end_of_file=*/0, wait_ms);
    if (rel.succeeded_strict()) {
      guard.std_info_pending = false;
    }
    ASSERT_TRUE(rel.succeeded_strict())
        << fstest::core::FormatNtStatus(rel.status);
    ASSERT_TRUE(rename_complete_worker.Join(wait_ms));
  } else {
    // 3b. Deliver [rename, FileStandardInformation] in one serial-ordered IPC
    //     reply batch; both are detached from PendingIrp before either runs.
    ASSERT_LT(guard.rename_ev.serial, guard.std_info_ev.serial);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->map_std_info_eof = 0;
    }
    const FsctlOutcome ack = SendBatchedRenameAndStdInfoReply(
        handles.reply_disk->get(), guard.rename_ev, guard.std_info_ev,
        /*end_of_file=*/0, wait_ms);
    if (ack.succeeded_strict()) {
      guard.rename_pending = false;
      guard.std_info_pending = false;
    }
    ASSERT_TRUE(ack.succeeded_strict())
        << fstest::core::FormatNtStatus(ack.status);
  }

  ASSERT_TRUE(map_worker.Join(wait_ms));
  ASSERT_TRUE(rename_worker.Join(wait_ms));
  ASSERT_TRUE(query1_worker.Join(wait_ms));
  EXPECT_EQ(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_FILE_INVALID));
  EXPECT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  EXPECT_EQ(q1->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             q1->status.load(std::memory_order_acquire));

  if (batched_reply) {
    auto h_new = OpenTrackedRawFile(
        env, ads_rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &new_ads_id);
    ASSERT_TRUE(h_new.valid());
    EXPECT_GT(new_ads_id, old_ads_id);
  }
}

// Verifies completing a base-file rename detaches a live sibling ADS FCB
// without blocking on the ADS FCB's MainResource while NtCreateSection holds it
// across a pending FileStandardInformation query, both for separate replies
// (single-pull-thread progress) and inside a single serial-ordered IPC batch.
TEST(PagingAndFcbLockSuite, RenameBaseFileDoesNotBlockOnLockedLiveAds) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(
      DOKAN_EVENT_ALTERNATIVE_STREAM_ON | DOKAN_EVENT_ALLOW_IPC_BATCHING,
      /*gc_interval_ms=*/0, L"lock_ads_probe.bin", timeout_ms));

  // Run the separate-reply check first so any regression fails safely under
  // HeldRepliesGuard before attempting the single-batch completion.
  ASSERT_NO_FATAL_FAILURE(RunLockedLiveAdsRenameCase(
      env, L"lock_a.txt", L"lock_b.txt", /*batched_reply=*/false));
  ASSERT_NO_FATAL_FAILURE(RunLockedLiveAdsRenameCase(
      env, L"batch_a.txt", L"batch_b.txt", /*batched_reply=*/true));
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void RunLockedLivePosixTargetRenameCase(const RawFcbMountHarness &env,
                                        const std::wstring &src_leaf,
                                        const std::wstring &dst_leaf,
                                        bool batched_reply,
                                        bool lock_source = false) {
  constexpr ULONG kPosixReplace = fstest::nt::kFileRenameReplaceIfExists |
                                  fstest::nt::kFileRenamePosixSemantics;
  const DWORD wait_ms = env.timeout_ms;
  auto rename_disk =
      OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  auto reply_disk =
      OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(rename_disk.ok() && reply_disk.ok());

  DebugLockHandles handles;
  handles.rename_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*rename_disk.value));
  handles.reply_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*reply_disk.value));
  const std::wstring &lock_leaf = lock_source ? src_leaf : dst_leaf;
  const bool same_key = ControllableFs::NormalizeKey(L"\\" + src_leaf) ==
                        ControllableFs::NormalizeKey(L"\\" + dst_leaf);
  ULONG64 locked_id = 0;
  ULONG64 src_id = 0;
  ASSERT_NO_FATAL_FAILURE(OpenLockedLiveAdsHandles(
      env, src_leaf, lock_leaf, &handles, &locked_id, &src_id));
  if (lock_source || same_key) {
    ASSERT_EQ(src_id, locked_id);
  } else {
    ASSERT_NE(src_id, locked_id);
  }

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_ack_status =
      std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_ack_timeout = std::make_shared<std::atomic<bool>>(false);
  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto rename_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto rename_ack_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(rename_done->valid() && rename_ack_done->valid() &&
              map_done->valid());

  ScopedWorker rename_worker(wait_ms);
  ScopedWorker map_worker(wait_ms);
  ScopedWorker query1_worker(wait_ms);
  ScopedWorker rename_complete_worker(wait_ms);
  HeldRepliesGuard guard(env.st, handles.reply_disk->get(), wait_ms);

  // 1. Dispatch and hold the POSIX replacing rename first so its SerialNumber
  //    strictly precedes the target's FileStandardInformation query.
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->rename_held.get());
    env.st->hold_rename = true;
  }
  ASSERT_TRUE(rename_worker.Start(
      [h = handles.rename_h, dst_leaf, rename_status, rename_done] {
        const auto res = fstest::core::SetRenameInfoEx(h->get(), dst_leaf,
                                                       nullptr, kPosixReplace);
        rename_status->store(res.status, std::memory_order_release);
        ::SetEvent(rename_done->get());
      }));
  HANDLE rename_waits[2] = {env.st->rename_held.get(), rename_done->get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, rename_waits, FALSE, wait_ms),
            WAIT_OBJECT_0);
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    guard.rename_ev = std::move(env.st->held_rename_ev);
    env.st->held_rename_ev = HeldRawEvent{};
  }
  ASSERT_TRUE(guard.rename_ev.valid);
  guard.rename_pending = true;

  // 2. Hold the live target FCB's MainResource RW inside NtCreateSection across
  //    its pending FileStandardInformation query.
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    ::ResetEvent(env.st->std_info_held.get());
    env.st->map_std_info_eof = kBlockSize;
    env.st->hold_std_info = true;
  }
  ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_err, map_done] {
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle sec(
        ::CreateFileMappingW(h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!sec.valid()) {
      map_err->store(::GetLastError(), std::memory_order_release);
    }
    ::SetEvent(map_done->get());
  }));
  std::shared_ptr<QueryWaitResult> q1;
  ASSERT_TRUE(WaitForLockedStdInfoHold(env.st, handles, map_done->get(),
                                       wait_ms, &guard, &query1_worker, &q1))
      << "CreateFileMappingW did not hold target MainResource across "
         "FileStandardInformation; map_err="
      << fstest::core::FormatWin32Error(
             map_err->load(std::memory_order_acquire));

  if (!batched_reply) {
    // 3a. Reply to the rename BEFORE releasing FileStandardInformation. The
    //     IPC reply must return without blocking by deferring completion onto
    //     CancelWorkItem; ~HeldRepliesGuard unblocks std_info on failure.
    const HeldRawEvent rename_ev = guard.rename_ev;
    const bool started = rename_complete_worker.Start(
        [disk = handles.rename_disk, rename_ev, wait_ms, rename_ack_status,
         rename_ack_timeout, rename_ack_done] {
          const FsctlOutcome ack =
              SendHeldRenameReply(disk->get(), rename_ev, wait_ms);
          rename_ack_timeout->store(ack.timed_out, std::memory_order_release);
          rename_ack_status->store(ack.status, std::memory_order_release);
          ::SetEvent(rename_ack_done->get());
        });
    if (started) {
      guard.rename_pending = false;
    }
    ASSERT_TRUE(started);
    const DWORD probe_ms = (std::min)(wait_ms, DWORD{5000});
    ASSERT_EQ(::WaitForSingleObject(rename_ack_done->get(), probe_ms),
              WAIT_OBJECT_0)
        << "POSIX rename reply blocked on locked live target FCB";
    EXPECT_FALSE(rename_ack_timeout->load(std::memory_order_acquire));
    EXPECT_EQ(rename_ack_status->load(std::memory_order_acquire),
              STATUS_SUCCESS);
    EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0), WAIT_TIMEOUT);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->map_std_info_eof = 0;
    }
    const FsctlOutcome rel =
        SendHeldStdInfoReply(handles.reply_disk->get(), guard.std_info_ev,
                             /*end_of_file=*/0, wait_ms);
    if (rel.succeeded_strict()) {
      guard.std_info_pending = false;
    }
    ASSERT_TRUE(rel.succeeded_strict())
        << fstest::core::FormatNtStatus(rel.status);
    ASSERT_TRUE(rename_complete_worker.Join(wait_ms));
  } else {
    // 3b. Deliver [rename, FileStandardInformation] in one serial-ordered IPC
    //     reply batch so both are detached before either completes.
    ASSERT_LT(guard.rename_ev.serial, guard.std_info_ev.serial);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->map_std_info_eof = 0;
    }
    const FsctlOutcome ack = SendBatchedRenameAndStdInfoReply(
        handles.reply_disk->get(), guard.rename_ev, guard.std_info_ev,
        /*end_of_file=*/0, wait_ms);
    if (ack.succeeded_strict()) {
      guard.rename_pending = false;
      guard.std_info_pending = false;
    }
    ASSERT_TRUE(ack.succeeded_strict())
        << fstest::core::FormatNtStatus(ack.status);
  }

  ASSERT_TRUE(map_worker.Join(wait_ms));
  ASSERT_TRUE(rename_worker.Join(wait_ms));
  ASSERT_TRUE(query1_worker.Join(wait_ms));
  EXPECT_EQ(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_FILE_INVALID));
  EXPECT_EQ(rename_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             rename_status->load(std::memory_order_acquire));
  EXPECT_EQ(q1->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             q1->status.load(std::memory_order_acquire));

  const auto old_std = fstest::core::QueryStandardInfo(handles.map_h->get());
  ASSERT_TRUE(old_std.ok()) << fstest::core::FormatNtStatus(old_std.status);
  const auto expected_dp = static_cast<BOOLEAN>(!lock_source && !same_key);
  EXPECT_EQ(old_std.value->delete_pending, expected_dp);

  if (same_key) {
    // Clear tracked_src_key so HandleRawFcbCreate records last_target_fcb_id
    // instead of matching the is_src branch first.
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_src_key.clear();
  }
  ULONG64 new_dst_id = 0;
  auto h_new = OpenTrackedRawFile(
      env, dst_leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &new_dst_id);
  ASSERT_TRUE(h_new.valid());
  EXPECT_EQ(new_dst_id, src_id);
  if (!lock_source && !same_key) {
    EXPECT_NE(new_dst_id, locked_id);
  }
  const auto new_std = fstest::core::QueryStandardInfo(h_new.get());
  ASSERT_TRUE(new_std.ok()) << fstest::core::FormatNtStatus(new_std.status);
  EXPECT_EQ(new_std.value->delete_pending, FALSE);
}

// Verifies completing a POSIX node-replacing rename defers off the IPC pull
// thread when NtCreateSection holds the live target FCB's MainResource RW
// across a pending FileStandardInformation query, both for separate replies and
// inside a single serial-ordered IPC batch.
TEST(PagingAndFcbLockSuite, PosixRenameDoesNotBlockOnLockedLiveTarget) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(
      DOKAN_EVENT_ALLOW_IPC_BATCHING | DOKAN_EVENT_POSIX_UNLINK_RENAME,
      /*gc_interval_ms=*/0, L"lock_posix_tgt_probe.bin", timeout_ms));

  ASSERT_NO_FATAL_FAILURE(RunLockedLivePosixTargetRenameCase(
      env, L"plock_a.txt", L"plock_b.txt", /*batched_reply=*/false));
  ASSERT_NO_FATAL_FAILURE(RunLockedLivePosixTargetRenameCase(
      env, L"pbatch_a.txt", L"pbatch_b.txt", /*batched_reply=*/true));
  // Same-key (case-only) and distinct-target POSIX replaces with the source
  // FCB's MainResource held across FileStandardInformation.
  ASSERT_NO_FATAL_FAILURE(RunLockedLivePosixTargetRenameCase(
      env, L"plock_same.txt", L"PLOCK_SAME.TXT", /*batched_reply=*/false,
      /*lock_source=*/true));
  ASSERT_NO_FATAL_FAILURE(RunLockedLivePosixTargetRenameCase(
      env, L"pbatch_same.txt", L"PBATCH_SAME.TXT", /*batched_reply=*/true,
      /*lock_source=*/true));
  ASSERT_NO_FATAL_FAILURE(RunLockedLivePosixTargetRenameCase(
      env, L"plock_sa.txt", L"plock_sb.txt", /*batched_reply=*/false,
      /*lock_source=*/true));
  ASSERT_NO_FATAL_FAILURE(RunLockedLivePosixTargetRenameCase(
      env, L"pbatch_sa.txt", L"pbatch_sb.txt", /*batched_reply=*/true,
      /*lock_source=*/true));
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

bool CancelRawRenameUntilDone(HANDLE file_handle, HANDLE worker_thread,
                              HANDLE done_event, DWORD wait_ms,
                              std::string *error_out) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  while (::GetTickCount64() < deadline) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelIoEx(file_handle, nullptr) == FALSE &&
        ::GetLastError() != ERROR_NOT_FOUND) {
      *error_out = "CancelIoEx failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelSynchronousIo(worker_thread) == FALSE &&
        ::GetLastError() != ERROR_NOT_FOUND) {
      *error_out = "CancelSynchronousIo failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    const DWORD rc = ::WaitForSingleObject(done_event, 10u);
    if (rc == WAIT_OBJECT_0) {
      return true;
    }
    if (rc != WAIT_TIMEOUT) {
      *error_out = "WaitForSingleObject failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
  }
  *error_out = "Timed out canceling held POSIX rename";
  return false;
}

void RunCanceledPosixGcTargetAttempt(const RawFcbMountHarness &env,
                                     HANDLE reply_disk, const std::wstring &tag,
                                     bool *observed_clean_window) {
  constexpr ULONG kPosixReplace = fstest::nt::kFileRenameReplaceIfExists |
                                  fstest::nt::kFileRenamePosixSemantics;
  *observed_clean_window = false;
  const DWORD wait_ms = env.timeout_ms;
  const std::wstring_view dev = env.session.info().device_name;
  const std::wstring src_leaf = L"pgc_src_" + tag + L".txt";
  const std::wstring dst_leaf = L"pgc_dst_" + tag + L".txt";
  const std::wstring ads_rel = dst_leaf + L":ads";
  std::string error;

  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + src_leaf);
    env.st->src_is_directory = false;
    env.st->last_src_fcb_id = 0;
  }
  auto src_res =
      OpenNtObject(env.nt_prefix + src_leaf, DELETE | FILE_READ_ATTRIBUTES,
                   kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(src_res.ok()) << fstest::core::FormatNtStatus(src_res.status);
  auto h_src =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*src_res.value));

  VolumeMetricsSnapshot before_target{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(dev, &before_target, wait_ms, &error))
      << error;
  ULONG64 old_dst_id = 0;
  ULONG64 old_ads_id = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenAndCloseTrackedRawTarget(env, dst_leaf, &old_dst_id));
  ASSERT_NO_FATAL_FAILURE(
      OpenAndCloseTrackedRawTarget(env, ads_rel, &old_ads_id));
  WaitBoundedMs(25);

  VolumeMetricsSnapshot before_rename{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(dev, &before_rename, wait_ms, &error))
      << error;
  if (before_rename.fcb_deletions != before_target.fcb_deletions ||
      before_rename.fcb_gc_cancellations !=
          before_target.fcb_gc_cancellations) {
    return;
  }

  auto rename_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto rename_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(rename_done->valid());
  {
    ScopedWorker rename_worker(wait_ms);
    HeldRepliesGuard guard(env.st, reply_disk, wait_ms);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->rename_held.get());
      env.st->hold_rename = true;
    }
    ASSERT_TRUE(
        rename_worker.Start([h_src, dst_leaf, rename_status, rename_done] {
          const auto res = fstest::core::SetRenameInfoEx(
              h_src->get(), dst_leaf, nullptr, kPosixReplace);
          rename_status->store(res.status, std::memory_order_release);
          ::SetEvent(rename_done->get());
        }));
    HANDLE waits[2] = {env.st->rename_held.get(), rename_done->get()};
    ASSERT_EQ(::WaitForMultipleObjects(2, waits, FALSE, wait_ms),
              WAIT_OBJECT_0);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.rename_ev = std::move(env.st->held_rename_ev);
      env.st->held_rename_ev = HeldRawEvent{};
    }
    ASSERT_TRUE(guard.rename_ev.valid);
    guard.rename_pending = true;

    ASSERT_TRUE(CancelRawRenameUntilDone(h_src->get(),
                                         rename_worker.native_handle(),
                                         rename_done->get(), wait_ms, &error))
        << error;
    ASSERT_TRUE(rename_worker.Join(wait_ms));
    ASSERT_EQ(rename_status->load(std::memory_order_acquire), STATUS_CANCELLED)
        << fstest::core::FormatNtStatus(
               rename_status->load(std::memory_order_acquire));

    const FsctlOutcome ack = SendHeldRenameReply(reply_disk, guard.rename_ev,
                                                 wait_ms, STATUS_SUCCESS);
    if (ack.succeeded_strict()) {
      guard.rename_pending = false;
    }
    ASSERT_TRUE(ack.succeeded_strict())
        << fstest::core::FormatNtStatus(ack.status);
  }

  VolumeMetricsSnapshot after_reply{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(dev, &after_reply, wait_ms, &error))
      << error;
  ULONG64 new_dst_id = 0;
  ULONG64 new_ads_id = 0;
  auto h_dst = OpenTrackedRawFile(
      env, dst_leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &new_dst_id);
  auto h_ads = OpenTrackedRawFile(
      env, ads_rel, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &new_ads_id);
  ASSERT_TRUE(h_dst.valid() && h_ads.valid());

  VolumeMetricsSnapshot after_reopen{};
  ASSERT_TRUE(QueryVolumeMetricsRaw(dev, &after_reopen, wait_ms, &error))
      << error;
  if (after_reopen.normal_gc_passes != before_rename.normal_gc_passes ||
      after_reopen.forced_gc_passes != before_rename.forced_gc_passes ||
      after_reply.fcb_deletions != before_rename.fcb_deletions) {
    return;
  }

  EXPECT_GT(new_dst_id, old_dst_id);
  EXPECT_GT(new_ads_id, old_ads_id);
  EXPECT_GE(after_reopen.fcb_deletions, before_rename.fcb_deletions + 2u);
  *observed_clean_window = true;
}

// Verifies a late STATUS_SUCCESS reply for a canceled POSIX node-replacing
// rename latches RenameOutcomeUnknown on GC-queued destination and
// alternate-stream FCBs so reopening replaces them instead of resurrecting
// stale cached FCBs via DokanCancelFcbGarbageCollection.
TEST(PagingAndFcbLockSuite,
     CanceledPosixRenameLateCommitReplacesGcQueuedTargetFcb) {
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(
      DOKAN_EVENT_ALTERNATIVE_STREAM_ON | DOKAN_EVENT_POSIX_UNLINK_RENAME,
      /*gc_interval_ms=*/5000, L"pgc_probe.bin", timeout_ms));
  auto reply_disk =
      OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(reply_disk.ok())
      << fstest::core::FormatNtStatus(reply_disk.status);

  bool observed = false;
  for (int attempt = 0; attempt < 5 && !observed; ++attempt) {
    ASSERT_NO_FATAL_FAILURE(RunCanceledPosixGcTargetAttempt(
        env, reply_disk.value->get(), std::to_wstring(attempt), &observed));
  }
  EXPECT_TRUE(observed) << "Did not observe a GC-pass-free window";
  reply_disk.value->reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void FillRwPatternBytes(void *dst, DWORD size, uint8_t seed) noexcept {
  auto *bytes = static_cast<uint8_t *>(dst);
  for (DWORD i = 0; i < size; ++i) {
    bytes[i] = static_cast<uint8_t>((i * 31u + seed) & 0xFFu);
  }
}

struct ReadOnlySourceWriteCase {
  const char *label;
  const wchar_t *leaf;
  DWORD size;
  DWORD flags;
  uint8_t seed;
};

void RunReadOnlySourceWriteCase(const ScopedMount &mount,
                                const ReadOnlySourceWriteCase &tc) {
  SCOPED_TRACE(tc.label);
  VirtualBuffer src(tc.size);
  VirtualBuffer dst(tc.size);
  ASSERT_NE(src.ptr, nullptr);
  ASSERT_NE(dst.ptr, nullptr);
  FillRwPatternBytes(src.ptr, tc.size, tc.seed);
  std::memset(dst.ptr, 0, tc.size);

  DWORD old_protect = 0;
  ASSERT_NE(::VirtualProtect(src.ptr, tc.size, PAGE_READONLY, &old_protect),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  const std::wstring path = mount.Path(tc.leaf);
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, CREATE_ALWAYS, tc.flags, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  DWORD written = 0;
  ASSERT_NE(::WriteFile(h.get(), src.ptr, tc.size, &written, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, tc.size);

  LARGE_INTEGER zero{};
  ASSERT_NE(::SetFilePointerEx(h.get(), zero, nullptr, FILE_BEGIN), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  DWORD read_bytes = 0;
  ASSERT_NE(::ReadFile(h.get(), dst.ptr, tc.size, &read_bytes, nullptr), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  ASSERT_EQ(read_bytes, tc.size);
  EXPECT_EQ(std::memcmp(dst.ptr, src.ptr, tc.size), 0);

  // Reading back into a PAGE_READONLY destination must fail cleanly because
  // DO_DIRECT_IO locks read buffers with IoWriteAccess.
  ASSERT_NE(::SetFilePointerEx(h.get(), zero, nullptr, FILE_BEGIN), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  DWORD ro_read = 0;
  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(::ReadFile(h.get(), src.ptr, tc.size, &ro_read, nullptr), FALSE);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_NOACCESS));
  EXPECT_EQ(ro_read, 0u);
}

// Verifies inline (<= EVENT_CONTEXT_MAX_SIZE) and staged
// (> EVENT_CONTEXT_MAX_SIZE) writes accept PAGE_READONLY source pages and
// round-trip cleanly across the exact inline/staged boundary. Because
// volDeviceObject sets DO_DIRECT_IO, user-mode WriteFile exercises the
// I/O-Manager-built IoReadAccess MDL path (DokanMapSingleMdl); MDL-less
// UserMode and chained-MDL IRPs require a kernel-mode caller or filter.
TEST(PagingAndFcbLockSuite, ReadWriteFromReadOnlySourceBuffer) {
  static_assert((sizeof(EVENT_CONTEXT) % 8u) == 0u);
  static_assert(EVENT_CONTEXT_MAX_SIZE > sizeof(EVENT_CONTEXT) + kBlockSize);
  static_assert(kFileSize > EVENT_CONTEXT_MAX_SIZE);
  constexpr DWORD kInlineMaxPayload =
      static_cast<DWORD>(EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT));
  constexpr DWORD kStagedMinPayload = kInlineMaxPayload + 1u;

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const ReadOnlySourceWriteCase cases[] = {
      {"inline_4k_unbuffered", L"ro_inline_4k.bin", kBlockSize,
       FILE_FLAG_NO_BUFFERING, 0x11u},
      {"inline_exact_max", L"ro_inline_max.bin", kInlineMaxPayload,
       FILE_ATTRIBUTE_NORMAL, 0x23u},
      {"staged_exact_min", L"ro_staged_min.bin", kStagedMinPayload,
       FILE_ATTRIBUTE_NORMAL, 0x37u},
      {"staged_64k_unbuffered", L"ro_staged_64k.bin", kFileSize,
       FILE_FLAG_NO_BUFFERING, 0x5Du},
  };
  for (const ReadOnlySourceWriteCase &tc : cases) {
    ASSERT_NO_FATAL_FAILURE(RunReadOnlySourceWriteCase(mount, tc));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void RunOplockParkedStagedWriteCancelAndResume(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &file_path,
    DWORD wait_ms, DWORD neg_ms, uint8_t expected_seed) {
  constexpr DWORD kOplockRw =
      OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;
  const DWORD self_pid = ::GetCurrentProcessId();

  fstest::core::UniqueHandle holder(::CreateFileW(
      file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(holder.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard rw_guard;
  ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRw, &rw_guard));

  // FILE_COMPLETE_IF_OPLOCKED starts the R|W -> R break without blocking the
  // open, so subsequent staged writes on peer park in DokanCheckOplock before
  // FSCTL_EVENT_WRITE runs.
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(file_path);
  auto peer_res = OpenNtObject(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
      kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING |
          fstest::nt::kFileCompleteIfOplocked);
  ASSERT_TRUE(peer_res.ok()) << fstest::core::FormatNtStatus(peer_res.status);
  fstest::core::UniqueHandle peer = std::move(*peer_res.value);

  DWORD break_err = ERROR_SUCCESS;
  DWORD break_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(holder.get(), rw_guard.req.get(), wait_ms,
                                  &break_err, &break_bytes));
  ASSERT_EQ(break_err, ERROR_SUCCESS)
      << fstest::core::FormatWin32Error(break_err);
  ASSERT_GE(break_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
  REQUEST_OPLOCK_OUTPUT_BUFFER break_out{};
  std::memcpy(&break_out, rw_guard.req->buf.ptr, sizeof(break_out));
  ASSERT_NE(break_out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);

  auto write_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kWrite, [write_calls, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path == L"\\STAGED_RW.BIN") {
          write_calls->fetch_add(1, std::memory_order_acq_rel);
        }
        return false;
      });

  // 1. Cancel a staged write while parked in the pre-stage DokanCheckOplock so
  // DokanRetryIrpAfterOplockBreak completes it without staging pool.
  {
    AsyncRequestGuard cancel_wr{peer.get(),
                                std::make_unique<AsyncRequest>(kFileSize, 0)};
    ASSERT_TRUE(cancel_wr.req->valid());
    FillRwPatternBytes(cancel_wr.req->buf.ptr, kFileSize, 0x5Au);
    DWORD immediate = 0;
    ASSERT_FALSE(::WriteFile(peer.get(), cancel_wr.req->buf.ptr, kFileSize,
                             &immediate, &cancel_wr.req->ov));
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    cancel_wr.req->pending = true;

    EXPECT_EQ(::WaitForSingleObject(cancel_wr.req->event.get(), neg_ms),
              WAIT_TIMEOUT);
    EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

    ASSERT_NE(::CancelIoEx(peer.get(), &cancel_wr.req->ov), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    DWORD wr_err = ERROR_SUCCESS;
    DWORD wr_bytes = kFileSize;
    ASSERT_TRUE(WaitOverlappedError(peer.get(), cancel_wr.req.get(), wait_ms,
                                    &wr_err, &wr_bytes));
    EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    EXPECT_EQ(wr_bytes, 0u);
    EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);
  }

  // 2. Park a second staged write on the same break, then close holder so
  // DokanRetryIrpAfterOplockBreak re-dispatches it via PendingRetryIrp and
  // transfers the staged payload intact.
  AsyncRequestGuard resume_wr{peer.get(),
                              std::make_unique<AsyncRequest>(kFileSize, 0)};
  ASSERT_TRUE(resume_wr.req->valid());
  FillRwPatternBytes(resume_wr.req->buf.ptr, kFileSize, expected_seed);
  DWORD immediate = 0;
  ASSERT_FALSE(::WriteFile(peer.get(), resume_wr.req->buf.ptr, kFileSize,
                           &immediate, &resume_wr.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  resume_wr.req->pending = true;

  EXPECT_EQ(::WaitForSingleObject(resume_wr.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(write_calls->load(std::memory_order_acquire), 0);

  holder.reset();
  DWORD wr_err = ERROR_SUCCESS;
  DWORD wr_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(peer.get(), resume_wr.req.get(), wait_ms,
                                  &wr_err, &wr_bytes));
  EXPECT_EQ(wr_err, ERROR_SUCCESS) << fstest::core::FormatWin32Error(wr_err);
  EXPECT_EQ(wr_bytes, kFileSize);
  EXPECT_EQ(write_calls->load(std::memory_order_acquire), 1);
}

void RunStagedWriteFailureAndGatedCancel(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &file_path,
    DWORD wait_ms) {
  const DWORD self_pid = ::GetCurrentProcessId();
  fstest::core::UniqueHandle h(::CreateFileW(
      file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  struct FailCase {
    NTSTATUS nt_status;
    DWORD expected_win32;
    uint8_t seed;
  };
  // DispatchWrite (dokan/write.c) completes FSCTL_EVENT_WRITE before calling
  // WriteFile, so these error hooks exercise post-FSCTL_EVENT_WRITE backend
  // failures (pre-FSCTL_EVENT_WRITE replies are covered by
  // IoctlSecurityAndBoundsSuite.StagedWriteCompletedWithoutEventWriteReturnsStatus).
  const FailCase fail_cases[] = {
      {STATUS_DISK_FULL, ERROR_DISK_FULL, 0x7Cu},
      {STATUS_INSUFFICIENT_RESOURCES, ERROR_NO_SYSTEM_RESOURCES, 0x83u},
  };
  for (const FailCase &fc : fail_cases) {
    SCOPED_TRACE(fc.expected_win32);
    auto hook_hits = std::make_shared<std::atomic<int>>(0);
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kWrite, [hook_hits, self_pid, nt_status = fc.nt_status](
                                  const OpContext &ctx, NTSTATUS *status_out) {
      if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
          ctx.normalized_path == L"\\STAGED_RW.BIN") {
        hook_hits->fetch_add(1, std::memory_order_acq_rel);
        *status_out = nt_status;
        return true;
      }
      return false;
    });

    AsyncRequestGuard wr{h.get(), std::make_unique<AsyncRequest>(kFileSize, 0)};
    ASSERT_TRUE(wr.req->valid());
    FillRwPatternBytes(wr.req->buf.ptr, kFileSize, fc.seed);
    DWORD wr_bytes = 0;
    const BOOL ok = ::WriteFile(h.get(), wr.req->buf.ptr, kFileSize, &wr_bytes,
                                &wr.req->ov);
    DWORD wr_err = ::GetLastError();
    if (ok == FALSE && wr_err == ERROR_IO_PENDING) {
      wr.req->pending = true;
      ASSERT_TRUE(WaitOverlappedError(h.get(), wr.req.get(), wait_ms, &wr_err,
                                      &wr_bytes));
    } else {
      ASSERT_EQ(ok, FALSE);
    }
    EXPECT_EQ(wr_err, fc.expected_win32)
        << fstest::core::FormatWin32Error(wr_err);
    EXPECT_EQ(wr_bytes, 0u);
    EXPECT_EQ(hook_hits->load(std::memory_order_acquire), 1);
  }

  // Cancel a staged write while parked inside the user-mode WriteFile callback
  // (after FSCTL_EVENT_WRITE has consumed the staged payload).
  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kWrite, [gate, self_pid](const OpContext &ctx,
                                             NTSTATUS *status_out) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.normalized_path == L"\\STAGED_RW.BIN") {
      gate->Enter();
      *status_out = STATUS_CANCELLED;
      return true;
    }
    return false;
  });

  AsyncRequestGuard wr{h.get(), std::make_unique<AsyncRequest>(kFileSize, 0)};
  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(wr.req->valid());
  FillRwPatternBytes(wr.req->buf.ptr, kFileSize, 0x9Du);
  DWORD immediate = 0;
  ASSERT_FALSE(::WriteFile(h.get(), wr.req->buf.ptr, kFileSize, &immediate,
                           &wr.req->ov));
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
  wr.req->pending = true;

  ASSERT_TRUE(gate->WaitForEntries(1, wait_ms));
  ASSERT_NE(::CancelIoEx(h.get(), &wr.req->ov), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  DWORD wr_err = ERROR_SUCCESS;
  DWORD wr_bytes = kFileSize;
  ASSERT_TRUE(
      WaitOverlappedError(h.get(), wr.req.get(), wait_ms, &wr_err, &wr_bytes));
  EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
  EXPECT_EQ(wr_bytes, 0u);

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(wait_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
}

// Exercises staged (> EVENT_CONTEXT_MAX_SIZE) MDL-backed writes across
// pre-stage oplock-parked cancel and retry (DokanRetryIrpAfterOplockBreak),
// plus DRIVER_CONTEXT_EVENT ownership across post-FSCTL_EVENT_WRITE backend
// error completions and gated callback cancel followed by unmount. Any leaked
// DOKA pool allocation surfaces via Driver Verifier Pool Tracking (0x8) on
// FSCTL_UNLOAD (UnloadSuite and post-suite dokanctl.exe /s).
TEST(PagingAndFcbLockSuite, LargeStagedWriteCancelAndFailureNoLeak) {
  static_assert(kFileSize > EVENT_CONTEXT_MAX_SIZE);
  constexpr uint8_t kCommittedSeed = 0x6Bu;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000});

  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\staged_rw.bin", std::vector<uint8_t>(kFileSize, 0x44u));

  MountConfig cfg;
  // Keep dcb->IrpTimeout above wait_ms (capped at
  // DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX) so heavy Driver Verifier stalls do not
  // expire the gated write before CancelIoEx runs.
  cfg.timeout_ms =
      (std::min)(ClampGateSafetyTimeoutMs(wait_ms), DWORD{300000u});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_path = mount.Path(L"staged_rw.bin");
  ASSERT_NO_FATAL_FAILURE(RunOplockParkedStagedWriteCancelAndResume(
      fs, file_path, wait_ms, neg_ms, kCommittedSeed));
  ASSERT_NO_FATAL_FAILURE(
      RunStagedWriteFailureAndGatedCancel(fs, file_path, wait_ms));

  std::vector<uint8_t> expected(kFileSize, 0u);
  FillRwPatternBytes(expected.data(), kFileSize, kCommittedSeed);
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\staged_rw.bin", &stored));
  EXPECT_EQ(stored, expected);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies that when an MDL-backed staged write retries on NotificationThread
// after an explicit R|W oplock break ACK, DokanFlushAndPurgeFcbRange flushes
// dirty mapped-section pages via inline PullIrpCsq without deadlocking on
// PendingRetryIrp (in both multi-threaded and single-threaded daemon modes).
TEST(PagingAndFcbLockSuite, StagedWriteOplockRetryFlushesDirtyMappedSection) {
  static_assert(kFileSize > EVENT_CONTEXT_MAX_SIZE);
  constexpr DWORD kOplockRw =
      OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE;
  constexpr uint8_t kSeedFill = 0x22u;
  constexpr uint8_t kDirtyFill = 0x55u;
  constexpr uint8_t kWriteSeed = 0x6Bu;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, DWORD{20000});
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\oplock_mmap_retry.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);

  for (bool single_thread : {false, true}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create();
    fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, kSeedFill));

    MountConfig cfg;
    cfg.single_thread = single_thread;
    cfg.timeout_ms =
        (std::min)(ClampGateSafetyTimeoutMs(wait_ms), DWORD{300000u});
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring file_path = mount.Path(L"oplock_mmap_retry.bin");
    fstest::core::UniqueHandle holder(::CreateFileW(
        file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
    ASSERT_TRUE(holder.valid())
        << fstest::core::FormatWin32Error(::GetLastError());

    // Request the R|W oplock before creating the writable section because
    // FSCTL_REQUEST_OPLOCK denies exclusive oplocks (ERROR_OPLOCK_NOT_GRANTED)
    // while a user-writable section exists, matching
    // SlowPagingIoUnderOplocksAndDirectoryWatcher.
    AsyncRequestGuard rw_guard;
    ASSERT_TRUE(StartPendingOplockRequest(holder.get(), kOplockRw, &rw_guard));

    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        holder.get(), nullptr, PAGE_READWRITE, 0u, kFileSize, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile view(::MapViewOfFile(
        sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0u, 0u, kFileSize));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(static_cast<const uint8_t *>(view.get())[0], kSeedFill);
    EXPECT_EQ(::WaitForSingleObject(rw_guard.req->event.get(), 0),
              WAIT_TIMEOUT);

    const std::wstring nt_path = fstest::core::VerbatimToNtPath(file_path);
    auto peer_res = OpenNtObject(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
        kShareAll,
        FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING |
            fstest::nt::kFileCompleteIfOplocked);
    ASSERT_TRUE(peer_res.ok()) << fstest::core::FormatNtStatus(peer_res.status);
    fstest::core::UniqueHandle peer = std::move(*peer_res.value);

    DWORD break_err = ERROR_SUCCESS;
    DWORD break_bytes = 0u;
    ASSERT_TRUE(WaitOverlappedError(holder.get(), rw_guard.req.get(), wait_ms,
                                    &break_err, &break_bytes));
    ASSERT_EQ(break_err, ERROR_SUCCESS)
        << fstest::core::FormatWin32Error(break_err);
    ASSERT_GE(break_bytes, sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER));
    REQUEST_OPLOCK_OUTPUT_BUFFER break_out{};
    std::memcpy(&break_out, rw_guard.req->buf.ptr, sizeof(break_out));
    ASSERT_NE(break_out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED, 0u);

    struct RetryFlushObserver {
      std::atomic<int> paging_writes_total{0};
      std::atomic<int> paging_writes_before_op{0};
      std::atomic<int> non_paging_ops{0};
    };
    auto obs = std::make_shared<RetryFlushObserver>();
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kWrite, [obs, norm_key, self_pid](const OpContext &ctx,
                                                        NTSTATUS *) {
      if (ctx.normalized_path != norm_key || ctx.file_info == nullptr) {
        return false;
      }
      if (ctx.file_info->PagingIo != FALSE) {
        obs->paging_writes_total.fetch_add(1, std::memory_order_acq_rel);
      } else if (ctx.file_info->ProcessId == self_pid) {
        obs->paging_writes_before_op.store(
            obs->paging_writes_total.load(std::memory_order_acquire),
            std::memory_order_release);
        obs->non_paging_ops.fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    });

    AsyncRequestGuard wr{peer.get(),
                         std::make_unique<AsyncRequest>(kFileSize, 0)};
    ASSERT_TRUE(wr.req->valid());
    FillRwPatternBytes(wr.req->buf.ptr, kFileSize, kWriteSeed);
    DWORD immediate = 0u;
    ASSERT_FALSE(::WriteFile(peer.get(), wr.req->buf.ptr, kFileSize, &immediate,
                             &wr.req->ov));
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
    wr.req->pending = true;

    EXPECT_EQ(::WaitForSingleObject(wr.req->event.get(), neg_ms), WAIT_TIMEOUT);
    EXPECT_EQ(obs->non_paging_ops.load(std::memory_order_acquire), 0);

    // Dirty page 0 and unmap immediately before ACKing (keeping holder open so
    // IRP_MJ_CLEANUP does not flush it first) so NotificationThread's retried
    // DokanDispatchWrite triggers the paging write.
    std::memset(view.get(), kDirtyFill, kBlockSize);
    view.reset();
    sec.reset();

    const FsctlOutcome ack = AckRawOplockToNone(holder.get(), wait_ms);
    ASSERT_TRUE(ack.ok()) << fstest::core::FormatNtStatus(ack.status);

    DWORD wr_err = ERROR_SUCCESS;
    DWORD wr_bytes = 0u;
    ASSERT_TRUE(WaitOverlappedError(peer.get(), wr.req.get(), wait_ms, &wr_err,
                                    &wr_bytes));
    EXPECT_EQ(wr_err, ERROR_SUCCESS) << fstest::core::FormatWin32Error(wr_err);
    EXPECT_EQ(wr_bytes, kFileSize);
    EXPECT_EQ(obs->non_paging_ops.load(std::memory_order_acquire), 1);
    EXPECT_GE(obs->paging_writes_before_op.load(std::memory_order_acquire), 1);

    std::vector<uint8_t> expected(kFileSize, 0u);
    FillRwPatternBytes(expected.data(), kFileSize, kWriteSeed);
    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
    EXPECT_EQ(stored, expected);

    peer.reset();
    holder.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

constexpr ULONG_PTR kIosbInfoPoison = ULONG_PTR{0xBEEFu};

// Optional IOSB poisoning for NtSyncTransferAt / NtAsyncTransferAt: on async
// handles where dokan3.sys returns STATUS_PENDING (and on sync handles for
// !NT_ERROR statuses such as NT_WARNING), IopCompleteRequest overwrites
// *UserIosb from Irp->IoStatus, so poisoning proves the driver actively wrote
// Information == 0 rather than leaving a zero-initialized stack IOSB untouched.
struct NtAsyncTransferOptions {
  bool poison_iosb = false;
  bool *was_pending_out = nullptr;
};

NTSTATUS NtIssueTransfer(HANDLE h, HANDLE event, LONGLONG byte_offset,
                         void *buf, ULONG len, bool is_write, bool poison_iosb,
                         fstest::nt::IoStatusBlock *iosb) {
  *iosb = {};
  if (poison_iosb) {
    iosb->status = STATUS_UNSUCCESSFUL;
    iosb->information = kIosbInfoPoison;
  }
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtReadFile == nullptr || ntdll.NtWriteFile == nullptr) {
    return STATUS_NOT_IMPLEMENTED;
  }
  LARGE_INTEGER offset{};
  offset.QuadPart = byte_offset;
  if (is_write) {
    return ntdll.NtWriteFile(h, event, nullptr, nullptr, iosb, buf, len,
                             &offset, nullptr);
  }
  return ntdll.NtReadFile(h, event, nullptr, nullptr, iosb, buf, len, &offset,
                          nullptr);
}

NTSTATUS NtSyncTransferAt(HANDLE h, LONGLONG byte_offset, void *buf, ULONG len,
                          bool is_write, ULONG_PTR *info_out = nullptr,
                          bool poison_iosb = false) {
  if (info_out != nullptr) {
    *info_out = poison_iosb ? kIosbInfoPoison : 0u;
  }
  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS st = NtIssueTransfer(h, nullptr, byte_offset, buf, len,
                                      is_write, poison_iosb, &iosb);
  if (st == STATUS_PENDING) {
    // Drain before returning so the kernel cannot complete into stack iosb.
    ::WaitForSingleObject(h, INFINITE);
    ADD_FAILURE() << (is_write ? "NtWriteFile" : "NtReadFile")
                  << " unexpectedly returned STATUS_PENDING on a synchronous "
                     "handle (final status "
                  << fstest::core::FormatNtStatus(iosb.status) << ")";
    return STATUS_PENDING;
  }
  if (info_out != nullptr) {
    *info_out = iosb.information;
  }
  return st;
}

NTSTATUS NtAsyncTransferAt(HANDLE h, LONGLONG byte_offset, void *buf, ULONG len,
                           bool is_write, DWORD timeout_ms,
                           ULONG_PTR *info_out = nullptr,
                           NtAsyncTransferOptions options = {}) {
  if (info_out != nullptr) {
    *info_out = options.poison_iosb ? kIosbInfoPoison : 0u;
  }
  if (options.was_pending_out != nullptr) {
    *options.was_pending_out = false;
  }
  fstest::core::UniqueHandle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!ev.valid()) {
    ADD_FAILURE() << "CreateEventW failed: "
                  << fstest::core::FormatWin32Error(::GetLastError());
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  fstest::nt::IoStatusBlock iosb{};
  NTSTATUS st = NtIssueTransfer(h, ev.get(), byte_offset, buf, len, is_write,
                                options.poison_iosb, &iosb);
  if (st == STATUS_PENDING) {
    if (options.was_pending_out != nullptr) {
      *options.was_pending_out = true;
    }
    const DWORD wait = ::WaitForSingleObject(ev.get(), timeout_ms);
    if (wait != static_cast<DWORD>(WAIT_OBJECT_0)) {
      ::CancelIoEx(h, nullptr);
      ::WaitForSingleObject(ev.get(), INFINITE);
      ADD_FAILURE() << "Async " << (is_write ? "NtWriteFile" : "NtReadFile")
                    << " timed out after " << timeout_ms << " ms";
      return STATUS_IO_TIMEOUT;
    }
    st = iosb.status;
  }
  if (info_out != nullptr) {
    *info_out = iosb.information;
  }
  return st;
}

bool RangeOverlapsPage1(int64_t offset, uint32_t length) noexcept {
  constexpr int64_t kPage1Start = static_cast<int64_t>(kBlockSize);
  constexpr int64_t kPage1End = static_cast<int64_t>(kBlockSize) * 2;
  if (offset < 0 || length == 0u || offset >= kPage1End) {
    return false;
  }
  return static_cast<uint64_t>(offset) + static_cast<uint64_t>(length) >
         static_cast<uint64_t>(kPage1Start);
}

void AssertCurrentFilePosition(HANDLE h, LONGLONG expected) {
  const auto res =
      fstest::core::QueryFixedFileInfo<fstest::nt::FilePositionInfo>(
          h, fstest::nt::FileInfoClass::FilePositionInformation);
  ASSERT_TRUE(res.ok()) << fstest::core::FormatNtStatus(res.status);
  EXPECT_EQ(res.value->current_byte_offset.QuadPart, expected);
}

void SetCurrentFilePosition(HANDLE h, LONGLONG offset) {
  fstest::nt::FilePositionInfo pos{};
  pos.current_byte_offset.QuadPart = offset;
  const auto res = fstest::core::SetFixedFileInfo(
      h, fstest::nt::FileInfoClass::FilePositionInformation, pos);
  ASSERT_TRUE(res.ok()) << fstest::core::FormatNtStatus(res.status);
}

struct MappedIoObserver {
  std::atomic<bool> armed{false};
  std::atomic<int> paging_writes_page1{0};
  std::atomic<int> paging_writes_total{0};
  std::atomic<int> paging_writes_before_op{0};
  std::atomic<int> non_paging_ops{0};
  std::atomic<int64_t> last_offset{-999};
  std::atomic<uint32_t> last_length{0};
  std::atomic<bool> saw_sync{false};
  std::atomic<bool> saw_write_to_eof{false};
};

void RunMappedDirtyReadCase(const std::shared_ptr<ControllableFs> &fs,
                            const ScopedMount &mount, const wchar_t *leaf,
                            bool use_file_pointer, uint8_t dirty_fill) {
  SCOPED_TRACE(use_file_pointer ? "read_file_pointer_neg2" : "read_explicit");
  constexpr LONGLONG kUseFilePointer = -2;
  constexpr LONGLONG kTargetOffset = static_cast<LONGLONG>(kBlockSize);
  const std::wstring node_path = std::wstring(L"\\") + leaf;
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const DWORD self_pid = ::GetCurrentProcessId();

  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, 0x11u));
  auto obs = std::make_shared<MappedIoObserver>();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kWrite, [obs, norm_key](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
        ctx.file_info->PagingIo != FALSE &&
        RangeOverlapsPage1(ctx.offset, ctx.length)) {
      obs->paging_writes_page1.fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });
  fs->SetHook(
      FsOp::kRead, [obs, norm_key, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (obs->armed.load(std::memory_order_acquire) &&
            ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
            ctx.file_info->PagingIo == FALSE &&
            ctx.file_info->ProcessId == self_pid) {
          obs->paging_writes_before_op.store(
              obs->paging_writes_page1.load(std::memory_order_acquire),
              std::memory_order_release);
          obs->last_offset.store(ctx.offset, std::memory_order_release);
          obs->last_length.store(ctx.length, std::memory_order_release);
          obs->saw_sync.store(ctx.file_info->SynchronousIo != FALSE,
                              std::memory_order_release);
          obs->non_paging_ops.fetch_add(1, std::memory_order_acq_rel);
        }
        return false;
      });

  fstest::core::UniqueHandle h;
  ASSERT_NO_FATAL_FAILURE(
      DirtyUnmappedSection(mount.Path(leaf), dirty_fill, &h));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kTargetOffset));

  std::vector<uint8_t> buf(kBlockSize, 0xA5u);
  ULONG_PTR info = 0;
  const LONGLONG req_offset =
      use_file_pointer ? kUseFilePointer : kTargetOffset;
  obs->armed.store(true, std::memory_order_release);
  const NTSTATUS st = NtSyncTransferAt(h.get(), req_offset, buf.data(),
                                       kBlockSize, /*is_write=*/false, &info);
  obs->armed.store(false, std::memory_order_release);

  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(kBlockSize));
  EXPECT_TRUE(AllBytesEqual(buf, dirty_fill));
  EXPECT_EQ(obs->non_paging_ops.load(std::memory_order_acquire), 1);
  EXPECT_EQ(obs->last_offset.load(std::memory_order_acquire), kTargetOffset);
  EXPECT_EQ(obs->last_length.load(std::memory_order_acquire), kBlockSize);
  EXPECT_TRUE(obs->saw_sync.load(std::memory_order_acquire));
  EXPECT_GE(obs->paging_writes_before_op.load(std::memory_order_acquire), 1);
  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(h.get(), kTargetOffset + kBlockSize));
}

void RunMappedDirtyWriteCase(const std::shared_ptr<ControllableFs> &fs,
                             const ScopedMount &mount, const wchar_t *leaf,
                             bool use_file_pointer, uint8_t dirty_fill,
                             uint8_t patch_fill) {
  SCOPED_TRACE(use_file_pointer ? "write_file_pointer_neg2" : "write_explicit");
  constexpr LONGLONG kUseFilePointer = -2;
  constexpr LONGLONG kPatchOffset = static_cast<LONGLONG>(kBlockSize) + 16;
  constexpr ULONG kPatchLen = 64u;
  const std::wstring node_path = std::wstring(L"\\") + leaf;
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const DWORD self_pid = ::GetCurrentProcessId();

  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, 0x11u));
  auto obs = std::make_shared<MappedIoObserver>();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kWrite, [obs, norm_key, self_pid](const OpContext &ctx,
                                                      NTSTATUS *) {
    if (ctx.normalized_path != norm_key || ctx.file_info == nullptr) {
      return false;
    }
    if (ctx.file_info->PagingIo != FALSE) {
      if (RangeOverlapsPage1(ctx.offset, ctx.length)) {
        obs->paging_writes_page1.fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    }
    if (obs->armed.load(std::memory_order_acquire) &&
        ctx.file_info->ProcessId == self_pid) {
      obs->paging_writes_before_op.store(
          obs->paging_writes_page1.load(std::memory_order_acquire),
          std::memory_order_release);
      obs->last_offset.store(ctx.offset, std::memory_order_release);
      obs->last_length.store(ctx.length, std::memory_order_release);
      obs->saw_sync.store(ctx.file_info->SynchronousIo != FALSE,
                          std::memory_order_release);
      obs->saw_write_to_eof.store(ctx.file_info->WriteToEndOfFile != FALSE,
                                  std::memory_order_release);
      obs->non_paging_ops.fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  fstest::core::UniqueHandle h;
  ASSERT_NO_FATAL_FAILURE(
      DirtyUnmappedSection(mount.Path(leaf), dirty_fill, &h));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kPatchOffset));

  std::vector<uint8_t> patch(kPatchLen, patch_fill);
  ULONG_PTR info = 0;
  const LONGLONG req_offset = use_file_pointer ? kUseFilePointer : kPatchOffset;
  obs->armed.store(true, std::memory_order_release);
  const NTSTATUS st = NtSyncTransferAt(h.get(), req_offset, patch.data(),
                                       kPatchLen, /*is_write=*/true, &info);
  obs->armed.store(false, std::memory_order_release);

  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(kPatchLen));
  EXPECT_EQ(obs->non_paging_ops.load(std::memory_order_acquire), 1);
  EXPECT_EQ(obs->last_offset.load(std::memory_order_acquire), kPatchOffset);
  EXPECT_EQ(obs->last_length.load(std::memory_order_acquire), kPatchLen);
  EXPECT_TRUE(obs->saw_sync.load(std::memory_order_acquire));
  EXPECT_FALSE(obs->saw_write_to_eof.load(std::memory_order_acquire));
  EXPECT_GE(obs->paging_writes_before_op.load(std::memory_order_acquire), 1);
  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(h.get(), kPatchOffset + kPatchLen));

  std::vector<uint8_t> expected_page1(kBlockSize, dirty_fill);
  std::fill_n(expected_page1.begin() + 16, kPatchLen, patch_fill);

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  ASSERT_EQ(stored.size(), static_cast<size_t>(kFileSize));
  EXPECT_EQ(std::vector<uint8_t>(stored.begin() + kBlockSize,
                                 stored.begin() + 2u * kBlockSize),
            expected_page1);

  // Re-map before cleanup: CcPurgeCacheSection on the resolved range must have
  // dropped the unmapped page so the new view observes the patched bytes.
  {
    fstest::core::UniqueHandle ro_map(::CreateFileMappingW(
        h.get(), nullptr, PAGE_READONLY, 0, kFileSize, nullptr));
    ASSERT_TRUE(ro_map.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile ro_view(
        ::MapViewOfFile(ro_map.get(), FILE_MAP_READ, 0, 0, kFileSize));
    ASSERT_TRUE(ro_view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    const auto *page1 =
        static_cast<const uint8_t *>(ro_view.get()) + kBlockSize;
    EXPECT_EQ(std::memcmp(page1, expected_page1.data(), kBlockSize), 0);
  }

  // Closing the handle triggers IRP_MJ_CLEANUP flush/purge; remaining dirty
  // pages must persist without clobbering the patched bytes in page 1.
  h.reset();
  std::vector<uint8_t> expected_full(kFileSize, dirty_fill);
  std::fill_n(expected_full.begin() + static_cast<std::ptrdiff_t>(kPatchOffset),
              kPatchLen, patch_fill);
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  EXPECT_EQ(stored, expected_full);
}

void RunMappedDirtyAppendCase(const std::shared_ptr<ControllableFs> &fs,
                              const ScopedMount &mount) {
  constexpr LONGLONG kWriteToEof = -1;
  constexpr uint8_t kDirtyFill = 0x55u;
  constexpr uint8_t kTailFill = 0x66u;
  constexpr ULONG kTailLen = 16u;
  const std::wstring node_path = L"\\mapped_append_eof.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const DWORD self_pid = ::GetCurrentProcessId();

  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, 0x11u));
  auto obs = std::make_shared<MappedIoObserver>();
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(FsOp::kWrite, [obs, norm_key, self_pid](const OpContext &ctx,
                                                      NTSTATUS *) {
    if (ctx.normalized_path != norm_key || ctx.file_info == nullptr) {
      return false;
    }
    if (ctx.file_info->PagingIo != FALSE) {
      obs->paging_writes_total.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }
    if (obs->armed.load(std::memory_order_acquire) &&
        ctx.file_info->ProcessId == self_pid) {
      obs->paging_writes_before_op.store(
          obs->paging_writes_total.load(std::memory_order_acquire),
          std::memory_order_release);
      obs->last_offset.store(ctx.offset, std::memory_order_release);
      obs->saw_write_to_eof.store(ctx.file_info->WriteToEndOfFile != FALSE,
                                  std::memory_order_release);
      obs->non_paging_ops.fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  fstest::core::UniqueHandle h;
  ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(
      mount.Path(L"mapped_append_eof.bin"), kDirtyFill, &h));

  std::vector<uint8_t> tail(kTailLen, kTailFill);
  ULONG_PTR info = 0;
  obs->armed.store(true, std::memory_order_release);
  const NTSTATUS st = NtSyncTransferAt(h.get(), kWriteToEof, tail.data(),
                                       kTailLen, /*is_write=*/true, &info);
  obs->armed.store(false, std::memory_order_release);

  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(kTailLen));
  EXPECT_EQ(obs->non_paging_ops.load(std::memory_order_acquire), 1);
  EXPECT_EQ(obs->last_offset.load(std::memory_order_acquire), kWriteToEof);
  EXPECT_TRUE(obs->saw_write_to_eof.load(std::memory_order_acquire));
  EXPECT_GE(obs->paging_writes_before_op.load(std::memory_order_acquire), 1);

  // writeToEoF passes (NULL, 0) to DokanFlushAndPurgeFcbRange, flushing the
  // full dirty section before the append reaches the backend (while h is still
  // open).
  std::vector<uint8_t> expected(kFileSize + kTailLen, kDirtyFill);
  std::fill_n(expected.begin() + kFileSize, kTailLen, kTailFill);
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  EXPECT_EQ(stored, expected);
}

// Exercises synchronous FILE_USE_FILE_POINTER_POSITION (-2) reads and writes
// (alongside explicit-offset controls and a FILE_WRITE_TO_END_OF_FILE (-1)
// append) against files with dirty unmapped DataSectionObjects and an active
// mapped view. Note: user-mode NtReadFile/NtWriteFile normally pre-resolves -2
// in the I/O Manager before entering DokanDispatchRead/DokanDispatchWrite; raw
// -2 IRPs from kernel/filter callers share DokanCoreResolveIoRange, which is
// unit-tested directly in tests/sys_core/irp_math_test.cpp.
TEST(PagingAndFcbLockSuite, SyncFilePointerReadWriteOnMappedFile) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(
      RunMappedDirtyReadCase(fs, mount, L"mapped_read_explicit.bin",
                             /*use_file_pointer=*/false, 0x22u));
  ASSERT_NO_FATAL_FAILURE(RunMappedDirtyReadCase(
      fs, mount, L"mapped_read_neg2.bin", /*use_file_pointer=*/true, 0x23u));
  ASSERT_NO_FATAL_FAILURE(
      RunMappedDirtyWriteCase(fs, mount, L"mapped_write_explicit.bin",
                              /*use_file_pointer=*/false, 0x32u, 0x72u));
  ASSERT_NO_FATAL_FAILURE(
      RunMappedDirtyWriteCase(fs, mount, L"mapped_write_neg2.bin",
                              /*use_file_pointer=*/true, 0x33u, 0x73u));
  ASSERT_NO_FATAL_FAILURE(RunMappedDirtyAppendCase(fs, mount));

  // Active mapped view check (flushed first so active-view coherency does not
  // depend on Cache Manager unified buffering): sync -2 read/write still
  // resolves offset 4096 and advances CurrentByteOffset cleanly.
  {
    constexpr LONGLONG kUseFilePointer = -2;
    constexpr LONGLONG kOffset = static_cast<LONGLONG>(kBlockSize);
    fs->SeedFile(L"\\mapped_active.bin",
                 std::vector<uint8_t>(kFileSize, 0x41u));
    fstest::core::UniqueHandle h(::CreateFileW(
        mount.Path(L"mapped_active.bin").c_str(), GENERIC_READ | GENERIC_WRITE,
        kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile view(::MapViewOfFile(
        sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    std::memset(view.get(), 0x42u, kFileSize);
    ASSERT_NE(::FlushViewOfFile(view.get(), kFileSize), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());

    ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kOffset));
    std::vector<uint8_t> rd(kBlockSize, 0u);
    ULONG_PTR info = 0;
    ASSERT_EQ(NtSyncTransferAt(h.get(), kUseFilePointer, rd.data(), kBlockSize,
                               /*is_write=*/false, &info),
              STATUS_SUCCESS);
    EXPECT_EQ(info, static_cast<ULONG_PTR>(kBlockSize));
    EXPECT_TRUE(AllBytesEqual(rd, 0x42u));
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(h.get(), kOffset + kBlockSize));

    ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kOffset));
    std::vector<uint8_t> wr(32u, 0x43u);
    ASSERT_EQ(NtSyncTransferAt(h.get(), kUseFilePointer, wr.data(),
                               static_cast<ULONG>(wr.size()), /*is_write=*/true,
                               &info),
              STATUS_SUCCESS);
    EXPECT_EQ(info, static_cast<ULONG_PTR>(wr.size()));
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), kOffset + 32));
    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\mapped_active.bin", &stored));
    std::vector<uint8_t> expected(kFileSize, 0x42u);
    std::fill_n(expected.begin() + static_cast<std::ptrdiff_t>(kOffset),
                wr.size(), 0x43u);
    EXPECT_EQ(stored, expected);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanDispatchRead and DokanDispatchWrite reject byte ranges whose
// end exceeds INT64_MAX with STATUS_INVALID_PARAMETER in the kernel (including
// when a dirty DataSectionObject exists) without dispatching ReadFile/WriteFile
// to user mode, while exact-INT64_MAX read and write requests still reach the
// backend.
TEST(PagingAndFcbLockSuite, OverflowingReadWriteRejectedBeforeBackend) {
  constexpr LONGLONG kMaxOffset = (std::numeric_limits<LONGLONG>::max)();
  constexpr LONGLONG kNearMax = LONGLONG{0x7FFFFFFFFFFFFFF0};
  constexpr LONGLONG kUseFilePointer = -2;
  constexpr uint8_t kSentinel = 0xA5u;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\overflow_guard.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);

  auto fs = ControllableFs::Create();
  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, 0x33u));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_path = mount.Path(L"overflow_guard.bin");
  fstest::core::UniqueHandle sync_h;
  ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(file_path, 0x44u, &sync_h));

  auto async_res = OpenNtObject(
      fstest::core::VerbatimToNtPath(file_path),
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(async_res.ok()) << fstest::core::FormatNtStatus(async_res.status);
  fstest::core::UniqueHandle async_h = std::move(*async_res.value);

  auto armed = std::make_shared<std::atomic<bool>>(false);
  auto read_hits = std::make_shared<std::atomic<int>>(0);
  auto write_hits = std::make_shared<std::atomic<int>>(0);
  auto self_paging_writes = std::make_shared<std::atomic<int>>(0);
  auto last_read_offset = std::make_shared<std::atomic<int64_t>>(-1);
  auto last_read_len = std::make_shared<std::atomic<uint32_t>>(0);
  auto last_write_offset = std::make_shared<std::atomic<int64_t>>(-1);
  auto last_write_len = std::make_shared<std::atomic<uint32_t>>(0);

  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kRead, [armed, read_hits, last_read_offset, last_read_len, norm_key,
                    self_pid](const OpContext &ctx, NTSTATUS *) {
        if (armed->load(std::memory_order_acquire) &&
            ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
            ctx.file_info->PagingIo == FALSE &&
            ctx.file_info->ProcessId == self_pid) {
          last_read_offset->store(ctx.offset, std::memory_order_release);
          last_read_len->store(ctx.length, std::memory_order_release);
          read_hits->fetch_add(1, std::memory_order_acq_rel);
        }
        return false;
      });
  fs->SetHook(FsOp::kWrite, [armed, write_hits, self_paging_writes,
                             last_write_offset, last_write_len, norm_key,
                             self_pid](const OpContext &ctx, NTSTATUS *st) {
    if (!armed->load(std::memory_order_acquire) ||
        ctx.normalized_path != norm_key || ctx.file_info == nullptr ||
        ctx.file_info->ProcessId != self_pid) {
      return false;
    }
    if (ctx.file_info->PagingIo != FALSE) {
      self_paging_writes->fetch_add(1, std::memory_order_acq_rel);
      return false;
    }
    // Fail intercepted non-paging writes before ControllableFs::HandleWrite
    // attempts to resize the in-memory buffer to ~INT64_MAX bytes.
    last_write_offset->store(ctx.offset, std::memory_order_release);
    last_write_len->store(ctx.length, std::memory_order_release);
    write_hits->fetch_add(1, std::memory_order_acq_rel);
    *st = STATUS_UNSUCCESSFUL;
    return true;
  });

  struct RangeCase {
    const char *name;
    LONGLONG offset;
    ULONG length;
  };
  constexpr RangeCase kCases[] = {
      {"near_max_plus_64", kNearMax, 64u},
      {"near_max_plus_16", kNearMax, 16u},
      {"max_plus_1", kMaxOffset, 1u},
      {"max_minus_63_plus_64", kMaxOffset - 63, 64u},
  };

  std::vector<uint8_t> rd(64u, kSentinel);
  std::vector<uint8_t> wr(64u, 0x99u);
  ULONG_PTR info = 0;

  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), 12));
  armed->store(true, std::memory_order_release);
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    std::fill(rd.begin(), rd.end(), kSentinel);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), tc.offset, rd.data(), tc.length,
                               /*is_write=*/false, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(AllBytesEqual(rd, kSentinel));
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), tc.offset, wr.data(), tc.length,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});

    std::fill(rd.begin(), rd.end(), kSentinel);
    EXPECT_EQ(NtAsyncTransferAt(async_h.get(), tc.offset, rd.data(), tc.length,
                                /*is_write=*/false, timeout_ms, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(AllBytesEqual(rd, kSentinel));
    EXPECT_EQ(NtAsyncTransferAt(async_h.get(), tc.offset, wr.data(), tc.length,
                                /*is_write=*/true, timeout_ms, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
  }
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 12));

  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kMaxOffset - 4));
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kUseFilePointer, rd.data(), 8u,
                             /*is_write=*/false, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kUseFilePointer, wr.data(), 8u,
                             /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(sync_h.get(), kMaxOffset - 4));

  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kMaxOffset));
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kUseFilePointer, rd.data(), 1u,
                             /*is_write=*/false, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kUseFilePointer, wr.data(), 1u,
                             /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kMaxOffset));

  EXPECT_EQ(read_hits->load(std::memory_order_acquire), 0);
  EXPECT_EQ(write_hits->load(std::memory_order_acquire), 0);
  EXPECT_EQ(self_paging_writes->load(std::memory_order_acquire), 0);

  // Positive controls: exact INT64_MAX end offsets do not overflow and reach
  // ControllableFs cleanly with a live dirty section (the write is intercepted
  // above and failed with STATUS_UNSUCCESSFUL to avoid an ~8 EiB resize).
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kMaxOffset - 63, rd.data(), 63u,
                             /*is_write=*/false, &info),
            STATUS_END_OF_FILE);
  EXPECT_EQ(read_hits->load(std::memory_order_acquire), 1);
  EXPECT_EQ(last_read_offset->load(std::memory_order_acquire), kMaxOffset - 63);
  EXPECT_EQ(last_read_len->load(std::memory_order_acquire), 63u);
  EXPECT_EQ(write_hits->load(std::memory_order_acquire), 0);

  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kMaxOffset - 63, wr.data(), 63u,
                             /*is_write=*/true, &info),
            STATUS_UNSUCCESSFUL);
  EXPECT_EQ(info, ULONG_PTR{0});
  armed->store(false, std::memory_order_release);
  EXPECT_EQ(write_hits->load(std::memory_order_acquire), 1);
  EXPECT_EQ(last_write_offset->load(std::memory_order_acquire),
            kMaxOffset - 63);
  EXPECT_EQ(last_write_len->load(std::memory_order_acquire), 63u);

  async_h.reset();
  sync_h.reset();
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  EXPECT_EQ(stored.size(), static_cast<size_t>(kFileSize));
  EXPECT_TRUE(AllBytesEqual(stored, 0x44u));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr ACCESS_MASK kRawRwAccess =
    FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

void OpenOverlappedDirWatchNt(const std::wstring &nt_dir_path,
                              fstest::core::UniqueHandle *dir_out,
                              AsyncRequestGuard *guard_out) {
  auto dir_res = OpenNtObject(nt_dir_path, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                              kShareAll, FILE_DIRECTORY_FILE);
  ASSERT_TRUE(dir_res.ok()) << fstest::core::FormatNtStatus(dir_res.status);
  *dir_out = std::move(*dir_res.value);
  guard_out->handle = dir_out->get();
  guard_out->req = std::make_unique<AsyncRequest>(kBlockSize);
  ASSERT_TRUE(guard_out->req->valid());
}

void ArmDirNotifyFilter(HANDLE dir_handle, DWORD notify_filter,
                        AsyncRequestGuard *guard) {
  guard->req->Reset();
  ASSERT_NE(::ReadDirectoryChangesW(dir_handle, guard->req->bytes(),
                                    guard->req->size(),
                                    /*bWatchSubtree=*/FALSE, notify_filter,
                                    nullptr, &guard->req->ov, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  guard->req->pending = true;
}

void CollectDirNotifyUntil(HANDLE dir_handle, DWORD notify_filter,
                           AsyncRequestGuard *guard,
                           std::wstring_view stop_leaf, DWORD timeout_ms,
                           std::vector<std::wstring> *seen_keys) {
  seen_keys->clear();
  const std::wstring stop_key = ControllableFs::NormalizeKey(stop_leaf);
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(dir_handle, guard->req.get(), timeout_ms,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(err);
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(guard->req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    bool found = false;
    for (const NotifyRecord &rec : records) {
      std::wstring key = ControllableFs::NormalizeKey(rec.name);
      if (key == stop_key) {
        found = true;
      }
      seen_keys->push_back(std::move(key));
    }
    if (found) {
      return;
    }
    ASSERT_NO_FATAL_FAILURE(
        ArmDirNotifyFilter(dir_handle, notify_filter, guard));
  }
  FAIL() << "Did not observe expected change notification fence";
}

bool ContainsNotifyLeaf(const std::vector<std::wstring> &seen_keys,
                        std::wstring_view leaf) {
  const std::wstring want = ControllableFs::NormalizeKey(leaf);
  return std::find(seen_keys.begin(), seen_keys.end(), want) != seen_keys.end();
}

void WriteSyncAtExpectOk(HANDLE h, LONGLONG offset, ULONG len,
                         uint8_t fill = 0x55u) {
  std::vector<uint8_t> data(len, fill);
  ULONG_PTR info = 0;
  const NTSTATUS st =
      NtSyncTransferAt(h, offset, data.data(), len, /*is_write=*/true, &info);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(len));
}

void FenceSizeNotify(HANDLE dir_handle, AsyncRequestGuard *guard,
                     HANDLE sentinel, std::wstring_view sentinel_leaf,
                     LONGLONG *sentinel_eof, DWORD timeout_ms,
                     std::vector<std::wstring> *seen_keys) {
  constexpr ULONG kFenceLen = 16u;
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncAtExpectOk(sentinel, *sentinel_eof, kFenceLen));
  *sentinel_eof += static_cast<LONGLONG>(kFenceLen);
  ASSERT_NO_FATAL_FAILURE(
      CollectDirNotifyUntil(dir_handle, FILE_NOTIFY_CHANGE_SIZE, guard,
                            sentinel_leaf, timeout_ms, seen_keys));
}

void FenceLastWriteNotify(HANDLE dir_handle, AsyncRequestGuard *guard,
                          const std::wstring &sentinel_nt_path,
                          std::wstring_view sentinel_leaf, DWORD timeout_ms,
                          std::vector<std::wstring> *seen_keys) {
  auto sh =
      OpenNtObject(sentinel_nt_path, kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(sh.ok()) << fstest::core::FormatNtStatus(sh.status);
  ASSERT_NO_FATAL_FAILURE(WriteSyncAtExpectOk(sh.value->get(), 0, 4u));
  sh.value->reset();
  ASSERT_NO_FATAL_FAILURE(
      CollectDirNotifyUntil(dir_handle, FILE_NOTIFY_CHANGE_LAST_WRITE, guard,
                            sentinel_leaf, timeout_ms, seen_keys));
}

void ExpectCachedFileSizeViaNotify(const std::wstring &nt_dir_path,
                                   HANDLE target, std::wstring_view target_leaf,
                                   HANDLE sentinel,
                                   std::wstring_view sentinel_leaf,
                                   LONGLONG *sentinel_eof,
                                   LONGLONG in_place_offset,
                                   LONGLONG expected_eof, DWORD timeout_ms) {
  constexpr ULONG kProbeLen = 16u;
  fstest::core::UniqueHandle dir_h;
  AsyncRequestGuard guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(nt_dir_path, &dir_h, &guard));
  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(dir_h.get(), FILE_NOTIFY_CHANGE_SIZE, &guard));
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncAtExpectOk(target, in_place_offset, kProbeLen));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(dir_h.get(), &guard, sentinel,
                                          sentinel_leaf, sentinel_eof,
                                          timeout_ms, &seen));
  EXPECT_FALSE(ContainsNotifyLeaf(seen, target_leaf))
      << "Spurious FILE_NOTIFY_CHANGE_SIZE at in-place offset "
      << in_place_offset << " (expected cached EOF " << expected_eof << ")";
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(dir_h.get(), FILE_NOTIFY_CHANGE_SIZE, &guard));
  ASSERT_NO_FATAL_FAILURE(WriteSyncAtExpectOk(target, expected_eof, kProbeLen));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(dir_h.get(), &guard, sentinel,
                                          sentinel_leaf, sentinel_eof,
                                          timeout_ms, &seen));
  EXPECT_TRUE(ContainsNotifyLeaf(seen, target_leaf))
      << "Expected FILE_NOTIFY_CHANGE_SIZE when extending past "
      << expected_eof;
}

void ArmRawWriteReply(const RawFcbMountHarness &env, ULONG expected_req_len,
                      NTSTATUS status, ULONG bytes_written,
                      LONGLONG reported_end,
                      ULONG flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET,
                      LONGLONG end_of_file = 0, LONGLONG allocation_size = 0) {
  RawIoReplyPlan plan{};
  plan.armed = true;
  plan.expected_request_len = expected_req_len;
  plan.status = status;
  plan.buffer_length = bytes_written;
  plan.flags = flags;
  plan.end_offset = reported_end;
  plan.end_of_file = end_of_file;
  plan.allocation_size = allocation_size;
  std::lock_guard<std::mutex> lock(env.st->mu);
  env.st->write_reply_plan = plan;
}

void ArmRawReadReply(const RawFcbMountHarness &env, ULONG expected_req_len,
                     NTSTATUS status, ULONG reply_len,
                     uint8_t fill_byte = 0x5Au, ULONG flags = 0u,
                     ULONG direct_length = 0u) {
  RawIoReplyPlan plan{};
  plan.armed = true;
  plan.expected_request_len = expected_req_len;
  plan.status = status;
  plan.buffer_length = reply_len;
  plan.flags = flags;
  plan.direct_length = direct_length;
  plan.fill_byte = fill_byte;
  std::lock_guard<std::mutex> lock(env.st->mu);
  env.st->read_reply_plan = plan;
}

void OpenRawTrackedRwPair(const RawFcbMountHarness &env, std::wstring_view leaf,
                          LONGLONG initial_eof, bool suppress_after_query,
                          fstest::core::UniqueHandle *sync_out,
                          fstest::core::UniqueHandle *async_out) {
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_src_key =
        ControllableFs::NormalizeKey(std::wstring(L"\\") + std::wstring(leaf));
    env.st->src_is_directory = false;
    env.st->map_std_info_eof = initial_eof;
    env.st->map_std_info_alloc = -1;
    env.st->suppress_map_size_queries = false;
  }
  const std::wstring path = env.nt_prefix + std::wstring(leaf);
  auto sync_res =
      OpenNtObject(path, kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(sync_res.ok()) << fstest::core::FormatNtStatus(sync_res.status);
  *sync_out = std::move(*sync_res.value);
  auto async_res =
      OpenNtObject(path, kRawRwAccess, kShareAll, FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(async_res.ok()) << fstest::core::FormatNtStatus(async_res.status);
  *async_out = std::move(*async_res.value);
  const auto std_info = fstest::core::QueryStandardInfo(sync_out->get());
  ASSERT_TRUE(std_info.ok()) << fstest::core::FormatNtStatus(std_info.status);
  ASSERT_EQ(std_info.value->end_of_file.QuadPart, initial_eof);
  if (suppress_after_query) {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->suppress_map_size_queries = true;
  }
}

void OpenRawSentinel(const RawFcbMountHarness &env, std::wstring_view leaf,
                     fstest::core::UniqueHandle *out, LONGLONG *eof_out) {
  auto res =
      OpenNtObject(env.nt_prefix + std::wstring(leaf), kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(res.ok()) << fstest::core::FormatNtStatus(res.status);
  *out = std::move(*res.value);
  const auto std_info = fstest::core::QueryStandardInfo(out->get());
  ASSERT_TRUE(std_info.ok()) << fstest::core::FormatNtStatus(std_info.status);
  *eof_out = std_info.value->end_of_file.QuadPart;
}

TEST(PagingAndFcbLockSuite, WriteReplyOversizedBufferLengthRejected) {
  constexpr ULONG kWriteLen = 16u;
  constexpr ULONG kStagedLen = EVENT_CONTEXT_MAX_SIZE + 4096u;
  constexpr LONGLONG kInitialPos = 100;
  constexpr LONGLONG kWriteOffset = 8192;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));

  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawTrackedRwPair(env, L"oversized_wr.bin", kBlockSize,
                           /*suppress_after_query=*/true, &sync_h, &async_h));
  fstest::core::UniqueHandle sentinel;
  LONGLONG sentinel_eof = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawSentinel(env, L"sentinel.bin", &sentinel, &sentinel_eof));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kInitialPos));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  std::vector<uint8_t> buf(kWriteLen, 0x41u);
  ULONG_PTR info = 0;
  bool was_pending = false;

  // Sync oversized reply (Length + 1).
  ArmRawWriteReply(env, kWriteLen, STATUS_SUCCESS, kWriteLen + 1u,
                   kWriteOffset + kWriteLen + 1);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteOffset, buf.data(), kWriteLen,
                             /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kInitialPos));

  // Async oversized replies (Length + 1 and UINT32_MAX) with poisoned IOSB.
  for (const ULONG bad_len :
       {kWriteLen + 1u, (std::numeric_limits<ULONG>::max)()}) {
    SCOPED_TRACE(bad_len);
    ArmRawWriteReply(env, kWriteLen, STATUS_SUCCESS, bad_len,
                     static_cast<LONGLONG>(bad_len));
    EXPECT_EQ(NtAsyncTransferAt(
                  async_h.get(), kWriteOffset, buf.data(), kWriteLen,
                  /*is_write=*/true, timeout_ms, &info,
                  {.poison_iosb = true, .was_pending_out = &was_pending}),
              STATUS_INVALID_PARAMETER);
    EXPECT_TRUE(was_pending);
    EXPECT_EQ(info, ULONG_PTR{0});
  }

  // Staged large write (> EVENT_CONTEXT_MAX_SIZE) replied oversized without
  // FSCTL_EVENT_WRITE: DokanTryCompleteWrite must still release the staged
  // DRIVER_CONTEXT_EVENT payload (verified under Driver Verifier unload).
  std::vector<uint8_t> staged(kStagedLen, 0x42u);
  ArmRawWriteReply(env, kStagedLen, STATUS_SUCCESS, kStagedLen + 1u,
                   kWriteOffset + kStagedLen + 1);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteOffset, staged.data(),
                             kStagedLen, /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kInitialPos));
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_writes_consumed, 4);
    EXPECT_GT(env.st->last_write_request_length,
              static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE));
  }

  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard,
                                          sentinel.get(), L"sentinel.bin",
                                          &sentinel_eof, timeout_ms, &seen));
  EXPECT_FALSE(ContainsNotifyLeaf(seen, L"oversized_wr.bin"));
  size_guard.CancelAndDrain();
  size_dir.reset();

  // Closing async_h (while sync_h keeps the FCB live) must not emit
  // FILE_NOTIFY_CHANGE_LAST_WRITE because DOKAN_FILE_CHANGE_LAST_WRITE was
  // never set by the rejected replies.
  {
    fstest::core::UniqueHandle lw_dir;
    AsyncRequestGuard lw_guard;
    ASSERT_NO_FATAL_FAILURE(
        OpenOverlappedDirWatchNt(env.nt_prefix, &lw_dir, &lw_guard));
    ASSERT_NO_FATAL_FAILURE(ArmDirNotifyFilter(
        lw_dir.get(), FILE_NOTIFY_CHANGE_LAST_WRITE, &lw_guard));
    async_h.reset();
    ASSERT_NO_FATAL_FAILURE(FenceLastWriteNotify(
        lw_dir.get(), &lw_guard, env.nt_prefix + L"sentinel_lw.bin",
        L"sentinel_lw.bin", timeout_ms, &seen));
    EXPECT_FALSE(ContainsNotifyLeaf(seen, L"oversized_wr.bin"));
  }

  // Positive control: cached FileSize stayed at kBlockSize (4096).
  ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
      env.nt_prefix, sync_h.get(), L"oversized_wr.bin", sentinel.get(),
      L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/4000,
      /*expected_eof=*/kBlockSize, timeout_ms));

  sync_h.reset();
  sentinel.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

TEST(PagingAndFcbLockSuite, WriteReplyFailureZeroesInformation) {
  constexpr ULONG kWriteLen = 32u;
  constexpr LONGLONG kInitialPos = 50;
  constexpr LONGLONG kWriteOffset = 8192;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));

  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, L"fail_wr.bin", kBlockSize,
                                               /*suppress_after_query=*/true,
                                               &sync_h, &async_h));
  fstest::core::UniqueHandle sentinel;
  LONGLONG sentinel_eof = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawSentinel(env, L"sentinel.bin", &sentinel, &sentinel_eof));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kInitialPos));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  struct FailCase {
    const char *name;
    NTSTATUS status;
    ULONG reply_len;
    bool poison_sync_iosb;
  };
  constexpr FailCase kCases[] = {
      {"disk_full_16", STATUS_DISK_FULL, 16u, false},
      {"disk_full_oversized_64", STATUS_DISK_FULL, 64u, false},
      // NT_WARNING (!NT_SUCCESS && !NT_ERROR) always writes *UserIosb even on
      // synchronous handles.
      {"warning_device_busy_16", STATUS_DEVICE_BUSY, 16u, true},
  };

  std::vector<uint8_t> buf(kWriteLen, 0x31u);
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ULONG_PTR info = 0;
    ArmRawWriteReply(env, kWriteLen, tc.status, tc.reply_len, 16384);
    EXPECT_EQ(
        NtSyncTransferAt(sync_h.get(), kWriteOffset, buf.data(), kWriteLen,
                         /*is_write=*/true, &info, tc.poison_sync_iosb),
        tc.status);
    EXPECT_EQ(info, ULONG_PTR{0});
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(sync_h.get(), kInitialPos));

    bool was_pending = false;
    ArmRawWriteReply(env, kWriteLen, tc.status, tc.reply_len, 16384);
    EXPECT_EQ(NtAsyncTransferAt(
                  async_h.get(), kWriteOffset, buf.data(), kWriteLen,
                  /*is_write=*/true, timeout_ms, &info,
                  {.poison_iosb = true, .was_pending_out = &was_pending}),
              tc.status);
    EXPECT_TRUE(was_pending);
    EXPECT_EQ(info, ULONG_PTR{0});
  }
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_writes_consumed, 6);
  }

  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard,
                                          sentinel.get(), L"sentinel.bin",
                                          &sentinel_eof, timeout_ms, &seen));
  EXPECT_FALSE(ContainsNotifyLeaf(seen, L"fail_wr.bin"));
  size_guard.CancelAndDrain();
  size_dir.reset();

  ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
      env.nt_prefix, sync_h.get(), L"fail_wr.bin", sentinel.get(),
      L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/4000,
      /*expected_eof=*/kBlockSize, timeout_ms));

  async_h.reset();
  sync_h.reset();
  sentinel.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void RunZeroByteWriteReplyCase(const std::shared_ptr<ControllableFs> &fs,
                               const ScopedMount &mount, const wchar_t *leaf,
                               ULONG request_len, HANDLE sentinel,
                               LONGLONG *sentinel_eof, DWORD timeout_ms) {
  SCOPED_TRACE(request_len);
  constexpr LONGLONG kInitialPos = 77;
  constexpr LONGLONG kHighOffset = 65536;
  constexpr LONGLONG kRealOffset = 8192;
  constexpr ULONG kRealLen = 16u;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring rel = std::wstring(L"zero_dir\\") + leaf;
  const std::wstring node_path = L"\\" + rel;
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const std::wstring dir_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"zero_dir"));
  // Use a distinct sentinel leaf per LAST_WRITE fence so a delayed cleanup of
  // an earlier sentinel (while DOKAN_FILE_CHANGE_LAST_WRITE stays set until
  // OpenCount hits 0, #1333) cannot satisfy a later fence early.
  const std::wstring lw1_leaf = std::wstring(leaf) + L".lw1";
  const std::wstring lw2_leaf = std::wstring(leaf) + L".lw2";
  const std::wstring lw1_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"zero_dir\\" + lw1_leaf));
  const std::wstring lw2_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"zero_dir\\" + lw2_leaf));

  fs->SeedFile(node_path, {});
  fs->SeedFile(L"\\zero_dir\\" + lw1_leaf, std::vector<uint8_t>(4u, 0x12u));
  fs->SeedFile(L"\\zero_dir\\" + lw2_leaf, std::vector<uint8_t>(4u, 0x12u));
  auto return_zero = std::make_shared<std::atomic<bool>>(false);
  auto suppress_info = std::make_shared<std::atomic<bool>>(false);
  auto zero_hits = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks{fs};
  fs->SetHook(
      FsOp::kCreate, [norm_key, self_pid](const OpContext &ctx, NTSTATUS *st) {
        if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
            ctx.file_info->ProcessId != self_pid) {
          *st = STATUS_ACCESS_DENIED;
          return true;
        }
        return false;
      });
  fs->SetHook(FsOp::kGetFileInfo,
              [norm_key, suppress_info](const OpContext &ctx, NTSTATUS *st) {
                if (suppress_info->load(std::memory_order_acquire) &&
                    ctx.normalized_path == norm_key) {
                  *st = STATUS_NOT_IMPLEMENTED;
                  return true;
                }
                return false;
              });
  fs->SetHook(FsOp::kWrite, [norm_key, self_pid, request_len, return_zero,
                             zero_hits](const OpContext &ctx, NTSTATUS *st) {
    if (return_zero->load(std::memory_order_acquire) &&
        ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
        ctx.file_info->PagingIo == FALSE &&
        ctx.file_info->ProcessId == self_pid && ctx.length == request_len) {
      // Leave write_result->BytesWritten = 0 and explicitly report
      // HAS_END_OFFSET with EndOffset = kHighOffset so dokan/write.c sends
      // STATUS_SUCCESS with BufferLength = 0, BytesWritten = 0,
      // HAS_END_OFFSET, and EndOffset = kHighOffset.
      if (ctx.write_result != nullptr) {
        ctx.write_result->Flags = DOKAN_WRITE_RESULT_HAS_END_OFFSET;
        ctx.write_result->EndOffset.QuadPart = kHighOffset;
      }
      zero_hits->fetch_add(1, std::memory_order_acq_rel);
      *st = STATUS_SUCCESS;
      return true;
    }
    return false;
  });

  // Open two handles on the fresh FCB with no intervening size query.
  const std::wstring file_nt = fstest::core::VerbatimToNtPath(mount.Path(rel));
  auto h1_res =
      OpenNtObject(file_nt, kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h1_res.ok()) << fstest::core::FormatNtStatus(h1_res.status);
  auto h2_res =
      OpenNtObject(file_nt, kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h2_res.ok()) << fstest::core::FormatNtStatus(h2_res.status);
  fstest::core::UniqueHandle h1 = std::move(*h1_res.value);
  fstest::core::UniqueHandle h2 = std::move(*h2_res.value);
  suppress_info->store(true, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h1.get(), kInitialPos));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(dir_nt, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  std::vector<uint8_t> payload(request_len, 0x2Au);
  ULONG_PTR info = kIosbInfoPoison;
  return_zero->store(true, std::memory_order_release);
  const NTSTATUS st =
      NtSyncTransferAt(h1.get(), kHighOffset, payload.data(), request_len,
                       /*is_write=*/true, &info, /*poison_iosb=*/true);
  return_zero->store(false, std::memory_order_release);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_EQ(zero_hits->load(std::memory_order_acquire), 1);
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h1.get(), kInitialPos));

  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard, sentinel,
                                          L"sentinel.bin", sentinel_eof,
                                          timeout_ms, &seen));
  EXPECT_FALSE(ContainsNotifyLeaf(seen, leaf));

  // Closing h1 (while h2 keeps the same FCB alive) must not emit
  // FILE_NOTIFY_CHANGE_LAST_WRITE after a 0-byte write completion.
  fstest::core::UniqueHandle lw_dir;
  AsyncRequestGuard lw_guard;
  ASSERT_NO_FATAL_FAILURE(OpenOverlappedDirWatchNt(dir_nt, &lw_dir, &lw_guard));
  ASSERT_NO_FATAL_FAILURE(ArmDirNotifyFilter(
      lw_dir.get(), FILE_NOTIFY_CHANGE_LAST_WRITE, &lw_guard));
  h1.reset();
  ASSERT_NO_FATAL_FAILURE(FenceLastWriteNotify(lw_dir.get(), &lw_guard, lw1_nt,
                                               lw1_leaf, timeout_ms, &seen));
  EXPECT_FALSE(ContainsNotifyLeaf(seen, leaf));

  // Subsequent real write ending at 8208 (> initial 4096, < 65536) must still
  // emit FILE_NOTIFY_CHANGE_SIZE and (on cleanup)
  // FILE_NOTIFY_CHANGE_LAST_WRITE.
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));
  {
    // Omit GROWTH_KNOWN/HAS_SIZES so this probe checks that the 0-byte reply at
    // kHighOffset did not advance cached AdvancedFCBHeader.FileSize.
    ScopedWriteGrowthAndSizes omit_growth(fs, false);
    ASSERT_NO_FATAL_FAILURE(
        WriteSyncAtExpectOk(h2.get(), kRealOffset, kRealLen));
  }
  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(h2.get(), kRealOffset + kRealLen));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard, sentinel,
                                          L"sentinel.bin", sentinel_eof,
                                          timeout_ms, &seen));
  EXPECT_TRUE(ContainsNotifyLeaf(seen, leaf));

  ASSERT_NO_FATAL_FAILURE(ArmDirNotifyFilter(
      lw_dir.get(), FILE_NOTIFY_CHANGE_LAST_WRITE, &lw_guard));
  h2.reset();
  ASSERT_NO_FATAL_FAILURE(FenceLastWriteNotify(lw_dir.get(), &lw_guard, lw2_nt,
                                               lw2_leaf, timeout_ms, &seen));
  EXPECT_TRUE(ContainsNotifyLeaf(seen, leaf));
}

TEST(PagingAndFcbLockSuite, WriteReplyZeroBytesSuppressesSizeAndModified) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"ZeroWriteReplyVol");
  fs->SeedDirectory(L"\\zero_dir");
  fs->SeedFile(L"\\zero_dir\\sentinel.bin",
               std::vector<uint8_t>(kBlockSize, 0x11u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto sentinel_res = OpenNtObject(
      fstest::core::VerbatimToNtPath(mount.Path(L"zero_dir\\sentinel.bin")),
      kRawRwAccess, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(sentinel_res.ok())
      << fstest::core::FormatNtStatus(sentinel_res.status);
  fstest::core::UniqueHandle sentinel = std::move(*sentinel_res.value);
  LONGLONG sentinel_eof = kBlockSize;

  ASSERT_NO_FATAL_FAILURE(RunZeroByteWriteReplyCase(
      fs, mount, L"zero_inline.bin", /*request_len=*/64u, sentinel.get(),
      &sentinel_eof, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunZeroByteWriteReplyCase(fs, mount, L"zero_staged.bin",
                                /*request_len=*/EVENT_CONTEXT_MAX_SIZE + 4096u,
                                sentinel.get(), &sentinel_eof, timeout_ms));

  sentinel.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, WriteReplyBogusCurrentByteOffsetIgnored) {
  constexpr LONGLONG kMaxOffset = (std::numeric_limits<LONGLONG>::max)();
  constexpr LONGLONG kAsyncPos = 25;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));

  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, L"bogus_wr.bin", kBlockSize,
                                               /*suppress_after_query=*/true,
                                               &sync_h, &async_h));
  fstest::core::UniqueHandle sentinel;
  LONGLONG sentinel_eof = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawSentinel(env, L"sentinel.bin", &sentinel, &sentinel_eof));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(async_h.get(), kAsyncPos));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  std::vector<std::wstring> seen;

  // Non-append writes reject HAS_END_OFFSET with EndOffset < BytesWritten and
  // reject non-zero EndOffset when HAS_END_OFFSET is clear.
  std::vector<uint8_t> buf(32u, 0x51u);
  ULONG_PTR info = 0;
  struct BadEndCase {
    ULONG flags;
    LONGLONG end_offset;
  };
  constexpr BadEndCase kBadEnds[] = {
      {DOKAN_WRITE_REPLY_HAS_END_OFFSET, -5},
      {DOKAN_WRITE_REPLY_HAS_END_OFFSET, 15},
      {0u, 5016},
  };
  for (const auto &tc : kBadEnds) {
    SCOPED_TRACE(tc.end_offset);
    ArmRawWriteReply(env, 16u, STATUS_SUCCESS, 16u, tc.end_offset, tc.flags);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), 5000, buf.data(), 16u,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 0));
  }

  // Smaller-but-valid EndOffset (16 >= BytesWritten, < 5016) is ignored in
  // favor of the kernel-computed end_offset = 5016.
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));
  ArmRawWriteReply(env, 16u, STATUS_SUCCESS, 16u, 16);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 5000, buf.data(), 16u,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 5016));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard,
                                          sentinel.get(), L"sentinel.bin",
                                          &sentinel_eof, timeout_ms, &seen));
  EXPECT_TRUE(ContainsNotifyLeaf(seen, L"bogus_wr.bin"));
  size_guard.CancelAndDrain();
  size_dir.reset();

  // HAS_END_OFFSET clear with EndOffset == 0 also computes 5516 in-kernel.
  ArmRawWriteReply(env, 16u, STATUS_SUCCESS, 16u, 0, /*flags=*/0u);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 5500, buf.data(), 16u,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 5516));

  // INT64_MAX reported EndOffset is ignored: end_offset = 6016, and
  // cached FileSize advances only to 6016 (not INT64_MAX).
  ArmRawWriteReply(env, 16u, STATUS_SUCCESS, 16u, kMaxOffset);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 6000, buf.data(), 16u,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 6016));
  ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
      env.nt_prefix, sync_h.get(), L"bogus_wr.bin", sentinel.get(),
      L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/6000,
      /*expected_eof=*/6016, timeout_ms));

  // Partial write (10 of 32 bytes) uses start + written (6042), not start +
  // requested (6064) and not the bogus reported offset (999999).
  ArmRawWriteReply(env, 32u, STATUS_SUCCESS, 10u, 999999);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 6032, buf.data(), 32u,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{10});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 6042));
  ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
      env.nt_prefix, sync_h.get(), L"bogus_wr.bin", sentinel.get(),
      L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/6026,
      /*expected_eof=*/6042, timeout_ms));

  // Async write ignores bogus reported offset and leaves
  // FilePositionInformation unchanged.
  ArmRawWriteReply(env, 16u, STATUS_SUCCESS, 16u, kMaxOffset);
  ASSERT_EQ(NtAsyncTransferAt(async_h.get(), 7000, buf.data(), 16u,
                              /*is_write=*/true, timeout_ms, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(async_h.get(), kAsyncPos));
  ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
      env.nt_prefix, sync_h.get(), L"bogus_wr.bin", sentinel.get(),
      L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/7000,
      /*expected_eof=*/7016, timeout_ms));

  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_writes_consumed, 8);
  }
  async_h.reset();
  sync_h.reset();
  sentinel.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void RunDokanDllAppendEndOffsetCheck(DWORD timeout_ms) {
  constexpr LONGLONG kWriteToEof = -1;
  constexpr LONGLONG kInitialPos = 2;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\append_dir\\append.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);

  auto fs = ControllableFs::Create(L"AppendGap45Vol");
  fs->SeedDirectory(L"\\append_dir");
  fs->SeedFile(node_path, std::vector<uint8_t>{'H', 'E', 'A', 'D'});
  fs->SeedFile(L"\\append_dir\\sentinel_lw.bin",
               std::vector<uint8_t>{'s', 'e', 'n', 't'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring file_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"append_dir\\append.bin"));
  auto h_res =
      OpenNtObject(file_nt, kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h_res.ok()) << fstest::core::FormatNtStatus(h_res.status);
  fstest::core::UniqueHandle h = std::move(*h_res.value);
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kInitialPos));

  // 4-byte and 1-byte appends: ControllableFs reports the resolved EndOffset
  // via DOKAN_WRITE_RESULT_HAS_END_OFFSET (#1555), advancing synchronous
  // CurrentByteOffset to the new EOF (4 -> 8 -> 9).
  ULONG_PTR info = 0;
  std::array<char, 4> tail = {'T', 'A', 'I', 'L'};
  ASSERT_EQ(NtSyncTransferAt(h.get(), kWriteToEof, tail.data(), 4u,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{4});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), 8));

  char bang = '!';
  ASSERT_EQ(NtSyncTransferAt(h.get(), kWriteToEof, &bang, 1u,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{1});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), 9));

  // 0-byte append: dokan/write.c sends BytesWritten = 0, Flags = 0,
  // EndOffset = 0, preserving CurrentByteOffset.
  auto zero_hits = std::make_shared<std::atomic<int>>(0);
  {
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kWrite, [norm_key, self_pid, zero_hits](
                                  const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
          ctx.file_info->PagingIo == FALSE &&
          ctx.file_info->ProcessId == self_pid &&
          ctx.file_info->WriteToEndOfFile != FALSE) {
        zero_hits->fetch_add(1, std::memory_order_acq_rel);
        *st = STATUS_SUCCESS;
        return true;
      }
      return false;
    });
    ASSERT_EQ(NtSyncTransferAt(h.get(), kWriteToEof, tail.data(), 4u,
                               /*is_write=*/true, &info),
              STATUS_SUCCESS);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_EQ(zero_hits->load(std::memory_order_acquire), 1);
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), 9));
  }

  // Non-empty non-paging append omitting DOKAN_WRITE_RESULT_HAS_END_OFFSET is
  // rejected by dokan3.dll with STATUS_INVALID_PARAMETER without moving
  // CurrentByteOffset.
  auto missing_end_hits = std::make_shared<std::atomic<int>>(0);
  {
    ScopedClearHooks clear_hooks{fs};
    fs->SetHook(FsOp::kWrite, [norm_key, self_pid, missing_end_hits](
                                  const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
          ctx.write_result != nullptr && ctx.file_info->PagingIo == FALSE &&
          ctx.file_info->ProcessId == self_pid &&
          ctx.file_info->WriteToEndOfFile != FALSE) {
        missing_end_hits->fetch_add(1, std::memory_order_acq_rel);
        ctx.write_result->BytesWritten = 4u;
        *st = STATUS_SUCCESS;
        return true;
      }
      return false;
    });
    EXPECT_EQ(NtSyncTransferAt(h.get(), kWriteToEof, tail.data(), 4u,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_EQ(missing_end_hits->load(std::memory_order_acquire), 1);
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), 9));
  }

  // Non-zero GAP-45 appends still set DOKAN_FILE_CHANGE_LAST_WRITE. Check on
  // closing h before opening the FILE_APPEND_DATA-only handle so this does not
  // rely on DOKAN_FILE_CHANGE_LAST_WRITE remaining sticky across cleanups.
  {
    fstest::core::UniqueHandle lw_dir;
    AsyncRequestGuard lw_guard;
    const std::wstring dir_nt =
        fstest::core::VerbatimToNtPath(mount.Path(L"append_dir"));
    const std::wstring sent_nt = fstest::core::VerbatimToNtPath(
        mount.Path(L"append_dir\\sentinel_lw.bin"));
    ASSERT_NO_FATAL_FAILURE(
        OpenOverlappedDirWatchNt(dir_nt, &lw_dir, &lw_guard));
    ASSERT_NO_FATAL_FAILURE(ArmDirNotifyFilter(
        lw_dir.get(), FILE_NOTIFY_CHANGE_LAST_WRITE, &lw_guard));
    h.reset();
    std::vector<std::wstring> seen;
    ASSERT_NO_FATAL_FAILURE(FenceLastWriteNotify(lw_dir.get(), &lw_guard,
                                                 sent_nt, L"sentinel_lw.bin",
                                                 timeout_ms, &seen));
    EXPECT_TRUE(ContainsNotifyLeaf(seen, L"append.bin"));
  }

  // FILE_APPEND_DATA-only handle also succeeds.
  {
    auto app_res =
        OpenNtObject(file_nt, FILE_APPEND_DATA | SYNCHRONIZE, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(app_res.ok()) << fstest::core::FormatNtStatus(app_res.status);
    char z = 'Z';
    DWORD written = 0;
    ASSERT_NE(::WriteFile(app_res.value->get(), &z, 1u, &written, nullptr),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(written, 1u);
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(app_res.value->get(), 10));
  }

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  const std::string got(stored.begin(), stored.end());
  EXPECT_EQ(got, "HEADTAIL!Z");

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, WriteReplyAppendRequiresEndOffset) {
  constexpr LONGLONG kWriteToEof = -1;
  constexpr ULONG kLen = 10u;
  constexpr LONGLONG kInitialPos = 123;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  ASSERT_NO_FATAL_FAILURE(RunDokanDllAppendEndOffsetCheck(timeout_ms));

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));

  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawTrackedRwPair(env, L"raw_append.bin", kBlockSize,
                           /*suppress_after_query=*/true, &sync_h, &async_h));
  fstest::core::UniqueHandle sentinel;
  LONGLONG sentinel_eof = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawSentinel(env, L"sentinel.bin", &sentinel, &sentinel_eof));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kInitialPos));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  std::vector<uint8_t> buf(kLen, 0x61u);
  ULONG_PTR info = 0;
  bool was_pending = false;

  // HAS_END_OFFSET with EndOffset < BytesWritten (including the removed
  // 0 <= reported < written shim) is rejected with STATUS_INVALID_PARAMETER.
  for (const LONGLONG bad_end :
       {LONGLONG{-1}, LONGLONG{-500}, LONGLONG{0}, LONGLONG{9}}) {
    SCOPED_TRACE(bad_end);
    ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, bad_end);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(sync_h.get(), kInitialPos));
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      EXPECT_EQ(env.st->last_write_raw_offset, kWriteToEof);
      EXPECT_NE(env.st->last_write_flags & DOKAN_WRITE_TO_END_OF_FILE, 0u);
    }
  }
  // HAS_END_OFFSET clear with non-zero EndOffset is also rejected.
  for (const LONGLONG bad_end : {LONGLONG{-1}, LONGLONG{9}, LONGLONG{10}}) {
    SCOPED_TRACE(bad_end);
    ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, bad_end, /*flags=*/0u);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(sync_h.get(), kInitialPos));
  }
  ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, -1);
  EXPECT_EQ(
      NtAsyncTransferAt(async_h.get(), kWriteToEof, buf.data(), kLen,
                        /*is_write=*/true, timeout_ms, &info,
                        {.poison_iosb = true, .was_pending_out = &was_pending}),
      STATUS_INVALID_PARAMETER);
  EXPECT_TRUE(was_pending);
  EXPECT_EQ(info, ULONG_PTR{0});

  constexpr ULONG kGapLen = 6000u;
  static_assert(sizeof(EVENT_CONTEXT) + kGapLen < EVENT_CONTEXT_MAX_SIZE);
  std::vector<uint8_t> gap_buf(kGapLen, 0x62u);
  ArmRawWriteReply(env, kGapLen, STATUS_SUCCESS, kGapLen,
                   static_cast<LONGLONG>(kGapLen) - 1);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, gap_buf.data(), kGapLen,
                             /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kInitialPos));

  // Mandatory append contract (#1555): non-empty non-paging
  // FILE_WRITE_TO_END_OF_FILE replies with HAS_END_OFFSET clear and
  // EndOffset == 0 are rejected with STATUS_INVALID_PARAMETER on both sync and
  // async handles without updating CurrentByteOffset or cached FileSize.
  ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, 0, /*flags=*/0u);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                             /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kInitialPos));

  ArmRawWriteReply(env, kGapLen, STATUS_SUCCESS, kGapLen, 0, /*flags=*/0u);
  EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, gap_buf.data(), kGapLen,
                             /*is_write=*/true, &info),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kInitialPos));

  was_pending = false;
  ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, 0, /*flags=*/0u);
  EXPECT_EQ(
      NtAsyncTransferAt(async_h.get(), kWriteToEof, buf.data(), kLen,
                        /*is_write=*/true, timeout_ms, &info,
                        {.poison_iosb = true, .was_pending_out = &was_pending}),
      STATUS_INVALID_PARAMETER);
  EXPECT_TRUE(was_pending);
  EXPECT_EQ(info, ULONG_PTR{0});

  // Exact boundary: HAS_END_OFFSET with EndOffset == BytesWritten (10 <= 4096)
  // succeeds and updates CurrentByteOffset without emitting a size notify.
  ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, kLen);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(kLen));
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), kLen));

  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard,
                                          sentinel.get(), L"sentinel.bin",
                                          &sentinel_eof, timeout_ms, &seen));
  EXPECT_FALSE(ContainsNotifyLeaf(seen, L"raw_append.bin"));

  // HAS_END_OFFSET with EndOffset == 5000 (4096 < 5000 < 6000) updates
  // CurrentByteOffset and cached FileSize, emitting FILE_NOTIFY_CHANGE_SIZE and
  // proving the 6000-byte flag-less append did not advance cached EOF.
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));
  ArmRawWriteReply(env, kLen, STATUS_SUCCESS, kLen, 5000);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(kLen));
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 5000));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard,
                                          sentinel.get(), L"sentinel.bin",
                                          &sentinel_eof, timeout_ms, &seen));
  EXPECT_TRUE(ContainsNotifyLeaf(seen, L"raw_append.bin"));

  // 0-byte append rejects negative EndOffset (with or without HAS_END_OFFSET)
  // and accepts Flags == 0, EndOffset == 0 while preserving position.
  for (const ULONG flags :
       {ULONG{DOKAN_WRITE_REPLY_HAS_END_OFFSET}, ULONG{0}}) {
    ArmRawWriteReply(env, kLen, STATUS_SUCCESS, 0u, -1, flags);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
  }
  ArmRawWriteReply(env, kLen, STATUS_SUCCESS, 0u, 0, /*flags=*/0u);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), kWriteToEof, buf.data(), kLen,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{0});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 5000));

  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_writes_consumed, 17);
  }
  size_guard.CancelAndDrain();
  size_dir.reset();
  async_h.reset();
  sync_h.reset();
  sentinel.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void ConfigureRawPagingFile(const RawFcbMountHarness &env,
                            std::wstring_view leaf, LONGLONG eof,
                            LONGLONG alloc, bool clamp_paging_writes,
                            bool suppress_on_set_eof) {
  std::lock_guard<std::mutex> lock(env.st->mu);
  env.st->tracked_src_key =
      ControllableFs::NormalizeKey(std::wstring(L"\\") + std::wstring(leaf));
  env.st->src_is_directory = false;
  env.st->enable_map_reads = true;
  env.st->allow_map_set_size = true;
  env.st->clamp_map_paging_writes = clamp_paging_writes;
  env.st->map_paging_write_extra_flags = 0u;
  env.st->map_paging_write_eof = 0;
  env.st->map_paging_write_alloc = 0;
  env.st->suppress_map_size_queries = false;
  env.st->suppress_map_size_queries_on_set_eof = suppress_on_set_eof;
  env.st->map_std_info_eof = eof;
  env.st->map_std_info_alloc = alloc;
  env.st->map_read_fill = 0x3Cu;
  env.st->map_paging_writes_seen = 0;
  env.st->map_max_paging_write_end = 0;
  env.st->map_short_paging_reads_seen = 0;
  env.st->map_set_eof_seen = 0;
}

TEST(PagingAndFcbLockSuite, PagingWriteDoesNotAdvanceCachedFileSize) {
  constexpr DWORD kLogicalEof = 5000u;
  constexpr LONGLONG kAllocSize = 8192;
  constexpr size_t kPage1Offset = 4096u;
  constexpr size_t kTailBytes = kLogicalEof - kPage1Offset;
  constexpr LONGLONG kSavedPos = 33;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));
  fstest::core::UniqueHandle sentinel;
  LONGLONG sentinel_eof = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawSentinel(env, L"sentinel.bin", &sentinel, &sentinel_eof));

  // 1. Unclamped final-page paging write (reports full 4096 bytes -> end 8192
  // past logical EOF 5000) must not advance cached FileSize to 8192.
  {
    ConfigureRawPagingFile(env, L"paging_eof.bin", kLogicalEof, kAllocSize,
                           /*clamp_paging_writes=*/false,
                           /*suppress_on_set_eof=*/false);
    auto h_res =
        OpenNtObject(env.nt_prefix + L"paging_eof.bin", kRawRwAccess, kShareAll,
                     FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(h_res.ok()) << fstest::core::FormatNtStatus(h_res.status);
    fstest::core::UniqueHandle h = std::move(*h_res.value);

    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h.get(), nullptr, PAGE_READWRITE, 0, kLogicalEof, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile view(::MapViewOfFile(
        sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kLogicalEof));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->suppress_map_size_queries = true;
    }

    // Fault in page 1 via a short paging read (904 of 4096 bytes) and verify
    // both the data prefix and the zero-filled final-page tail.
    auto *bytes = static_cast<uint8_t *>(view.get());
    EXPECT_TRUE(AllBytesEqual(
        std::vector<uint8_t>(bytes + kPage1Offset, bytes + kLogicalEof),
        0x3Cu));
    SYSTEM_INFO sys_info{};
    ::GetSystemInfo(&sys_info);
    MEMORY_BASIC_INFORMATION mbi{};
    if (sys_info.dwPageSize == kBlockSize &&
        ::VirtualQuery(bytes, &mbi, sizeof(mbi)) == sizeof(mbi) &&
        mbi.RegionSize >= static_cast<SIZE_T>(kAllocSize)) {
      EXPECT_TRUE(AllBytesEqual(
          std::vector<uint8_t>(bytes + kLogicalEof,
                               bytes + static_cast<size_t>(kAllocSize)),
          0x00u));
    }
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      EXPECT_GE(env.st->map_short_paging_reads_seen, 1);
      env.st->map_paging_writes_seen = 0;
      env.st->map_max_paging_write_end = 0;
    }

    ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kSavedPos));
    std::memset(bytes + kPage1Offset, 0x77u, kTailBytes);
    ASSERT_NE(::FlushViewOfFile(bytes + kPage1Offset, kTailBytes), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ASSERT_GE(env.st->map_paging_writes_seen, 1);
      ASSERT_GE(env.st->map_max_paging_write_end, kAllocSize);
    }
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), kSavedPos));

    // Equal-size SetEndOfFile(5000) while mapped succeeds when cached FileSize
    // stayed 5000; an inflated 8192 would trigger RequirePurge=TRUE at
    // sys/fileinfo.c and fail with STATUS_USER_MAPPED_FILE.
    const NTSTATUS same_eof =
        fstest::core::SetEndOfFileNt(h.get(), kLogicalEof).status;
    EXPECT_EQ(same_eof, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(same_eof);

    // Flush a second unclamped final-page paging write (after SetEndOfFile)
    // carrying HAS_SIZES | GROWTH_KNOWN | EOF_EXTENDED and verify paging writes
    // ignore them: no FILE_NOTIFY_CHANGE_SIZE and cached FileSize stays 5000.
    fstest::core::UniqueHandle pg_dir;
    AsyncRequestGuard pg_guard;
    ASSERT_NO_FATAL_FAILURE(
        OpenOverlappedDirWatchNt(env.nt_prefix, &pg_dir, &pg_guard));
    ASSERT_NO_FATAL_FAILURE(
        ArmDirNotifyFilter(pg_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &pg_guard));
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->map_paging_writes_seen = 0;
      env.st->map_max_paging_write_end = 0;
      env.st->map_paging_write_extra_flags = DOKAN_WRITE_REPLY_HAS_SIZES |
                                             DOKAN_WRITE_REPLY_GROWTH_KNOWN |
                                             DOKAN_WRITE_REPLY_EOF_EXTENDED;
      env.st->map_paging_write_eof = 16384;
      env.st->map_paging_write_alloc = 32768;
    }
    std::memset(bytes + kPage1Offset, 0x78u, kTailBytes);
    ASSERT_NE(::FlushViewOfFile(bytes + kPage1Offset, kTailBytes), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ASSERT_GE(env.st->map_paging_writes_seen, 1);
      ASSERT_GE(env.st->map_max_paging_write_end, kAllocSize);
      env.st->map_paging_write_extra_flags = 0u;
      env.st->map_paging_write_eof = 0;
      env.st->map_paging_write_alloc = 0;
    }
    std::vector<std::wstring> pg_seen;
    ASSERT_NO_FATAL_FAILURE(
        FenceSizeNotify(pg_dir.get(), &pg_guard, sentinel.get(),
                        L"sentinel.bin", &sentinel_eof, timeout_ms, &pg_seen));
    EXPECT_FALSE(ContainsNotifyLeaf(pg_seen, L"paging_eof.bin"));
    pg_guard.CancelAndDrain();
    pg_dir.reset();
    view.reset();
    sec.reset();

    ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
        env.nt_prefix, h.get(), L"paging_eof.bin", sentinel.get(),
        L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/4900,
        /*expected_eof=*/kLogicalEof, timeout_ms));
  }

  // 2. Clamped partial final-page paging write (904 bytes -> end 5000) still
  // succeeds and leaves cached FileSize at 5000.
  {
    ConfigureRawPagingFile(env, L"paging_clamped.bin", kLogicalEof, kAllocSize,
                           /*clamp_paging_writes=*/true,
                           /*suppress_on_set_eof=*/false);
    auto h_res = OpenNtObject(
        env.nt_prefix + L"paging_clamped.bin", kRawRwAccess, kShareAll,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(h_res.ok()) << fstest::core::FormatNtStatus(h_res.status);
    fstest::core::UniqueHandle h = std::move(*h_res.value);
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h.get(), nullptr, PAGE_READWRITE, 0, kLogicalEof, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile view(::MapViewOfFile(
        sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kLogicalEof));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->suppress_map_size_queries = true;
      env.st->map_paging_writes_seen = 0;
      env.st->map_max_paging_write_end = 0;
    }
    auto *bytes = static_cast<uint8_t *>(view.get());
    std::memset(bytes + kPage1Offset, 0x66u, kTailBytes);
    ASSERT_NE(::FlushViewOfFile(bytes + kPage1Offset, kTailBytes), FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      EXPECT_GE(env.st->map_paging_writes_seen, 1);
      EXPECT_EQ(env.st->map_max_paging_write_end,
                static_cast<LONGLONG>(kLogicalEof));
    }
    view.reset();
    sec.reset();

    ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
        env.nt_prefix, h.get(), L"paging_clamped.bin", sentinel.get(),
        L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/4900,
        /*expected_eof=*/kLogicalEof, timeout_ms));
  }

  // 3. Real SetEndOfFile section growth (CreateFileMappingW 5000 -> 12000) and
  // explicit SetEndOfFile (16000) still advance cached FileSize.
  {
    constexpr DWORD kGrownEof = 12000u;
    constexpr LONGLONG kExplicitEof = 16000;
    ConfigureRawPagingFile(env, L"paging_grow.bin", kLogicalEof, kAllocSize,
                           /*clamp_paging_writes=*/false,
                           /*suppress_on_set_eof=*/true);
    auto h_res = OpenNtObject(
        env.nt_prefix + L"paging_grow.bin", kRawRwAccess, kShareAll,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_TRUE(h_res.ok()) << fstest::core::FormatNtStatus(h_res.status);
    fstest::core::UniqueHandle h = std::move(*h_res.value);
    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h.get(), nullptr, PAGE_READWRITE, 0, kGrownEof, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->suppress_map_size_queries = true;
      EXPECT_GE(env.st->map_set_eof_seen, 1);
    }
    sec.reset();

    ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
        env.nt_prefix, h.get(), L"paging_grow.bin", sentinel.get(),
        L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/10000,
        /*expected_eof=*/kGrownEof, timeout_ms));

    ASSERT_EQ(fstest::core::SetEndOfFileNt(h.get(), kExplicitEof).status,
              STATUS_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(ExpectCachedFileSizeViaNotify(
        env.nt_prefix, h.get(), L"paging_grow.bin", sentinel.get(),
        L"sentinel.bin", &sentinel_eof, /*in_place_offset=*/14000,
        /*expected_eof=*/kExplicitEof, timeout_ms));
  }

  sentinel.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

TEST(PagingAndFcbLockSuite, ReadReplyFailurePreservesCallerBuffer) {
  constexpr ULONG kReadLen = 64u;
  constexpr uint8_t kSentinel = 0xA5u;
  constexpr uint8_t kPayloadFill = 0x5Au;
  constexpr LONGLONG kInitialPos = 42;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));

  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, L"fail_rd.bin", kBlockSize,
                                               /*suppress_after_query=*/false,
                                               &sync_h, &async_h));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kInitialPos));

  struct ReadCase {
    const char *name;
    NTSTATUS reply_status;
    ULONG reply_len;
    NTSTATUS expected_status;
    bool poison_sync_iosb;
  };
  constexpr ReadCase kCases[] = {
      {"eof_zero", STATUS_END_OF_FILE, 0u, STATUS_END_OF_FILE, false},
      {"eof_nonzero_16", STATUS_END_OF_FILE, 16u, STATUS_END_OF_FILE, false},
      {"io_error_16", STATUS_IO_DEVICE_ERROR, 16u, STATUS_IO_DEVICE_ERROR,
       false},
      {"io_error_oversized_65", STATUS_IO_DEVICE_ERROR, kReadLen + 1u,
       STATUS_IO_DEVICE_ERROR, false},
      {"warning_overflow_16", STATUS_BUFFER_OVERFLOW, 16u,
       STATUS_BUFFER_OVERFLOW, true},
      {"success_oversized_65", STATUS_SUCCESS, kReadLen + 1u,
       STATUS_INVALID_PARAMETER, false},
      {"success_zero", STATUS_SUCCESS, 0u, STATUS_SUCCESS, true},
  };

  std::vector<uint8_t> buf(kReadLen, kSentinel);
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ULONG_PTR info = 0;
    std::fill(buf.begin(), buf.end(), kSentinel);
    ArmRawReadReply(env, kReadLen, tc.reply_status, tc.reply_len, kPayloadFill);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), /*byte_offset=*/100, buf.data(),
                               kReadLen, /*is_write=*/false, &info,
                               tc.poison_sync_iosb),
              tc.expected_status);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(AllBytesEqual(buf, kSentinel));
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(sync_h.get(), kInitialPos));

    bool was_pending = false;
    std::fill(buf.begin(), buf.end(), kSentinel);
    ArmRawReadReply(env, kReadLen, tc.reply_status, tc.reply_len, kPayloadFill);
    EXPECT_EQ(NtAsyncTransferAt(
                  async_h.get(), /*byte_offset=*/100, buf.data(), kReadLen,
                  /*is_write=*/false, timeout_ms, &info,
                  {.poison_iosb = true, .was_pending_out = &was_pending}),
              tc.expected_status);
    EXPECT_TRUE(was_pending);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(AllBytesEqual(buf, kSentinel));
  }

  // Short non-paging read copies [0, 12) and leaves [12, 64) untouched.
  std::fill(buf.begin(), buf.end(), kSentinel);
  ULONG_PTR info = 0;
  ArmRawReadReply(env, kReadLen, STATUS_SUCCESS, 12u, kPayloadFill);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 100, buf.data(), kReadLen,
                             /*is_write=*/false, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{12});
  EXPECT_TRUE(AllBytesEqual(std::vector<uint8_t>(buf.begin(), buf.begin() + 12),
                            kPayloadFill));
  EXPECT_TRUE(AllBytesEqual(std::vector<uint8_t>(buf.begin() + 12, buf.end()),
                            kSentinel));
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 112));

  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_reads_consumed,
              static_cast<int>(std::size(kCases) * 2u + 1u));
  }
  async_h.reset();
  sync_h.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

TEST(PagingAndFcbLockSuite, ReadReplyBogusCurrentByteOffsetIgnored) {
  constexpr LONGLONG kUseFilePointer = -2;
  constexpr LONGLONG kAsyncPos = 17;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"probe.bin", timeout_ms));

  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, L"bogus_rd.bin", kBlockSize,
                                               /*suppress_after_query=*/false,
                                               &sync_h, &async_h));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(async_h.get(), kAsyncPos));

  std::vector<uint8_t> buf(32u, 0xA5u);
  ULONG_PTR info = 0;

  ArmRawReadReply(env, 32u, STATUS_SUCCESS, 20u, 0x11u);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 100, buf.data(), 32u,
                             /*is_write=*/false, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{20});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 120));

  ArmRawReadReply(env, 32u, STATUS_SUCCESS, 32u, 0x22u);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), 200, buf.data(), 32u,
                             /*is_write=*/false, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{32});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 232));

  ArmRawReadReply(env, 16u, STATUS_SUCCESS, 10u, 0x33u);
  ASSERT_EQ(NtSyncTransferAt(sync_h.get(), kUseFilePointer, buf.data(), 16u,
                             /*is_write=*/false, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{10});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 242));

  ArmRawReadReply(env, 32u, STATUS_SUCCESS, 16u, 0x44u);
  ASSERT_EQ(NtAsyncTransferAt(async_h.get(), 300, buf.data(), 32u,
                              /*is_write=*/false, timeout_ms, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(async_h.get(), kAsyncPos));

  // Non-zero Operation.Read.{Flags, DirectLength} are rejected on 0x812
  // without touching the caller buffer or CurrentByteOffset.
  for (const bool set_direct : {false, true}) {
    std::fill(buf.begin(), buf.end(), 0xA5u);
    ArmRawReadReply(env, 32u, STATUS_SUCCESS, 16u, 0x55u, set_direct ? 0u : 1u,
                    set_direct ? 16u : 0u);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), 400, buf.data(), 32u,
                               /*is_write=*/false, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(AllBytesEqual(buf, 0xA5u));
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(sync_h.get(), 242));
  }

  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_reads_consumed, 6);
  }
  async_h.reset();
  sync_h.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

struct SectionFlushProbe {
  std::atomic<bool> fail_paging{false};
  std::atomic<bool> armed{false};
  std::atomic<int> seq{0};
  std::atomic<int> paging_err_hits{0};
  std::atomic<int> paging_ok_hits{0};
  std::atomic<int> last_paging_seq{0};
  std::atomic<int> non_paging_ops{0};
  std::atomic<int> flush_calls{0};
  std::atomic<int> last_flush_seq{0};
  std::atomic<int> paging_at_last_flush{0};
  std::mutex mu;
  std::vector<uint8_t> bytes_at_last_flush;
};

void BlockNewCreatesOnKey(const std::shared_ptr<ControllableFs> &fs,
                          std::wstring norm_key) {
  // Reject subsequent opens (for example, background minifilter probes) so
  // their IRP_MJ_CLEANUP cannot flush or purge the dirty section prematurely.
  fs->SetHook(FsOp::kCreate,
              [key = std::move(norm_key)](const OpContext &ctx, NTSTATUS *st) {
                if (ctx.normalized_path == key) {
                  *st = STATUS_ACCESS_DENIED;
                  return true;
                }
                return false;
              });
}

void ExpectMappedSectionFilled(HANDLE file_handle, DWORD size,
                               uint8_t expected_fill) {
  fstest::core::UniqueHandle check_map(
      ::CreateFileMappingW(file_handle, nullptr, PAGE_READONLY, 0, 0, nullptr));
  ASSERT_TRUE(check_map.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile check_view(
      ::MapViewOfFile(check_map.get(), FILE_MAP_READ, 0, 0, size));
  ASSERT_TRUE(check_view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const auto *mapped = static_cast<const uint8_t *>(check_view.get());
  EXPECT_TRUE(AllBytesEqual(std::vector<uint8_t>(mapped, mapped + size),
                            expected_fill));
}

void UpdateAtomicMax(std::atomic<int> *target, int value) noexcept {
  int current = target->load(std::memory_order_acquire);
  while (current < value && !target->compare_exchange_weak(
                                current, value, std::memory_order_acq_rel,
                                std::memory_order_acquire)) {
  }
}

void InstallSectionFlushWriteHook(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<SectionFlushProbe> &probe, std::wstring norm_key,
    DWORD self_pid, NTSTATUS injected_status, bool count_non_paging_writes) {
  fs->SetHook(FsOp::kWrite, [probe, key = std::move(norm_key), self_pid,
                             injected_status, count_non_paging_writes](
                                const OpContext &ctx, NTSTATUS *st) {
    if (ctx.normalized_path != key || ctx.file_info == nullptr) {
      return false;
    }
    if (ctx.file_info->PagingIo != FALSE) {
      const int order = probe->seq.fetch_add(1, std::memory_order_acq_rel);
      UpdateAtomicMax(&probe->last_paging_seq, order + 1);
      if (probe->fail_paging.load(std::memory_order_acquire)) {
        probe->paging_err_hits.fetch_add(1, std::memory_order_acq_rel);
        *st = injected_status;
        return true;
      }
      probe->paging_ok_hits.fetch_add(1, std::memory_order_acq_rel);
      return false;
    }
    if (count_non_paging_writes &&
        probe->armed.load(std::memory_order_acquire) &&
        ctx.file_info->ProcessId == self_pid) {
      probe->non_paging_ops.fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });
}

void InstallSectionFlushHook(const std::shared_ptr<ControllableFs> &fs,
                             const std::shared_ptr<SectionFlushProbe> &probe,
                             std::wstring node_path, std::wstring norm_key,
                             DWORD self_pid) {
  fs->SetHook(FsOp::kFlush, [fs, probe, node = std::move(node_path),
                             key = std::move(norm_key),
                             self_pid](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path != key || ctx.file_info == nullptr ||
        ctx.file_info->ProcessId != self_pid) {
      return false;
    }
    const int order = probe->seq.fetch_add(1, std::memory_order_acq_rel);
    probe->last_flush_seq.store(order + 1, std::memory_order_release);
    probe->paging_at_last_flush.store(
        probe->paging_ok_hits.load(std::memory_order_acquire),
        std::memory_order_release);
    std::vector<uint8_t> snapshot;
    if (fs->ReadNodeBytes(node, &snapshot)) {
      std::lock_guard<std::mutex> lock(probe->mu);
      probe->bytes_at_last_flush = std::move(snapshot);
    }
    probe->flush_calls.fetch_add(1, std::memory_order_acq_rel);
    return false;
  });
}

TEST(PagingAndFcbLockSuite, ReadFailsWhenSectionFlushPagingWriteFails) {
  constexpr LONGLONG kTargetOffset = static_cast<LONGLONG>(kBlockSize);
  constexpr uint8_t kSeedFill = 0x20u;
  constexpr uint8_t kDirtyFill = 0x77u;
  constexpr uint8_t kBufSentinel = 0xA5u;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\read_flush_err.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const std::vector<uint8_t> seed(kFileSize, kSeedFill);

  for (bool single_thread : {false, true}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create(L"ReadFlushErrVol");
    fs->SeedFile(node_path, seed);
    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    // Declare h before clear_hooks so early assertion exits clear fault
    // injection before IRP_MJ_CLEANUP flushes the handle.
    fstest::core::UniqueHandle h;
    auto probe = std::make_shared<SectionFlushProbe>();
    probe->fail_paging.store(true, std::memory_order_release);
    ScopedClearHooks clear_hooks(fs);
    // Arm the paging-write fault hook before dirtying so the modified page
    // writer cannot silently write back kDirtyFill ahead of ReadFile.
    InstallSectionFlushWriteHook(fs, probe, norm_key, self_pid,
                                 STATUS_DISK_FULL,
                                 /*count_non_paging_writes=*/false);
    fs->SetHook(FsOp::kRead, [probe, norm_key, self_pid](const OpContext &ctx,
                                                         NTSTATUS *) {
      if (probe->armed.load(std::memory_order_acquire) &&
          ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
          ctx.file_info->PagingIo == FALSE &&
          ctx.file_info->ProcessId == self_pid) {
        probe->non_paging_ops.fetch_add(1, std::memory_order_acq_rel);
      }
      return false;
    });

    ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(
        mount.Path(L"read_flush_err.bin"), kDirtyFill, &h));
    BlockNewCreatesOnKey(fs, norm_key);
    ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kTargetOffset));

    std::vector<uint8_t> rd_buf(kBlockSize, kBufSentinel);
    DWORD bytes_read = kBlockSize;
    ::SetLastError(ERROR_SUCCESS);
    probe->armed.store(true, std::memory_order_release);
    const BOOL read_ok =
        ::ReadFile(h.get(), rd_buf.data(), kBlockSize, &bytes_read, nullptr);
    const DWORD err = ::GetLastError();
    probe->armed.store(false, std::memory_order_release);

    EXPECT_EQ(read_ok, FALSE);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_DISK_FULL))
        << fstest::core::FormatWin32Error(err);
    EXPECT_EQ(bytes_read, 0u);
    EXPECT_TRUE(AllBytesEqual(rd_buf, kBufSentinel));
    EXPECT_GE(probe->paging_err_hits.load(std::memory_order_acquire), 1);
    EXPECT_EQ(probe->non_paging_ops.load(std::memory_order_acquire), 0);
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), kTargetOffset));

    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
    EXPECT_EQ(stored, seed);

    // Clear fault injection and confirm the dirty section remained resident and
    // a subsequent ReadFile succeeds.
    probe->fail_paging.store(false, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(
        ExpectMappedSectionFilled(h.get(), kFileSize, kDirtyFill));

    probe->armed.store(true, std::memory_order_release);
    ASSERT_NE(
        ::ReadFile(h.get(), rd_buf.data(), kBlockSize, &bytes_read, nullptr),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    probe->armed.store(false, std::memory_order_release);
    EXPECT_EQ(bytes_read, kBlockSize);
    EXPECT_EQ(probe->non_paging_ops.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(AllBytesEqual(rd_buf, kDirtyFill));

    fs->ClearHooks();
    h.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

TEST(PagingAndFcbLockSuite, WriteFailsWhenSectionFlushPagingWriteFails) {
  constexpr LONGLONG kPatchOffset = static_cast<LONGLONG>(kBlockSize) + 16;
  constexpr DWORD kPatchLen = 64u;
  constexpr uint8_t kSeedFill = 0x20u;
  constexpr uint8_t kDirtyFill = 0x77u;
  constexpr uint8_t kPatchFill = 0x88u;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\write_flush_err.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const std::vector<uint8_t> seed(kFileSize, kSeedFill);
  const std::vector<uint8_t> patch(kPatchLen, kPatchFill);

  for (bool single_thread : {false, true}) {
    SCOPED_TRACE(single_thread ? "single_thread" : "multi_thread");
    auto fs = ControllableFs::Create(L"WriteFlushErrVol");
    fs->SeedFile(node_path, seed);
    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    fstest::core::UniqueHandle h;
    auto probe = std::make_shared<SectionFlushProbe>();
    probe->fail_paging.store(true, std::memory_order_release);
    ScopedClearHooks clear_hooks(fs);
    InstallSectionFlushWriteHook(fs, probe, norm_key, self_pid,
                                 STATUS_DISK_FULL,
                                 /*count_non_paging_writes=*/true);

    ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(
        mount.Path(L"write_flush_err.bin"), kDirtyFill, &h));
    BlockNewCreatesOnKey(fs, norm_key);
    ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(h.get(), kPatchOffset));

    DWORD written = kPatchLen;
    ::SetLastError(ERROR_SUCCESS);
    probe->armed.store(true, std::memory_order_release);
    const BOOL write_ok =
        ::WriteFile(h.get(), patch.data(), kPatchLen, &written, nullptr);
    const DWORD err = ::GetLastError();
    probe->armed.store(false, std::memory_order_release);

    EXPECT_EQ(write_ok, FALSE);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_DISK_FULL))
        << fstest::core::FormatWin32Error(err);
    EXPECT_EQ(written, 0u);
    EXPECT_GE(probe->paging_err_hits.load(std::memory_order_acquire), 1);
    EXPECT_EQ(probe->non_paging_ops.load(std::memory_order_acquire), 0);
    ASSERT_NO_FATAL_FAILURE(AssertCurrentFilePosition(h.get(), kPatchOffset));

    std::vector<uint8_t> stored;
    ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
    EXPECT_EQ(stored, seed);

    // Clear fault injection. Because CcPurgeCacheSection was skipped on the
    // failed flush, the unmapped 0x77u pages must still be resident (including
    // page 1) and the retried WriteFile must flush them before applying patch.
    probe->fail_paging.store(false, std::memory_order_release);
    ASSERT_NO_FATAL_FAILURE(
        ExpectMappedSectionFilled(h.get(), kFileSize, kDirtyFill));

    probe->armed.store(true, std::memory_order_release);
    ASSERT_NE(::WriteFile(h.get(), patch.data(), kPatchLen, &written, nullptr),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    probe->armed.store(false, std::memory_order_release);
    EXPECT_EQ(written, kPatchLen);
    EXPECT_EQ(probe->non_paging_ops.load(std::memory_order_acquire), 1);
    EXPECT_GE(probe->paging_ok_hits.load(std::memory_order_acquire), 1);
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(h.get(), kPatchOffset + kPatchLen));

    std::vector<uint8_t> expected_page1(kBlockSize, kDirtyFill);
    std::fill_n(expected_page1.begin() + 16, kPatchLen, kPatchFill);
    ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
    ASSERT_EQ(stored.size(), static_cast<size_t>(kFileSize));
    EXPECT_EQ(std::vector<uint8_t>(stored.begin() + kBlockSize,
                                   stored.begin() + 2u * kBlockSize),
              expected_page1);

    fs->ClearHooks();
    h.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

void RunFlushUnmappedSuccessCase(const std::shared_ptr<ControllableFs> &fs,
                                 const ScopedMount &mount, DWORD self_pid,
                                 const char *mode_tag) {
  constexpr uint8_t kSeedFill = 0x11u;
  constexpr uint8_t kDirtyFill = 0x55u;
  const std::wstring node_path = L"\\flush_unmapped.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, kSeedFill));

  auto probe = std::make_shared<SectionFlushProbe>();
  ScopedClearHooks clear_hooks(fs);
  InstallSectionFlushWriteHook(fs, probe, norm_key, self_pid, STATUS_SUCCESS,
                               /*count_non_paging_writes=*/false);
  InstallSectionFlushHook(fs, probe, node_path, norm_key, self_pid);

  fstest::core::UniqueHandle h;
  ASSERT_NO_FATAL_FAILURE(
      DirtyUnmappedSection(mount.Path(L"flush_unmapped.bin"), kDirtyFill, &h));
  BlockNewCreatesOnKey(fs, norm_key);

  const int paging_before =
      probe->paging_ok_hits.load(std::memory_order_acquire);
  ASSERT_NE(::FlushFileBuffers(h.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  const int paging_at_flush =
      probe->paging_at_last_flush.load(std::memory_order_acquire);
  std::printf(
      "[  INFO    ] flush_unmapped (%s): paging_before=%d "
      "paging_at_flush=%d\n",
      mode_tag, paging_before, paging_at_flush);
  EXPECT_EQ(probe->flush_calls.load(std::memory_order_acquire), 1);
  EXPECT_GE(paging_at_flush, 1);
  EXPECT_LT(probe->last_paging_seq.load(std::memory_order_acquire),
            probe->last_flush_seq.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(probe->mu);
    EXPECT_EQ(probe->bytes_at_last_flush.size(),
              static_cast<size_t>(kFileSize));
    EXPECT_TRUE(AllBytesEqual(probe->bytes_at_last_flush, kDirtyFill));
  }
}

void RunFlushUnmappedFailureCase(const std::shared_ptr<ControllableFs> &fs,
                                 const ScopedMount &mount, DWORD self_pid) {
  constexpr uint8_t kSeedFill = 0x20u;
  constexpr uint8_t kDirtyFill = 0x66u;
  const std::wstring node_path = L"\\flush_unmapped_err.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  const std::vector<uint8_t> seed(kFileSize, kSeedFill);
  fs->SeedFile(node_path, seed);

  fstest::core::UniqueHandle h;
  auto probe = std::make_shared<SectionFlushProbe>();
  probe->fail_paging.store(true, std::memory_order_release);
  ScopedClearHooks clear_hooks(fs);
  InstallSectionFlushWriteHook(fs, probe, norm_key, self_pid, STATUS_DISK_FULL,
                               /*count_non_paging_writes=*/false);
  InstallSectionFlushHook(fs, probe, node_path, norm_key, self_pid);

  ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(
      mount.Path(L"flush_unmapped_err.bin"), kDirtyFill, &h));
  BlockNewCreatesOnKey(fs, norm_key);

  ::SetLastError(ERROR_SUCCESS);
  const BOOL flush_ok = ::FlushFileBuffers(h.get());
  const DWORD err = ::GetLastError();
  EXPECT_EQ(flush_ok, FALSE);
  EXPECT_EQ(err, static_cast<DWORD>(ERROR_DISK_FULL))
      << fstest::core::FormatWin32Error(err);
  EXPECT_GE(probe->paging_err_hits.load(std::memory_order_acquire), 1);
  EXPECT_EQ(probe->flush_calls.load(std::memory_order_acquire), 0);

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  EXPECT_EQ(stored, seed);

  // Clear fault injection: dirty pages stay resident and a retry flush writes
  // them out before invoking the backend FlushFileBuffers callback.
  probe->fail_paging.store(false, std::memory_order_release);
  ASSERT_NO_FATAL_FAILURE(
      ExpectMappedSectionFilled(h.get(), kFileSize, kDirtyFill));

  ASSERT_NE(::FlushFileBuffers(h.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(probe->flush_calls.load(std::memory_order_acquire), 1);
  {
    std::lock_guard<std::mutex> lock(probe->mu);
    EXPECT_EQ(probe->bytes_at_last_flush.size(),
              static_cast<size_t>(kFileSize));
    EXPECT_TRUE(AllBytesEqual(probe->bytes_at_last_flush, kDirtyFill));
  }
}

void RunFlushStillMappedCase(const std::shared_ptr<ControllableFs> &fs,
                             const ScopedMount &mount, DWORD self_pid,
                             const char *mode_tag) {
  constexpr uint8_t kSeedFill = 0x30u;
  constexpr uint8_t kDirtyFill = 0x77u;
  const std::wstring node_path = L"\\flush_still_mapped.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, kSeedFill));

  auto probe = std::make_shared<SectionFlushProbe>();
  ScopedClearHooks clear_hooks(fs);
  InstallSectionFlushWriteHook(fs, probe, norm_key, self_pid, STATUS_SUCCESS,
                               /*count_non_paging_writes=*/false);
  InstallSectionFlushHook(fs, probe, node_path, norm_key, self_pid);

  fstest::core::UniqueHandle h(
      ::CreateFileW(mount.Path(L"flush_still_mapped.bin").c_str(),
                    GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle sec(::CreateFileMappingW(
      h.get(), nullptr, PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(sec.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueViewOfFile view(::MapViewOfFile(
      sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(view.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  BlockNewCreatesOnKey(fs, norm_key);

  std::memset(view.get(), kDirtyFill, kFileSize);
  ASSERT_NE(::FlushFileBuffers(h.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(probe->flush_calls.load(std::memory_order_acquire), 1);

  // Record observed OS behavior for a still-mapped dirty view without asserting
  // a paging write count: CcFlushCache does not harvest dirty bits held solely
  // in active process PTEs (callers use FlushViewOfFile or unmap), though
  // working-set trimming can transfer them asynchronously.
  const int mapped_paging =
      probe->paging_at_last_flush.load(std::memory_order_acquire);
  size_t dirty_bytes_at_flush = 0;
  {
    std::lock_guard<std::mutex> lock(probe->mu);
    dirty_bytes_at_flush = static_cast<size_t>(
        std::count(probe->bytes_at_last_flush.begin(),
                   probe->bytes_at_last_flush.end(), kDirtyFill));
  }
  const std::string prop_prefix = std::string("still_mapped_") + mode_tag;
  ::testing::Test::RecordProperty(prop_prefix + "_paging_writes",
                                  std::to_string(mapped_paging));
  ::testing::Test::RecordProperty(prop_prefix + "_dirty_bytes",
                                  std::to_string(dirty_bytes_at_flush));
  std::printf(
      "[  INFO    ] flush_still_mapped (%s): paging_at_flush=%d "
      "dirty_bytes_at_flush=%lu/%lu\n",
      mode_tag, mapped_paging, static_cast<unsigned long>(dirty_bytes_at_flush),
      static_cast<unsigned long>(kFileSize));

  const auto *mapped = static_cast<const uint8_t *>(view.get());
  EXPECT_TRUE(AllBytesEqual(std::vector<uint8_t>(mapped, mapped + kFileSize),
                            kDirtyFill));

  // Unmapping transfers dirty PTE bits to the section; the next
  // FlushFileBuffers must push all dirty bytes before the backend flush.
  view.reset();
  sec.reset();
  ASSERT_NE(::FlushFileBuffers(h.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(probe->flush_calls.load(std::memory_order_acquire), 2);
  {
    std::lock_guard<std::mutex> lock(probe->mu);
    EXPECT_EQ(probe->bytes_at_last_flush.size(),
              static_cast<size_t>(kFileSize));
    EXPECT_TRUE(AllBytesEqual(probe->bytes_at_last_flush, kDirtyFill));
  }
}

TEST(PagingAndFcbLockSuite,
     FlushFileBuffersFlushesDirtyUnmappedSectionBeforeBackendFlush) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();

  for (bool single_thread : {false, true}) {
    const char *mode_tag = single_thread ? "single_thread" : "multi_thread";
    SCOPED_TRACE(mode_tag);
    auto fs = ControllableFs::Create(L"FlushSectionVol");
    MountConfig cfg;
    cfg.single_thread = single_thread;
    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    ASSERT_NO_FATAL_FAILURE(
        RunFlushUnmappedSuccessCase(fs, mount, self_pid, mode_tag));
    ASSERT_NO_FATAL_FAILURE(RunFlushUnmappedFailureCase(fs, mount, self_pid));
    ASSERT_NO_FATAL_FAILURE(
        RunFlushStillMappedCase(fs, mount, self_pid, mode_tag));

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

TEST(PagingAndFcbLockSuite,
     FlushFileBuffersOnDirectorySucceedsWithoutSectionFlush) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring dir_key = ControllableFs::NormalizeKey(L"\\flush_dir");

  auto fs = ControllableFs::Create(L"FlushDirVol");
  fs->SeedDirectory(L"\\flush_dir");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto dir_writes = std::make_shared<std::atomic<int>>(0);
  auto dir_flushes = std::make_shared<std::atomic<int>>(0);
  auto saw_is_dir = std::make_shared<std::atomic<bool>>(false);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kWrite,
              [dir_key, dir_writes](const OpContext &ctx, NTSTATUS *) {
                if (ctx.normalized_path == dir_key) {
                  dir_writes->fetch_add(1, std::memory_order_acq_rel);
                }
                return false;
              });
  fs->SetHook(FsOp::kFlush, [dir_key, self_pid, dir_flushes, saw_is_dir](
                                const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == dir_key && ctx.file_info != nullptr &&
        ctx.file_info->ProcessId == self_pid) {
      if (ctx.file_info->IsDirectory != FALSE) {
        saw_is_dir->store(true, std::memory_order_release);
      }
      dir_flushes->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  fstest::core::UniqueHandle dir_h(::CreateFileW(
      mount.Path(L"flush_dir").c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(dir_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_NE(::FlushFileBuffers(dir_h.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(dir_flushes->load(std::memory_order_acquire), 1);
  EXPECT_TRUE(saw_is_dir->load(std::memory_order_acquire));
  EXPECT_EQ(dir_writes->load(std::memory_order_acquire), 0);

  dir_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(PagingAndFcbLockSuite, FlushFileBuffersOnUnmountingFileHandleFails) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\unmount_flush_handle.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  // Use a distinct file for the concurrent flush worker so a flush already
  // pulled by dokan3.dll before FSCTL_EVENT_RELEASE cannot increment h's
  // post-release callback counter after ReleasePendingIrp cancels the IRP.
  const std::wstring race_node_path = L"\\unmount_flush_race.bin";
  const std::wstring race_key = ControllableFs::NormalizeKey(race_node_path);

  auto fs = ControllableFs::Create(L"UnmountFlushHandleVol");
  fs->SeedFile(node_path, std::vector<uint8_t>(kBlockSize, 0x42u));
  fs->SeedFile(race_node_path, std::vector<uint8_t>(kBlockSize, 0x43u));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  auto disk_open = OpenNtObject(
      KernelDeviceToNtPath(device_name), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(disk_open.ok()) << fstest::core::FormatNtStatus(disk_open.status);
  fstest::core::UniqueHandle disk_h = std::move(*disk_open.value);

  const std::wstring path = mount.Path(L"unmount_flush_handle.bin");
  const std::wstring race_path = mount.Path(L"unmount_flush_race.bin");
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << fstest::core::FormatWin32Error(::GetLastError());
  auto race_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(race_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(race_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto fail_flush = std::make_shared<std::atomic<bool>>(false);
  auto flush_hits = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kFlush, [norm_key, race_key, self_pid, fail_flush,
                             flush_hits](const OpContext &ctx, NTSTATUS *st) {
    if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid) {
      return false;
    }
    if (ctx.normalized_path == norm_key) {
      flush_hits->fetch_add(1, std::memory_order_acq_rel);
    } else if (ctx.normalized_path != race_key) {
      return false;
    }
    if (fail_flush->load(std::memory_order_acquire)) {
      *st = STATUS_IO_DEVICE_ERROR;
      return true;
    }
    return false;
  });

  // Baseline: flush succeeds while mounted and reaches the backend.
  ASSERT_NE(::FlushFileBuffers(h.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  EXPECT_EQ(flush_hits->load(std::memory_order_acquire), 1);

  // Return STATUS_IO_DEVICE_ERROR for every flush that reaches user mode while
  // racing FSCTL_EVENT_RELEASE so any spurious STATUS_SUCCESS short-circuit in
  // the DokanDispatchMajorFunction -> DokanDispatchFlush DokanCheckCCB window
  // is caught immediately (post-release calls are also rejected by
  // DokanDispatchMajorFunction's IsUnmountPending check).
  fail_flush->store(true, std::memory_order_release);
  ::SetLastError(ERROR_SUCCESS);
  ASSERT_EQ(::FlushFileBuffers(h.get()), FALSE);
  ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_DEVICE));

  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto unexpected_ok = std::make_shared<std::atomic<int>>(0);
  auto started = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(started->valid());

  ScopedWorker race_worker(timeout_ms);
  RaceStopGuard stop_guard{nullptr, stop};
  ASSERT_TRUE(race_worker.Start([race_h, stop, unexpected_ok, started]() {
    bool signaled = false;
    while (!stop->load(std::memory_order_acquire)) {
      if (::FlushFileBuffers(race_h->get()) != FALSE) {
        unexpected_ok->fetch_add(1, std::memory_order_acq_rel);
      }
      if (!signaled) {
        signaled = true;
        ::SetEvent(started->get());
      }
    }
  }));
  ASSERT_EQ(::WaitForSingleObject(started->get(), timeout_ms), WAIT_OBJECT_0);

  const FsctlOutcome release_out = SendFsctlBounded(
      disk_h.get(), FSCTL_EVENT_RELEASE, nullptr, 0, nullptr, 0, timeout_ms);
  stop->store(true, std::memory_order_release);
  ASSERT_TRUE(race_worker.Join(timeout_ms));
  ASSERT_TRUE(release_out.succeeded_strict())
      << "timed_out=" << release_out.timed_out
      << " status=" << fstest::core::FormatNtStatus(release_out.status);
  EXPECT_EQ(unexpected_ok->load(std::memory_order_acquire), 0);

  // With the writable file handle still open after FSCTL_EVENT_RELEASE, both
  // FlushFileBuffers and NtFlushBuffersFile must fail with
  // STATUS_NO_SUCH_DEVICE without dispatching to user mode.
  const int hits_before = flush_hits->load(std::memory_order_acquire);
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtFlushBuffersFile, nullptr);
  ASSERT_NE(ntdll.RtlNtStatusToDosError, nullptr);

  ::SetLastError(ERROR_SUCCESS);
  const BOOL post_ok = ::FlushFileBuffers(h.get());
  const DWORD post_err = ::GetLastError();
  EXPECT_EQ(post_ok, FALSE);
  EXPECT_EQ(post_err, ntdll.RtlNtStatusToDosError(STATUS_NO_SUCH_DEVICE))
      << fstest::core::FormatWin32Error(post_err);

  fstest::nt::IoStatusBlock iosb{};
  const NTSTATUS nt_st = ntdll.NtFlushBuffersFile(h.get(), &iosb);
  EXPECT_EQ(nt_st, STATUS_NO_SUCH_DEVICE)
      << fstest::core::FormatNtStatus(nt_st);
  EXPECT_EQ(flush_hits->load(std::memory_order_acquire), hits_before);

  race_h->reset();
  h.reset();
  disk_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct DeferredWriteSectionHandles {
  std::shared_ptr<fstest::core::UniqueHandle> map_h;
  std::shared_ptr<fstest::core::UniqueHandle> write_h;
  std::shared_ptr<fstest::core::UniqueHandle> probe_h;
  fstest::core::UniqueHandle sec;
  fstest::core::UniqueViewOfFile view;
  bool locked = false;

  DeferredWriteSectionHandles() = default;
  DeferredWriteSectionHandles(const DeferredWriteSectionHandles &) = delete;
  DeferredWriteSectionHandles &operator=(const DeferredWriteSectionHandles &) =
      delete;
  ~DeferredWriteSectionHandles() { Unmap(); }

  void Unmap() noexcept {
    if (locked && view.valid()) {
      static_cast<void>(::VirtualUnlock(view.get(), kFileSize));
    }
    locked = false;
    view.reset();
    sec.reset();
  }
};

void OpenMappedFileForDeferredWrite(const std::wstring &file_path,
                                    uint8_t dirty_fill,
                                    DeferredWriteSectionHandles *out) {
  out->map_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(out->map_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  out->write_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(out->write_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  out->probe_h = std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
      file_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(out->probe_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  out->sec.reset(::CreateFileMappingW(out->map_h->get(), nullptr,
                                      PAGE_READWRITE, 0, kFileSize, nullptr));
  ASSERT_TRUE(out->sec.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  out->view.reset(::MapViewOfFile(
      out->sec.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFileSize));
  ASSERT_TRUE(out->view.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  // Fault in and dirty all pages while the pull thread is free, then pin them
  // in the working set (best effort) so dirty bits stay in active PTEs until
  // Unmap() transfers them to DataSectionObject after W1 parks.
  std::memset(out->view.get(), dirty_fill, kFileSize);
  out->locked = ::VirtualLock(out->view.get(), kFileSize) != FALSE;
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(
      out->write_h->get(), static_cast<LONGLONG>(kFileSize)));
}

// Polls in-kernel FileNameInformation (which acquires Fcb->MainResource RO
// without dispatching to user mode) until it stays blocked for 150 ms, proving
// another thread currently holds Fcb->MainResource RW.
bool WaitForMainResourceExclusiveHold(
    const std::shared_ptr<fstest::core::UniqueHandle> &probe_h,
    HANDLE abort_event, DWORD wait_ms, ScopedWorker *probe_worker,
    std::shared_ptr<QueryWaitResult> *q_out) {
  constexpr DWORD kProbeBlockMs = 150u;
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  while (::GetTickCount64() < deadline) {
    if (abort_event != nullptr &&
        ::WaitForSingleObject(abort_event, 0u) == WAIT_OBJECT_0) {
      return false;
    }
    auto q = std::make_shared<QueryWaitResult>();
    if (!q->Init() ||
        !probe_worker->Start([probe_h, q] { RunTimedNameQuery(probe_h, q); }) ||
        ::WaitForSingleObject(q->started.get(), wait_ms) != WAIT_OBJECT_0) {
      return false;
    }
    if (::WaitForSingleObject(q->done.get(), kProbeBlockMs) == WAIT_TIMEOUT) {
      *q_out = std::move(q);
      return true;
    }
    if (!probe_worker->Join(wait_ms)) {
      return false;
    }
    WaitBoundedMs(10u);
  }
  return false;
}

struct DeferredWriteGateState {
  std::shared_ptr<CallbackGate> w1_gate;
  std::shared_ptr<CallbackGate> pw_gate;
  std::shared_ptr<CallbackGate> trunc_gate;
  std::atomic<bool> arm_w1{false};
  std::atomic<bool> w1_parked{false};
  std::atomic<bool> arm_pw{false};
  std::atomic<bool> pw_parked{false};
  std::atomic<bool> trunc_parked{false};
  std::atomic<bool> suppress_info{false};
  std::atomic<int> paging_writes{0};

  bool Init(const std::shared_ptr<ControllableFs> &fs, DWORD safety_ms,
            bool with_trunc_gate) {
    w1_gate = CallbackGate::Create(safety_ms);
    pw_gate = CallbackGate::Create(safety_ms);
    if (!w1_gate->valid() || !pw_gate->valid()) {
      return false;
    }
    fs->TrackGate(w1_gate);
    fs->TrackGate(pw_gate);
    if (with_trunc_gate) {
      trunc_gate = CallbackGate::Create(safety_ms);
      if (!trunc_gate->valid()) {
        return false;
      }
      fs->TrackGate(trunc_gate);
    }
    return true;
  }
};

void InstallDeferredWriteHooks(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<DeferredWriteGateState> &state,
    const std::wstring &norm_key, DWORD self_pid) {
  // Reject external scanner opens during setup so a later background
  // IRP_MJ_CLEANUP cannot flush the dirty section ahead of the test's flush.
  // Callers replace this hook after OpenMappedFileForDeferredWrite returns.
  fs->SetHook(FsOp::kCreate, [norm_key, self_pid](const OpContext &ctx,
                                                  NTSTATUS *st) {
    if (ctx.normalized_path == norm_key &&
        (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid)) {
      *st = STATUS_ACCESS_DENIED;
      return true;
    }
    return false;
  });
  fs->SetHook(FsOp::kWrite, [state, norm_key, self_pid](const OpContext &ctx,
                                                        NTSTATUS *) {
    if (ctx.normalized_path != norm_key || ctx.file_info == nullptr) {
      return false;
    }
    if (ctx.file_info->PagingIo != FALSE) {
      state->paging_writes.fetch_add(1, std::memory_order_acq_rel);
      if (state->arm_pw.load(std::memory_order_acquire) &&
          !state->pw_parked.exchange(true, std::memory_order_acq_rel)) {
        state->pw_gate->Enter();
      }
      return false;
    }
    if (state->arm_w1.load(std::memory_order_acquire) &&
        ctx.file_info->ProcessId == self_pid &&
        ctx.offset == static_cast<int64_t>(kFileSize) &&
        ctx.length == kBlockSize &&
        !state->w1_parked.exchange(true, std::memory_order_acq_rel)) {
      state->w1_gate->Enter();
    }
    return false;
  });
  fs->SetHook(FsOp::kGetFileInfo,
              [state, norm_key](const OpContext &ctx, NTSTATUS *st) {
                if (state->suppress_info.load(std::memory_order_acquire) &&
                    ctx.normalized_path == norm_key) {
                  *st = STATUS_NOT_IMPLEMENTED;
                  return true;
                }
                return false;
              });
}

struct SyncWriteOutcome {
  fstest::core::UniqueHandle done;
  std::atomic<bool> ok{false};
  std::atomic<DWORD> err{ERROR_SUCCESS};
  std::atomic<DWORD> written{0};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

bool StartExtendingWriteWorker(
    ScopedWorker *worker,
    const std::shared_ptr<fstest::core::UniqueHandle> &write_h, uint8_t fill,
    const std::shared_ptr<SyncWriteOutcome> &out) {
  return worker->Start([write_h, fill, out] {
    const std::vector<uint8_t> payload(kBlockSize, fill);
    DWORD written = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::WriteFile(write_h->get(), payload.data(), kBlockSize,
                                &written, nullptr);
    const DWORD err = ok != FALSE ? ERROR_SUCCESS : ::GetLastError();
    out->written.store(written, std::memory_order_release);
    out->err.store(err, std::memory_order_release);
    out->ok.store(ok != FALSE, std::memory_order_release);
    ::SetEvent(out->done.get());
  });
}

// Verifies a SingleThread=TRUE mount does not stall its sole pull/reply thread
// when an extending non-paging write reply arrives while FlushFileBuffers holds
// Fcb->MainResource RW inside CcFlushCache waiting on a dirty-section paging
// write. Both operations must finish well below the 15 s IrpTimeout floor, and
// the deferred write must update CurrentByteOffset and emit
// FILE_NOTIFY_CHANGE_SIZE only after MainResource RW is released.
TEST(PagingAndFcbLockSuite,
     SingleThreadExtendingWriteReplyDoesNotStallSectionFlush) {
  constexpr uint8_t kSeedFill = 0x11u;
  constexpr uint8_t kDirtyFill = 0x55u;
  constexpr uint8_t kExtendFill = 0xAAu;
  constexpr DWORD kProbeWaitMs = 5000u;
  constexpr DWORD kDeferWaitMs = 8000u;
  constexpr ULONGLONG kMaxElapsedMs = 10000u;
  constexpr LONGLONG kExpectedEnd =
      static_cast<LONGLONG>(kFileSize) + static_cast<LONGLONG>(kBlockSize);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  // Leave headroom past DOKAN_IRP_PENDING_TIMEOUT (15 s) + DOKAN_CHECK_INTERVAL
  // (5 s) so workers still join cleanly if a fault-injected OOM triggers the
  // synchronous fallback.
  const DWORD join_ms = (std::max)(timeout_ms, DWORD{30000});
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\watch\\defer_flush.bin";
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);

  auto fs = ControllableFs::Create(L"DeferWriteFlushVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, kSeedFill));
  MountConfig cfg;
  cfg.single_thread = true;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto state = std::make_shared<DeferredWriteGateState>();
  ASSERT_TRUE(state->Init(fs, ClampGateSafetyTimeoutMs(timeout_ms),
                          /*with_trunc_gate=*/false));
  DeferredWriteSectionHandles handles;
  ScopedClearHooks clear_hooks(fs);
  InstallDeferredWriteHooks(fs, state, norm_key, self_pid);

  ASSERT_NO_FATAL_FAILURE(OpenMappedFileForDeferredWrite(
      mount.Path(L"watch\\defer_flush.bin"), kDirtyFill, &handles));
  BlockNewCreatesOnKey(fs, norm_key);

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(
      mount.Path(L"watch"), FILE_NOTIFY_CHANGE_SIZE, &size_dir, &size_watch));

  auto w1_out = std::make_shared<SyncWriteOutcome>();
  auto flush_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto flush_ok = std::make_shared<std::atomic<bool>>(false);
  auto flush_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  ASSERT_TRUE(w1_out->Init() && flush_done->valid());

  ScopedWorker w1_worker(join_ms);
  ScopedWorker flush_worker(join_ms);
  ScopedWorker probe_worker(join_ms);
  GateReleaseGuard release_w1(state->w1_gate);
  GateReleaseGuard release_pw(state->pw_gate);

  // 1. Park extending write W1 [64 KiB, 68 KiB) on the sole pull thread while
  //    the dirty [0, 64 KiB) view stays mapped (disjoint from W1's flush
  //    range).
  state->arm_w1.store(true, std::memory_order_release);
  ASSERT_TRUE(StartExtendingWriteWorker(&w1_worker, handles.write_h,
                                        kExtendFill, w1_out));
  ASSERT_TRUE(state->w1_gate->WaitForEntries(1, timeout_ms));
  ASSERT_EQ(state->paging_writes.load(std::memory_order_acquire), 0);

  // 2. Unmap to transfer dirty PTE bits onto DataSectionObject, then start
  //    FlushFileBuffers on a separate handle so DokanFlushAndPurgeFcbRange
  //    holds MainResource RW while queueing the paging write.
  state->arm_pw.store(true, std::memory_order_release);
  handles.Unmap();
  ASSERT_TRUE(
      flush_worker.Start([h = handles.map_h, flush_ok, flush_err, flush_done] {
        ::SetLastError(ERROR_SUCCESS);
        const BOOL ok = ::FlushFileBuffers(h->get());
        flush_err->store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                         std::memory_order_release);
        flush_ok->store(ok != FALSE, std::memory_order_release);
        ::SetEvent(flush_done->get());
      }));
  std::shared_ptr<QueryWaitResult> q_probe;
  ASSERT_TRUE(WaitForMainResourceExclusiveHold(handles.probe_h,
                                               flush_done->get(), kProbeWaitMs,
                                               &probe_worker, &q_probe))
      << "FlushFileBuffers did not hold MainResource RW across paging write";

  // 3. Suppress FileStandardInformation refreshes from background minifilters
  //    so cached FileSize cannot jump to 68 KiB ahead of the deferred worker
  //    (#1555), then release W1. On SingleThread=TRUE, the paging write can
  //    reach pw_gate only if W1's reply deferred instead of blocking.
  state->suppress_info.store(true, std::memory_order_release);
  const ULONGLONG t0 = ::GetTickCount64();
  state->w1_gate->ReleaseAll();
  ASSERT_TRUE(state->pw_gate->WaitForEntries(1, kDeferWaitMs))
      << "Single pull thread stalled completing contended extending write";

  // While the paging write stays parked under MainResource RW, W1's IRP and
  // SIZE notification must both remain deferred.
  EXPECT_EQ(::WaitForSingleObject(w1_out->done.get(), 50u), WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(q_probe->done.get(), 0u), WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(size_watch.req->event.get(), 0u),
            WAIT_TIMEOUT);

  state->pw_gate->ReleaseAll();
  ASSERT_TRUE(flush_worker.Join(join_ms));
  ASSERT_TRUE(w1_worker.Join(join_ms));
  ASSERT_TRUE(probe_worker.Join(join_ms));
  const ULONGLONG elapsed_ms = ::GetTickCount64() - t0;

  EXPECT_LT(elapsed_ms, kMaxElapsedMs);
  EXPECT_TRUE(flush_ok->load(std::memory_order_acquire))
      << fstest::core::FormatWin32Error(
             flush_err->load(std::memory_order_acquire));
  EXPECT_EQ(flush_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_TRUE(w1_out->ok.load(std::memory_order_acquire))
      << fstest::core::FormatWin32Error(
             w1_out->err.load(std::memory_order_acquire));
  EXPECT_EQ(w1_out->written.load(std::memory_order_acquire), kBlockSize);
  EXPECT_EQ(q_probe->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             q_probe->status.load(std::memory_order_acquire));
  EXPECT_EQ(state->w1_gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(state->pw_gate->SafetyTimeoutCount(), 0);

  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(handles.write_h->get(), kExpectedEnd));
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir.get(), &size_watch, timeout_ms, L"defer_flush.bin",
      "deferred extending write emits FILE_NOTIFY_CHANGE_SIZE"));
  state->suppress_info.store(false, std::memory_order_release);

  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(node_path, &stored));
  ASSERT_EQ(stored.size(), static_cast<size_t>(kExpectedEnd));
  EXPECT_TRUE(AllBytesEqual(
      std::vector<uint8_t>(stored.begin(), stored.begin() + kFileSize),
      kDirtyFill));
  EXPECT_TRUE(AllBytesEqual(
      std::vector<uint8_t>(stored.begin() + kFileSize, stored.end()),
      kExtendFill));

  size_dir.reset();
  fs->ClearHooks();
  handles.probe_h.reset();
  handles.write_h.reset();
  handles.map_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

enum class DeferredTruncateKind {
  kCreateAlways,
  kFileOverwrite,
  kSetEndOfFile,
  kSetAllocationSize,
};

struct TruncateOutcome {
  fstest::core::UniqueHandle done;
  std::atomic<bool> ok{false};
  std::atomic<DWORD> win32_err{ERROR_SUCCESS};
  std::atomic<NTSTATUS> nt_status{STATUS_SUCCESS};

  bool Init() {
    done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return done.valid();
  }
};

void ExecuteDeferredTruncate(DeferredTruncateKind kind,
                             const std::wstring &file_path, HANDLE map_h,
                             fstest::core::UniqueHandle *trunc_h,
                             TruncateOutcome *out) {
  ::SetLastError(ERROR_SUCCESS);
  bool ok = false;
  DWORD win32_err = ERROR_SUCCESS;
  NTSTATUS nt_status = STATUS_SUCCESS;
  if (kind == DeferredTruncateKind::kSetEndOfFile) {
    // Issue a single FileEndOfFileInformation IRP; Win32 SetEndOfFile follows
    // it with FileAllocationInformation(0), which would run after W1 completed
    // and shrink the reconciled cached FileSize back to 0.
    const auto res = fstest::core::SetEndOfFileNt(map_h, 0);
    ok = res.ok();
    nt_status = res.status;
  } else if (kind == DeferredTruncateKind::kSetAllocationSize) {
    // Covers the FileAllocationInformation(0) shrink path emitted by Win32
    // CreateFileW(TRUNCATE_EXISTING) on Windows 11.
    const auto res = fstest::core::SetAllocationSizeNt(map_h, 0);
    ok = res.ok();
    nt_status = res.status;
  } else if (kind == DeferredTruncateKind::kFileOverwrite) {
    // Issue a genuine IRP_MJ_CREATE with FILE_OVERWRITE; Win32
    // CreateFileW(TRUNCATE_EXISTING) emits FILE_OPEN +
    // FileAllocationInformation(0) on Windows 11, bypassing
    // DokanCompleteCreate's overwrite path.
    constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                                fstest::nt::kFileSynchronousIoNonalert;
    auto res = fstest::core::NtCreateFilePath(
        fstest::core::VerbatimToNtPath(file_path),
        FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, kShareAll,
        fstest::nt::kFileOverwrite, kSyncFile);
    ok = res.ok();
    nt_status = res.status;
    if (ok) {
      *trunc_h = std::move(*res.value);
    }
  } else {
    trunc_h->reset(::CreateFileW(file_path.c_str(), GENERIC_WRITE, kShareAll,
                                 nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                 nullptr));
    ok = trunc_h->valid();
    win32_err = ok ? ERROR_SUCCESS : ::GetLastError();
  }
  out->win32_err.store(win32_err, std::memory_order_release);
  out->nt_status.store(nt_status, std::memory_order_release);
  out->ok.store(ok, std::memory_order_release);
  ::SetEvent(out->done.get());
}

void InstallTruncateGateHooks(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<DeferredWriteGateState> &state,
    const std::wstring &norm_key, DWORD self_pid, DeferredTruncateKind kind) {
  if (kind == DeferredTruncateKind::kSetEndOfFile ||
      kind == DeferredTruncateKind::kSetAllocationSize) {
    BlockNewCreatesOnKey(fs, norm_key);
    const FsOp set_op = (kind == DeferredTruncateKind::kSetEndOfFile)
                            ? FsOp::kSetEndOfFile
                            : FsOp::kSetAllocationSize;
    fs->SetHook(
        set_op, [state, norm_key, self_pid](const OpContext &ctx, NTSTATUS *) {
          if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
              ctx.file_info->ProcessId == self_pid &&
              ctx.file_info->PagingIo == FALSE &&
              !state->trunc_parked.exchange(true, std::memory_order_acq_rel)) {
            state->trunc_gate->Enter();
          }
          return false;
        });
    return;
  }
  fs->SetHook(
      FsOp::kCreate, [norm_key, self_pid](const OpContext &ctx, NTSTATUS *st) {
        if (ctx.normalized_path != norm_key) {
          return false;
        }
        if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
            !IsDestructiveCreateDisposition(ctx.create_disposition)) {
          *st = STATUS_ACCESS_DENIED;
          return true;
        }
        return false;
      });
  fs->SetHook(FsOp::kPostCreate, [state, norm_key, self_pid](
                                     const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
        ctx.file_info->ProcessId == self_pid &&
        IsDestructiveCreateDisposition(ctx.create_disposition) &&
        !state->trunc_parked.exchange(true, std::memory_order_acq_rel)) {
      state->trunc_gate->Enter();
    }
    return false;
  });
}

void RunDeferredWriteVsTruncateCase(const std::shared_ptr<ControllableFs> &fs,
                                    const ScopedMount &mount,
                                    const std::wstring &leaf,
                                    DeferredTruncateKind kind, DWORD timeout_ms,
                                    DWORD neg_ms) {
  constexpr uint8_t kSeedFill = 0x22u;
  constexpr uint8_t kDirtyFill = 0x44u;
  constexpr uint8_t kExtendFill = 0x88u;
  constexpr DWORD kProbeLen = 512u;
  constexpr DWORD kProbeWaitMs = 5000u;
  constexpr DWORD kDeferWaitMs = 8000u;
  constexpr LONGLONG kExpectedEnd =
      static_cast<LONGLONG>(kFileSize) + static_cast<LONGLONG>(kBlockSize);
  const DWORD join_ms = (std::max)(timeout_ms, DWORD{30000});
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\watch\\" + leaf;
  const std::wstring file_path = mount.Path(L"watch\\" + leaf);
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  fs->SeedFile(node_path, std::vector<uint8_t>(kFileSize, kSeedFill));

  auto state = std::make_shared<DeferredWriteGateState>();
  ASSERT_TRUE(state->Init(fs, ClampGateSafetyTimeoutMs(timeout_ms),
                          /*with_trunc_gate=*/true));
  DeferredWriteSectionHandles handles;
  auto trunc_h = std::make_shared<fstest::core::UniqueHandle>();
  ScopedClearHooks clear_hooks(fs);
  InstallDeferredWriteHooks(fs, state, norm_key, self_pid);

  ASSERT_NO_FATAL_FAILURE(
      OpenMappedFileForDeferredWrite(file_path, kDirtyFill, &handles));
  InstallTruncateGateHooks(fs, state, norm_key, self_pid, kind);

  auto w1_out = std::make_shared<SyncWriteOutcome>();
  auto trunc_out = std::make_shared<TruncateOutcome>();
  ASSERT_TRUE(w1_out->Init() && trunc_out->Init());

  {
    ScopedWorker w1_worker(join_ms);
    ScopedWorker trunc_worker(join_ms);
    ScopedWorker probe_worker(join_ms);
    GateReleaseGuard release_w1(state->w1_gate);
    GateReleaseGuard release_pw(state->pw_gate);
    GateReleaseGuard release_trunc(state->trunc_gate);

    // Park at most 2 callbacks concurrently (w1_gate + pw_gate) so 2-vCPU
    // guests (DOKAN_MAIN_PULL_THREAD_COUNT_MIN == 2) never starve pull threads.
    state->arm_w1.store(true, std::memory_order_release);
    ASSERT_TRUE(StartExtendingWriteWorker(&w1_worker, handles.write_h,
                                          kExtendFill, w1_out));
    ASSERT_TRUE(state->w1_gate->WaitForEntries(1, timeout_ms));
    ASSERT_EQ(state->paging_writes.load(std::memory_order_acquire), 0);

    state->arm_pw.store(true, std::memory_order_release);
    handles.Unmap();
    ASSERT_TRUE(trunc_worker.Start(
        [kind, file_path, map_h = handles.map_h, trunc_h, trunc_out] {
          ExecuteDeferredTruncate(kind, file_path, map_h->get(), trunc_h.get(),
                                  trunc_out.get());
        }));

    // Both DokanPrepareAndAdmitCreate and DokanDispatchSetSizeInformation hold
    // MainResource RW continuously across the checked section flush and
    // PendingOverwriteCount admission.
    ASSERT_TRUE(state->pw_gate->WaitForEntries(1, kDeferWaitMs))
        << "trunc_done="
        << (::WaitForSingleObject(trunc_out->done.get(), 0u) == WAIT_OBJECT_0)
        << " trunc_ok=" << trunc_out->ok.load(std::memory_order_acquire)
        << " win32_err="
        << fstest::core::FormatWin32Error(
               trunc_out->win32_err.load(std::memory_order_acquire))
        << " nt_status="
        << fstest::core::FormatNtStatus(
               trunc_out->nt_status.load(std::memory_order_acquire))
        << " paging_writes="
        << state->paging_writes.load(std::memory_order_acquire);
    std::shared_ptr<QueryWaitResult> q_probe;
    ASSERT_TRUE(WaitForMainResourceExclusiveHold(
        handles.probe_h, trunc_out->done.get(), kProbeWaitMs, &probe_worker,
        &q_probe));

    // Suppress size-query refreshes before releasing W1 so a free pull thread
    // on a >= 3-vCPU host cannot answer a background minifilter size query
    // after HandleWrite grows the backing file to 68 KiB (while
    // PendingOverwriteCount is still 0) and let W1 bypass deferral, and so the
    // SIZE-watch probe after trunc_gate->ReleaseAll() inspects cached FileSize
    // directly rather than a refreshed 0-byte backing size.
    // Release W1 while MainResource RW is held so its completion defers onto
    // DokanCompleteWriteWorkItem (or runs synchronously if IoAllocateWorkItem
    // fails under Driver Verifier low-resources simulation) instead of
    // advancing FileSize ahead of PendingOverwriteCount admission.
    state->suppress_info.store(true, std::memory_order_release);
    state->w1_gate->ReleaseAll();
    ASSERT_TRUE(state->w1_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(w1_out->done.get(), neg_ms), WAIT_TIMEOUT);

    // Release the paging write: the truncate commits PendingOverwriteCount = 1,
    // drops MainResource RW, and parks in user mode; W1 then finishes under
    // MainResource RO and must record kExpectedEnd on the pending truncate/CCB.
    state->pw_gate->ReleaseAll();
    ASSERT_TRUE(state->trunc_gate->WaitForEntries(1, timeout_ms));
    ASSERT_TRUE(w1_worker.Join(join_ms));
    ASSERT_TRUE(probe_worker.Join(join_ms));
    EXPECT_TRUE(w1_out->ok.load(std::memory_order_acquire))
        << fstest::core::FormatWin32Error(
               w1_out->err.load(std::memory_order_acquire));
    EXPECT_EQ(w1_out->written.load(std::memory_order_acquire), kBlockSize);
    EXPECT_EQ(q_probe->status.load(std::memory_order_acquire), STATUS_SUCCESS);

    // Complete the truncate with suppress_info still enabled (it bumps
    // SizeEpoch) so the SIZE-watch probe below observes the reconciled EOF.
    state->trunc_gate->ReleaseAll();
    ASSERT_TRUE(trunc_worker.Join(join_ms));
  }

  ASSERT_TRUE(trunc_out->ok.load(std::memory_order_acquire))
      << "win32_err="
      << fstest::core::FormatWin32Error(
             trunc_out->win32_err.load(std::memory_order_acquire))
      << " nt_status="
      << fstest::core::FormatNtStatus(
             trunc_out->nt_status.load(std::memory_order_acquire));
  EXPECT_EQ(state->w1_gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(state->pw_gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(state->trunc_gate->SafetyTimeoutCount(), 0);
  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(handles.write_h->get(), kExpectedEnd));

  // If OverwriteConcurrentWriteEnd / PendingTruncate->ConcurrentWriteEnd had
  // been lost, cached FileSize would be 0 and writing up to kExpectedEnd would
  // emit FILE_NOTIFY_CHANGE_SIZE; writing past kExpectedEnd must emit it.
  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(
      mount.Path(L"watch"), FILE_NOTIFY_CHANGE_SIZE, &size_dir, &size_watch));
  const std::vector<uint8_t> probe_buf(kProbeLen, 0x66u);
  DWORD written = 0;
  {
    // Omit GROWTH_KNOWN/HAS_SIZES so both probes observe dokan3.sys's
    // reconciled cached FileSize rather than ControllableFs's truncated buffer.
    ScopedWriteGrowthAndSizes omit_growth(fs, false);
    ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(
        handles.write_h->get(),
        kExpectedEnd - static_cast<LONGLONG>(kProbeLen)));
    ASSERT_NE(::WriteFile(handles.write_h->get(), probe_buf.data(), kProbeLen,
                          &written, nullptr),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(written, kProbeLen);
    EXPECT_EQ(::WaitForSingleObject(size_watch.req->event.get(), neg_ms),
              WAIT_TIMEOUT)
        << "Write ending at reconciled EOF must not emit SIZE notification";

    ASSERT_NE(::WriteFile(handles.write_h->get(), probe_buf.data(), kProbeLen,
                          &written, nullptr),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_EQ(written, kProbeLen);
  }
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir.get(), &size_watch, timeout_ms, leaf,
      "write past reconciled EOF emits FILE_NOTIFY_CHANGE_SIZE"));
  state->suppress_info.store(false, std::memory_order_release);
}

void RunExtendingWriteStressLoop(HANDLE h, uint8_t fill, int iters,
                                 WorkerErrorCounts *errors,
                                 const std::atomic<bool> *stop) {
  const std::vector<uint8_t> buf(kBlockSize, fill);
  for (int i = 0; i < iters && !stop->load(std::memory_order_acquire); ++i) {
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>((i % 8) + 1) * kBlockSize;
    DWORD written = 0;
    if (::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) == FALSE ||
        ::WriteFile(h, buf.data(), kBlockSize, &written, nullptr) == FALSE) {
      errors->Record(::GetLastError());
      return;
    }
    if (written != kBlockSize) {
      errors->Record(ERROR_WRITE_FAULT);
      return;
    }
  }
}

void RunDestructiveCreateStressLoop(const std::wstring &file_path, int iters,
                                    WorkerErrorCounts *errors,
                                    const std::atomic<bool> *stop) {
  constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
  const std::wstring nt_path = fstest::core::VerbatimToNtPath(file_path);
  for (int i = 0; i < iters && !stop->load(std::memory_order_acquire); ++i) {
    if (i % 3 == 2) {
      auto res = fstest::core::NtCreateFilePath(
          nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          kShareAll, fstest::nt::kFileOverwrite, kSyncFile);
      if (!res.ok()) {
        const DWORD err = (res.status == STATUS_INSUFFICIENT_RESOURCES)
                              ? ERROR_NO_SYSTEM_RESOURCES
                          : (res.status == STATUS_IO_TIMEOUT)
                              ? ERROR_SEM_TIMEOUT
                              : static_cast<DWORD>(res.status);
        errors->Record(err);
        return;
      }
      continue;
    }
    const DWORD disp = (i % 3 == 0) ? CREATE_ALWAYS : TRUNCATE_EXISTING;
    fstest::core::UniqueHandle h(::CreateFileW(file_path.c_str(), GENERIC_WRITE,
                                               kShareAll, nullptr, disp,
                                               FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      errors->Record(::GetLastError());
      return;
    }
  }
}

void RunSetEofStressLoop(HANDLE h, int iters, WorkerErrorCounts *errors,
                         const std::atomic<bool> *stop) {
  for (int i = 0; i < iters && !stop->load(std::memory_order_acquire); ++i) {
    LARGE_INTEGER pos{};
    pos.QuadPart = (i % 2 == 0) ? 0 : static_cast<LONGLONG>(kBlockSize);
    if (::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) == FALSE ||
        ::SetEndOfFile(h) == FALSE) {
      errors->Record(::GetLastError());
      return;
    }
  }
}

void RunConcurrentWriteAndTruncateStress(
    const std::shared_ptr<ControllableFs> &fs, const ScopedMount &mount,
    DWORD timeout_ms) {
  const DWORD self_pid = ::GetCurrentProcessId();
  const std::wstring node_path = L"\\watch\\race_stress.bin";
  const std::wstring file_path = mount.Path(L"watch\\race_stress.bin");
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_path);
  constexpr int kIters = 40;
  fs->SeedFile(node_path, std::vector<uint8_t>(kBlockSize, 0x33u));

  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(
      FsOp::kCreate, [norm_key, self_pid](const OpContext &ctx, NTSTATUS *st) {
        if (ctx.normalized_path == norm_key && ctx.file_info != nullptr &&
            ctx.file_info->ProcessId != self_pid) {
          *st = STATUS_ACCESS_DENIED;
          return true;
        }
        return false;
      });

  auto open_rw = [&file_path]() {
    return std::make_shared<fstest::core::UniqueHandle>(::CreateFileW(
        file_path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  };
  auto wr_h0 = open_rw();
  auto wr_h1 = open_rw();
  auto eof_h = open_rw();
  ASSERT_TRUE(wr_h0->valid() && wr_h1->valid() && eof_h->valid());

  auto errors = std::make_shared<WorkerErrorCounts>();
  auto stop = std::make_shared<std::atomic<bool>>(false);
  const DWORD join_ms = (std::max)(timeout_ms, DWORD{30000});
  std::vector<ScopedWorker> workers;
  workers.reserve(4);
  for (int i = 0; i < 4; ++i) {
    workers.emplace_back(kBatchWorkerTeardownMs);
  }
  RaceStopGuard stop_guard{nullptr, stop};

  ASSERT_TRUE(workers[0].Start([wr_h0, errors, stop] {
    RunExtendingWriteStressLoop(wr_h0->get(), 0x51u, kIters, errors.get(),
                                stop.get());
  }));
  ASSERT_TRUE(workers[1].Start([wr_h1, errors, stop] {
    RunExtendingWriteStressLoop(wr_h1->get(), 0x52u, kIters, errors.get(),
                                stop.get());
  }));
  ASSERT_TRUE(workers[2].Start([file_path, errors, stop] {
    RunDestructiveCreateStressLoop(file_path, kIters, errors.get(), stop.get());
  }));
  ASSERT_TRUE(workers[3].Start([eof_h, errors, stop] {
    RunSetEofStressLoop(eof_h->get(), kIters, errors.get(), stop.get());
  }));

  const ULONGLONG deadline = ::GetTickCount64() + join_ms;
  ASSERT_TRUE(JoinWorkersByDeadline(&workers, nullptr, deadline));
  EXPECT_EQ(errors->timeouts.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(errors->other.load(std::memory_order_relaxed), 0)
      << fstest::core::FormatWin32Error(
             errors->first_other.load(std::memory_order_relaxed));
}

// Verifies contended extending writes racing CREATE_ALWAYS, FILE_OVERWRITE,
// FileEndOfFileInformation, and FileAllocationInformation (plus concurrent
// Win32 CREATE_ALWAYS / TRUNCATE_EXISTING / FILE_OVERWRITE / SetEndOfFile
// stress) preserve OverwriteConcurrentWriteEnd /
// PendingTruncate->ConcurrentWriteEnd and complete without deadlock. Clean
// FSCTL_UNLOAD (ActiveWorkItems == 0 and zero leaked pool allocations) is
// enforced by UnloadSuite and post-suite dokanctl.exe /s.
TEST(PagingAndFcbLockSuite,
     ContendedExtendingWriteRacesDestructiveCreateAndTruncate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs = ControllableFs::Create(L"DeferWriteRaceVol");
  fs->SeedDirectory(L"\\watch");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    SCOPED_TRACE("create_always");
    ASSERT_NO_FATAL_FAILURE(RunDeferredWriteVsTruncateCase(
        fs, mount, L"race_create_always.bin",
        DeferredTruncateKind::kCreateAlways, timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("file_overwrite");
    ASSERT_NO_FATAL_FAILURE(RunDeferredWriteVsTruncateCase(
        fs, mount, L"race_file_overwrite.bin",
        DeferredTruncateKind::kFileOverwrite, timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("set_end_of_file");
    ASSERT_NO_FATAL_FAILURE(RunDeferredWriteVsTruncateCase(
        fs, mount, L"race_set_eof.bin", DeferredTruncateKind::kSetEndOfFile,
        timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("set_allocation_size");
    ASSERT_NO_FATAL_FAILURE(RunDeferredWriteVsTruncateCase(
        fs, mount, L"race_set_alloc.bin",
        DeferredTruncateKind::kSetAllocationSize, timeout_ms, neg_ms));
  }
  {
    SCOPED_TRACE("concurrent_stress");
    ASSERT_NO_FATAL_FAILURE(
        RunConcurrentWriteAndTruncateStress(fs, mount, timeout_ms));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Runs FSCTL_EVENT_RELEASE on a dedicated worker because DokanEventRelease
// executes synchronously inside NtFsControlFile (so SendFsctlBounded's wait_ms
// alone would not bound a leaked CancelWorkRundown wait). Callers must declare
// release_worker before HeldRepliesGuard and pass a disk handle distinct from
// guard->reply_disk.
void ReleaseRawSessionBounded(
    const std::shared_ptr<fstest::core::UniqueHandle> &release_disk,
    DWORD wait_ms, ScopedWorker *release_worker, RawFcbMountHarness *env,
    HeldRepliesGuard *guard) {
  env->st->stop.store(true, std::memory_order_release);
  auto release_out = std::make_shared<FsctlOutcome>();
  ASSERT_TRUE(release_worker->Start([release_disk, wait_ms, release_out] {
    *release_out = SendFsctlBounded(release_disk->get(), FSCTL_EVENT_RELEASE,
                                    nullptr, 0, nullptr, 0, wait_ms);
  }));
  ASSERT_TRUE(release_worker->Join(wait_ms))
      << "FSCTL_EVENT_RELEASE blocked past " << wait_ms
      << " ms (possible leaked CancelWorkRundown reference)";
  if (release_out->succeeded_strict()) {
    guard->std_info_pending = false;
    env->session.MarkReleased();
    env->release_guard->released = true;
  }
  ASSERT_TRUE(release_out->succeeded_strict())
      << "timed_out=" << release_out->timed_out
      << " status=" << fstest::core::FormatNtStatus(release_out->status);
}

void RunDeferredWriteUnmountCase(ULONG64 event_flags, DWORD wait_ms) {
  constexpr LONGLONG kFirstOffset = static_cast<LONGLONG>(kBlockSize);
  constexpr LONGLONG kSecondOffset = static_cast<LONGLONG>(kBlockSize) * 2;
  constexpr LONGLONG kSecondEnd = static_cast<LONGLONG>(kBlockSize) * 3;
  const std::wstring leaf = L"defer_unmount.bin";

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(event_flags, /*gc_interval_ms=*/0,
                                    L"defer_unmount_probe.bin", wait_ms));

  fstest::core::UniqueHandle sync_raw;
  fstest::core::UniqueHandle async_raw;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, leaf, kBlockSize,
                                               /*suppress_after_query=*/false,
                                               &sync_raw, &async_raw));
  auto write_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(sync_raw));
  DebugLockHandles handles;
  handles.map_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(async_raw));
  auto q_res = OpenNtObject(
      env.nt_prefix + leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(q_res.ok()) << fstest::core::FormatNtStatus(q_res.status);
  handles.query1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*q_res.value));

  auto open_disk = [&env]() {
    return OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0);
  };
  auto write_disk_res = open_disk();
  auto reply_disk_res = open_disk();
  ASSERT_TRUE(write_disk_res.ok())
      << fstest::core::FormatNtStatus(write_disk_res.status);
  ASSERT_TRUE(reply_disk_res.ok())
      << fstest::core::FormatNtStatus(reply_disk_res.status);
  auto write_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*write_disk_res.value));
  handles.reply_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*reply_disk_res.value));

  // Exercise the uncontended DokanFCBTryLockRO -> DokanFCBUnlock path first
  // (including DokanResourceUnlockWithDebugInfo under DOKAN_EVENT_DEBUG_LOCK).
  {
    std::vector<uint8_t> first_buf(kBlockSize, 0x31u);
    ULONG_PTR first_info = 0;
    ASSERT_EQ(NtSyncTransferAt(write_h->get(), kFirstOffset, first_buf.data(),
                               kBlockSize, /*is_write=*/true, &first_info),
              STATUS_SUCCESS);
    EXPECT_EQ(first_info, static_cast<ULONG_PTR>(kBlockSize));
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(write_h->get(), kSecondOffset));
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->map_std_info_eof = kSecondOffset;
  }

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  auto write_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto write_info = std::make_shared<std::atomic<ULONG_PTR>>(0);
  auto write_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto ack_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto ack_timeout = std::make_shared<std::atomic<bool>>(false);
  auto ack_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(write_done->valid() && map_done->valid() && ack_done->valid());

  {
    ScopedWorker write_worker(wait_ms);
    ScopedWorker map_worker(wait_ms);
    ScopedWorker query1_worker(wait_ms);
    ScopedWorker write_reply_worker(wait_ms);
    ScopedWorker release_worker(DWORD{2000});
    HeldRepliesGuard guard(env.st, handles.reply_disk->get(), wait_ms);

    // 1. Dispatch and hold extending write W1 [8 KiB, 12 KiB).
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->write_held.get());
      env.st->hold_write_count = 1u;
    }
    ASSERT_TRUE(
        write_worker.Start([write_h, write_status, write_info, write_done] {
          std::vector<uint8_t> buf(kBlockSize, 0x73u);
          ULONG_PTR info = 0;
          const NTSTATUS st =
              NtSyncTransferAt(write_h->get(), kSecondOffset, buf.data(),
                               kBlockSize, /*is_write=*/true, &info);
          write_info->store(info, std::memory_order_release);
          write_status->store(st, std::memory_order_release);
          ::SetEvent(write_done->get());
        }));
    HANDLE write_waits[2] = {env.st->write_held.get(), write_done->get()};
    ASSERT_EQ(::WaitForMultipleObjects(2, write_waits, FALSE, wait_ms),
              WAIT_OBJECT_0);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.write_evs = std::move(env.st->held_write_evs);
      env.st->held_write_evs.clear();
    }
    ASSERT_EQ(guard.write_evs.size(), size_t{1});
    ASSERT_TRUE(guard.write_evs[0].ev.valid);

    // 2. Hold Fcb->MainResource RW inside NtCreateSection across its pending
    //    FileStandardInformation query.
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->std_info_held.get());
      env.st->hold_std_info = true;
    }
    ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_err, map_done] {
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle sec(::CreateFileMappingW(
          h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
      if (!sec.valid()) {
        map_err->store(::GetLastError(), std::memory_order_release);
      }
      ::SetEvent(map_done->get());
    }));
    std::shared_ptr<QueryWaitResult> q1;
    ASSERT_TRUE(WaitForLockedStdInfoHold(env.st, handles, map_done->get(),
                                         wait_ms, &guard, &query1_worker, &q1))
        << "CreateFileMappingW did not hold MainResource RW; map_err="
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));

    // 3. Deliver W1's STATUS_SUCCESS reply while MainResource RW is held; the
    //    reply FSCTL must return immediately while W1 remains deferred.
    const HeldRawEvent write_ev = guard.write_evs[0].ev;
    const bool started = write_reply_worker.Start(
        [write_disk, write_ev, wait_ms, ack_status, ack_timeout, ack_done] {
          const FsctlOutcome ack =
              SendHeldWriteReply(write_disk->get(), write_ev, STATUS_SUCCESS,
                                 kBlockSize, kSecondEnd, wait_ms);
          ack_timeout->store(ack.timed_out, std::memory_order_release);
          ack_status->store(ack.status, std::memory_order_release);
          ::SetEvent(ack_done->get());
        });
    if (started) {
      guard.write_evs.clear();
    }
    ASSERT_TRUE(started);
    const DWORD probe_ms = (std::min)(wait_ms, DWORD{5000});
    ASSERT_EQ(::WaitForSingleObject(ack_done->get(), probe_ms), WAIT_OBJECT_0)
        << "Extending write reply blocked on locked Fcb->MainResource";
    ASSERT_TRUE(write_reply_worker.Join(wait_ms));
    ASSERT_FALSE(ack_timeout->load(std::memory_order_acquire));
    ASSERT_EQ(ack_status->load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               ack_status->load(std::memory_order_acquire));
    EXPECT_EQ(::WaitForSingleObject(write_done->get(), 50u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(size_guard.req->event.get(), 0u),
              WAIT_TIMEOUT);

    // 4. Trigger FSCTL_EVENT_RELEASE without replying to
    //    FileStandardInformation. DokanEventRelease must cancel the pending
    //    query first (releasing MainResource RW), then drain
    //    DokanCompleteWriteWorkItem via CancelWorkRundown before cleaning up
    //    change-notification waiters. Reuse write_disk (now idle after joining
    //    write_reply_worker) so ~HeldRepliesGuard keeps exclusive use of
    //    handles.reply_disk on timeout.
    ASSERT_NO_FATAL_FAILURE(ReleaseRawSessionBounded(
        write_disk, wait_ms, &release_worker, &env, &guard));

    ASSERT_TRUE(map_worker.Join(wait_ms));
    ASSERT_TRUE(write_worker.Join(wait_ms));
    ASSERT_TRUE(query1_worker.Join(wait_ms));
  }

  // The backend already reported STATUS_SUCCESS before unmount, so the deferred
  // write must complete with STATUS_SUCCESS (not STATUS_NO_SUCH_DEVICE) and
  // deliver FILE_NOTIFY_CHANGE_SIZE before notify-waiter teardown.
  EXPECT_EQ(write_status->load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             write_status->load(std::memory_order_acquire));
  EXPECT_EQ(write_info->load(std::memory_order_acquire),
            static_cast<ULONG_PTR>(kBlockSize));
  EXPECT_NE(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS));
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir.get(), &size_guard, wait_ms, leaf,
      "deferred write emits SIZE before unmount notify cleanup"));

  size_dir.reset();
  handles.query1_h.reset();
  handles.map_h.reset();
  write_h.reset();
  write_disk.reset();
  handles.reply_disk.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

// Verifies FSCTL_EVENT_RELEASE cleanly drains an in-flight deferred
// IRP_MJ_WRITE completion (with and without DOKAN_EVENT_DEBUG_LOCK) while
// preserving the backend's STATUS_SUCCESS and SIZE notification.
// ActiveWorkItems returning to 0 is verified by FSCTL_UNLOAD in UnloadSuite and
// post-suite dokanctl.exe /s (which reject unload with STATUS_DEVICE_BUSY while
// ActiveWorkItems != 0).
TEST(PagingAndFcbLockSuite, DeferredWriteCompletionDrainsAcrossUnmount) {
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  for (const ULONG64 event_flags :
       {ULONG64{0}, ULONG64{DOKAN_EVENT_DEBUG_LOCK}}) {
    SCOPED_TRACE(event_flags == 0u ? "default_flags" : "debug_lock");
    ASSERT_NO_FATAL_FAILURE(RunDeferredWriteUnmountCase(event_flags, wait_ms));
  }
}

void IssuePendingOverlappedWriteBurst(
    HANDLE async_h, size_t count, DWORD write_len, LONGLONG base_offset,
    std::vector<std::unique_ptr<AsyncRequestGuard>> *writes,
    std::vector<HANDLE> *events) {
  writes->reserve(count);
  events->reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const uint64_t offset =
        static_cast<uint64_t>(base_offset) +
        static_cast<uint64_t>(i) * static_cast<uint64_t>(write_len);
    auto entry = std::make_unique<AsyncRequestGuard>();
    entry->handle = async_h;
    entry->req = std::make_unique<AsyncRequest>(write_len, offset);
    ASSERT_TRUE(entry->req->valid());
    std::memset(entry->req->buf.ptr, static_cast<int>(0x40u + (i & 0x3Fu)),
                write_len);
    DWORD immediate = 0;
    ASSERT_FALSE(::WriteFile(async_h, entry->req->buf.ptr, write_len,
                             &immediate, &entry->req->ov))
        << "write " << i << " completed synchronously while pump held writes";
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
        << "write " << i;
    entry->req->pending = true;
    events->push_back(entry->req->event.get());
    writes->push_back(std::move(entry));
  }
}

void ReplyHeldWriteBurst(HANDLE disk, const std::vector<HeldRawWrite> &held,
                         ULONG write_len, DWORD wait_ms,
                         std::atomic<NTSTATUS> *status_out,
                         std::atomic<bool> *timeout_out) {
  NTSTATUS first_err = STATUS_SUCCESS;
  bool timed_out = false;
  for (const HeldRawWrite &w : held) {
    const bool ok_so_far = (first_err == STATUS_SUCCESS);
    const FsctlOutcome ack = SendHeldWriteReply(
        disk, w.ev, ok_so_far ? STATUS_SUCCESS : STATUS_CANCELLED,
        ok_so_far ? write_len : 0u, ok_so_far ? w.end_offset : 0, wait_ms);
    if (ack.timed_out) {
      timed_out = true;
      if (ok_so_far) {
        first_err = ack.status;
      }
      break;
    }
    if (ok_so_far && ack.status != STATUS_SUCCESS) {
      first_err = ack.status;
    }
  }
  timeout_out->store(timed_out, std::memory_order_release);
  status_out->store(first_err, std::memory_order_release);
}

void WaitForOverlappedWriteBurst(
    HANDLE async_h,
    const std::vector<std::unique_ptr<AsyncRequestGuard>> &writes,
    DWORD write_len, DWORD wait_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
  for (size_t i = 0; i < writes.size(); ++i) {
    const ULONGLONG now = ::GetTickCount64();
    const DWORD rem_ms =
        (now < deadline) ? static_cast<DWORD>(deadline - now) : 0u;
    DWORD wr_err = ERROR_SUCCESS;
    DWORD wr_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(async_h, writes[i]->req.get(), rem_ms,
                                    &wr_err, &wr_bytes))
        << "write " << i << " timed out";
    EXPECT_EQ(wr_err, static_cast<DWORD>(ERROR_SUCCESS))
        << "write " << i << ": " << fstest::core::FormatWin32Error(wr_err);
    EXPECT_EQ(wr_bytes, write_len) << "write " << i;
  }
}

void AssertRawCachedEofEquals(const RawFcbMountHarness &env, HANDLE sync_h,
                              std::wstring_view leaf, LONGLONG expected_eof,
                              DWORD probe_len, DWORD wait_ms, DWORD neg_ms) {
  // Open a fresh directory watch handle so buffered FILE_NOTIFY_CHANGE_SIZE
  // records from the preceding burst cannot leak into the boundary probe.
  fstest::core::UniqueHandle probe_dir;
  AsyncRequestGuard probe_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &probe_dir, &probe_guard));
  ASSERT_NO_FATAL_FAILURE(ArmDirNotifyFilter(
      probe_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &probe_guard));

  std::vector<uint8_t> buf(probe_len, 0x5Cu);
  ULONG_PTR info = 0;
  ASSERT_EQ(
      NtSyncTransferAt(sync_h, expected_eof - static_cast<LONGLONG>(probe_len),
                       buf.data(), probe_len, /*is_write=*/true, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(probe_len));
  EXPECT_EQ(::WaitForSingleObject(probe_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT)
      << "Write ending at coalesced EOF must not emit SIZE notification";

  ASSERT_EQ(NtSyncTransferAt(sync_h, expected_eof, buf.data(), probe_len,
                             /*is_write=*/true, &info),
            STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(probe_len));
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      probe_dir.get(), &probe_guard, wait_ms, leaf,
      "write past coalesced EOF emits FILE_NOTIFY_CHANGE_SIZE"));
}

void RunCoalescedDeferredWriteBurstCase(size_t burst_count,
                                        bool unmount_while_queued,
                                        DWORD wait_ms, DWORD neg_ms) {
  ASSERT_LE(burst_count, static_cast<size_t>(MAXIMUM_WAIT_OBJECTS));
  constexpr DWORD kWriteLen = 16u;
  constexpr LONGLONG kInitialPos = 123;
  constexpr LONGLONG kBaseOffset = static_cast<LONGLONG>(kBlockSize);
  const LONGLONG final_eof = kBaseOffset + static_cast<LONGLONG>(burst_count) *
                                               static_cast<LONGLONG>(kWriteLen);
  const std::wstring leaf =
      unmount_while_queued ? L"defer_burst_unmount.bin" : L"defer_burst.bin";

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"defer_burst_probe.bin", wait_ms));

  fstest::core::UniqueHandle sync_raw;
  fstest::core::UniqueHandle async_raw;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, leaf, kBlockSize,
                                               /*suppress_after_query=*/false,
                                               &sync_raw, &async_raw));
  DebugLockHandles handles;
  handles.map_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(sync_raw));
  auto async_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(async_raw));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(async_h->get(), kInitialPos));

  auto q_res = OpenNtObject(
      env.nt_prefix + leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(q_res.ok()) << fstest::core::FormatNtStatus(q_res.status);
  handles.query1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*q_res.value));

  auto open_disk = [&env]() {
    return OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0);
  };
  auto write_disk_res = open_disk();
  auto reply_disk_res = open_disk();
  ASSERT_TRUE(write_disk_res.ok())
      << fstest::core::FormatNtStatus(write_disk_res.status);
  ASSERT_TRUE(reply_disk_res.ok())
      << fstest::core::FormatNtStatus(reply_disk_res.status);
  auto write_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*write_disk_res.value));
  handles.reply_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*reply_disk_res.value));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto ack_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto ack_timeout = std::make_shared<std::atomic<bool>>(false);
  auto ack_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(map_done->valid() && ack_done->valid());

  {
    std::vector<std::unique_ptr<AsyncRequestGuard>> writes;
    std::vector<HANDLE> write_events;
    ScopedWorker map_worker(wait_ms);
    ScopedWorker query1_worker(wait_ms);
    ScopedWorker write_reply_worker(wait_ms);
    ScopedWorker release_worker(DWORD{2000});
    HeldRepliesGuard guard(env.st, handles.reply_disk->get(), wait_ms);

    // 1. Issue burst_count overlapped extending writes before locking the FCB.
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->write_held.get());
      env.st->hold_write_count = burst_count;
    }
    ASSERT_NO_FATAL_FAILURE(
        IssuePendingOverlappedWriteBurst(async_h->get(), burst_count, kWriteLen,
                                         kBaseOffset, &writes, &write_events));
    ASSERT_EQ(::WaitForSingleObject(env.st->write_held.get(), wait_ms),
              WAIT_OBJECT_0);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.write_evs = std::move(env.st->held_write_evs);
      env.st->held_write_evs.clear();
    }
    ASSERT_EQ(guard.write_evs.size(), burst_count);

    // 2. Hold Fcb->MainResource RW inside NtCreateSection.
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->std_info_held.get());
      env.st->hold_std_info = true;
    }
    ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_err, map_done] {
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle sec(::CreateFileMappingW(
          h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
      if (!sec.valid()) {
        map_err->store(::GetLastError(), std::memory_order_release);
      }
      ::SetEvent(map_done->get());
    }));
    std::shared_ptr<QueryWaitResult> q1;
    ASSERT_TRUE(WaitForLockedStdInfoHold(env.st, handles, map_done->get(),
                                         wait_ms, &guard, &query1_worker, &q1))
        << "CreateFileMappingW did not hold MainResource RW; map_err="
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));

    // 3. Reply STATUS_SUCCESS to every held write while MainResource RW is
    //    held so writes 2..N coalesce onto Fcb->DeferredWriteList behind the
    //    single active DokanCompleteWriteWorkItem.
    std::vector<HeldRawWrite> held_writes = guard.write_evs;
    const bool started = write_reply_worker.Start(
        [write_disk, held_writes = std::move(held_writes), wait_ms, ack_status,
         ack_timeout, ack_done] {
          ReplyHeldWriteBurst(write_disk->get(), held_writes, kWriteLen,
                              wait_ms, ack_status.get(), ack_timeout.get());
          ::SetEvent(ack_done->get());
        });
    if (started) {
      guard.write_evs.clear();
    }
    ASSERT_TRUE(started);
    const DWORD probe_ms = (std::min)(wait_ms, DWORD{5000});
    ASSERT_EQ(::WaitForSingleObject(ack_done->get(), probe_ms), WAIT_OBJECT_0)
        << "Coalesced extending write replies blocked on Fcb->MainResource";
    ASSERT_TRUE(write_reply_worker.Join(wait_ms));
    ASSERT_FALSE(ack_timeout->load(std::memory_order_acquire));
    ASSERT_EQ(ack_status->load(std::memory_order_acquire), STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(
               ack_status->load(std::memory_order_acquire));

    EXPECT_EQ(
        ::WaitForMultipleObjects(static_cast<DWORD>(write_events.size()),
                                 write_events.data(), /*bWaitAll=*/FALSE, 50u),
        WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(size_guard.req->event.get(), 0u),
              WAIT_TIMEOUT);

    // 4. Either unmount while the coalesced queue is active (draining every
    //    entry's CancelWorkRundown ref) or reply EOF 0 to drop MainResource RW
    //    without creating a section.
    if (unmount_while_queued) {
      ASSERT_NO_FATAL_FAILURE(ReleaseRawSessionBounded(
          write_disk, wait_ms, &release_worker, &env, &guard));
    } else {
      {
        std::lock_guard<std::mutex> lock(env.st->mu);
        env.st->suppress_map_size_queries = true;
      }
      const FsctlOutcome rel = SendHeldStdInfoReply(
          handles.reply_disk->get(), guard.std_info_ev, 0, wait_ms);
      if (rel.succeeded_strict()) {
        guard.std_info_pending = false;
      }
      ASSERT_TRUE(rel.succeeded_strict())
          << fstest::core::FormatNtStatus(rel.status);
    }

    ASSERT_TRUE(map_worker.Join(wait_ms));
    ASSERT_TRUE(query1_worker.Join(wait_ms));
    ASSERT_NO_FATAL_FAILURE(WaitForOverlappedWriteBurst(async_h->get(), writes,
                                                        kWriteLen, wait_ms));
  }

  EXPECT_NE(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS));
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      size_dir.get(), &size_guard, wait_ms, leaf,
      "coalesced deferred writes emit FILE_NOTIFY_CHANGE_SIZE"));
  size_dir.reset();

  if (!unmount_while_queued) {
    // Non-FO_SYNCHRONOUS_IO deferred writes must leave CurrentByteOffset alone,
    // and every coalesced entry must have applied its EOF update.
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(async_h->get(), kInitialPos));
    ASSERT_NO_FATAL_FAILURE(AssertRawCachedEofEquals(env, handles.map_h->get(),
                                                     leaf, final_eof, kWriteLen,
                                                     wait_ms, neg_ms));
  }

  handles.query1_h.reset();
  handles.map_h.reset();
  async_h.reset();
  write_disk.reset();
  handles.reply_disk.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

// Verifies a burst of 64 overlapped extending writes replied while
// Fcb->MainResource is held exclusively coalesces onto Fcb->DeferredWriteList
// without blocking the reply thread, leaves async CurrentByteOffset untouched,
// advances cached FileSize to the final write end, and drains multiple
// coalesced entries cleanly across FSCTL_EVENT_RELEASE.
TEST(PagingAndFcbLockSuite,
     CoalescedDeferredWriteBurstCompletesWithoutBlockingReply) {
  constexpr size_t kBurstCount = 64u;
  constexpr size_t kUnmountBurstCount = 8u;
  static_assert(kBurstCount <= MAXIMUM_WAIT_OBJECTS);
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  {
    SCOPED_TRACE("burst_64_release_lock");
    ASSERT_NO_FATAL_FAILURE(RunCoalescedDeferredWriteBurstCase(
        kBurstCount, /*unmount_while_queued=*/false, wait_ms, neg_ms));
  }
  {
    SCOPED_TRACE("burst_8_drain_across_unmount");
    ASSERT_NO_FATAL_FAILURE(RunCoalescedDeferredWriteBurstCase(
        kUnmountBurstCount, /*unmount_while_queued=*/true, wait_ms, neg_ms));
  }
}

void AssertRawCachedAllocSizeEquals(HANDLE sync_h, HANDLE async_h,
                                    DWORD expected_alloc, DWORD wait_ms) {
  // sys/fscontrol.c delegates shared oplock eligibility to
  // FsRtlCheckLockForOplockRequest(&Fcb->FileLock, &AllocationSize): a lock at
  // expected_alloc sits outside [0, AllocationSize) so a Read oplock is
  // granted, whereas a lock at expected_alloc - 1 declines it.
  ASSERT_GT(expected_alloc, 0u);
  ASSERT_NE(::LockFile(sync_h, expected_alloc, 0u, 1u, 0u), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  {
    AsyncRequestGuard op_guard;
    DWORD err = ERROR_SUCCESS;
    EXPECT_TRUE(StartPendingOplockRequest(async_h, OPLOCK_LEVEL_CACHE_READ,
                                          &op_guard, &err))
        << "Expected Read oplock granted with lock at " << expected_alloc
        << "; err=" << fstest::core::FormatWin32Error(err);
    if (op_guard.req != nullptr && op_guard.req->pending) {
      EXPECT_EQ(::WaitForSingleObject(op_guard.req->event.get(), 50u),
                WAIT_TIMEOUT);
    }
    op_guard.CancelAndDrain();
  }
  ASSERT_NE(::UnlockFile(sync_h, expected_alloc, 0u, 1u, 0u), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_NE(::LockFile(sync_h, expected_alloc - 1u, 0u, 1u, 0u), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  AssertSharedFileOplocksDeclined(async_h, wait_ms);
  ASSERT_NE(::UnlockFile(sync_h, expected_alloc - 1u, 0u, 1u, 0u), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
}

struct DeferredWriteMetadataCase {
  const char *name;
  const wchar_t *leaf;
  LONGLONG write_offset;
  ULONG reply_flags;
  LONGLONG reply_end_offset;
  LONGLONG reply_eof;
  LONGLONG reply_alloc;
  LONGLONG expected_pos;
  LONGLONG expected_eof;
  DWORD expected_alloc;  // 0 skips AllocationSize oplock probe
  bool expect_notify;
};

void RunDeferredWriteMetadataCase(const DeferredWriteMetadataCase &tc,
                                  DWORD wait_ms, DWORD neg_ms) {
  SCOPED_TRACE(tc.name);
  constexpr ULONG kWriteLen = 16u;
  constexpr LONGLONG kInitialPos = 77;
  const std::wstring leaf = tc.leaf;

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"defer_meta_probe.bin", wait_ms));

  fstest::core::UniqueHandle map_raw;
  fstest::core::UniqueHandle async_raw;
  ASSERT_NO_FATAL_FAILURE(OpenRawTrackedRwPair(env, leaf, kBlockSize,
                                               /*suppress_after_query=*/false,
                                               &map_raw, &async_raw));
  auto wr_res =
      OpenNtObject(env.nt_prefix + leaf, kRawRwAccess, kShareAll,
                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(wr_res.ok()) << fstest::core::FormatNtStatus(wr_res.status);
  auto q_res = OpenNtObject(
      env.nt_prefix + leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(q_res.ok()) << fstest::core::FormatNtStatus(q_res.status);

  DebugLockHandles handles;
  handles.map_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(map_raw));
  handles.query1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*q_res.value));
  auto write_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*wr_res.value));
  auto async_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(async_raw));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(write_h->get(), kInitialPos));

  fstest::core::UniqueHandle sentinel;
  LONGLONG sentinel_eof = 0;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawSentinel(env, L"sentinel.bin", &sentinel, &sentinel_eof));

  auto open_disk = [&env]() {
    return OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        /*create_options=*/0);
  };
  auto write_disk_res = open_disk();
  auto reply_disk_res = open_disk();
  ASSERT_TRUE(write_disk_res.ok() && reply_disk_res.ok());
  auto write_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*write_disk_res.value));
  handles.reply_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*reply_disk_res.value));

  fstest::core::UniqueHandle size_dir;
  AsyncRequestGuard size_guard;
  ASSERT_NO_FATAL_FAILURE(
      OpenOverlappedDirWatchNt(env.nt_prefix, &size_dir, &size_guard));
  ASSERT_NO_FATAL_FAILURE(
      ArmDirNotifyFilter(size_dir.get(), FILE_NOTIFY_CHANGE_SIZE, &size_guard));

  auto write_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto ack_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  auto write_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto write_info = std::make_shared<std::atomic<ULONG_PTR>>(0u);
  auto ack_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  auto ack_timeout = std::make_shared<std::atomic<bool>>(false);
  ASSERT_TRUE(write_done->valid() && map_done->valid() && ack_done->valid());

  {
    ScopedWorker write_worker(wait_ms);
    ScopedWorker map_worker(wait_ms);
    ScopedWorker query1_worker(wait_ms);
    ScopedWorker write_reply_worker(wait_ms);
    HeldRepliesGuard guard(env.st, handles.reply_disk->get(), wait_ms);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->write_held.get());
      env.st->hold_write_count = 1u;
    }
    const LONGLONG wr_off = tc.write_offset;
    ASSERT_TRUE(write_worker.Start(
        [write_h, wr_off, write_done, write_status, write_info] {
          std::array<uint8_t, kWriteLen> data{};
          data.fill(0x5Cu);
          ULONG_PTR info = 0;
          const NTSTATUS st =
              NtSyncTransferAt(write_h->get(), wr_off, data.data(), kWriteLen,
                               /*is_write=*/true, &info);
          write_status->store(st, std::memory_order_release);
          write_info->store(info, std::memory_order_release);
          ::SetEvent(write_done->get());
        }));
    HANDLE wr_waits[2] = {env.st->write_held.get(), write_done->get()};
    ASSERT_EQ(::WaitForMultipleObjects(2u, wr_waits, FALSE, wait_ms),
              WAIT_OBJECT_0);
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      guard.write_evs = std::move(env.st->held_write_evs);
      env.st->held_write_evs.clear();
    }
    ASSERT_EQ(guard.write_evs.size(), 1u);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->std_info_held.get());
      env.st->hold_std_info = true;
    }
    ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_done] {
      fstest::core::UniqueHandle sec(::CreateFileMappingW(
          h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
      ::SetEvent(map_done->get());
    }));
    std::shared_ptr<QueryWaitResult> q1;
    ASSERT_TRUE(WaitForLockedStdInfoHold(env.st, handles, map_done->get(),
                                         wait_ms, &guard, &query1_worker, &q1));

    const HeldRawEvent held_ev = guard.write_evs[0].ev;
    const bool started = write_reply_worker.Start(
        [write_disk, held_ev, tc, wait_ms, ack_status, ack_timeout, ack_done] {
          const FsctlOutcome ack =
              SendHeldWriteReply(write_disk->get(), held_ev, STATUS_SUCCESS,
                                 kWriteLen, tc.reply_end_offset, wait_ms,
                                 tc.reply_flags, tc.reply_eof, tc.reply_alloc);
          ack_timeout->store(ack.timed_out, std::memory_order_release);
          ack_status->store(ack.status, std::memory_order_release);
          ::SetEvent(ack_done->get());
        });
    if (started) {
      guard.write_evs.clear();
    }
    ASSERT_TRUE(started);
    const DWORD probe_ms = (std::min)(wait_ms, DWORD{5000});
    ASSERT_EQ(::WaitForSingleObject(ack_done->get(), probe_ms), WAIT_OBJECT_0);
    ASSERT_TRUE(write_reply_worker.Join(wait_ms));
    ASSERT_FALSE(ack_timeout->load(std::memory_order_acquire));
    ASSERT_EQ(ack_status->load(std::memory_order_acquire), STATUS_SUCCESS);

    EXPECT_EQ(::WaitForSingleObject(write_done->get(), 50u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0u), WAIT_TIMEOUT);
    EXPECT_EQ(::WaitForSingleObject(size_guard.req->event.get(), 0u),
              WAIT_TIMEOUT);

    // Fail the held FileStandardInformation so NtCreateSection releases
    // MainResource RW without creating a section or overwriting cached
    // FileSize/AllocationSize (both remain kBlockSize == 4096).
    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->suppress_map_size_queries = true;
    }
    EVENT_INFORMATION fail_std{};
    fail_std.Length = DOKAN_EVENT_INFO_HEADER_SIZE;
    fail_std.SerialNumber = guard.std_info_ev.serial;
    fail_std.Status = STATUS_IO_DEVICE_ERROR;
    const FsctlOutcome rel = SendFsctlBounded(
        handles.reply_disk->get(), FSCTL_EVENT_PROCESS_N_PULL, &fail_std,
        DOKAN_EVENT_INFO_HEADER_SIZE, nullptr, 0, wait_ms);
    if (rel.succeeded_strict()) {
      guard.std_info_pending = false;
    }
    ASSERT_TRUE(rel.succeeded_strict())
        << fstest::core::FormatNtStatus(rel.status);

    ASSERT_TRUE(map_worker.Join(wait_ms));
    ASSERT_TRUE(query1_worker.Join(wait_ms));
    ASSERT_TRUE(write_worker.Join(wait_ms));
  }

  EXPECT_EQ(write_status->load(std::memory_order_acquire), STATUS_SUCCESS);
  EXPECT_EQ(write_info->load(std::memory_order_acquire),
            static_cast<ULONG_PTR>(kWriteLen));
  ASSERT_NO_FATAL_FAILURE(
      AssertCurrentFilePosition(write_h->get(), tc.expected_pos));

  std::vector<std::wstring> seen;
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotify(size_dir.get(), &size_guard,
                                          sentinel.get(), L"sentinel.bin",
                                          &sentinel_eof, wait_ms, &seen));
  EXPECT_EQ(ContainsNotifyLeaf(seen, leaf), tc.expect_notify);
  size_guard.CancelAndDrain();
  size_dir.reset();

  if (tc.expected_alloc > 0u) {
    ASSERT_NO_FATAL_FAILURE(AssertRawCachedAllocSizeEquals(
        write_h->get(), async_h->get(), tc.expected_alloc, wait_ms));
  }
  ASSERT_NO_FATAL_FAILURE(AssertRawCachedEofEquals(
      env, write_h->get(), leaf, tc.expected_eof, kWriteLen, wait_ms, neg_ms));

  sentinel.reset();
  handles.query1_h.reset();
  handles.map_h.reset();
  write_h.reset();
  async_h.reset();
  write_disk.reset();
  handles.reply_disk.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

void ExerciseInvalidWriteReplyFlags(DWORD wait_ms) {
  constexpr ULONG kWriteLen = 16u;
  constexpr LONGLONG kInitialPos = 55;
  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(/*event_flags=*/0, /*gc_interval_ms=*/0,
                                    L"bad_wflags_probe.bin", wait_ms));
  fstest::core::UniqueHandle sync_h;
  fstest::core::UniqueHandle async_h;
  ASSERT_NO_FATAL_FAILURE(
      OpenRawTrackedRwPair(env, L"bad_wflags.bin", kBlockSize,
                           /*suppress_after_query=*/true, &sync_h, &async_h));
  ASSERT_NO_FATAL_FAILURE(SetCurrentFilePosition(sync_h.get(), kInitialPos));

  struct BadCase {
    const char *name;
    NTSTATUS status;
    ULONG flags;
    LONGLONG eof;
    LONGLONG alloc;
  };
  constexpr BadCase kCases[] = {
      {"unknown_bit4", STATUS_SUCCESS, 0x10u, 0, 0},
      {"eof_ext_without_growth", STATUS_SUCCESS, DOKAN_WRITE_REPLY_EOF_EXTENDED,
       0, 0},
      {"has_sizes_neg_eof", STATUS_SUCCESS, DOKAN_WRITE_REPLY_HAS_SIZES, -1, 0},
      {"has_sizes_neg_alloc", STATUS_SUCCESS, DOKAN_WRITE_REPLY_HAS_SIZES, 0,
       -1},
      {"no_sizes_nonzero_eof", STATUS_SUCCESS, 0u, 1, 0},
      {"no_sizes_nonzero_alloc", STATUS_SUCCESS, 0u, 0, 1},
      {"err_unknown_bit4", STATUS_DISK_FULL, 0x10u, 0, 0},
      {"err_eof_ext_alone", STATUS_DISK_FULL, DOKAN_WRITE_REPLY_EOF_EXTENDED, 0,
       0},
  };
  std::array<uint8_t, kWriteLen> buf{};
  buf.fill(0x33u);
  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    ULONG_PTR info = 0;
    ArmRawWriteReply(env, kWriteLen, tc.status, kWriteLen, 0, tc.flags, tc.eof,
                     tc.alloc);
    EXPECT_EQ(NtSyncTransferAt(sync_h.get(), 0, buf.data(), kWriteLen,
                               /*is_write=*/true, &info),
              STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    ASSERT_NO_FATAL_FAILURE(
        AssertCurrentFilePosition(sync_h.get(), kInitialPos));
  }
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    EXPECT_EQ(env.st->injected_writes_consumed,
              static_cast<int>(std::size(kCases)));
  }
  async_h.reset();
  sync_h.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());
}

// Verifies DOKAN_DEFERRED_WRITE_RESULT preserves Flags, EndOfFile, and
// AllocationSize across contended Fcb->MainResource deferral (including
// sub-4 KiB EOF_EXTENDED notifications, sub-4 KiB append deferral with
// HAS_END_OFFSET, and GROWTH_KNOWN non-extending overwrite suppression), and
// that invalid Operation.Write.{Flags, EndOfFile, AllocationSize} are rejected.
TEST(PagingAndFcbLockSuite, DeferredWritePreservesFlagsAndSizes) {
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  constexpr ULONG kHasEnd = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
  constexpr ULONG kHasSizes = DOKAN_WRITE_REPLY_HAS_SIZES;
  constexpr ULONG kGrowth = DOKAN_WRITE_REPLY_GROWTH_KNOWN;
  constexpr ULONG kExtended = DOKAN_WRITE_REPLY_EOF_EXTENDED;

  constexpr DeferredWriteMetadataCase kCases[] = {
      {"extending_has_sizes_and_alloc", L"defer_sizes.bin", 0,
       kHasEnd | kHasSizes | kGrowth | kExtended, 16, 10000, 16384, 16, 10000,
       16384u, true},
      {"sub_4k_eof_extended", L"defer_sub4k.bin", 0,
       kHasEnd | kGrowth | kExtended, 16, 0, 0, 16, kBlockSize, 0u, true},
      {"append_sub_4k_eof_extended", L"defer_append.bin", -1,
       kHasEnd | kGrowth | kExtended, 128, 0, 0, 128, kBlockSize, 0u, true},
      {"non_extending_overwrite_suppresses_notify", L"defer_overwrite.bin",
       kBlockSize, kHasEnd | kHasSizes | kGrowth, kBlockSize + 16, 8192, 8192,
       kBlockSize + 16, 8192, 0u, false},
  };
  for (const auto &tc : kCases) {
    ASSERT_NO_FATAL_FAILURE(RunDeferredWriteMetadataCase(tc, wait_ms, neg_ms));
  }
  ASSERT_NO_FATAL_FAILURE(ExerciseInvalidWriteReplyFlags(wait_ms));
}

bool ConsumeWidePrefix(std::wstring_view *cur,
                       std::wstring_view prefix) noexcept {
  if (!cur->starts_with(prefix)) {
    return false;
  }
  cur->remove_prefix(prefix.size());
  return true;
}

bool ConsumeWideUntil(std::wstring_view *cur, std::wstring_view delim,
                      std::wstring_view *out) noexcept {
  const size_t pos = cur->find(delim);
  if (pos == std::wstring_view::npos) {
    return false;
  }
  *out = cur->substr(0, pos);
  cur->remove_prefix(pos + delim.size());
  return true;
}

bool IsKnownLockDebugLabel(std::wstring_view token) noexcept {
  return token == L"FCB.MainResource" || token == L"FCB.PagingIoResource" ||
         token == L"VCB.Resource";
}

// Parses a non-zero canonical unsigned 32-bit decimal thread ID (%lu).
bool ParseDecimalThreadId(std::wstring_view token, DWORD *tid_out) noexcept {
  if (token.empty() || token.front() == L'0') {
    return false;
  }
  uint64_t value = 0u;
  for (const wchar_t ch : token) {
    if (ch < L'0' || ch > L'9') {
      return false;
    }
    value = value * 10u + static_cast<uint64_t>(ch - L'0');
    if (value > UINT32_MAX) {
      return false;
    }
  }
  *tid_out = static_cast<DWORD>(value);
  return true;
}

bool IsCallSiteToken(std::wstring_view token) noexcept {
  const size_t colon = token.find(L':');
  if (colon == std::wstring_view::npos || colon == 0u ||
      colon + 1u >= token.size()) {
    return false;
  }
  for (const wchar_t ch : token.substr(0, colon)) {
    const bool is_ident = (ch >= L'A' && ch <= L'Z') ||
                          (ch >= L'a' && ch <= L'z') ||
                          (ch >= L'0' && ch <= L'9') || ch == L'_';
    if (!is_ident) {
      return false;
    }
  }
  bool nonzero_line = false;
  for (const wchar_t ch : token.substr(colon + 1u)) {
    if (ch < L'0' || ch > L'9') {
      return false;
    }
    if (ch != L'0') {
      nonzero_line = true;
    }
  }
  return nonzero_line;
}

struct ParsedLockWarn {
  std::wstring lock_label;
  DWORD waiter_tid = 0u;
  std::wstring waiter_site;
  bool has_exclusive_owner = false;
  DWORD owner_tid = 0u;
  std::wstring owner_site;
};

struct ParsedLockResolved {
  std::wstring lock_label;
  DWORD waiter_tid = 0u;
};

bool ParseLockWarnMessage(std::wstring_view msg, ParsedLockWarn *out) {
  std::wstring_view cur = msg;
  std::wstring_view label;
  std::wstring_view waiter;
  std::wstring_view waiter_site;
  if (!ConsumeWidePrefix(&cur, L"Stuck trying to lock \"<no name>\" (") ||
      !ConsumeWideUntil(&cur, L") in thread ", &label) ||
      !ConsumeWideUntil(&cur, L" at ", &waiter) ||
      !ConsumeWideUntil(&cur, L". ", &waiter_site)) {
    return false;
  }
  DWORD waiter_tid = 0u;
  if (!IsKnownLockDebugLabel(label) ||
      !ParseDecimalThreadId(waiter, &waiter_tid) ||
      !IsCallSiteToken(waiter_site)) {
    return false;
  }
  out->lock_label.assign(label);
  out->waiter_tid = waiter_tid;
  out->waiter_site.assign(waiter_site);
  out->owner_tid = 0u;
  out->owner_site.clear();
  if (cur == L"This resource has an unknown shared lock.") {
    out->has_exclusive_owner = false;
    return true;
  }
  std::wstring_view owner;
  if (!ConsumeWidePrefix(&cur, L"Current exclusive owner is thread ") ||
      !ConsumeWideUntil(&cur, L" with outermost lock at ", &owner) ||
      cur.empty() || cur.back() != L'.') {
    return false;
  }
  const std::wstring_view owner_site = cur.substr(0, cur.size() - 1u);
  DWORD owner_tid = 0u;
  if (!ParseDecimalThreadId(owner, &owner_tid) ||
      !IsCallSiteToken(owner_site)) {
    return false;
  }
  out->has_exclusive_owner = true;
  out->owner_tid = owner_tid;
  out->owner_site.assign(owner_site);
  return true;
}

bool ParseLockResolvedMessage(std::wstring_view msg, ParsedLockResolved *out) {
  std::wstring_view cur = msg;
  std::wstring_view label;
  if (!ConsumeWidePrefix(&cur, L"Blocking on ERESOURCE ") ||
      !ConsumeWideUntil(&cur, L" has resolved on thread ", &label)) {
    return false;
  }
  DWORD waiter_tid = 0u;
  if (!IsKnownLockDebugLabel(label) ||
      !ParseDecimalThreadId(cur, &waiter_tid)) {
    return false;
  }
  out->lock_label.assign(label);
  out->waiter_tid = waiter_tid;
  return true;
}

bool IsCompleteLockWarnText(std::wstring_view text) noexcept {
  if (text.empty() || text.back() != L'.') {
    return false;
  }
  return text.find(L" with outermost lock at ") != std::wstring_view::npos ||
         text.find(L" This resource has an unknown shared lock.") !=
             std::wstring_view::npos;
}

bool StartsStandaloneDokanInfoLog(std::wstring_view chunk) noexcept {
  static constexpr std::wstring_view kPrefixes[] = {
      L"Stuck trying to lock \"", L"Blocking on ERESOURCE ",
      L"Entered event release.",  L"Starting unmount for device ",
      L"Finished event release.", L"Event start using mount ID: ",
      L"Finished event start ",   L"Mounting successfully done.",
  };
  for (const std::wstring_view prefix : kPrefixes) {
    if (chunk.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

struct CollectedLockLog {
  std::vector<std::wstring> warnings;
  std::vector<std::wstring> resolved;
  std::wstring pending_warning;
  bool saw_release_done = false;
};

// Reads dokan3 DOKANFS_INFO_MSG records after after_record in ascending
// RecordNumber order and reassembles multi-packet DokanLockWarn strings split
// by DokanPrintToSysLog's ERROR_LOG_MAXIMUM_SIZE chunking.
bool CollectDokanLockLogAfter(DWORD after_record, CollectedLockLog *out,
                              DWORD *error_out) {
  *out = CollectedLockLog{};
  std::vector<std::wstring> chunks;
  if (!ReadDokanInfoEventStringsAfter(after_record, &chunks, error_out)) {
    return false;
  }

  constexpr size_t kMaxReassembledChars = 2048u;
  std::wstring pending;
  for (const std::wstring &chunk : chunks) {
    if (!pending.empty() && StartsStandaloneDokanInfoLog(chunk)) {
      out->warnings.push_back(std::move(pending));
      pending.clear();
    }
    if (chunk == kEventReleaseDoneMsg) {
      out->saw_release_done = true;
      continue;
    }
    if (chunk.starts_with(L"Blocking on ERESOURCE ")) {
      out->resolved.push_back(chunk);
      continue;
    }
    if (chunk.starts_with(L"Stuck trying to lock \"")) {
      pending = chunk;
    } else if (!pending.empty()) {
      pending += chunk;
    } else {
      continue;
    }
    if (IsCompleteLockWarnText(pending) ||
        pending.size() > kMaxReassembledChars) {
      out->warnings.push_back(std::move(pending));
      pending.clear();
    }
  }
  out->pending_warning = std::move(pending);
  return true;
}

bool HasLockWarnForWaiter(const CollectedLockLog &log, DWORD waiter_tid) {
  for (const std::wstring &raw : log.warnings) {
    ParsedLockWarn warn;
    if (ParseLockWarnMessage(raw, &warn) && warn.waiter_tid == waiter_tid) {
      return true;
    }
  }
  return false;
}

void VerifyCollectedLockLog(const CollectedLockLog &log,
                            DWORD expected_owner_tid,
                            DWORD expected_waiter_tid) {
  EXPECT_TRUE(log.saw_release_done);
  EXPECT_TRUE(log.pending_warning.empty())
      << "Unfinalized trailing DokanLockWarn fragment: "
      << fstest::core::WideToUtf8(log.pending_warning);
  ASSERT_FALSE(log.warnings.empty())
      << "Expected at least one DokanLockWarn System event";
  ASSERT_FALSE(log.resolved.empty())
      << "Expected at least one DokanLockNotifyResolved System event";

  std::vector<ParsedLockResolved> parsed_resolved;
  for (const std::wstring &raw : log.resolved) {
    EXPECT_FALSE(ContainsHexAddressToken(raw))
        << "DokanLockNotifyResolved contained a hex address token: "
        << fstest::core::WideToUtf8(raw);
    ParsedLockResolved item;
    if (!ParseLockResolvedMessage(raw, &item)) {
      ADD_FAILURE() << "Malformed DokanLockNotifyResolved message: "
                    << fstest::core::WideToUtf8(raw);
      continue;
    }
    parsed_resolved.push_back(std::move(item));
  }

  size_t exclusive_count = 0u;
  bool saw_expected_waiter = false;
  ParsedLockWarn first_exclusive;
  for (const std::wstring &raw : log.warnings) {
    EXPECT_FALSE(ContainsHexAddressToken(raw))
        << "DokanLockWarn contained a hex address token: "
        << fstest::core::WideToUtf8(raw);
    ParsedLockWarn warn;
    if (!ParseLockWarnMessage(raw, &warn)) {
      ADD_FAILURE() << "Malformed DokanLockWarn message: "
                    << fstest::core::WideToUtf8(raw);
      continue;
    }
    if (!warn.has_exclusive_owner) {
      continue;
    }
    EXPECT_EQ(warn.lock_label, L"FCB.MainResource");
    EXPECT_EQ(warn.owner_tid, expected_owner_tid);
    EXPECT_NE(warn.owner_tid, warn.waiter_tid);
    EXPECT_TRUE(warn.owner_site.starts_with(L"DokanAcquireFcbForSectionSync:"))
        << "Unexpected owner site: "
        << fstest::core::WideToUtf8(warn.owner_site);
    const bool matched =
        std::any_of(parsed_resolved.begin(), parsed_resolved.end(),
                    [&](const ParsedLockResolved &res) {
                      return res.lock_label == warn.lock_label &&
                             res.waiter_tid == warn.waiter_tid;
                    });
    EXPECT_TRUE(matched) << "No matching DokanLockNotifyResolved for label="
                         << fstest::core::WideToUtf8(warn.lock_label)
                         << " tid=" << warn.waiter_tid;
    if (warn.waiter_tid == expected_waiter_tid) {
      saw_expected_waiter = true;
    }
    if (exclusive_count == 0u) {
      first_exclusive = warn;
    } else {
      EXPECT_EQ(warn.lock_label, first_exclusive.lock_label);
      EXPECT_EQ(warn.owner_tid, first_exclusive.owner_tid);
      EXPECT_EQ(warn.owner_site, first_exclusive.owner_site);
    }
    ++exclusive_count;
  }
  EXPECT_GE(exclusive_count, 1u)
      << "Expected an exclusive-owner DokanLockWarn entry";
  EXPECT_TRUE(saw_expected_waiter)
      << "Expected DokanLockWarn for blocked waiter tid="
      << expected_waiter_tid;
}

// Verifies single-waiter DOKAN_EVENT_DEBUG_LOCK contention emits object/lock
// type labels and numeric decimal thread IDs (with zero hex kernel addresses),
// a coherent (ExclusiveOwnerThreadId, ExclusiveLockSite) snapshot in
// DokanLockWarn, and a matching (label, TID) DokanLockNotifyResolved.
TEST(PagingAndFcbLockSuite,
     DebugLockWarnAndResolvedLogCoherentOwnerAndThreadIds) {
  // Keep >= 5 s of headroom above the 10 s mount-start Event Log fence so the
  // idle raw pump's SendFsctlBounded wait cannot time out while fencing.
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{15000});
  const DWORD fence_timeout_ms =
      (std::min)(wait_ms - DWORD{5000}, DWORD{10000});
  DWORD pre_start_record = 0u;
  DWORD ev_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryLatestSystemEventRecord(&pre_start_record, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  RawFcbMountHarness env;
  ASSERT_NO_FATAL_FAILURE(env.Start(DOKAN_EVENT_DEBUG_LOCK,
                                    /*gc_interval_ms=*/0, L"lock_fmt_probe.bin",
                                    wait_ms));

  DWORD baseline_record = 0u;
  ASSERT_TRUE(
      WaitForDokanMountStartFence(pre_start_record, env.session.info().mount_id,
                                  fence_timeout_ms, &baseline_record, &ev_err))
      << fstest::core::FormatWin32Error(ev_err);

  const std::wstring leaf = L"lock_fmt_target.bin";
  {
    std::lock_guard<std::mutex> lock(env.st->mu);
    env.st->tracked_src_key = ControllableFs::NormalizeKey(L"\\" + leaf);
  }
  constexpr ULONG kFileOpts =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  auto h_map = OpenNtObject(env.nt_prefix + leaf,
                            FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, kFileOpts);
  auto h_q1 =
      OpenNtObject(env.nt_prefix + leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   kShareAll, kFileOpts);
  auto reply_disk =
      OpenNtObject(env.disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                   /*create_options=*/0);
  ASSERT_TRUE(h_map.ok()) << fstest::core::FormatNtStatus(h_map.status);
  ASSERT_TRUE(h_q1.ok()) << fstest::core::FormatNtStatus(h_q1.status);
  ASSERT_TRUE(reply_disk.ok())
      << fstest::core::FormatNtStatus(reply_disk.status);

  DebugLockHandles handles;
  handles.map_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*h_map.value));
  handles.query1_h =
      std::make_shared<fstest::core::UniqueHandle>(std::move(*h_q1.value));
  handles.reply_disk = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*reply_disk.value));

  auto map_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  auto map_tid = std::make_shared<std::atomic<DWORD>>(0u);
  auto map_done = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(map_done->valid());

  std::shared_ptr<QueryWaitResult> q1;
  {
    ScopedWorker map_worker(wait_ms);
    ScopedWorker query1_worker(wait_ms);
    HeldRepliesGuard guard(env.st, handles.reply_disk->get(), wait_ms);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      ::ResetEvent(env.st->std_info_held.get());
      env.st->map_std_info_eof = kBlockSize;
      env.st->hold_std_info = true;
    }
    ASSERT_TRUE(map_worker.Start([h = handles.map_h, map_err, map_tid,
                                  map_done] {
      map_tid->store(::GetCurrentThreadId(), std::memory_order_release);
      ::SetLastError(ERROR_SUCCESS);
      fstest::core::UniqueHandle sec(::CreateFileMappingW(
          h->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
      if (!sec.valid()) {
        map_err->store(::GetLastError(), std::memory_order_release);
      }
      ::SetEvent(map_done->get());
    }));
    ASSERT_TRUE(WaitForLockedStdInfoHold(env.st, handles, map_done->get(),
                                         wait_ms, &guard, &query1_worker, &q1))
        << "CreateFileMappingW did not hold Fcb->MainResource across "
           "FileStandardInformation; map_err="
        << fstest::core::FormatWin32Error(
               map_err->load(std::memory_order_acquire));

    // Keep a single waiter blocked past the 1 s DokanLockWarn threshold so its
    // multi-packet System Event Log chunks cannot interleave with a peer
    // waiter.
    const DWORD waiter_tid = q1->thread_id.load(std::memory_order_acquire);
    ASSERT_NE(waiter_tid, 0u);
    WaitBoundedMs(1100u);
    const ULONGLONG warn_deadline = ::GetTickCount64() + 2500u;
    while (::GetTickCount64() < warn_deadline) {
      CollectedLockLog probe;
      DWORD probe_err = ERROR_SUCCESS;
      if (CollectDokanLockLogAfter(baseline_record, &probe, &probe_err) &&
          HasLockWarnForWaiter(probe, waiter_tid)) {
        break;
      }
      WaitBoundedMs(50u);
    }
    EXPECT_EQ(::WaitForSingleObject(q1->done.get(), 0u), WAIT_TIMEOUT);

    {
      std::lock_guard<std::mutex> lock(env.st->mu);
      env.st->map_std_info_eof = 0;
    }
    const FsctlOutcome rel =
        SendHeldStdInfoReply(handles.reply_disk->get(), guard.std_info_ev,
                             /*end_of_file=*/0, wait_ms);
    if (rel.succeeded_strict()) {
      guard.std_info_pending = false;
    }
    ASSERT_TRUE(rel.succeeded_strict())
        << fstest::core::FormatNtStatus(rel.status);

    ASSERT_TRUE(map_worker.Join(wait_ms));
    ASSERT_TRUE(query1_worker.Join(wait_ms));
  }

  EXPECT_EQ(map_err->load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_FILE_INVALID));
  EXPECT_EQ(q1->status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             q1->status.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(q1->mu);
    EXPECT_EQ(q1->name, L"\\" + leaf);
  }

  handles.query1_h.reset();
  handles.map_h.reset();
  handles.reply_disk.reset();
  ASSERT_NO_FATAL_FAILURE(env.Stop());

  CollectedLockLog log;
  bool last_ok = false;
  DWORD scan_err = ERROR_SUCCESS;
  const ULONGLONG log_deadline =
      ::GetTickCount64() + (std::min)(wait_ms, DWORD{10000});
  for (;;) {
    last_ok = CollectDokanLockLogAfter(baseline_record, &log, &scan_err);
    const bool ready = !log.warnings.empty() && !log.resolved.empty() &&
                       log.pending_warning.empty() && log.saw_release_done;
    if ((last_ok && ready) || ::GetTickCount64() >= log_deadline) {
      break;
    }
    WaitBoundedMs(50u);
  }
  ASSERT_TRUE(last_ok) << fstest::core::FormatWin32Error(scan_err);
  const DWORD expected_owner_tid = map_tid->load(std::memory_order_acquire);
  const DWORD expected_waiter_tid =
      q1->thread_id.load(std::memory_order_acquire);
  ASSERT_NE(expected_owner_tid, 0u);
  ASSERT_NE(expected_waiter_tid, 0u);
  VerifyCollectedLockLog(log, expected_owner_tid, expected_waiter_tid);
}

struct FlagRaceState {
  fstest::core::UniqueHandle start_ev;
  std::atomic<bool> stop{false};
  std::atomic<bool> abort{false};
  std::atomic<NTSTATUS> write_err{STATUS_SUCCESS};
  std::atomic<DWORD> disp_err{ERROR_SUCCESS};
  std::atomic<int> write_count{0};
  std::atomic<int> toggle_count{0};
  std::atomic<int> closed_count{0};
};

struct FlagRaceGuard {
  std::shared_ptr<FlagRaceState> st;
  ~FlagRaceGuard() {
    if (st == nullptr) {
      return;
    }
    st->abort.store(true, std::memory_order_release);
    st->stop.store(true, std::memory_order_release);
    if (st->start_ev.valid()) {
      ::SetEvent(st->start_ev.get());
    }
  }
};

void RecordFirstNtError(std::atomic<NTSTATUS> *slot, NTSTATUS status) noexcept {
  NTSTATUS expected = STATUS_SUCCESS;
  slot->compare_exchange_strong(expected, status, std::memory_order_acq_rel);
}

void RunFlagRaceWriter(const std::shared_ptr<fstest::core::UniqueHandle> &h,
                       const std::shared_ptr<FlagRaceState> &st, uint8_t fill,
                       int min_writes, DWORD timeout_ms) {
  if (::WaitForSingleObject(st->start_ev.get(), timeout_ms) != WAIT_OBJECT_0) {
    RecordFirstNtError(&st->write_err, STATUS_IO_TIMEOUT);
    st->abort.store(true, std::memory_order_release);
    return;
  }
  std::array<uint8_t, 64> payload{};
  payload.fill(fill);
  int local_writes = 0;
  while (!st->abort.load(std::memory_order_acquire) &&
         (!st->stop.load(std::memory_order_acquire) ||
          local_writes < min_writes)) {
    ULONG_PTR info = 0u;
    const NTSTATUS status = NtSyncTransferAt(
        h->get(), /*byte_offset=*/0, payload.data(),
        static_cast<ULONG>(payload.size()), /*is_write=*/true, &info);
    if (status != STATUS_SUCCESS || info != payload.size()) {
      NTSTATUS err = status;
      if (err == STATUS_SUCCESS) {
        err = STATUS_UNSUCCESSFUL;
      }
      RecordFirstNtError(&st->write_err, err);
      st->abort.store(true, std::memory_order_release);
      return;
    }
    ++local_writes;
    st->write_count.fetch_add(1, std::memory_order_acq_rel);
  }
}

bool SetDispositionFlag(HANDLE h, bool delete_file) noexcept {
  FILE_DISPOSITION_INFO disp{};
  if (delete_file) {
    disp.DeleteFile = TRUE;
  }
  return ::SetFileInformationByHandle(h, FileDispositionInfo, &disp,
                                      sizeof(disp)) != FALSE;
}

void RunFlagRaceDispositionToggler(
    const std::shared_ptr<fstest::core::UniqueHandle> &h,
    const std::shared_ptr<FlagRaceState> &st, int toggle_iters,
    DWORD timeout_ms) {
  if (::WaitForSingleObject(st->start_ev.get(), timeout_ms) != WAIT_OBJECT_0) {
    st->disp_err.store(WAIT_TIMEOUT, std::memory_order_release);
    st->abort.store(true, std::memory_order_release);
    return;
  }
  for (int i = 0;
       i < toggle_iters && !st->abort.load(std::memory_order_acquire); ++i) {
    if (!SetDispositionFlag(h->get(), (i % 2) == 0)) {
      st->disp_err.store(::GetLastError(), std::memory_order_release);
      st->abort.store(true, std::memory_order_release);
      return;
    }
    st->toggle_count.fetch_add(1, std::memory_order_acq_rel);
  }
}

void RunFlagRaceCloser(
    const std::shared_ptr<std::vector<fstest::core::UniqueHandle>> &handles,
    const std::shared_ptr<FlagRaceState> &st, DWORD timeout_ms) {
  if (::WaitForSingleObject(st->start_ev.get(), timeout_ms) != WAIT_OBJECT_0) {
    st->abort.store(true, std::memory_order_release);
    return;
  }
  for (auto &h : *handles) {
    if (st->abort.load(std::memory_order_acquire)) {
      return;
    }
    h.reset();
    st->closed_count.fetch_add(1, std::memory_order_acq_rel);
    ::SwitchToThread();
  }
}

void RunConcurrentFcbFlagRaceRound(const std::shared_ptr<ControllableFs> &fs,
                                   const ScopedMount &mount,
                                   const std::wstring &dir_rel, int round,
                                   DWORD timeout_ms) {
  constexpr int kDocHandles = 6;
  constexpr int kToggleIters = 40;
  constexpr int kMinWritesPerWorker = 16;
  constexpr size_t kWriteLen = 64u;
  constexpr uint8_t kSeedFill = 0x11u;
  const uint8_t write_fill =
      static_cast<uint8_t>(0x40u + static_cast<unsigned>(round));
  const bool expect_deleted = (round % 2) == 1;
  const std::wstring leaf = L"flag_race_" + std::to_wstring(round) + L".bin";
  const std::wstring rel = dir_rel + L"\\" + leaf;
  const std::wstring fs_path = L"\\" + rel;
  const std::wstring full = mount.Path(rel);

  fs->SeedFile(fs_path, std::vector<uint8_t>(kBlockSize, kSeedFill));

  // Pre-open all handles before toggling DELETE_PENDING so closing the
  // FILE_FLAG_DELETE_ON_CLOSE handles never drops UncleanCount to 0 mid-race.
  auto open_file = [&full](DWORD access, DWORD flags) {
    return std::make_shared<fstest::core::UniqueHandle>(
        ::CreateFileW(full.c_str(), access, kShareAll, nullptr, OPEN_EXISTING,
                      flags, nullptr));
  };
  auto h_write1 = open_file(GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h_write1->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  auto h_write2 = open_file(GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h_write2->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  auto h_disp = open_file(DELETE | FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(h_disp->valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  auto doc_handles =
      std::make_shared<std::vector<fstest::core::UniqueHandle>>();
  doc_handles->reserve(static_cast<size_t>(kDocHandles));
  for (int i = 0; i < kDocHandles; ++i) {
    fstest::core::UniqueHandle h(::CreateFileW(
        full.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    ASSERT_TRUE(h.valid()) << "i=" << i << " "
                           << fstest::core::FormatWin32Error(::GetLastError());
    doc_handles->push_back(std::move(h));
  }

  // Prime cached FileSize so the very first 64-byte write at offset 0 is
  // non-extending and runs DokanApplyWriteCompletionFlags without MainResource.
  const auto initial_info = fstest::core::QueryStandardInfo(h_disp->get());
  ASSERT_TRUE(initial_info.ok())
      << fstest::core::FormatNtStatus(initial_info.status);
  ASSERT_EQ(initial_info.value->end_of_file.QuadPart,
            static_cast<LONGLONG>(kBlockSize));

  auto st = std::make_shared<FlagRaceState>();
  st->start_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(st->start_ev.valid());

  {
    ScopedWorker writer1(timeout_ms);
    ScopedWorker writer2(timeout_ms);
    ScopedWorker toggler(timeout_ms);
    ScopedWorker closer(timeout_ms);
    FlagRaceGuard guard{st};

    ASSERT_TRUE(writer1.Start([h_write1, st, write_fill, timeout_ms] {
      RunFlagRaceWriter(h_write1, st, write_fill, kMinWritesPerWorker,
                        timeout_ms);
    }));
    ASSERT_TRUE(writer2.Start([h_write2, st, write_fill, timeout_ms] {
      RunFlagRaceWriter(h_write2, st, write_fill, kMinWritesPerWorker,
                        timeout_ms);
    }));
    ASSERT_TRUE(toggler.Start([h_disp, st, timeout_ms] {
      RunFlagRaceDispositionToggler(h_disp, st, kToggleIters, timeout_ms);
    }));
    ASSERT_TRUE(closer.Start([doc_handles, st, timeout_ms] {
      RunFlagRaceCloser(doc_handles, st, timeout_ms);
    }));

    ASSERT_NE(::SetEvent(st->start_ev.get()), FALSE);
    ASSERT_TRUE(toggler.Join(timeout_ms));
    ASSERT_TRUE(closer.Join(timeout_ms));

    // Force a real DOKAN_FCB_STATE_DELETE_PENDING transition to expect_deleted
    // while both writers remain active (bypassing the same-state no-op in
    // DokanCoreValidateDisposition) so a clobbered DELETE_PENDING bit is
    // observable both before and after the writers drain.
    ASSERT_TRUE(SetDispositionFlag(h_disp->get(), !expect_deleted))
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_TRUE(SetDispositionFlag(h_disp->get(), expect_deleted))
        << fstest::core::FormatWin32Error(::GetLastError());
    const auto mid_info = fstest::core::QueryStandardInfo(h_disp->get());
    ASSERT_TRUE(mid_info.ok()) << fstest::core::FormatNtStatus(mid_info.status);
    EXPECT_EQ(mid_info.value->delete_pending != FALSE, expect_deleted);

    st->stop.store(true, std::memory_order_release);
    ASSERT_TRUE(writer1.Join(timeout_ms));
    ASSERT_TRUE(writer2.Join(timeout_ms));
  }

  EXPECT_EQ(st->write_err.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->write_err.load(std::memory_order_acquire));
  EXPECT_EQ(st->disp_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS))
      << fstest::core::FormatWin32Error(
             st->disp_err.load(std::memory_order_acquire));
  EXPECT_EQ(st->toggle_count.load(std::memory_order_acquire), kToggleIters);
  EXPECT_EQ(st->closed_count.load(std::memory_order_acquire), kDocHandles);
  EXPECT_GE(st->write_count.load(std::memory_order_acquire),
            2 * kMinWritesPerWorker);

  const auto final_info = fstest::core::QueryStandardInfo(h_disp->get());
  ASSERT_TRUE(final_info.ok())
      << fstest::core::FormatNtStatus(final_info.status);
  EXPECT_EQ(final_info.value->delete_pending != FALSE, expect_deleted);

  if (!expect_deleted) {
    // Force a real DokanClearFlag(DOKAN_FCB_STATE_DELETE_PENDING) after all
    // writers have joined so no later write can restore LAST_WRITE before the
    // cleanup watch below.
    ASSERT_TRUE(SetDispositionFlag(h_disp->get(), true))
        << fstest::core::FormatWin32Error(::GetLastError());
    ASSERT_TRUE(SetDispositionFlag(h_disp->get(), false))
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  // Verify the sticky DOKAN_FILE_CHANGE_LAST_WRITE bit remains set after the
  // race and (on even rounds) the forced post-join DokanClearFlag. Because
  // writers keep running until st->stop after toggler/closer join, this checks
  // final preservation rather than proving no transient mid-race clear was
  // re-set by a subsequent write.
  fstest::core::UniqueHandle lw_dir;
  AsyncRequestGuard lw_watch;
  ASSERT_NO_FATAL_FAILURE(ArmSingleDirWatch(
      mount.Path(dir_rel), FILE_NOTIFY_CHANGE_LAST_WRITE, &lw_dir, &lw_watch));
  h_write1->reset();
  ASSERT_NO_FATAL_FAILURE(ExpectModifiedWatchEvent(
      lw_dir.get(), &lw_watch, timeout_ms, leaf,
      "LAST_WRITE remains set after FCB flag race and disposition update"));
  lw_dir.reset();

  // Confirm a subsequent write's DokanSetFlag(DOKAN_FILE_CHANGE_LAST_WRITE)
  // preserves DOKAN_FCB_STATE_DELETE_PENDING without masking the check above.
  if (expect_deleted) {
    std::array<uint8_t, kWriteLen> tail{};
    tail.fill(write_fill);
    ULONG_PTR info = 0u;
    ASSERT_EQ(NtSyncTransferAt(h_write2->get(), /*byte_offset=*/0, tail.data(),
                               static_cast<ULONG>(tail.size()),
                               /*is_write=*/true, &info),
              STATUS_SUCCESS);
    EXPECT_EQ(info, kWriteLen);
    const auto post_write_info = fstest::core::QueryStandardInfo(h_disp->get());
    ASSERT_TRUE(post_write_info.ok())
        << fstest::core::FormatNtStatus(post_write_info.status);
    EXPECT_NE(post_write_info.value->delete_pending, FALSE);
  }

  h_write2->reset();
  h_disp->reset();

  std::vector<uint8_t> stored;
  if (expect_deleted) {
    EXPECT_FALSE(fs->ReadNodeBytes(fs_path, &stored));
    return;
  }
  ASSERT_TRUE(fs->ReadNodeBytes(fs_path, &stored));
  ASSERT_EQ(stored.size(), static_cast<size_t>(kBlockSize));
  EXPECT_TRUE(AllBytesEqual(
      std::vector<uint8_t>(
          stored.begin(),
          stored.begin() + static_cast<std::ptrdiff_t>(kWriteLen)),
      write_fill));
  EXPECT_EQ(stored[kWriteLen], kSeedFill);
}

// Stress-tests concurrent DokanSetFlag/DokanClearFlag updates on the same FCB
// across unlocked non-extending write completions
// (DOKAN_FILE_CHANGE_LAST_WRITE), FileDispositionInfo toggles, and
// FILE_FLAG_DELETE_ON_CLOSE handle cleanups (DOKAN_FCB_STATE_DELETE_PENDING)
// for operation success and absence of DBG ASSERTs, checks a forced
// DELETE_PENDING transition issued while writers remain active, and verifies
// final disjoint-bit preservation across a forced clear (even rounds) and a
// subsequent write (odd rounds).
TEST(PagingAndFcbLockSuite, ConcurrentWriteDispositionAndCloseFcbFlags) {
  constexpr int kRounds = 8;
  const DWORD timeout_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{10000});
  auto fs = ControllableFs::Create();
  const std::wstring dir_rel = L"flag_race_dir";
  fs->SeedDirectory(L"\\" + dir_rel);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  for (int round = 0; round < kRounds; ++round) {
    SCOPED_TRACE("round=" + std::to_string(round));
    ASSERT_NO_FATAL_FAILURE(
        RunConcurrentFcbFlagRaceRound(fs, mount, dir_rel, round, timeout_ms));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
