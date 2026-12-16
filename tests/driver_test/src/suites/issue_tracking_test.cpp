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
#include "harness/gate.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::EqualsIgnoreCase;
using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::Ntdll;
using fstest::core::UniqueHandle;
namespace nt = fstest::nt;

std::wstring MakeUniqueUncName(const wchar_t *tag) {
  static std::atomic<uint64_t> seq{0};
  const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
  return std::wstring(L"\\dkit_") + tag + L"_" +
         std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(n) +
         L"\\s";
}

bool RunConsoleCommand(const std::wstring &exe, const std::wstring &cmdline,
                       DWORD timeout_ms, DWORD *exit_code_out,
                       std::string *output_out, std::string *error_out) {
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE raw_read = INVALID_HANDLE_VALUE;
  HANDLE raw_write = INVALID_HANDLE_VALUE;
  if (::CreatePipe(&raw_read, &raw_write, &sa, 0) == FALSE) {
    *error_out = "CreatePipe failed: " + FormatWin32Error(::GetLastError());
    return false;
  }
  UniqueHandle pipe_read(raw_read);
  UniqueHandle pipe_write(raw_write);
  if (::SetHandleInformation(pipe_read.get(), HANDLE_FLAG_INHERIT, 0) ==
      FALSE) {
    *error_out =
        "SetHandleInformation failed: " + FormatWin32Error(::GetLastError());
    return false;
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = pipe_write.get();
  si.hStdError = pipe_write.get();
  si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);

  std::wstring mutable_cmd = cmdline;
  PROCESS_INFORMATION pi{};
  if (::CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) == FALSE) {
    *error_out = "CreateProcessW failed: " + FormatWin32Error(::GetLastError());
    return false;
  }
  UniqueHandle proc(pi.hProcess);
  UniqueHandle thread(pi.hThread);
  pipe_write.reset();

  auto buf = std::make_shared<std::string>();
  const HANDLE r_handle = pipe_read.get();
  ScopedWorker reader(timeout_ms);
  if (!reader.Start([r_handle, buf] {
        char chunk[1024];
        DWORD got = 0;
        while (::ReadFile(r_handle, chunk, sizeof(chunk), &got, nullptr) !=
                   FALSE &&
               got > 0) {
          buf->append(chunk, chunk + got);
        }
      })) {
    ::TerminateProcess(proc.get(), 1u);
    *error_out = "Failed to start pipe reader";
    return false;
  }

  const DWORD wait_rc = ::WaitForSingleObject(proc.get(), timeout_ms);
  if (wait_rc != WAIT_OBJECT_0) {
    ::TerminateProcess(proc.get(), 1u);
    static_cast<void>(::WaitForSingleObject(proc.get(), 5000));
    reader.CancelSyncIo();
    const bool joined = reader.Join(5000);
    if (joined) {
      pipe_read.reset();
    } else {
      static_cast<void>(pipe_read.release());
    }
    *error_out = "Command timed out";
    return false;
  }
  DWORD code = 0;
  ::GetExitCodeProcess(proc.get(), &code);
  if (!reader.Join(5000)) {
    reader.CancelSyncIo();
    if (!reader.Join(5000)) {
      static_cast<void>(pipe_read.release());
      *error_out = "Pipe reader timed out";
      return false;
    }
  }
  *exit_code_out = code;
  *output_out = *buf;
  return true;
}

// Starts closing `file` on `closer`, waits until the worker thread is running,
// and lets CloseHandle settle up to `settle_ms` without stalling indefinitely
// on a driver that serializes IRP_MJ_CLEANUP behind a gated operation.
void CloseHandleAsyncAndSettle(ScopedWorker *closer,
                               std::shared_ptr<UniqueHandle> file,
                               DWORD timeout_ms, DWORD settle_ms) {
  auto started = std::make_shared<UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(started->valid()) << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(closer->Start([file = std::move(file), started] {
    ::SetEvent(started->get());
    file->reset();
  }));
  ASSERT_EQ(::WaitForSingleObject(started->get(), timeout_ms), WAIT_OBJECT_0);
  static_cast<void>(closer->Join(settle_ms));
}

