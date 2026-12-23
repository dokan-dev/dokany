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
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
  // Exercises the current pre-GAP-17 path where MoveFileExW permits renaming a
  // directory with open descendants (the NTFS STATUS_ACCESS_DENIED contract is
  // enforced separately in RenameDirectoryWithOpenCachedDescendantRejected).
  EXPECT_EQ(rename_err->load(std::memory_order_acquire), ERROR_SUCCESS);
  EXPECT_GE(paging_writes->load(std::memory_order_acquire), 1);

  // Verify mapped.bin and dirty2.bin backing bytes while their handles remain
  // open so FlushAllCachedFcb is verified directly rather than cleanup flush.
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
  mapped_h->reset();
  dirty2_h.reset();
  dirty1_h->reset();

  stored.clear();
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\tree_renamed\\dirty1.bin", &stored));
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

// Tracked as GAP-17 in baselines/dokan_driver.json: per [MS-FSA] 2.1.5.15.12,
// renaming a directory while descendant file handles stay open must fail with
// STATUS_ACCESS_DENIED and leave the directory unchanged.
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

// Tracked as GAP-32 in baselines/dokan_driver.json: IsCachedDescendantFcb uses
// case-sensitive StartsWith, so opening \PARENT\TREE\dirty2.bin and renaming
// \parent\tree on a default case-insensitive mount (nested beneath \parent so
// neither the renamed directory FCB nor the SL_OPEN_TARGET_DIRECTORY parent FCB
// shares a case-sensitive prefix; a root-level rename flushes everything via
// targetFcb "\") skips flushing dirty2.bin before rename completes. Superseded
// if GAP-17 starts rejecting open-descendant renames.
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

  fstest::core::UniqueHandle dirty2_h;
  ASSERT_NO_FATAL_FAILURE(DirtyUnmappedSection(
      mount.Path(L"PARENT\\TREE\\dirty2.bin"), 0x33u, &dirty2_h));
  std::vector<uint8_t> before;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\parent\\tree\\dirty2.bin", &before));
  if (AllBytesEqual(before, 0x33u)) {
    dirty2_h.reset();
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

  dirty2_h.reset();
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
      EXPECT_EQ(info_b.nNumberOfLinks, 1u);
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
    std::vector<uint8_t> stored_d;
    ASSERT_TRUE(fs->ReadNodeBytes(L"\\rn_d.bin", &stored_d));
    ASSERT_EQ(stored_d.size(), 64u);
    EXPECT_EQ(stored_d[0], static_cast<uint8_t>(0xEEu));
    const auto b_tag = static_cast<uint8_t>(tag + 1);
    EXPECT_TRUE(std::all_of(stored_d.begin() + 1, stored_d.end(),
                            [b_tag](uint8_t b) { return b == b_tag; }));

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
      const DWORD expected_links = (idx + 2u == retained.size()) ? 1u : 0u;
      EXPECT_EQ(info.nNumberOfLinks, expected_links) << "idx=" << idx;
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

bool CreateEventMatchesKey(const EVENT_CONTEXT *ev, ULONG_PTR bytes_received,
                           std::wstring_view want_key) {
  const size_t create_offset = offsetof(EVENT_CONTEXT, Operation.Create);
  const ULONG rel_offset = ev->Operation.Create.FileNameOffset;
  const ULONG name_bytes = ev->Operation.Create.FileNameLength;
  if (bytes_received < create_offset ||
      rel_offset > static_cast<size_t>(bytes_received) - create_offset ||
      name_bytes >
          static_cast<size_t>(bytes_received) - create_offset - rel_offset ||
      (name_bytes % sizeof(wchar_t)) != 0) {
    return false;
  }
  const size_t wchar_count = name_bytes / sizeof(wchar_t);
  std::wstring name(wchar_count, L'\0');
  if (name_bytes > 0) {
    const auto *src =
        reinterpret_cast<const uint8_t *>(&ev->Operation.Create) + rel_offset;
    std::memcpy(name.data(), src, name_bytes);
  }
  while (!name.empty() && name.back() == L'\0') {
    name.pop_back();
  }
  return ControllableFs::NormalizeKey(name) == want_key;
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
    reply.StructSize = sizeof(reply);
    reply.SerialNumber = ev->SerialNumber;
    reply.Context = ev->Context;
    if (ev->MajorFunction == kIrpMjClose) {
      // IRP_MJ_CLOSE does not register a pending IRP entry to complete.
      continue;
    }
    if (ev->MajorFunction == kIrpMjCreate) {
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
    const FsctlOutcome trailing =
        SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr,
                         in_size, nullptr, 0, st->timeout_ms);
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

// Tracked as GAP-31 in baselines/dokan_driver.json: DokanDispatchWrite omits
// FsRtlCheckLockForWriteAccess, letting non-paging writes succeed across
// another handle's exclusive or shared byte-range lock.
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

TEST(PagingAndFcbLockSuite, OpenChildHandleSeesRenamedParentDirectory) {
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
  ASSERT_EQ(rn.status, STATUS_SUCCESS)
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
  hdir.reset();

  const std::wstring want = L"\\RENAME_DIR_NEW\\CHILD.TXT";
  std::lock_guard<std::mutex> lock(rec->mu);
  ExpectAllPathsEqual(rec->read, want, "ReadFile");
  ExpectAllPathsEqual(rec->cleanup, want, "Cleanup");
  ExpectAllPathsEqual(rec->close, want, "CloseFile");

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

bool IsDestructiveCreateDisposition(ULONG disposition) noexcept {
  return disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF ||
         disposition == FILE_SUPERSEDE;
}

struct DestructiveCreateAttempt {
  const char *label;
  ACCESS_MASK access;
  ULONG disposition;
  ULONG extra_options;
};

void AssertDestructiveCreatesRejected(const std::wstring &nt_path,
                                      const std::atomic<int> &create_count,
                                      NTSTATUS expected_status,
                                      bool include_atomic_oplock,
                                      NTSTATUS alt_atomic_oplock_status = 0) {
  constexpr ULONG kSyncFile = fstest::nt::kFileNonDirectoryFile |
                              fstest::nt::kFileSynchronousIoNonalert;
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
    const int before = create_count.load(std::memory_order_acquire);
    auto res = fstest::core::NtCreateFilePath(
        nt_path, attempt.access, FILE_ATTRIBUTE_NORMAL, kShareAll,
        attempt.disposition, kSyncFile | attempt.extra_options);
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
    EXPECT_EQ(create_count.load(std::memory_order_acquire), before);
  }
}

// Probes the same live FCB (still pinned by an active mapping with zero open
// handles) to verify rejected destructive creates left no leaked ShareAccess
// or AtomicOplockRequestPending state. FsRtlOplockFsctrl denies exclusive RWH
// oplocks while a writable user mapping exists, so request RWH when only a
// read-only or SEC_IMAGE section pins the FCB.
void AssertLiveFcbCleanUnwind(const std::wstring &path,
                              bool has_writable_mapping) {
  const DWORD probe_share = has_writable_mapping ? FILE_SHARE_WRITE : 0u;
  fstest::core::UniqueHandle probe(::CreateFileW(
      path.c_str(), GENERIC_READ, probe_share, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(probe.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  if (!has_writable_mapping) {
    AsyncRequestGuard oplock_guard;
    ASSERT_TRUE(StartPendingOplockRequest(probe.get(),
                                          OPLOCK_LEVEL_CACHE_READ |
                                              OPLOCK_LEVEL_CACHE_WRITE |
                                              OPLOCK_LEVEL_CACHE_HANDLE,
                                          &oplock_guard));
    oplock_guard.CancelAndDrain();
  }
}

void AssertUserMappedOverwriteBlockedAndRecovers(
    const std::shared_ptr<ControllableFs> &fs, const std::wstring &path,
    const std::wstring &node_key, DWORD open_access, DWORD fl_protect,
    DWORD map_access) {
  const std::vector<uint8_t> seed(kFileSize, 0x4Du);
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

  const DWORD self_pid = ::GetCurrentProcessId();
  auto create_count = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_key);
  fs->SetHook(FsOp::kCreate, [create_count, norm_key, self_pid](
                                 const OpContext &ctx, NTSTATUS *st) {
    if (ctx.normalized_path != norm_key) {
      return false;
    }
    if (!IsDestructiveCreateDisposition(ctx.create_disposition)) {
      // Reject non-destructive PreCreate minifilter probes (e.g., WdFilter)
      // so they neither inflate create_count nor hold scan handles open during
      // FILE_OPEN_REQUIRING_OPLOCK checks.
      *st = STATUS_ACCESS_DENIED;
      return true;
    }
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      create_count->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  // With PAGE_READWRITE, FsRtlOplockFsctrl grants FILE_OPEN_REQUIRING_OPLOCK
  // on Server 2016-2022 (so DokanPrepareOverwriteOrSupersedeCreate rejects and
  // unwinds with STATUS_USER_MAPPED_FILE), whereas newer Windows 11 builds
  // decline it with STATUS_OPLOCK_NOT_GRANTED ahead of section checks while
  // writable user references exist. With PAGE_READONLY, all OS builds reserve
  // the atomic oplock and unwind on STATUS_USER_MAPPED_FILE.
  const NTSTATUS alt_atomic_status =
      (fl_protect == PAGE_READWRITE) ? STATUS_OPLOCK_NOT_GRANTED : 0;
  AssertDestructiveCreatesRejected(fstest::core::VerbatimToNtPath(path),
                                   *create_count, STATUS_USER_MAPPED_FILE,
                                   /*include_atomic_oplock=*/true,
                                   alt_atomic_status);
  fs->ClearHooks();

  // Verify zero leaked share-access or atomic-oplock reservations on the same
  // live FCB while the mapping still pins it.
  ASSERT_NO_FATAL_FAILURE(
      AssertLiveFcbCleanUnwind(path, fl_protect == PAGE_READWRITE));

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
    const std::wstring &node_key, const std::vector<uint8_t> &pe_bytes) {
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

  const DWORD self_pid = ::GetCurrentProcessId();
  auto create_count = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  const std::wstring norm_key = ControllableFs::NormalizeKey(node_key);
  fs->SetHook(FsOp::kCreate, [create_count, norm_key, self_pid](
                                 const OpContext &ctx, NTSTATUS *st) {
    if (ctx.normalized_path != norm_key) {
      return false;
    }
    if (!IsDestructiveCreateDisposition(ctx.create_disposition)) {
      *st = STATUS_ACCESS_DENIED;
      return true;
    }
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      create_count->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  const std::wstring nt_path = fstest::core::VerbatimToNtPath(path);
  {
    // With h_exec still open (UncleanCount == 1), FILE_OPEN_REQUIRING_OPLOCK
    // is evaluated by FsRtlOplockFsctrl ahead of the image-section check, so
    // keep the atomic-oplock rejection case in the mapping-only phase below
    // (UncleanCount == 0).
    SCOPED_TRACE("with_handle_open");
    AssertDestructiveCreatesRejected(nt_path, *create_count,
                                     STATUS_SHARING_VIOLATION,
                                     /*include_atomic_oplock=*/false);
  }
  h_exec.reset();
  {
    SCOPED_TRACE("with_only_sec_image_mapping");
    AssertDestructiveCreatesRejected(nt_path, *create_count,
                                     STATUS_SHARING_VIOLATION,
                                     /*include_atomic_oplock=*/true);
  }
  fs->ClearHooks();

  // Verify zero leaked share-access or atomic-oplock reservations on the same
  // live FCB while the SEC_IMAGE view still pins it.
  ASSERT_NO_FATAL_FAILURE(
      AssertLiveFcbCleanUnwind(path, /*has_writable_mapping=*/false));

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
  ASSERT_NE(::WriteFile(h_new.get(), short_payload.data(), kShortWriteLen,
                        &written, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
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
          FILE_MAP_READ | FILE_MAP_WRITE));
    }
    {
      SCOPED_TRACE("read_only_data_mapping");
      ASSERT_NO_FATAL_FAILURE(AssertUserMappedOverwriteBlockedAndRecovers(
          fs, mount.Path(L"mapped_ro.dat"), L"\\mapped_ro.dat", GENERIC_READ,
          PAGE_READONLY, FILE_MAP_READ));
    }
    {
      SCOPED_TRACE("sec_image_mapping");
      ASSERT_NO_FATAL_FAILURE(AssertImageMappedOverwriteBlockedAndRecovers(
          fs, mount.Path(L"mapped_img.dll"), L"\\mapped_img.dll", pe_bytes));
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
  auto parked = std::make_shared<std::atomic<bool>>(false);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kCreate, [gate, parked, norm_key, self_pid, fail_create](
                                 const OpContext &ctx, NTSTATUS *st) {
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
      if (!parked->exchange(true, std::memory_order_acq_rel)) {
        gate->Enter();
      }
      if (fail_create) {
        *st = STATUS_ACCESS_DENIED;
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

  if (fail_create) {
    EXPECT_EQ(create_err->load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_ACCESS_DENIED));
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
  // kPostCreate. Write 8 KiB via h_existing so DokanCompleteWrite records the
  // concurrent EOF before DokanCompleteCreate runs.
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
  ASSERT_NE(
      ::WriteFile(h_existing2.get(), inplace_buf.data(),
                  static_cast<DWORD>(inplace_buf.size()), &written, nullptr),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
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

}  // namespace
}  // namespace dokan_driver_test
