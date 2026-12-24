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
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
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

size_t CountMatchingRecords(const std::vector<NotifyRecord> &records,
                            DWORD action, std::wstring_view leaf) {
  size_t count = 0;
  for (const auto &rec : records) {
    if (rec.action == action && EqualsIgnoreCase(rec.name, leaf)) {
      ++count;
    }
  }
  return count;
}

size_t CountNotifyMatches(const uint8_t *buf, DWORD bytes, DWORD action,
                          std::wstring_view leaf) {
  std::vector<NotifyRecord> records;
  std::string error;
  if (!TryParseNotifyRecords(buf, bytes, &records, &error,
                             EmptyNotifyBehavior::kAllow)) {
    ADD_FAILURE() << error;
    return 0;
  }
  return CountMatchingRecords(records, action, leaf);
}

bool BufferContainsNotify(const uint8_t *buf, DWORD bytes, DWORD action,
                          std::wstring_view leaf) {
  return CountNotifyMatches(buf, bytes, action, leaf) > 0;
}

::testing::AssertionResult ArmDirectoryWatch(HANDLE watch_h, DWORD filter,
                                             AsyncRequest *req) {
  if (req == nullptr || !req->valid()) {
    return ::testing::AssertionFailure() << "Invalid watch AsyncRequest";
  }
  req->Reset();
  ::SetLastError(ERROR_SUCCESS);
  if (::ReadDirectoryChangesW(watch_h, req->bytes(), req->size(),
                              /*bWatchSubtree=*/FALSE, filter, nullptr,
                              &req->ov, nullptr) == FALSE) {
    return ::testing::AssertionFailure() << "ReadDirectoryChangesW failed: "
                                         << FormatWin32Error(::GetLastError());
  }
  req->pending = true;
  return ::testing::AssertionSuccess();
}

// Drains an already-armed directory watcher (re-arming up to 4 batches) until
// (stop_action, stop_leaf) is observed, appending all decoded records to *out.
// Leaves req->pending == false on success.
void DrainNotifyUntil(HANDLE watch_h, DWORD filter, AsyncRequest *req,
                      DWORD stop_action, std::wstring_view stop_leaf,
                      DWORD timeout_ms, std::vector<NotifyRecord> *out,
                      bool *found_out) {
  *found_out = false;
  for (int attempt = 0; attempt < 4; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(watch_h, req, timeout_ms, &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS)) << FormatWin32Error(err);
    ASSERT_EQ(static_cast<NTSTATUS>(req->ov.Internal), STATUS_SUCCESS)
        << FormatNtStatus(static_cast<NTSTATUS>(req->ov.Internal));
    ASSERT_GT(bytes, 0u);
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(req->bytes(), bytes, out, &parse_err,
                                      EmptyNotifyBehavior::kReject))
        << parse_err;
    if (CountMatchingRecords(*out, stop_action, stop_leaf) > 0) {
      *found_out = true;
      break;
    }
    if (attempt + 1 < 4) {
      ASSERT_TRUE(ArmDirectoryWatch(watch_h, filter, req));
    }
  }
}