template <typename EntryT>
bool QueryEntryField(HANDLE dir_handle, nt::FileInfoClass info_class,
                     std::wstring_view target_name, ULONG EntryT::*field,
                     ULONG *value_out, std::string *error_out) {
  static_assert(alignof(EntryT) <= alignof(uint64_t));
  constexpr size_t kBufBytes = 16384;
  std::vector<uint64_t> buf(kBufBytes / sizeof(uint64_t), 0u);
  const auto *raw_buf = reinterpret_cast<const uint8_t *>(buf.data());
  constexpr size_t kHeaderBytes = offsetof(EntryT, file_name);
  BOOLEAN restart = TRUE;
  for (int iter = 0; iter < 64; ++iter) {
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = Ntdll().NtQueryDirectoryFile(
        dir_handle, nullptr, nullptr, nullptr, &iosb, buf.data(),
        static_cast<ULONG>(kBufBytes), info_class,
        /*return_single_entry=*/FALSE, nullptr, restart);
    restart = FALSE;
    if (st == STATUS_NO_MORE_FILES) {
      break;
    }
    if (!nt::NtSuccess(st)) {
      *error_out = "NtQueryDirectoryFile failed: " + FormatNtStatus(st);
      return false;
    }
    const size_t valid_bytes =
        (std::min)(kBufBytes, static_cast<size_t>(iosb.information));
    size_t offset = 0;
    while (offset < valid_bytes) {
      if (valid_bytes - offset < kHeaderBytes) {
        *error_out = "Truncated directory entry header";
        return false;
      }
      const auto *entry = reinterpret_cast<const EntryT *>(raw_buf + offset);
      const size_t remaining_name = valid_bytes - (offset + kHeaderBytes);
      if ((entry->file_name_length % sizeof(WCHAR)) != 0 ||
          entry->file_name_length > remaining_name) {
        *error_out = "Invalid FileNameLength in directory entry";
        return false;
      }
      const std::wstring_view name(entry->file_name,
                                   entry->file_name_length / sizeof(WCHAR));
      if (EqualsIgnoreCase(name, target_name)) {
        *value_out = entry->*field;
        return true;
      }
      if (entry->next_entry_offset == 0) {
        break;
      }
      const size_t min_entry = kHeaderBytes + entry->file_name_length;
      if ((entry->next_entry_offset % alignof(EntryT)) != 0 ||
          entry->next_entry_offset < min_entry ||
          entry->next_entry_offset > valid_bytes - offset) {
        *error_out = "Invalid NextEntryOffset in directory entry";
        return false;
      }
      offset += entry->next_entry_offset;
    }
  }
  *error_out = "Entry not found";
  return false;
}