void ExpectNoRemovalUntilSentinel(HANDLE watch_h, DWORD filter,
                                  AsyncRequest *req,
                                  const std::wstring &sentinel_path,
                                  std::wstring_view sentinel_leaf,
                                  std::wstring_view removed_leaf, bool is_dir,
                                  DWORD timeout_ms) {
  ASSERT_TRUE(ArmDirectoryWatch(watch_h, filter, req));
  if (is_dir) {
    ASSERT_NE(::CreateDirectoryW(sentinel_path.c_str(), nullptr), FALSE)
        << FormatWin32Error(::GetLastError());
  } else {
    UniqueHandle sentinel(::CreateFileW(sentinel_path.c_str(), GENERIC_WRITE,
                                        kShareAll, nullptr, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(sentinel.valid()) << FormatWin32Error(::GetLastError());
  }

  std::vector<NotifyRecord> records;
  bool saw_sentinel = false;
  ASSERT_NO_FATAL_FAILURE(
      DrainNotifyUntil(watch_h, filter, req, FILE_ACTION_ADDED, sentinel_leaf,
                       timeout_ms, &records, &saw_sentinel));
  EXPECT_TRUE(saw_sentinel) << "Did not observe sentinel FILE_ACTION_ADDED";
  EXPECT_EQ(CountMatchingRecords(records, FILE_ACTION_REMOVED, removed_leaf),
            0u)
      << "Unexpected FILE_ACTION_REMOVED observed";
}

struct StaggeredCleanupState {
  std::shared_ptr<CallbackGate> gate;
  std::atomic<int> seq{0};
  std::atomic<int> first_del{-1};
  std::atomic<int> second_del{-1};
};

std::shared_ptr<StaggeredCleanupState> InstallStaggeredCleanupHook(
    const std::shared_ptr<ControllableFs> &fs, std::wstring key,
    DWORD timeout_ms) {
  auto st = std::make_shared<StaggeredCleanupState>();
  st->gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  if (!st->gate->valid()) {
    return nullptr;
  }
  fs->TrackGate(st->gate);
  fs->SetHook(FsOp::kCleanup, [st, key = std::move(key)](const OpContext &ctx,
                                                         NTSTATUS *) {
    if (ctx.normalized_path != key) {
      return false;
    }
    const int del =
        (ctx.file_info != nullptr && ctx.file_info->DeletePending != 0) ? 1 : 0;
    const int idx = st->seq.fetch_add(1, std::memory_order_acq_rel);
    if (idx == 0) {
      st->first_del.store(del, std::memory_order_release);
      st->gate->Enter();
    } else if (idx == 1) {
      st->second_del.store(del, std::memory_order_release);
    }
    return false;
  });
  return st;
}

void RunOutOfOrderDeleteCleanupCase(const std::shared_ptr<ControllableFs> &fs,
                                    const ScopedMount &mount, bool is_dir,
                                    DWORD timeout_ms, DWORD neg_ms) {
  const std::wstring leaf = is_dir ? L"ooo_dir" : L"ooo.txt";
  const std::wstring sentinel_leaf = is_dir ? L"sentinel_dir" : L"sentinel.txt";
  const std::wstring key = is_dir ? L"\\WATCH\\OOO_DIR" : L"\\WATCH\\OOO.TXT";
  const DWORD filter =
      is_dir ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME;
  const DWORD open_flags =
      is_dir ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
  const std::wstring full = mount.Path(L"watch\\" + leaf);

  // Open a fresh watcher per subcase because FsRtlNotifyFullChangeDirectory
  // latches CompletionFilter on the first call for a given handle.
  UniqueHandle watch_h(::CreateFileW(
      mount.Path(L"watch").c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(4096)};
  ASSERT_TRUE(ArmDirectoryWatch(watch_h.get(), filter, watch_guard.req.get()));

  auto h0 = std::make_shared<UniqueHandle>(::CreateFileW(
      full.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
      OPEN_EXISTING, open_flags | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(h0->valid()) << FormatWin32Error(::GetLastError());
  auto h1 = std::make_shared<UniqueHandle>(
      ::CreateFileW(full.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                    OPEN_EXISTING, open_flags, nullptr));
  ASSERT_TRUE(h1->valid()) << FormatWin32Error(::GetLastError());

  // Install the gating hook after opening both handles (and declare
  // ScopedClearHooks after them) so an early open/start failure never parks
  // handle teardown on an unreleased gate.
  ScopedClearHooks clear_hooks(fs);
  auto st = InstallStaggeredCleanupHook(fs, key, timeout_ms);
  ASSERT_NE(st, nullptr);

  {
    ScopedWorker w0(timeout_ms * 2);
    ScopedWorker w1(timeout_ms * 2);
    GateReleaseGuard release_guard(st->gate);

    // Close h0 first (transfers DELETE_PENDING to FCB, DeletePending=FALSE)
    // and park its Cleanup in user mode.
    ASSERT_TRUE(w0.Start([h0] { h0->reset(); }));
    h0.reset();
    ASSERT_TRUE(st->gate->WaitForEntries(1, timeout_ms));
    EXPECT_EQ(st->first_del.load(std::memory_order_acquire), 0);

    // Close h1 while h0 is parked: h1 carries FinalDeleteCleanup=TRUE and
    // completes first, latching FinalDeleteCompleted while UncleanCount == 1.
    ASSERT_TRUE(w1.Start([h1] { h1->reset(); }));
    h1.reset();
    ASSERT_TRUE(w1.Join(timeout_ms));
    EXPECT_EQ(st->second_del.load(std::memory_order_acquire), 1);

    EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT)
        << "FILE_ACTION_REMOVED fired before remainingUnclean reached 0";
    EXPECT_EQ(st->gate->ActiveCount(), 1);

    // Release h0 so it completes last and drops UncleanCount to 0.
    st->gate->ReleaseAll();
    ASSERT_TRUE(w0.Join(timeout_ms * 2));
    ASSERT_TRUE(st->gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(st->gate->SafetyTimeoutCount(), 0);
  }
  EXPECT_EQ(st->seq.load(std::memory_order_acquire), 2);

  DWORD watch_err = ERROR_SUCCESS;
  DWORD watch_bytes = 0;
  ASSERT_TRUE(WaitOverlappedError(watch_h.get(), watch_guard.req.get(),
                                  timeout_ms, &watch_err, &watch_bytes));
  ASSERT_EQ(watch_err, static_cast<DWORD>(ERROR_SUCCESS))
      << FormatWin32Error(watch_err);
  ASSERT_EQ(static_cast<NTSTATUS>(watch_guard.req->ov.Internal), STATUS_SUCCESS)
      << FormatNtStatus(static_cast<NTSTATUS>(watch_guard.req->ov.Internal));
  EXPECT_EQ(CountNotifyMatches(watch_guard.req->bytes(), watch_bytes,
                               FILE_ACTION_REMOVED, leaf),
            1u);

  ASSERT_NO_FATAL_FAILURE(
      ExpectNoRemovalUntilSentinel(watch_h.get(), filter, watch_guard.req.get(),
                                   mount.Path(L"watch\\" + sentinel_leaf),
                                   sentinel_leaf, leaf, is_dir, timeout_ms));

  ::SetLastError(ERROR_SUCCESS);
  const DWORD attrs = ::GetFileAttributesW(full.c_str());
  const DWORD attr_err = ::GetLastError();
  EXPECT_EQ(attrs, INVALID_FILE_ATTRIBUTES);
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    EXPECT_EQ(attr_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND))
        << FormatWin32Error(attr_err);
  }

  watch_guard.CancelAndDrain();
  watch_h.reset();
}

constexpr UCHAR kRawIrpMjCreate = 0x00u;
constexpr UCHAR kRawIrpMjClose = 0x02u;
constexpr UCHAR kRawIrpMjCleanup = 0x12u;
constexpr ULONG64 kRawWatchDirCtx = 1u;
constexpr ULONG64 kRawFailOomCtx = 2u;
constexpr ULONG64 kRawFailPendingCtx = 3u;
constexpr ULONG64 kRawOkDelCtx = 4u;

struct RawCleanupNotifyState {
  UniqueHandle disk;
  std::atomic<bool> stop{false};
  std::atomic<int> oom_replies{0};
  std::atomic<int> pending_replies{0};
  std::atomic<int> ok_replies{0};
  std::atomic<int> ack_failures{0};
  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
};

bool ExtractRawCreateKey(const uint8_t *frame, size_t frame_bytes,
                         const EVENT_CONTEXT *ev, std::wstring *key_out) {
  key_out->clear();
  if (frame_bytes < sizeof(EVENT_CONTEXT) ||
      ev->Length < sizeof(EVENT_CONTEXT)) {
    return false;
  }
  const size_t valid = (std::min)(static_cast<size_t>(ev->Length), frame_bytes);
  const size_t create_offset = offsetof(EVENT_CONTEXT, Operation.Create);
  const ULONG rel_offset = ev->Operation.Create.FileNameOffset;
  const ULONG name_bytes = ev->Operation.Create.FileNameLength;
  if ((name_bytes % sizeof(wchar_t)) != 0 ||
      rel_offset > valid - create_offset ||
      name_bytes > valid - create_offset - rel_offset) {
    return false;
  }
  std::wstring name(name_bytes / sizeof(wchar_t), L'\0');
  if (name_bytes > 0) {
    std::memcpy(name.data(), frame + create_offset + rel_offset, name_bytes);
  }
  while (!name.empty() && name.back() == L'\0') {
    name.pop_back();
  }
  *key_out = ControllableFs::NormalizeKey(name);
  return true;
}

void FillRawCreateReply(const uint8_t *frame, size_t frame_bytes,
                        const EVENT_CONTEXT *ev, DWORD self_pid,
                        EVENT_INFORMATION *reply) {
  reply->Status = STATUS_OBJECT_NAME_NOT_FOUND;
  std::wstring key;
  if (!ExtractRawCreateKey(frame, frame_bytes, ev, &key)) {
    return;
  }
  if (key == L"\\" || key == L"\\WATCH") {
    reply->Status = STATUS_SUCCESS;
    reply->Context = kRawWatchDirCtx;
    reply->Operation.Create.Flags = DOKAN_FILE_DIRECTORY;
    reply->Operation.Create.Information = static_cast<ULONG>(nt::kFileOpened);
    return;
  }
  if (ev->ProcessId != self_pid) {
    return;
  }
  ULONG64 ctx = 0;
  if (key == L"\\WATCH\\FAIL_OOM.TXT") {
    ctx = kRawFailOomCtx;
  } else if (key == L"\\WATCH\\FAIL_PENDING.TXT") {
    ctx = kRawFailPendingCtx;
  } else if (key == L"\\WATCH\\OK_DEL.TXT") {
    ctx = kRawOkDelCtx;
  } else {
    return;
  }
  reply->Status = STATUS_SUCCESS;
  reply->Context = ctx;
  reply->Operation.Create.Information = static_cast<ULONG>(nt::kFileOpened);
}

NTSTATUS SelectRawCleanupStatus(const EVENT_CONTEXT *ev,
                                RawCleanupNotifyState *st) {
  if ((ev->FileFlags & DOKAN_DELETE_ON_CLOSE) == 0) {
    return STATUS_SUCCESS;
  }
  if (ev->Context == kRawFailOomCtx) {
    st->oom_replies.fetch_add(1, std::memory_order_acq_rel);
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  if (ev->Context == kRawFailPendingCtx) {
    st->pending_replies.fetch_add(1, std::memory_order_acq_rel);
    return STATUS_PENDING;
  }
  if (ev->Context == kRawOkDelCtx) {
    st->ok_replies.fetch_add(1, std::memory_order_acq_rel);
    return STATUS_SUCCESS;
  }
  return STATUS_SUCCESS;
}

void RunRawCleanupNotifyPump(const std::shared_ptr<RawCleanupNotifyState> &st) {
  static_assert(EVENT_CONTEXT_MAX_SIZE % sizeof(uint64_t) == 0);
  static_assert(alignof(EVENT_CONTEXT) <= alignof(uint64_t));
  std::vector<uint64_t> out_buf(EVENT_CONTEXT_MAX_SIZE / sizeof(uint64_t), 0u);
  const auto *raw = reinterpret_cast<const uint8_t *>(out_buf.data());
  EVENT_INFORMATION pull_in{};
  pull_in.StructSize = static_cast<ULONG>(sizeof(pull_in));
  pull_in.PullEventTimeoutMs = 200u;

  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome pull = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
        static_cast<ULONG>(sizeof(pull_in)), out_buf.data(),
        static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE), st->timeout_ms);
    if (!pull.ok()) {
      break;
    }
    if (!pull.succeeded_strict() || pull.information < sizeof(EVENT_CONTEXT) ||
        pull.information > EVENT_CONTEXT_MAX_SIZE) {
      continue;
    }
    // event_flags == 0 disables DOKAN_EVENT_ALLOW_IPC_BATCHING, so each pull
    // yields a single EVENT_CONTEXT frame.
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(raw);
    if (ev->MajorFunction == kRawIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
      continue;
    }
    EVENT_INFORMATION reply{};
    reply.StructSize = static_cast<ULONG>(sizeof(reply));
    reply.SerialNumber = ev->SerialNumber;
    reply.Context = ev->Context;
    reply.Status = STATUS_NOT_IMPLEMENTED;
    if (ev->MajorFunction == kRawIrpMjCreate) {
      FillRawCreateReply(raw, static_cast<size_t>(pull.information), ev,
                         st->self_pid, &reply);
    } else if (ev->MajorFunction == kRawIrpMjCleanup) {
      reply.Status = SelectRawCleanupStatus(ev, st.get());
    }
    const FsctlOutcome ack = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &reply,
        static_cast<ULONG>(sizeof(reply)), nullptr, 0, st->timeout_ms);
    if (!ack.succeeded_strict() && !st->stop.load(std::memory_order_acquire)) {
      st->ack_failures.fetch_add(1, std::memory_order_acq_rel);
    }
  }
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

// Verifies overlapping delete cleanups completing out of order emit exactly one
// FILE_ACTION_REMOVED (with the matching file or directory filter) only when
// the last in-flight cleanup drops UncleanCount to 0 (#1451).
TEST(IssueTrackingSuite,
     FileActionRemovedEmittedOnceOnOutOfOrderDeleteCleanup) {
  ASSERT_GE(ComputePullThreadCount(), 2);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"CleanupOooVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\ooo.txt", std::vector<uint8_t>{1u, 2u});
  fs->SeedDirectory(L"\\watch\\ooo_dir");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  for (bool is_dir : {false, true}) {
    SCOPED_TRACE(is_dir ? "directory" : "file");
    ASSERT_NO_FATAL_FAILURE(
        RunOutOfOrderDeleteCleanupCase(fs, mount, is_dir, timeout_ms, neg_ms));
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies a sibling renamed onto the vacated path between out-of-order delete
// cleanup completions (detaching the old FCB via ReplacedByRename) suppresses
// the stale FILE_ACTION_REMOVED when the earlier parked cleanup completes last,
// so watchers never observe the live replacement reported as removed (#1451).
TEST(IssueTrackingSuite,
     FileActionRemovedSuppressedWhenRenamedOverBeforeLastCleanup) {
  ASSERT_GE(ComputePullThreadCount(), 2);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const std::vector<uint8_t> kNewPayload{'n', 'e', 'w'};
  auto fs = ControllableFs::Create(L"CleanupRenameOverVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\target.txt", std::vector<uint8_t>{'o', 'l', 'd'});
  fs->SeedFile(L"\\watch\\sibling.txt", kNewPayload);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring target = mount.Path(L"watch\\target.txt");
  const std::wstring sibling = mount.Path(L"watch\\sibling.txt");
  UniqueHandle watch_h(::CreateFileW(
      mount.Path(L"watch").c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(4096)};
  ASSERT_TRUE(ArmDirectoryWatch(watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME,
                                watch_guard.req.get()));

  auto h0 = std::make_shared<UniqueHandle>(::CreateFileW(
      target.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(h0->valid()) << FormatWin32Error(::GetLastError());
  auto h1 = std::make_shared<UniqueHandle>(
      ::CreateFileW(target.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h1->valid()) << FormatWin32Error(::GetLastError());

  ScopedClearHooks clear_hooks(fs);
  auto st = InstallStaggeredCleanupHook(fs, L"\\WATCH\\TARGET.TXT", timeout_ms);
  ASSERT_NE(st, nullptr);

  {
    ScopedWorker w0(timeout_ms * 2);
    ScopedWorker w1(timeout_ms * 2);
    ScopedWorker renamer(timeout_ms * 2);
    GateReleaseGuard release_guard(st->gate);

    ASSERT_TRUE(w0.Start([h0] { h0->reset(); }));
    h0.reset();
    ASSERT_TRUE(st->gate->WaitForEntries(1, timeout_ms));
    EXPECT_EQ(st->first_del.load(std::memory_order_acquire), 0);

    // h1 unlinks target.txt in user mode and latches FinalDeleteCompleted while
    // h0 remains parked (UncleanCount == 1, Unlinked == FALSE).
    ASSERT_TRUE(w1.Start([h1] { h1->reset(); }));
    h1.reset();
    ASSERT_TRUE(w1.Join(timeout_ms));
    EXPECT_EQ(st->second_del.load(std::memory_order_acquire), 1);
    EXPECT_EQ(st->seq.load(std::memory_order_acquire), 2);
    EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT);

    // Rename sibling.txt onto the vacated target.txt while h0 is still parked;
    // DokanDetachConflictingRenameTargetLocked sets ReplacedByRename on the old
    // FCB before emitting RENAMED_OLD_NAME/RENAMED_NEW_NAME.
    auto rename_ok = std::make_shared<std::atomic<bool>>(false);
    auto rename_err = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
    ASSERT_TRUE(renamer.Start([sibling, target, rename_ok, rename_err] {
      ::SetLastError(ERROR_SUCCESS);
      if (::MoveFileExW(sibling.c_str(), target.c_str(), 0u) != FALSE) {
        rename_ok->store(true, std::memory_order_release);
      } else {
        rename_err->store(::GetLastError(), std::memory_order_release);
      }
    }));
    ASSERT_TRUE(renamer.Join(timeout_ms));
    ASSERT_TRUE(rename_ok->load(std::memory_order_acquire))
        << FormatWin32Error(rename_err->load(std::memory_order_acquire));

    std::vector<NotifyRecord> rename_records;
    bool saw_renamed_new = false;
    ASSERT_NO_FATAL_FAILURE(DrainNotifyUntil(
        watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME, watch_guard.req.get(),
        FILE_ACTION_RENAMED_NEW_NAME, L"target.txt", timeout_ms,
        &rename_records, &saw_renamed_new));
    EXPECT_TRUE(saw_renamed_new);
    EXPECT_EQ(CountMatchingRecords(rename_records, FILE_ACTION_RENAMED_OLD_NAME,
                                   L"sibling.txt"),
              1u);
    EXPECT_EQ(CountMatchingRecords(rename_records, FILE_ACTION_RENAMED_NEW_NAME,
                                   L"target.txt"),
              1u);
    EXPECT_EQ(CountMatchingRecords(rename_records, FILE_ACTION_REMOVED,
                                   L"target.txt"),
              0u);
    EXPECT_EQ(st->gate->ActiveCount(), 1);

    st->gate->ReleaseAll();
    ASSERT_TRUE(w0.Join(timeout_ms * 2));
    ASSERT_TRUE(st->gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(st->gate->SafetyTimeoutCount(), 0);
  }

  ASSERT_NO_FATAL_FAILURE(ExpectNoRemovalUntilSentinel(
      watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME, watch_guard.req.get(),
      mount.Path(L"watch\\sentinel.txt"), L"sentinel.txt", L"target.txt",
      /*is_dir=*/false, timeout_ms));

  ::SetLastError(ERROR_SUCCESS);
  const DWORD attrs = ::GetFileAttributesW(target.c_str());
  const DWORD attr_err = ::GetLastError();
  EXPECT_NE(attrs, INVALID_FILE_ATTRIBUTES) << FormatWin32Error(attr_err);
  std::vector<uint8_t> stored;
  ASSERT_TRUE(fs->ReadNodeBytes(L"\\watch\\target.txt", &stored));
  EXPECT_EQ(stored, kNewPayload);

  watch_guard.CancelAndDrain();
  watch_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies the Unlinked == FALSE guard keeps FILE_ACTION_REMOVED at-most-once
// when an already-admitted IRP_MJ_CREATE races a FILE_DELETE_ON_CLOSE cleanup
// (GAP-37 / #1451 item 1) and later closes on the already-unlinked FCB. Holds
// both while item 1 reproduces (two Cleanup(DeletePending=TRUE) callbacks) and
// once item 1 is fixed (one callback).
TEST(IssueTrackingSuite,
     FileActionRemovedNotDuplicatedAfterRacingInFlightCreate) {
  ASSERT_GE(ComputePullThreadCount(), 2);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD settle_ms =
      (std::max)(GetTestConfig().negative_wait_ms, static_cast<DWORD>(500));
  auto fs = ControllableFs::Create(L"CleanupOnceVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\idempotent.txt", std::vector<uint8_t>{'a', 'b'});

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
  ASSERT_TRUE(ArmDirectoryWatch(watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME,
                                watch_guard.req.get()));

  const std::wstring target = mount.Path(L"watch\\idempotent.txt");
  auto h1 = std::make_shared<UniqueHandle>(::CreateFileW(
      target.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(h1->valid()) << FormatWin32Error(::GetLastError());

  auto create_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(create_gate->valid());
  fs->TrackGate(create_gate);
  auto arm_create = std::make_shared<std::atomic<bool>>(true);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kPostCreate,
              [create_gate, arm_create](const OpContext &ctx, NTSTATUS *) {
                if (arm_create->load(std::memory_order_acquire) &&
                    ctx.normalized_path == L"\\WATCH\\IDEMPOTENT.TXT") {
                  create_gate->Enter();
                }
                return false;
              });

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

    ASSERT_NO_FATAL_FAILURE(
        CloseHandleAsyncAndSettle(&closer, h1, timeout_ms, settle_ms));

    arm_create->store(false, std::memory_order_release);
    create_gate->ReleaseAll();
    ASSERT_TRUE(closer.Join(timeout_ms * 2));
    ASSERT_TRUE(opener.Join(timeout_ms * 2));
    ASSERT_TRUE(create_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(create_gate->SafetyTimeoutCount(), 0);
  }

  if (h2_out->valid()) {
    h2_out->reset();
  } else {
    const DWORD err = h2_err->load(std::memory_order_acquire);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_ACCESS_DENIED))
        << FormatWin32Error(err);
  }

  int delete_cleanups = 0;
  for (const auto &rec : fs->SnapshotCleanupRecords()) {
    if (EqualsIgnoreCase(rec.path, L"\\WATCH\\IDEMPOTENT.TXT") &&
        rec.delete_pending) {
      ++delete_cleanups;
    }
  }
  EXPECT_GE(delete_cleanups, 1);
  ::testing::Test::RecordProperty("delete_cleanups", delete_cleanups);

  {
    UniqueHandle sentinel(::CreateFileW(
        mount.Path(L"watch\\sentinel.txt").c_str(), GENERIC_WRITE, kShareAll,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(sentinel.valid()) << FormatWin32Error(::GetLastError());
  }
  std::vector<NotifyRecord> records;
  bool saw_sentinel = false;
  ASSERT_NO_FATAL_FAILURE(DrainNotifyUntil(
      watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME, watch_guard.req.get(),
      FILE_ACTION_ADDED, L"sentinel.txt", timeout_ms, &records, &saw_sentinel));
  EXPECT_TRUE(saw_sentinel);
  EXPECT_EQ(
      CountMatchingRecords(records, FILE_ACTION_REMOVED, L"idempotent.txt"),
      1u);

  watch_guard.CancelAndDrain();
  watch_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies a parked delete-on-close cleanup canceled by unmount emits no false
// FILE_ACTION_REMOVED ahead of STATUS_NOTIFY_CLEANUP, and a second
// delete-on-close handle closed after unmount (once DirNotifyList is drained)
// tears down locally without dispatching Cleanup to user mode (#1451).
TEST(IssueTrackingSuite, DeleteOnCloseCleanupCanceledByUnmountEmitsNoRemoved) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"CleanupUnmountVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\unmount_parked.txt", std::vector<uint8_t>{7u});
  fs->SeedFile(L"\\watch\\unmount_after.txt", std::vector<uint8_t>{8u});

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
  ASSERT_TRUE(ArmDirectoryWatch(watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME,
                                watch_guard.req.get()));

  auto parked_file = std::make_shared<UniqueHandle>(
      ::CreateFileW(mount.Path(L"watch\\unmount_parked.txt").c_str(),
                    DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(parked_file->valid()) << FormatWin32Error(::GetLastError());
  UniqueHandle after_file(
      ::CreateFileW(mount.Path(L"watch\\unmount_after.txt").c_str(),
                    DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
  ASSERT_TRUE(after_file.valid()) << FormatWin32Error(::GetLastError());

  // Install the gating hook after opening both handles (and declare
  // ScopedClearHooks after them) so an early open/start failure never parks
  // handle teardown on an unreleased gate.
  auto cleanup_gate =
      CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(cleanup_gate->valid());
  fs->TrackGate(cleanup_gate);
  auto after_cleanup_calls = std::make_shared<std::atomic<int>>(0);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(FsOp::kCleanup, [cleanup_gate, after_cleanup_calls](
                                  const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\WATCH\\UNMOUNT_PARKED.TXT" &&
        ctx.file_info != nullptr && ctx.file_info->DeletePending != 0) {
      cleanup_gate->Enter();
    } else if (ctx.normalized_path == L"\\WATCH\\UNMOUNT_AFTER.TXT") {
      after_cleanup_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });

  {
    ScopedWorker closer(timeout_ms * 2);
    GateReleaseGuard release_guard(cleanup_gate);
    ASSERT_TRUE(closer.Start([parked_file] { parked_file->reset(); }));
    parked_file.reset();
    ASSERT_TRUE(cleanup_gate->WaitForEntries(1, timeout_ms));
    EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT);

    // DokanEventRelease cancels the parked IRP_MJ_CLEANUP and waits on
    // CancelWorkRundown (running DokanExecuteCleanup with
    // UserModeCompleted=FALSE) before draining DirNotifyList, so any spurious
    // FILE_ACTION_REMOVED would complete the watcher ahead of
    // STATUS_NOTIFY_CLEANUP.
    ASSERT_NE(GetDokanApi().RemoveMountPoint(mount.mount_point().c_str()),
              FALSE);
    ASSERT_TRUE(closer.Join(timeout_ms));

    DWORD watch_err = ERROR_SUCCESS;
    DWORD watch_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(watch_h.get(), watch_guard.req.get(),
                                    timeout_ms, &watch_err, &watch_bytes));
    const int active_before_release = cleanup_gate->ActiveCount();
    const NTSTATUS watch_internal =
        static_cast<NTSTATUS>(watch_guard.req->ov.Internal);
    EXPECT_EQ(active_before_release, 1);
    EXPECT_EQ(watch_err, static_cast<DWORD>(ERROR_SUCCESS))
        << FormatWin32Error(watch_err);
    EXPECT_EQ(watch_bytes, 0u);
    EXPECT_EQ(watch_internal, STATUS_NOTIFY_CLEANUP)
        << FormatNtStatus(watch_internal);
    if (watch_bytes > 0) {
      EXPECT_EQ(CountNotifyMatches(watch_guard.req->bytes(), watch_bytes,
                                   FILE_ACTION_REMOVED, L"unmount_parked.txt"),
                0u);
    }

    // Closing a second delete-on-close handle while unmount is pending must
    // tear down locally without dispatching Cleanup to user mode.
    after_file.reset();

    cleanup_gate->ReleaseAll();
    ASSERT_TRUE(cleanup_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(cleanup_gate->SafetyTimeoutCount(), 0);
  }

  EXPECT_EQ(after_cleanup_calls->load(std::memory_order_acquire), 0);
  watch_guard.CancelAndDrain();
  watch_h.reset();
  fs->ClearHooks();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies non-STATUS_SUCCESS IRP_MJ_CLEANUP replies (DLL OOM fallback
// STATUS_INSUFFICIENT_RESOURCES and malformed STATUS_PENDING rewritten to
// STATUS_INVALID_PARAMETER) do not emit FILE_ACTION_REMOVED, while a
// subsequent STATUS_SUCCESS reply on the same live watcher does (#1451).
TEST(IssueTrackingSuite, FailedDeleteCleanupReplyEmitsNoRemoved) {
  ASSERT_NE(Ntdll().NtClose, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  EVENT_INFORMATION arm_probe{};
  arm_probe.StructSize = static_cast<ULONG>(sizeof(arm_probe));
  arm_probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  const FsctlOutcome armed = SendFsctlBounded(
      session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, &arm_probe,
      static_cast<ULONG>(sizeof(arm_probe)), nullptr, 0, timeout_ms);
  ASSERT_TRUE(armed.succeeded_strict()) << FormatNtStatus(armed.status);

  auto pump_open = OpenNtObject(
      KernelDeviceToNtPath(session.info().device_name),
      FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      /*create_options=*/0);
  ASSERT_TRUE(pump_open.ok()) << FormatNtStatus(pump_open.status);

  auto st = std::make_shared<RawCleanupNotifyState>();
  st->disk = std::move(*pump_open.value);
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";

  // Declare watch_h and watch_guard outside stop_guard so an early ASSERT
  // releases the raw session first, avoiding blocking handle teardown if the
  // pump has already stopped.
  UniqueHandle watch_h;
  AsyncRequestGuard watch_guard;
  {
    ScopedWorker pump(timeout_ms);
    RawSessionStopGuard stop_guard(
        &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop),
        timeout_ms);
    ASSERT_TRUE(pump.Start([st] { RunRawCleanupNotifyPump(st); }));

    auto watch_res = fstest::core::NtCreateFilePath(
        nt_prefix + L"watch", FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_ATTRIBUTE_DIRECTORY, kShareAll, nt::kFileOpen,
        nt::kFileDirectoryFile);
    ASSERT_EQ(watch_res.status, STATUS_SUCCESS)
        << FormatNtStatus(watch_res.status);
    ASSERT_TRUE(watch_res.value.has_value());
    watch_h = std::move(*watch_res.value);
    watch_guard.handle = watch_h.get();
    watch_guard.req = std::make_unique<AsyncRequest>(4096);
    ASSERT_TRUE(ArmDirectoryWatch(watch_h.get(), FILE_NOTIFY_CHANGE_FILE_NAME,
                                  watch_guard.req.get()));

    auto open_and_close_doc = [&nt_prefix](const wchar_t *leaf) {
      SCOPED_TRACE(fstest::core::WideToUtf8(leaf));
      auto res = fstest::core::NtCreateFilePath(
          nt_prefix + L"watch\\" + leaf,
          DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          kShareAll, nt::kFileOpen,
          nt::kFileNonDirectoryFile | nt::kFileDeleteOnClose |
              nt::kFileSynchronousIoNonalert);
      ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
      ASSERT_TRUE(res.value.has_value());
      const NTSTATUS close_st = Ntdll().NtClose(res.value->release());
      EXPECT_EQ(close_st, STATUS_SUCCESS) << FormatNtStatus(close_st);
    };

    ASSERT_NO_FATAL_FAILURE(open_and_close_doc(L"fail_oom.txt"));
    EXPECT_EQ(st->oom_replies.load(std::memory_order_acquire), 1);
    ASSERT_NO_FATAL_FAILURE(open_and_close_doc(L"fail_pending.txt"));
    EXPECT_EQ(st->pending_replies.load(std::memory_order_acquire), 1);
    EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
              WAIT_TIMEOUT)
        << "FILE_ACTION_REMOVED fired on unconfirmed IRP_MJ_CLEANUP reply";

    // Positive control: a confirmed STATUS_SUCCESS delete cleanup wakes the
    // same watcher with only ok_del.txt.
    ASSERT_NO_FATAL_FAILURE(open_and_close_doc(L"ok_del.txt"));
    EXPECT_EQ(st->ok_replies.load(std::memory_order_acquire), 1);

    DWORD watch_err = ERROR_SUCCESS;
    DWORD watch_bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(watch_h.get(), watch_guard.req.get(),
                                    timeout_ms, &watch_err, &watch_bytes));
    ASSERT_EQ(watch_err, static_cast<DWORD>(ERROR_SUCCESS))
        << FormatWin32Error(watch_err);
    ASSERT_EQ(static_cast<NTSTATUS>(watch_guard.req->ov.Internal),
              STATUS_SUCCESS)
        << FormatNtStatus(static_cast<NTSTATUS>(watch_guard.req->ov.Internal));
    EXPECT_EQ(CountNotifyMatches(watch_guard.req->bytes(), watch_bytes,
                                 FILE_ACTION_REMOVED, L"ok_del.txt"),
              1u);
    EXPECT_EQ(CountNotifyMatches(watch_guard.req->bytes(), watch_bytes,
                                 FILE_ACTION_REMOVED, L"fail_oom.txt"),
              0u);
    EXPECT_EQ(CountNotifyMatches(watch_guard.req->bytes(), watch_bytes,
                                 FILE_ACTION_REMOVED, L"fail_pending.txt"),
              0u);

    watch_guard.CancelAndDrain();
    watch_h.reset();
    st->stop.store(true, std::memory_order_release);
    stop_guard.ReleaseNow();
    ASSERT_TRUE(pump.Join(timeout_ms));
  }

  EXPECT_EQ(st->ack_failures.load(std::memory_order_acquire), 0);
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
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

// Verifies DokanDispatchCreate rejects relative path compositions whose total
// byte length exceeds 65534 bytes (preventing USHORT wrap to 0-byte or
// truncated FCB keys), preserves RootDirectory relative rename targets, and
// rejects SL_OPEN_TARGET_DIRECTORY on the volume root with
// STATUS_INVALID_PARAMETER per [MS-FSA 2.1.5.1.2].
TEST(IssueTrackingSuite, RelativeCreatePathOverflowAndRootTargetDirRejected) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PathBoundsVol");

  // Build a nested directory path of exact length 4096 WCHARs (8192 bytes):
  // 16 segments of 255 'd' characters, each preceded by '\\' (16 * 256), so
  // CREATE/RENAME frames fit comfortably inside EVENT_CONTEXT_MAX_SIZE (32768).
  std::wstring deep_dir;
  deep_dir.reserve(4096);
  const std::wstring seg(255, L'd');
  for (int i = 0; i < 16; ++i) {
    deep_dir.push_back(L'\\');
    deep_dir.append(seg);
    fs->SeedDirectory(deep_dir);
  }
  ASSERT_EQ(deep_dir.size() * sizeof(wchar_t), 8192u);
  fs->SeedFile(L"\\root_target_src.txt", std::vector<uint8_t>{'x'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring nt_root = L"\\??\\" + mount.mount_point();
  while (!nt_root.empty() && nt_root.back() == L'\\') {
    nt_root.pop_back();
  }

  // Open the 8192-byte directory via verbatim NT path so Object Manager does
  // not reject Win32 MAX_PATH.
  const std::wstring deep_nt = nt_root + deep_dir;
  auto dir_res = fstest::core::NtCreateFilePath(
      deep_nt, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_DIRECTORY, kShareAll, nt::kFileOpen,
      nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(dir_res.status, STATUS_SUCCESS) << FormatNtStatus(dir_res.status);
  ASSERT_TRUE(dir_res.value.has_value());

  // Positive control: a short relative create under the nested directory
  // succeeds cleanly.
  {
    auto ok_res = fstest::core::NtCreateFilePath(
        L"ok.txt", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/dir_res.value->get());
    ASSERT_EQ(ok_res.status, STATUS_SUCCESS) << FormatNtStatus(ok_res.status);
    ASSERT_TRUE(ok_res.value.has_value());
  }

  // Build multi-component relative leaves (<= 255 chars per component, never
  // ending in '\\') so Object Manager forwards the counted UNICODE_STRING.
  auto make_relative_leaf = [](size_t target_chars, wchar_t fill) {
    std::wstring leaf;
    leaf.reserve(target_chars);
    while (leaf.size() < target_chars) {
      if (!leaf.empty()) {
        leaf.push_back(L'\\');
      }
      const size_t rem = target_chars - leaf.size();
      size_t chunk = (rem > 255u) ? 255u : rem;
      if (rem == 256u) {
        // Avoid leaving 1 char remaining (which would become a trailing '\\').
        chunk = 254u;
      }
      leaf.append(chunk, fill);
    }
    return leaf;
  };

  // Exact 65536-byte composition: 8192 (base) + 2 ('\\') + 57342 (28671 chars)
  // = 65536 bytes (would wrap to USHORT 0 without bounds validation).
  const std::wstring leaf_exact_wrap = make_relative_leaf(28671u, L'x');
  ASSERT_EQ(leaf_exact_wrap.back(), L'x');
  ASSERT_EQ(deep_dir.size() * sizeof(wchar_t) + sizeof(wchar_t) +
                leaf_exact_wrap.size() * sizeof(wchar_t),
            65536u);
  auto wrap_res = fstest::core::NtCreateFilePath(
      leaf_exact_wrap, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
      /*root_directory=*/dir_res.value->get());
  EXPECT_FALSE(wrap_res.value.has_value());
  EXPECT_EQ(wrap_res.status, STATUS_OBJECT_NAME_INVALID)
      << FormatNtStatus(wrap_res.status);

  // 65538-byte composition (would wrap to USHORT 2).
  const std::wstring leaf_over_wrap = make_relative_leaf(28672u, L'y');
  ASSERT_EQ(leaf_over_wrap.back(), L'y');
  ASSERT_EQ(deep_dir.size() * sizeof(wchar_t) + sizeof(wchar_t) +
                leaf_over_wrap.size() * sizeof(wchar_t),
            65538u);
  auto over_res = fstest::core::NtCreateFilePath(
      leaf_over_wrap, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
      /*root_directory=*/dir_res.value->get());
  EXPECT_FALSE(over_res.value.has_value());
  EXPECT_EQ(over_res.status, STATUS_OBJECT_NAME_INVALID)
      << FormatNtStatus(over_res.status);

  // Relative rename with RootDirectory preserves the directory prefix.
  {
    auto src_h = fstest::core::NtCreateFilePath(
        L"ok.txt", DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, kShareAll,
        nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/dir_res.value->get());
    ASSERT_EQ(src_h.status, STATUS_SUCCESS) << FormatNtStatus(src_h.status);
    auto ren = fstest::core::SetRenameInfo(src_h.value->get(), L"renamed.txt",
                                           dir_res.value->get(),
                                           /*replace_if_exists=*/false);
    EXPECT_EQ(ren.status, STATUS_SUCCESS) << FormatNtStatus(ren.status);
    std::vector<uint8_t> bytes;
    EXPECT_TRUE(fs->ReadNodeBytes(deep_dir + L"\\renamed.txt", &bytes));
    EXPECT_FALSE(fs->ReadNodeBytes(deep_dir + L"\\ok.txt", &bytes));
  }

  // Renaming onto the volume root triggers SL_OPEN_TARGET_DIRECTORY on L"\\",
  // which must fail with STATUS_INVALID_PARAMETER per [MS-FSA 2.1.5.1.2].
  {
    const std::wstring src_nt = nt_root + L"\\root_target_src.txt";
    auto src_h = fstest::core::NtCreateFilePath(
        src_nt, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, kShareAll,
        nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    ASSERT_EQ(src_h.status, STATUS_SUCCESS) << FormatNtStatus(src_h.status);
    const std::wstring root_nt = nt_root + L"\\";
    auto ren_root = fstest::core::SetRenameInfo(src_h.value->get(), root_nt,
                                                /*root_dir=*/nullptr,
                                                /*replace_if_exists=*/false);
    EXPECT_EQ(ren_root.status, STATUS_INVALID_PARAMETER)
        << FormatNtStatus(ren_root.status);
  }

  dir_res.value.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanCompleteCreate only translates STATUS_OBJECT_NAME_NOT_FOUND
// into STATUS_MEDIA_WRITE_PROTECTED for downgraded read-only FILE_OPEN_IF
// requests, preserving STATUS_NOT_A_DIRECTORY, STATUS_FILE_IS_A_DIRECTORY,
// STATUS_OBJECT_PATH_NOT_FOUND, and STATUS_ACCESS_DENIED.
TEST(IssueTrackingSuite, ReadOnlyOpenIfPreservesNonMissingErrors) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"RoOpenIfVol");
  fs->SeedFile(L"\\existing.txt", std::vector<uint8_t>{'a', 'b'});
  fs->SeedDirectory(L"\\existing_dir");

  ScopedMount mount;
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_WRITE_PROTECT;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Install test create hook after WaitForDispatchReady, which temporarily
  // replaces and clears the kCreate hook for its readiness probe.
  fs->SetHook(FsOp::kCreate, [](const OpContext &ctx, NTSTATUS *status_out) {
    if (ctx.normalized_path == L"\\DENIED.TXT") {
      *status_out = STATUS_ACCESS_DENIED;
      return true;
    }
    return false;
  });
  ScopedClearHooks clear_hooks(fs);

  std::wstring nt_root = L"\\??\\" + mount.mount_point();
  while (!nt_root.empty() && nt_root.back() == L'\\') {
    nt_root.pop_back();
  }

  struct Case {
    const char *label;
    const wchar_t *rel_path;
    ULONG disposition;
    ULONG options;
    NTSTATUS expected_status;
  };
  const Case kCases[] = {
      {"open_existing_file_as_dir", L"\\existing.txt", nt::kFileOpen,
       nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_NOT_A_DIRECTORY},
      {"open_if_existing_file_as_dir", L"\\existing.txt", nt::kFileOpenIf,
       nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_NOT_A_DIRECTORY},
      {"open_if_existing_dir_as_file", L"\\existing_dir", nt::kFileOpenIf,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_FILE_IS_A_DIRECTORY},
      {"open_if_missing_parent", L"\\missing_dir\\child.txt", nt::kFileOpenIf,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_OBJECT_PATH_NOT_FOUND},
      {"open_if_access_denied", L"\\denied.txt", nt::kFileOpenIf,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_ACCESS_DENIED},
      {"open_if_missing_leaf", L"\\new_leaf.txt", nt::kFileOpenIf,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_MEDIA_WRITE_PROTECTED},
      {"create_rejected", L"\\new_create.txt", nt::kFileCreate,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_MEDIA_WRITE_PROTECTED},
      {"overwrite_rejected", L"\\existing.txt", nt::kFileOverwrite,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_MEDIA_WRITE_PROTECTED},
      {"overwrite_if_rejected", L"\\existing.txt", nt::kFileOverwriteIf,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_MEDIA_WRITE_PROTECTED},
      {"supersede_rejected", L"\\existing.txt", nt::kFileSupersede,
       nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_MEDIA_WRITE_PROTECTED},
      {"open_delete_on_close_rejected", L"\\existing.txt", nt::kFileOpen,
       nt::kFileDeleteOnClose | nt::kFileSynchronousIoNonalert,
       STATUS_MEDIA_WRITE_PROTECTED},
  };

  for (const Case &tc : kCases) {
    SCOPED_TRACE(tc.label);
    const ACCESS_MASK access =
        (tc.options & nt::kFileDeleteOnClose) != 0u
            ? (DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE)
            : (FILE_READ_ATTRIBUTES | SYNCHRONIZE);
    auto res = fstest::core::NtCreateFilePath(nt_root + tc.rel_path, access,
                                              FILE_ATTRIBUTE_NORMAL, kShareAll,
                                              tc.disposition, tc.options);
    EXPECT_FALSE(res.value.has_value());
    EXPECT_EQ(res.status, tc.expected_status) << FormatNtStatus(res.status);
  }

  // Positive control: FILE_OPEN_IF on an existing regular file succeeds.
  auto existing_open = fstest::core::NtCreateFilePath(
      nt_root + L"\\existing.txt", FILE_READ_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileOpenIf,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(existing_open.status, STATUS_SUCCESS)
      << FormatNtStatus(existing_open.status);
  EXPECT_EQ(existing_open.information, nt::kFileOpened);
  existing_open.value.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanDispatchCreate sets DOKAN_UNICODE_STRING_INTERMEDIATE
// MaximumLength to actual Buffer[] capacity (slot_size - 4) so ObjectName and
// ObjectType buffers never overlap the adjacent slot header or FileName.
TEST(IssueTrackingSuite, CreateEventUnicodeStringMaximumLengthBounds) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"CreateFrameVol");

  struct FrameSample {
    std::wstring path;
    bool has_security_ctx = false;
    bool has_sd = false;
    USHORT obj_name_len = 0;
    USHORT obj_name_max = 0;
    USHORT obj_type_len = 0;
    USHORT obj_type_max = 0;
    uintptr_t obj_name_end = 0;
    uintptr_t obj_type_hdr = 0;
    uintptr_t obj_type_end = 0;
    uintptr_t file_name_ptr = 0;
  };
  struct SharedSamples {
    std::mutex mutex;
    std::vector<FrameSample> items;
  };
  auto shared = std::make_shared<SharedSamples>();

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  fs->SetHook(FsOp::kCreate, [shared](const OpContext &ctx,
                                      NTSTATUS *status_out) {
    UNREFERENCED_PARAMETER(status_out);
    if (ctx.normalized_path == L"\\BOUNDS_NO_SD.TXT" ||
        ctx.normalized_path == L"\\BOUNDS_WITH_SD.TXT") {
      FrameSample s;
      s.path = ctx.normalized_path;
      s.file_name_ptr = reinterpret_cast<uintptr_t>(ctx.raw_file_name);
      if (ctx.security_context != nullptr) {
        s.has_security_ctx = true;
        const auto &as = ctx.security_context->AccessState;
        s.has_sd = (as.SecurityDescriptor != nullptr);
        s.obj_name_len = as.ObjectName.Length;
        s.obj_name_max = as.ObjectName.MaximumLength;
        s.obj_type_len = as.ObjectType.Length;
        s.obj_type_max = as.ObjectType.MaximumLength;
        s.obj_name_end = reinterpret_cast<uintptr_t>(as.ObjectName.Buffer) +
                         as.ObjectName.MaximumLength;
        s.obj_type_hdr = reinterpret_cast<uintptr_t>(as.ObjectType.Buffer) -
                         offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer);
        s.obj_type_end = reinterpret_cast<uintptr_t>(as.ObjectType.Buffer) +
                         as.ObjectType.MaximumLength;
      }
      std::lock_guard<std::mutex> lock(shared->mutex);
      shared->items.push_back(std::move(s));
    }
    return false;
  });
  ScopedClearHooks clear_hooks(fs);

  std::wstring nt_root = L"\\??\\" + mount.mount_point();
  while (!nt_root.empty() && nt_root.back() == L'\\') {
    nt_root.pop_back();
  }

  auto h1 = fstest::core::NtCreateFilePath(
      nt_root + L"\\bounds_no_sd.txt",
      FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(h1.status, STATUS_SUCCESS) << FormatNtStatus(h1.status);
  h1.value.reset();

  // Build a minimal self-relative SECURITY_DESCRIPTOR with an explicit
  // protected DACL so SeAssignSecurity produces a non-empty security
  // descriptor slot in the CREATE_CONTEXT frame.
  auto file_sd =
      fstest::core::SddlToSecurityDescriptor(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)");
  ASSERT_TRUE(file_sd.ok()) << FormatWin32Error(file_sd.error);

  auto h2 = fstest::core::NtCreateFilePath(
      nt_root + L"\\bounds_with_sd.txt",
      FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
      /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0u,
      /*allocation_size=*/nullptr, nt::kObjCaseInsensitive,
      file_sd.value->get());
  ASSERT_EQ(h2.status, STATUS_SUCCESS) << FormatNtStatus(h2.status);
  h2.value.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  std::vector<FrameSample> recorded;
  {
    std::lock_guard<std::mutex> lock(shared->mutex);
    recorded = shared->items;
  }

  bool saw_no_sd = false;
  bool saw_with_sd = false;
  for (const FrameSample &s : recorded) {
    SCOPED_TRACE(fstest::core::WideToUtf8(s.path));
    ASSERT_TRUE(s.has_security_ctx);
    EXPECT_LE(static_cast<size_t>(s.obj_name_len) + sizeof(WCHAR),
              static_cast<size_t>(s.obj_name_max));
    EXPECT_LE(static_cast<size_t>(s.obj_type_len) + sizeof(WCHAR),
              static_cast<size_t>(s.obj_type_max));
    EXPECT_EQ(s.obj_name_end, s.obj_type_hdr);
    EXPECT_EQ(s.obj_type_end, s.file_name_ptr);
    if (s.path == L"\\BOUNDS_NO_SD.TXT") {
      saw_no_sd = true;
    } else if (s.path == L"\\BOUNDS_WITH_SD.TXT") {
      saw_with_sd = true;
      EXPECT_TRUE(s.has_sd);
    }
  }
  EXPECT_TRUE(saw_no_sd);
  EXPECT_TRUE(saw_with_sd);
}

// Verifies volume-open policy validation (destructive dispositions,
// FILE_DIRECTORY_FILE, FILE_DELETE_ON_CLOSE), rejection of non-empty relative
// opens against a volume handle, and temporary directory creation rejection.
TEST(IssueTrackingSuite, VolumeOpenPolicyAndRelativeVolumeOpenRejection) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"VolPolicyVol");
  fs->SeedDirectory(L"\\existing_dir");

  auto unexpected_rel_hits = std::make_shared<std::atomic<int>>(0);
  auto positive_hits = std::make_shared<std::atomic<int>>(0);

  // Grant GENERIC_ALL (including DELETE) to Builtin Administrators on the disk
  // device object so IopParseDevice lets FILE_DELETE_ON_CLOSE reach
  // DokanDispatchCreate -> DokanCoreValidateVolumeOpen instead of failing the
  // default GRGWGX device DACL with STATUS_ACCESS_DENIED.
  auto vol_sd = fstest::core::SddlToSecurityDescriptor(
      L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGWGX;;;WD)");
  ASSERT_TRUE(vol_sd.ok()) << FormatWin32Error(vol_sd.error);
  const DWORD vol_sd_len = ::GetSecurityDescriptorLength(vol_sd.value->get());
  ASSERT_GT(vol_sd_len, 0u);
  MountConfig cfg;
  cfg.volume_security_descriptor.resize(vol_sd_len);
  std::memcpy(cfg.volume_security_descriptor.data(), vol_sd.value->get(),
              vol_sd_len);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  fs->SetHook(FsOp::kCreate, [unexpected_rel_hits, positive_hits](
                                 const OpContext &ctx, NTSTATUS *status_out) {
    UNREFERENCED_PARAMETER(status_out);
    if (ctx.normalized_path == L"\\REL_VOL.TXT") {
      unexpected_rel_hits->fetch_add(1, std::memory_order_acq_rel);
    } else if (ctx.normalized_path == L"\\EXISTING_DIR") {
      positive_hits->fetch_add(1, std::memory_order_acq_rel);
    }
    return false;
  });
  ScopedClearHooks clear_hooks(fs);

  std::wstring nt_vol = L"\\??\\" + mount.mount_point();
  while (!nt_vol.empty() && nt_vol.back() == L'\\') {
    nt_vol.pop_back();
  }

  // Include FILE_READ_DATA on every volume open so I/O Manager traverses the
  // VPB to Vcb->DeviceObject (VolumeFileHeader) instead of opening
  // Dcb->DeviceObject directly.
  constexpr ACCESS_MASK kVolumeReadAccess =
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

  // Allowed volume opens: FILE_OPEN and FILE_OPEN_IF.
  for (ULONG disp : {nt::kFileOpen, nt::kFileOpenIf}) {
    auto vol =
        fstest::core::NtCreateFilePath(nt_vol, kVolumeReadAccess, 0u, kShareAll,
                                       disp, nt::kFileSynchronousIoNonalert);
    ASSERT_EQ(vol.status, STATUS_SUCCESS) << FormatNtStatus(vol.status);
    EXPECT_EQ(vol.information, nt::kFileOpened);
    vol.value.reset();
  }

  // Rejected volume opens: FILE_DIRECTORY_FILE, destructive dispositions
  // (STATUS_ACCESS_DENIED matching NTFS/FastFAT), and FILE_DELETE_ON_CLOSE.
  struct VolCase {
    const char *label;
    ULONG disp;
    ULONG opts;
    NTSTATUS expected;
  };
  const VolCase kVolCases[] = {
      {"dir_flag", nt::kFileOpen,
       nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert,
       STATUS_NOT_A_DIRECTORY},
      {"file_create", nt::kFileCreate, nt::kFileSynchronousIoNonalert,
       STATUS_ACCESS_DENIED},
      {"file_overwrite", nt::kFileOverwrite, nt::kFileSynchronousIoNonalert,
       STATUS_ACCESS_DENIED},
      {"file_overwrite_if", nt::kFileOverwriteIf,
       nt::kFileSynchronousIoNonalert, STATUS_ACCESS_DENIED},
      {"file_supersede", nt::kFileSupersede, nt::kFileSynchronousIoNonalert,
       STATUS_ACCESS_DENIED},
      {"delete_on_close", nt::kFileOpen,
       nt::kFileDeleteOnClose | nt::kFileSynchronousIoNonalert,
       STATUS_INVALID_PARAMETER},
  };
  for (const VolCase &tc : kVolCases) {
    SCOPED_TRACE(tc.label);
    const ACCESS_MASK access = (tc.opts & nt::kFileDeleteOnClose) != 0u
                                   ? (DELETE | kVolumeReadAccess)
                                   : kVolumeReadAccess;
    auto res = fstest::core::NtCreateFilePath(nt_vol, access, 0u, kShareAll,
                                              tc.disp, tc.opts);
    EXPECT_FALSE(res.value.has_value());
    EXPECT_EQ(res.status, tc.expected) << FormatNtStatus(res.status);
  }

  // Relative opens against a VCB volume handle (VolumeFileHeader,
  // FsContext2 == NULL): both non-rooted and rooted non-empty target names
  // must be rejected before user-mode dispatch / FCB lookup (matching NTFS);
  // empty-name volume reopens follow DokanCoreValidateVolumeOpen.
  auto vol_h = fstest::core::NtCreateFilePath(nt_vol, kVolumeReadAccess, 0u,
                                              kShareAll, nt::kFileOpen,
                                              nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(vol_h.status, STATUS_SUCCESS) << FormatNtStatus(vol_h.status);
  EXPECT_EQ(vol_h.information, nt::kFileOpened);

  for (const wchar_t *rel_name : {L"rel_vol.txt", L"\\rel_vol.txt"}) {
    SCOPED_TRACE(fstest::core::WideToUtf8(rel_name));
    auto rel_open = fstest::core::NtCreateFilePath(
        rel_name, FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        kShareAll, nt::kFileOpenIf,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/vol_h.value->get());
    EXPECT_FALSE(rel_open.value.has_value());
    EXPECT_EQ(rel_open.status, STATUS_INVALID_PARAMETER)
        << FormatNtStatus(rel_open.status);
  }

  auto rel_empty_open = fstest::core::NtCreateFilePath(
      L"", kVolumeReadAccess, 0u, kShareAll, nt::kFileOpen,
      nt::kFileSynchronousIoNonalert, /*root_directory=*/vol_h.value->get());
  ASSERT_EQ(rel_empty_open.status, STATUS_SUCCESS)
      << FormatNtStatus(rel_empty_open.status);
  EXPECT_EQ(rel_empty_open.information, nt::kFileOpened);
  rel_empty_open.value.reset();

  auto rel_empty_create = fstest::core::NtCreateFilePath(
      L"", kVolumeReadAccess, 0u, kShareAll, nt::kFileCreate,
      nt::kFileSynchronousIoNonalert, /*root_directory=*/vol_h.value->get());
  EXPECT_FALSE(rel_empty_create.value.has_value());
  EXPECT_EQ(rel_empty_create.status, STATUS_ACCESS_DENIED)
      << FormatNtStatus(rel_empty_create.status);

  vol_h.value.reset();

  // Temporary directory creation must be rejected for FILE_CREATE and
  // FILE_OPEN_IF, while FILE_OPEN on an existing directory succeeds (and acts
  // as a positive control that the kCreate hook is active).
  for (ULONG disp : {nt::kFileCreate, nt::kFileOpenIf}) {
    auto tmp_dir = fstest::core::NtCreateFilePath(
        nt_vol + L"\\temp_dir", FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_TEMPORARY, kShareAll, disp,
        nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(tmp_dir.value.has_value());
    EXPECT_EQ(tmp_dir.status, STATUS_INVALID_PARAMETER)
        << FormatNtStatus(tmp_dir.status);
  }
  auto open_existing_dir = fstest::core::NtCreateFilePath(
      nt_vol + L"\\existing_dir", FILE_LIST_DIRECTORY | SYNCHRONIZE,
      FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_TEMPORARY, kShareAll,
      nt::kFileOpen, nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(open_existing_dir.status, STATUS_SUCCESS)
      << FormatNtStatus(open_existing_dir.status);
  open_existing_dir.value.reset();

  EXPECT_GE(positive_hits->load(std::memory_order_acquire), 1);
  EXPECT_EQ(unexpected_rel_hits->load(std::memory_order_acquire), 0);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