bool BufferContainsNotify(const uint8_t *buf, DWORD bytes, DWORD action,
                          std::wstring_view leaf) {
  constexpr size_t kHeaderBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
  constexpr size_t kAlign = alignof(FILE_NOTIFY_INFORMATION);
  size_t offset = 0;
  bool found = false;
  while (offset <= bytes && bytes - offset >= kHeaderBytes) {
    DWORD next_offset = 0;
    DWORD entry_action = 0;
    DWORD name_len = 0;
    std::memcpy(&next_offset, buf + offset, sizeof(next_offset));
    std::memcpy(&entry_action,
                buf + offset + offsetof(FILE_NOTIFY_INFORMATION, Action),
                sizeof(entry_action));
    std::memcpy(
        &name_len,
        buf + offset + offsetof(FILE_NOTIFY_INFORMATION, FileNameLength),
        sizeof(name_len));
    const size_t remaining_name = bytes - (offset + kHeaderBytes);
    if (name_len == 0 || (name_len % sizeof(WCHAR)) != 0 ||
        name_len > remaining_name) {
      ADD_FAILURE() << "Malformed FILE_NOTIFY_INFORMATION.FileNameLength="
                    << name_len << " at offset " << offset;
      return false;
    }
    std::wstring name(name_len / sizeof(WCHAR), L'\0');
    std::memcpy(name.data(), buf + offset + kHeaderBytes, name_len);
    if (entry_action == action && EqualsIgnoreCase(name, leaf)) {
      found = true;
    }
    const size_t min_entry = kHeaderBytes + name_len;
    if (next_offset == 0) {
      const size_t trailing = bytes - (offset + min_entry);
      if (trailing >= kAlign) {
        ADD_FAILURE() << "Unparsed trailing bytes (" << trailing
                      << ") after final FILE_NOTIFY_INFORMATION entry";
        return false;
      }
      return found;
    }
    if ((next_offset % kAlign) != 0 || next_offset < min_entry ||
        next_offset > bytes - offset) {
      ADD_FAILURE() << "Malformed FILE_NOTIFY_INFORMATION.NextEntryOffset="
                    << next_offset << " at offset " << offset;
      return false;
    }
    offset += next_offset;
  }
  if (bytes > 0) {
    ADD_FAILURE() << "Truncated FILE_NOTIFY_INFORMATION header at offset "
                  << offset << " of " << bytes << " bytes";
    return false;
  }
  return found;
}

// Verifies overlapped LockFileEx signals OVERLAPPED.hEvent (fast and gated) and
// overlapped UnlockFileEx completes cleanly when
// DOKAN_OPTION_FILELOCK_USER_MODE is enabled (#471). NtUnlockFile has no Event
// parameter in the NT ABI, so UnlockFileEx completes synchronously without
// signaling OVERLAPPED.hEvent (matching NTFS on Windows 11 26200) and is run on
// a worker thread when gated instead of waiting on hEvent.
TEST(IssueTrackingSuite, UserModeOverlappedLockSignalsEventAndUnlockCompletes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"UserLockVol");
  fs->SeedFile(L"\\lock.dat", std::vector<uint8_t>(4096, 0x22u));

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  fs->TrackGate(gate);
  auto use_gate = std::make_shared<std::atomic<bool>>(false);
  auto lock_calls = std::make_shared<std::atomic<int>>(0);
  auto unlock_calls = std::make_shared<std::atomic<int>>(0);

  fs->SetHook(FsOp::kLockFile,
              [gate, use_gate, lock_calls](const OpContext &, NTSTATUS *st) {
                lock_calls->fetch_add(1, std::memory_order_relaxed);
                if (use_gate->load(std::memory_order_acquire)) {
                  gate->Enter();
                }
                *st = STATUS_SUCCESS;
                return true;
              });
  fs->SetHook(FsOp::kUnlockFile,
              [gate, use_gate, unlock_calls](const OpContext &, NTSTATUS *st) {
                unlock_calls->fetch_add(1, std::memory_order_relaxed);
                if (use_gate->load(std::memory_order_acquire)) {
                  gate->Enter();
                }
                *st = STATUS_SUCCESS;
                return true;
              });
  ScopedClearHooks clear_hooks(fs);

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_FILELOCK_USER_MODE;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto h = std::make_shared<UniqueHandle>(::CreateFileW(
      mount.Path(L"lock.dat").c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h->valid()) << FormatWin32Error(::GetLastError());

  for (bool gated : {false, true}) {
    SCOPED_TRACE(gated ? "gated" : "fast");
    use_gate->store(gated, std::memory_order_release);

    {
      SCOPED_TRACE("LockFileEx");
      if (gated) {
        ASSERT_TRUE(gate->Reset());
      }
      AsyncRequestGuard req_guard{h->get(), std::make_unique<AsyncRequest>(64)};
      ASSERT_TRUE(req_guard.req->valid());
      GateReleaseGuard release_guard(gate);
      const BOOL ok = ::LockFileEx(h->get(), LOCKFILE_EXCLUSIVE_LOCK,
                                   /*dwReserved=*/0, 64, 0, &req_guard.req->ov);
      if (ok == FALSE) {
        const DWORD err = ::GetLastError();
        ASSERT_EQ(err, static_cast<DWORD>(ERROR_IO_PENDING))
            << FormatWin32Error(err);
        req_guard.req->pending = true;
      }
      if (gated) {
        ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
        gate->ReleaseAll();
      }
      if (req_guard.req->pending) {
        DWORD io_err = ERROR_SUCCESS;
        const auto res = WaitOverlappedError(h->get(), req_guard.req.get(),
                                             timeout_ms, &io_err);
        EXPECT_TRUE(res) << "LockFileEx did not signal OVERLAPPED.hEvent: "
                         << res.message();
        if (res) {
          EXPECT_EQ(io_err, static_cast<DWORD>(ERROR_SUCCESS))
              << FormatWin32Error(io_err);
        }
      } else {
        EXPECT_EQ(::WaitForSingleObject(req_guard.req->event.get(), 0),
                  WAIT_OBJECT_0)
            << "LockFileEx completed synchronously without signaling hEvent";
      }
      req_guard.CancelAndDrain();
      if (gated) {
        ASSERT_TRUE(gate->WaitForDrain(timeout_ms));
        EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
      }
    }

    {
      SCOPED_TRACE("UnlockFileEx");
      if (gated) {
        ASSERT_TRUE(gate->Reset());
      }
      auto unlock_req = std::make_shared<AsyncRequest>(64);
      ASSERT_TRUE(unlock_req->valid());
      auto unlock_ok = std::make_shared<std::atomic<bool>>(false);
      auto unlock_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
      ScopedWorker unlocker(timeout_ms * 2);
      GateReleaseGuard release_guard(gate);
      ASSERT_TRUE(unlocker.Start([h, unlock_req, unlock_ok, unlock_err] {
        const BOOL ok =
            ::UnlockFileEx(h->get(), /*dwReserved=*/0, 64, 0, &unlock_req->ov);
        if (ok != FALSE) {
          unlock_ok->store(true, std::memory_order_release);
        } else {
          unlock_err->store(::GetLastError(), std::memory_order_release);
        }
      }));
      if (gated) {
        ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
        gate->ReleaseAll();
      }
      ASSERT_TRUE(unlocker.Join(timeout_ms * 2));
      if (gated) {
        ASSERT_TRUE(gate->WaitForDrain(timeout_ms));
        EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
      }
      EXPECT_TRUE(unlock_ok->load(std::memory_order_acquire))
          << "UnlockFileEx failed: "
          << FormatWin32Error(unlock_err->load(std::memory_order_acquire));
    }
  }

  EXPECT_GE(lock_calls->load(std::memory_order_acquire), 2);
  EXPECT_GE(unlock_calls->load(std::memory_order_acquire), 2);
  h->reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies an active DOKAN_OPTION_NETWORK mount does not break `fltmc
// instances` with 0x80070057 (E_INVALIDARG) (#1305).
TEST(IssueTrackingSuite, NetworkMountKeepsFltmcInstancesHealthy) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  wchar_t sys_dir[MAX_PATH]{};
  const UINT len =
      ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
  ASSERT_GT(len, 0u);
  ASSERT_LT(len, static_cast<UINT>(std::size(sys_dir)));
  const std::wstring fltmc = std::wstring(sys_dir, len) + L"\\fltmc.exe";

  DWORD pre_code = 0;
  std::string pre_out;
  std::string err;
  if (!RunConsoleCommand(fltmc, L"\"fltmc.exe\" instances", timeout_ms,
                         &pre_code, &pre_out, &err) ||
      pre_code != 0u) {
    GTEST_SKIP() << "Baseline fltmc instances unavailable (code=" << pre_code
                 << ", err=" << err << "): " << pre_out;
  }

  auto fs = ControllableFs::Create(L"FltmcNetVol");
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = MakeUniqueUncName(L"fltmc");
  ScopedMount mount;
  ASSERT_TRUE(mount.Mount(fs, cfg, &err)) << err;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &err)) << err;

  DWORD during_code = 0;
  std::string during_out;
  ASSERT_TRUE(RunConsoleCommand(fltmc, L"\"fltmc.exe\" instances", timeout_ms,
                                &during_code, &during_out, &err))
      << err;
  EXPECT_EQ(during_code, 0u) << "fltmc instances failed while mounted:\n"
                             << during_out;
  EXPECT_EQ(during_out.find("0x80070057"), std::string::npos) << during_out;

  ASSERT_TRUE(mount.Unmount(timeout_ms, &err)) << err;

  DWORD post_code = 0;
  std::string post_out;
  ASSERT_TRUE(RunConsoleCommand(fltmc, L"\"fltmc.exe\" instances", timeout_ms,
                                &post_code, &post_out, &err))
      << err;
  EXPECT_EQ(post_code, 0u) << "fltmc instances failed after unmount:\n"
                           << post_out;
}

// Verifies closing a FILE_DELETE_ON_CLOSE handle while a second ZwCreateFile is
// parked in user mode neither deletes the file underneath a succeeding handle
// nor invokes Cleanup(DeletePending=TRUE) twice (#1451).
TEST(IssueTrackingSuite, DeleteOnCloseCleanupDoesNotDeleteUnderInFlightCreate) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"CleanupRace1Vol");
  const std::string payload = "alive";
  fs->SeedFile(L"\\race1.txt",
               std::vector<uint8_t>(payload.begin(), payload.end()));

  auto create_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  auto arm_create = std::make_shared<std::atomic<bool>>(false);
  fs->TrackGate(create_gate);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Park after HandleCreate opens the node (incrementing refcounts and setting
  // info->Context) and releases data_lock_, so h1's cleanup cannot mask the
  // kernel race by making the user-mode lookup return
  // STATUS_OBJECT_NAME_NOT_FOUND.
  fs->SetHook(FsOp::kPostCreate,
              [create_gate, arm_create](const OpContext &ctx, NTSTATUS *) {
                if (arm_create->load(std::memory_order_acquire) &&
                    ctx.normalized_path == L"\\RACE1.TXT") {
                  create_gate->Enter();
                }
                return false;
              });
  ScopedClearHooks clear_hooks(fs);

  const std::wstring target = mount.Path(L"race1.txt");
  auto h1 = std::make_shared<UniqueHandle>(::CreateFileW(
      target.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(h1->valid()) << FormatWin32Error(::GetLastError());

  arm_create->store(true, std::memory_order_release);
  auto h2_out = std::make_shared<UniqueHandle>();
  auto h2_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  {
    ScopedWorker opener(timeout_ms * 2);
    ScopedWorker closer(timeout_ms * 2);
    GateReleaseGuard release_guard(create_gate);
    ASSERT_TRUE(opener.Start([target, h2_out, h2_err] {
      UniqueHandle h(::CreateFileW(target.c_str(), GENERIC_READ, kShareAll,
                                   nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        h2_err->store(::GetLastError(), std::memory_order_release);
      } else {
        *h2_out = std::move(h);
      }
    }));
    ASSERT_TRUE(create_gate->WaitForEntries(1, timeout_ms));

    // Close the delete-on-close handle asynchronously so a serializing fix
    // cannot stall the main thread until create_gate's safety timeout expires.
    ASSERT_NO_FATAL_FAILURE(CloseHandleAsyncAndSettle(
        &closer, h1, timeout_ms, GetTestConfig().negative_wait_ms));

    arm_create->store(false, std::memory_order_release);
    create_gate->ReleaseAll();
    ASSERT_TRUE(closer.Join(timeout_ms * 2));
    ASSERT_TRUE(opener.Join(timeout_ms * 2));
    ASSERT_TRUE(create_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(create_gate->SafetyTimeoutCount(), 0);
  }

  int delete_cleanups_while_open = 0;
  for (const auto &rec : fs->SnapshotCleanupRecords()) {
    if (EqualsIgnoreCase(rec.path, L"\\RACE1.TXT") && rec.delete_pending) {
      ++delete_cleanups_while_open;
    }
  }
  if (h2_out->valid()) {
    EXPECT_EQ(delete_cleanups_while_open, 0)
        << "File was deleted while racing second create succeeded";
    h2_out->reset();
  } else {
    const DWORD err = h2_err->load(std::memory_order_acquire);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_ACCESS_DENIED))
        << "Unexpected racing open error (expected STATUS_DELETE_PENDING): "
        << FormatWin32Error(err);
  }

  int total_delete_cleanups = 0;
  for (const auto &rec : fs->SnapshotCleanupRecords()) {
    if (EqualsIgnoreCase(rec.path, L"\\RACE1.TXT") && rec.delete_pending) {
      ++total_delete_cleanups;
    }
  }
  EXPECT_EQ(total_delete_cleanups, 1);

  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies closing an overlapped handle while SetFileDisposition(TRUE) is still
// parked in user mode still deletes the file once the disposition returns
// (#1451).
TEST(IssueTrackingSuite,
     CloseWhileOverlappedSetDispositionPendingStillDeletes) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"CleanupRace2Vol");
  fs->SeedFile(L"\\race2.txt", std::vector<uint8_t>{1u, 2u, 3u});

  auto disp_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  fs->TrackGate(disp_gate);
  fs->SetHook(FsOp::kSetDisposition,
              [disp_gate](const OpContext &ctx, NTSTATUS *) {
                if (ctx.normalized_path == L"\\RACE2.TXT") {
                  disp_gate->Enter();
                }
                return false;
              });
  ScopedClearHooks clear_hooks(fs);

  // Heap-own IOSB and payload buffer before ScopedMount so ~ScopedMount drains
  // pending IRPs before cleanup; leak intentionally on any exit path where
  // explicit Unmount has not succeeded.
  struct PendingDispIo {
    alignas(nt::kInfoBufferAlignment) nt::IoStatusBlock iosb{};
    alignas(nt::kInfoBufferAlignment) nt::FileDispositionInfo disp_info{TRUE};
  };
  struct PendingIoLeakGuard {
    std::shared_ptr<PendingDispIo> io;
    const bool *unmounted = nullptr;
    ~PendingIoLeakGuard() {
      if (io != nullptr && (unmounted == nullptr || !*unmounted)) {
        static_cast<void>(new std::shared_ptr<PendingDispIo>(std::move(io)));
      }
    }
  };
  bool unmounted = false;
  auto pending_io = std::make_shared<PendingDispIo>();
  PendingIoLeakGuard pending_io_guard{pending_io, &unmounted};

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring target = mount.Path(L"race2.txt");
  auto shared_file = std::make_shared<UniqueHandle>(
      ::CreateFileW(target.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(shared_file->valid()) << FormatWin32Error(::GetLastError());

  // NtSetInformationFile has no Event parameter and blocks on FileObject->Event
  // until the IRP completes even on FILE_FLAG_OVERLAPPED handles, so issue it
  // on a dedicated worker thread while closing the handle from another worker.
  auto set_status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
  {
    const HANDLE raw_h = shared_file->get();
    ScopedWorker setter(timeout_ms * 2);
    ScopedWorker closer(timeout_ms * 2);
    GateReleaseGuard release_guard(disp_gate);
    ASSERT_TRUE(setter.Start([raw_h, pending_io, set_status] {
      const NTSTATUS st = Ntdll().NtSetInformationFile(
          raw_h, &pending_io->iosb, &pending_io->disp_info,
          sizeof(pending_io->disp_info),
          nt::FileInfoClass::FileDispositionInformation);
      set_status->store(st, std::memory_order_release);
    }));
    ASSERT_TRUE(disp_gate->WaitForEntries(1, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(CloseHandleAsyncAndSettle(
        &closer, shared_file, timeout_ms, GetTestConfig().negative_wait_ms));

    disp_gate->ReleaseAll();
    ASSERT_TRUE(closer.Join(timeout_ms * 2));
    ASSERT_TRUE(setter.Join(timeout_ms * 2));
    ASSERT_TRUE(disp_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(disp_gate->SafetyTimeoutCount(), 0);
  }
  const NTSTATUS final_set_st = set_status->load(std::memory_order_acquire);
  EXPECT_EQ(final_set_st, STATUS_SUCCESS)
      << "NtSetInformationFile failed: " << FormatNtStatus(final_set_st);

  ::SetLastError(ERROR_SUCCESS);
  const DWORD attrs = ::GetFileAttributesW(target.c_str());
  const DWORD attr_err = ::GetLastError();
  EXPECT_EQ(attrs, INVALID_FILE_ATTRIBUTES);
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    EXPECT_EQ(attr_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND))
        << "Expected deletion (not STATUS_DELETE_PENDING): "
        << FormatWin32Error(attr_err);
  }
  fs->ClearHooks();
  unmounted = mount.Unmount(timeout_ms, &error);
  ASSERT_TRUE(unmounted) << error;
}

// Verifies FILE_ACTION_REMOVED is not emitted until Cleanup(DeletePending=TRUE)
// returns from user mode (#1451).
TEST(IssueTrackingSuite, FileActionRemovedDeferredUntilDeleteCleanupReturns) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"CleanupRace3Vol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\gone.txt", std::vector<uint8_t>{4u, 5u});

  auto cleanup_gate =
      CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  fs->TrackGate(cleanup_gate);
  fs->SetHook(FsOp::kCleanup, [cleanup_gate](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\WATCH\\GONE.TXT" &&
        ctx.file_info != nullptr && ctx.file_info->DeletePending != 0) {
      cleanup_gate->Enter();
    }
    return false;
  });
  ScopedClearHooks clear_hooks(fs);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle watch_h(::CreateFileW(
      mount.Path(L"watch").c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(4096)};
  ASSERT_TRUE(watch_guard.req->valid());
  ASSERT_NE(::ReadDirectoryChangesW(watch_h.get(), watch_guard.req->bytes(),
                                    watch_guard.req->size(), FALSE,
                                    FILE_NOTIFY_CHANGE_FILE_NAME, nullptr,
                                    &watch_guard.req->ov, nullptr),
            FALSE)
      << FormatWin32Error(::GetLastError());
  watch_guard.req->pending = true;

  auto shared_file = std::make_shared<UniqueHandle>(::CreateFileW(
      mount.Path(L"watch\\gone.txt").c_str(), DELETE | FILE_READ_ATTRIBUTES,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(shared_file->valid()) << FormatWin32Error(::GetLastError());

  ScopedWorker closer(timeout_ms * 2);
  GateReleaseGuard release_guard(cleanup_gate);
  ASSERT_TRUE(closer.Start([shared_file] { shared_file->reset(); }));
  ASSERT_TRUE(cleanup_gate->WaitForEntries(1, timeout_ms));

  // While Cleanup(DeletePending=TRUE) is still parked, no removal event yet.
  const DWORD early_rc =
      ::WaitForSingleObject(watch_guard.req->event.get(), neg_ms);
  EXPECT_EQ(early_rc, WAIT_TIMEOUT) << "FILE_ACTION_REMOVED fired before "
                                       "Cleanup(DeletePending=TRUE) returned";

  cleanup_gate->ReleaseAll();
  ASSERT_TRUE(closer.Join(timeout_ms * 2));
  ASSERT_TRUE(cleanup_gate->WaitForDrain(timeout_ms));

  DWORD watch_err = ERROR_SUCCESS;
  DWORD watch_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(watch_h.get(), watch_guard.req.get(),
                                  timeout_ms, &watch_err, &watch_bytes));
  ASSERT_EQ(watch_err, static_cast<DWORD>(ERROR_SUCCESS))
      << FormatWin32Error(watch_err);
  EXPECT_TRUE(BufferContainsNotify(watch_guard.req->bytes(), watch_bytes,
                                   FILE_ACTION_REMOVED, L"gone.txt"));

  watch_guard.CancelAndDrain();
  watch_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanWriteDirectoryEntry surfaces DOKAN_FIND_DATA::ReparseTag in
// EaSize (for Full/Both/IdFull/IdBoth classes), ReparsePointTag (for
// FileIdExtdDirectoryInformation), and WIN32_FIND_DATA::dwReserved0 without
// requiring FSCTL_SET_REPARSE_POINT (#716).
TEST(IssueTrackingSuite, DirectoryEnumerationReportsSyntheticReparseTag) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"ReparseTagVol");
  fs->SeedFile(L"\\plain.txt", std::vector<uint8_t>{'a'});
  fs->SeedFile(L"\\sym.txt", std::vector<uint8_t>{'b'});
  ASSERT_TRUE(fs->SetNodeReparseTag(L"\\sym.txt", IO_REPARSE_TAG_SYMLINK));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring sym_path = mount.Path(L"sym.txt");
  const std::wstring plain_path = mount.Path(L"plain.txt");
  WIN32_FIND_DATAW fdw{};
  HANDLE fh = ::FindFirstFileW(sym_path.c_str(), &fdw);
  ASSERT_NE(fh, INVALID_HANDLE_VALUE) << FormatWin32Error(::GetLastError());
  ::FindClose(fh);
  EXPECT_NE(fdw.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  EXPECT_EQ(fdw.dwReserved0, static_cast<DWORD>(IO_REPARSE_TAG_SYMLINK));

  fh = ::FindFirstFileW(plain_path.c_str(), &fdw);
  ASSERT_NE(fh, INVALID_HANDLE_VALUE) << FormatWin32Error(::GetLastError());
  ::FindClose(fh);
  EXPECT_EQ(fdw.dwReserved0, 0u);

  const std::wstring root_path = mount.mount_point();
  auto check_class = [&]<typename EntryT>(nt::FileInfoClass cls,
                                          const char *name,
                                          ULONG EntryT::*field) {
    SCOPED_TRACE(name);
    UniqueHandle dir(::CreateFileW(
        root_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(dir.valid()) << FormatWin32Error(::GetLastError());
    ULONG tag = 0;
    std::string qerr;
    ASSERT_TRUE(
        QueryEntryField<EntryT>(dir.get(), cls, L"sym.txt", field, &tag, &qerr))
        << qerr;
    EXPECT_EQ(tag, static_cast<ULONG>(IO_REPARSE_TAG_SYMLINK));

    ASSERT_TRUE(QueryEntryField<EntryT>(dir.get(), cls, L"plain.txt", field,
                                        &tag, &qerr))
        << qerr;
    EXPECT_EQ(tag, 0u);
  };

  check_class(nt::FileInfoClass::FileFullDirectoryInformation, "FileFull",
              &nt::FileFullDirInfo::ea_size);
  check_class(nt::FileInfoClass::FileBothDirectoryInformation, "FileBoth",
              &nt::FileBothDirInfo::ea_size);
  check_class(nt::FileInfoClass::FileIdFullDirectoryInformation, "FileIdFull",
              &nt::FileIdFullDirInfo::ea_size);
  check_class(nt::FileInfoClass::FileIdBothDirectoryInformation, "FileIdBoth",
              &nt::FileIdBothDirInfo::ea_size);
  check_class(nt::FileInfoClass::FileIdExtdDirectoryInformation, "FileIdExtd",
              &nt::FileIdExtdDirInfo::reparse_point_tag);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
