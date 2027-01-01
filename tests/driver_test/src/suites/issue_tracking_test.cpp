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

#include <sddl.h>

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
#include <tuple>
#include <type_traits>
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
  const size_t hdr_size = ev->HeaderSize;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  const ULONG name_bytes = ev->Operation.Create.FileNameLength;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > valid ||
      (name_bytes % sizeof(wchar_t)) != 0) {
    return false;
  }
  std::wstring name(name_bytes / sizeof(wchar_t), L'\0');
  if (name_bytes == 0) {
    if (name_off != 0) {
      return false;
    }
  } else {
    if (name_off < hdr_size || name_off > valid ||
        name_bytes > valid - name_off) {
      return false;
    }
    std::memcpy(name.data(), frame + name_off, name_bytes);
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
  reply->Flags |= DOKAN_EVENT_INFO_CREATE_REPLY;
  reply->Context = 0;
  reply->Status = STATUS_OBJECT_NAME_NOT_FOUND;
  std::wstring key;
  if (!ExtractRawCreateKey(frame, frame_bytes, ev, &key)) {
    return;
  }
  if (key == L"\\" || key == L"\\WATCH") {
    reply->Status = STATUS_SUCCESS;
    reply->Context = kRawWatchDirCtx;
    reply->Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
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
  pull_in.Length = static_cast<ULONG>(sizeof(pull_in));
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
    if (ev->SerialNumber == 0u || ev->MajorFunction == kRawIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_LOG_MESSAGE ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    EVENT_INFORMATION reply{};
    reply.Length = static_cast<ULONG>(sizeof(reply));
    reply.Flags = DOKAN_EVENT_INFO_NO_PULL;
    reply.SerialNumber = ev->SerialNumber;
    reply.Status = STATUS_NOT_IMPLEMENTED;
    if (ev->MajorFunction == kRawIrpMjCreate) {
      FillRawCreateReply(raw, static_cast<size_t>(pull.information), ev,
                         st->self_pid, &reply);
    } else if (ev->MajorFunction == kRawIrpMjCleanup) {
      reply.Status = SelectRawCleanupStatus(ev, st.get());
    }
    EVENT_CONTEXT orphan_out{};
    const bool needs_orphan_buf =
        (reply.Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
        nt::NtSuccess(reply.Status);
    const FsctlOutcome ack = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &reply,
        static_cast<ULONG>(sizeof(reply)),
        needs_orphan_buf ? &orphan_out : nullptr,
        needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u, st->timeout_ms);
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
  arm_probe.Length = static_cast<ULONG>(sizeof(arm_probe));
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
    uintptr_t sd_ptr = 0;
    USHORT obj_name_len = 0;
    USHORT obj_name_max = 0;
    uintptr_t obj_name_buf = 0;
    USHORT obj_type_len = 0;
    USHORT obj_type_max = 0;
    uintptr_t obj_type_buf = 0;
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
        s.sd_ptr = reinterpret_cast<uintptr_t>(as.SecurityDescriptor);
        s.obj_name_len = as.ObjectName.Length;
        s.obj_name_max = as.ObjectName.MaximumLength;
        s.obj_name_buf = reinterpret_cast<uintptr_t>(as.ObjectName.Buffer);
        s.obj_type_len = as.ObjectType.Length;
        s.obj_type_max = as.ObjectType.MaximumLength;
        s.obj_type_buf = reinterpret_cast<uintptr_t>(as.ObjectType.Buffer);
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
    constexpr uintptr_t kHdr =
        offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer);
    EXPECT_EQ(s.file_name_ptr % 8u, 0u);
    const uintptr_t obj_type_hdr =
        (s.obj_type_len > 0u) ? (s.obj_type_buf - kHdr) : s.file_name_ptr;
    const uintptr_t obj_name_hdr =
        (s.obj_name_len > 0u) ? (s.obj_name_buf - kHdr) : obj_type_hdr;
    if (s.obj_name_len == 0u) {
      EXPECT_EQ(s.obj_name_max, 0u);
      EXPECT_EQ(s.obj_name_buf, 0u);
    } else {
      ASSERT_NE(s.obj_name_buf, 0u);
      EXPECT_EQ(obj_name_hdr % 8u, 0u);
      EXPECT_LE(static_cast<size_t>(s.obj_name_len) + sizeof(WCHAR),
                static_cast<size_t>(s.obj_name_max));
      EXPECT_EQ(s.obj_name_buf + s.obj_name_max, obj_type_hdr);
    }
    if (s.obj_type_len == 0u) {
      EXPECT_EQ(s.obj_type_max, 0u);
      EXPECT_EQ(s.obj_type_buf, 0u);
    } else {
      ASSERT_NE(s.obj_type_buf, 0u);
      EXPECT_EQ(obj_type_hdr % 8u, 0u);
      EXPECT_LE(static_cast<size_t>(s.obj_type_len) + sizeof(WCHAR),
                static_cast<size_t>(s.obj_type_max));
      EXPECT_EQ(s.obj_type_buf + s.obj_type_max, s.file_name_ptr);
    }
    if (s.has_sd) {
      EXPECT_EQ(s.sd_ptr % 8u, 0u);
      EXPECT_LT(s.sd_ptr, obj_name_hdr);
    }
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

template <typename Fn>
struct LastCallbackParam;

template <typename R, typename... Args>
struct LastCallbackParam<R(DOKAN_CALLBACK *)(Args...)> {
  using type = std::tuple_element_t<sizeof...(Args) - 1u, std::tuple<Args...>>;
};

template <typename Fn>
constexpr bool kTakesConstFileInfo =
    std::is_same_v<typename LastCallbackParam<Fn>::type,
                   const DOKAN_FILE_INFO *>;

// Compile-time check of the write-once DOKAN_FILE_INFO contract (#1308, #1398):
// only ZwCreateFile accepts a mutable PDOKAN_FILE_INFO.
static_assert(std::is_same_v<
              LastCallbackParam<decltype(DOKAN_OPERATIONS::ZwCreateFile)>::type,
              PDOKAN_FILE_INFO>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::Cleanup)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::CloseFile)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::ReadFile)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::WriteFile)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::FlushFileBuffers)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::GetFileInformation)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::FindFiles)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::FindFilesWithPattern)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::SetFileBasicInformation)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::SetFileDisposition)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::MoveFile)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::SetEndOfFile)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::SetAllocationSize)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::SetValidDataLength)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::LockFile)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::UnlockFile)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::GetDiskFreeSpace)>);
static_assert(
    kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::GetVolumeInformation)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::Mounted)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::Unmounted)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::GetFileSecurity)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::SetFileSecurity)>);
static_assert(kTakesConstFileInfo<decltype(DOKAN_OPERATIONS::FindStreams)>);
static_assert(kTakesConstFileInfo<PFillFindData>);
static_assert(kTakesConstFileInfo<PFillFindStreamData>);
static_assert(kTakesConstFileInfo<DokanApi::FnResetTimeout>);
static_assert(kTakesConstFileInfo<DokanApi::FnOpenRequestorToken>);
static_assert(
    std::is_same_v<DokanApi::FnResetTimeout, decltype(&DokanResetTimeout)>);
static_assert(std::is_same_v<DokanApi::FnOpenRequestorToken,
                             decltype(&DokanOpenRequestorToken)>);

// Simulates an FFI binding or caller casting away const to write Context in a
// non-create callback. dokan3.dll passes &IoEvent->DokanFileInfo (a non-const
// DOKAN_FILE_INFO object), so the write is well-defined and must be ignored by
// ReleaseDokanOpenInfo.
void SimulateLegacyContextWrite(const DOKAN_FILE_INFO *info,
                                ULONG64 value) noexcept {
  const_cast<DOKAN_FILE_INFO *>(info)->Context = value;
}

LONG FilterMappedInPageError(EXCEPTION_POINTERS *ep,
                             NTSTATUS *status_out) noexcept {
  if (ep == nullptr || ep->ExceptionRecord == nullptr ||
      ep->ExceptionRecord->ExceptionCode !=
          static_cast<DWORD>(STATUS_IN_PAGE_ERROR)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  *status_out =
      (ep->ExceptionRecord->NumberParameters >= 3u)
          ? static_cast<NTSTATUS>(ep->ExceptionRecord->ExceptionInformation[2])
          : STATUS_IN_PAGE_ERROR;
  return EXCEPTION_EXECUTE_HANDLER;
}

// POD-only SEH wrapper (no C++ destructors, avoiding MSVC C2712).
bool TryReadMappedByte(const volatile uint8_t *addr, uint8_t *value_out,
                       NTSTATUS *in_page_status_out) noexcept {
  *in_page_status_out = STATUS_SUCCESS;
  __try {
    *value_out = *addr;
    return true;
  } __except (
      FilterMappedInPageError(GetExceptionInformation(), in_page_status_out)) {
    return false;
  }
}

bool HasZeroPerRequestCloseFields(const DOKAN_FILE_INFO &info) noexcept {
  return info.StructSize == sizeof(DOKAN_FILE_INFO) && info.Flags == 0u &&
         info.DokanContext == 0 && info.LockKey == 0u &&
         info.DeletePending == 0 && info.PagingIo == 0 &&
         info.SynchronousIo == 0 && info.Nocache == 0 &&
         info.WriteToEndOfFile == 0 && info.CaseSensitive == 0 &&
         info.Reserved0 == 0 && info.ReservedPtr == nullptr;
}

constexpr ULONG64 kBogusReadCtx = 0xDEADBEEFCAFE0001ULL;
constexpr ULONG64 kBogusVolInfoCtx = 0xDEADBEEFCAFE0002ULL;
constexpr ULONG64 kBogusFreeSpaceCtx = 0xDEADBEEFCAFE0003ULL;
constexpr size_t kMmapCtxChunkSize = 64u * 1024u;
constexpr size_t kMmapCtxChunkCount = 64u;
constexpr size_t kMmapCtxFileSize = kMmapCtxChunkSize * kMmapCtxChunkCount;

uint64_t ChunkRangeMask(size_t begin_chunk, size_t end_chunk) noexcept {
  uint64_t mask = 0;
  const size_t clamped_end = (std::min)(end_chunk, kMmapCtxChunkCount);
  for (size_t c = begin_chunk; c < clamped_end; ++c) {
    mask |= (uint64_t{1} << c);
  }
  return mask;
}

bool CoversOffset(LONGLONG offset, DWORD length, uint64_t target) noexcept {
  if (offset < 0 || length == 0) {
    return false;
  }
  const uint64_t start = static_cast<uint64_t>(offset);
  return start <= target && target - start < static_cast<uint64_t>(length);
}

struct ContextProbeState {
  DOKAN_OPERATIONS orig_ops{};
  DWORD self_pid = 0;
  std::shared_ptr<CallbackGate> read_gate;
  UniqueHandle cleanup_event;
  std::atomic<ULONG64> created_ctx{0};
  std::atomic<bool> arm_vol{false};
  std::atomic<int> read_phase{0};
  std::atomic<uint64_t> first_offset{0};
  std::atomic<uint64_t> second_offset{0};
  std::atomic<bool> parked_first{false};
  std::atomic<bool> arm_cleanup{false};
  std::atomic<int> vol_info_calls{0};
  std::atomic<int> free_space_calls{0};
  std::atomic<int> total_reads{0};
  std::atomic<int> paging_reads{0};
  std::atomic<uint64_t> paging_chunk_mask{0};
  std::atomic<ULONG64> read1_ctx{0};
  std::atomic<ULONG64> cleanup_ctx{0};
  std::atomic<bool> cleanup_saw_read_parked{false};
  std::atomic<int> cleanup_count{0};
  std::atomic<int> read2_count{0};
  std::atomic<ULONG64> read2_ctx{0};
  std::atomic<int> read2_bad_ctx{0};
  std::atomic<int> close_bad_count{0};
  BoundedErrorLog read_trace{16u};
};

void RecordTargetRead(ContextProbeState *probe, int phase, LONGLONG offset,
                      DWORD length, const DOKAN_FILE_INFO *info) {
  probe->total_reads.fetch_add(1, std::memory_order_acq_rel);
  if (info->PagingIo != 0) {
    probe->paging_reads.fetch_add(1, std::memory_order_acq_rel);
    if (offset >= 0 && length > 0 &&
        static_cast<uint64_t>(offset) < kMmapCtxFileSize) {
      const uint64_t start = static_cast<uint64_t>(offset);
      const uint64_t end = (std::min)(start + static_cast<uint64_t>(length),
                                      static_cast<uint64_t>(kMmapCtxFileSize));
      const size_t begin_chunk = static_cast<size_t>(start / kMmapCtxChunkSize);
      const size_t end_chunk = static_cast<size_t>(
          (end + kMmapCtxChunkSize - 1u) / kMmapCtxChunkSize);
      probe->paging_chunk_mask.fetch_or(ChunkRangeMask(begin_chunk, end_chunk),
                                        std::memory_order_acq_rel);
    }
  }
  probe->read_trace.Add("phase=" + std::to_string(phase) +
                        " paging=" + std::to_string(info->PagingIo) +
                        " off=" + std::to_string(offset) +
                        " len=" + std::to_string(length) +
                        " pid=" + std::to_string(info->ProcessId) +
                        " ctx=" + std::to_string(info->Context));
}

std::string FormatReadTrace(const ContextProbeState &probe) {
  std::string out =
      "total_reads=" +
      std::to_string(probe.total_reads.load(std::memory_order_acquire)) +
      " paging_reads=" +
      std::to_string(probe.paging_reads.load(std::memory_order_acquire)) +
      " chunk_mask=" +
      std::to_string(probe.paging_chunk_mask.load(std::memory_order_acquire)) +
      " [";
  for (const std::string &entry : probe.read_trace.Snapshot()) {
    out += entry + "; ";
  }
  out += "]";
  return out;
}

bool FindColdViewOffset(uint64_t used_mask, size_t granularity,
                        size_t *offset_out) noexcept {
  if (granularity == 0 || (granularity % kMmapCtxChunkSize) != 0) {
    return false;
  }
  const size_t span = granularity / kMmapCtxChunkSize;
  // Prefer a 256 KiB (4-chunk) unread margin on both sides to avoid head/tail
  // data-scan paging reads (for example, WdFilter/MsMpEng) and Mm read-ahead.
  for (size_t margin : {size_t{4}, size_t{0}}) {
    const size_t start = ((margin + span - 1u) / span) * span;
    for (size_t c = start; c + span + margin <= kMmapCtxChunkCount; c += span) {
      if ((used_mask & ChunkRangeMask(c - margin, c + span + margin)) == 0) {
        *offset_out = c * kMmapCtxChunkSize;
        return true;
      }
    }
  }
  return false;
}

std::shared_ptr<ContextProbeState> ProbeFromInfo(const DOKAN_FILE_INFO *info) {
  return std::static_pointer_cast<ContextProbeState>(
      ControllableFs::UserDataFromInfo(info));
}

bool IsMmapCtxTarget(LPCWSTR file_name) {
  return file_name != nullptr &&
         ControllableFs::NormalizeKey(file_name) == L"\\MMAP_CTX.BIN";
}

NTSTATUS DOKAN_CALLBACK ProbeReadFile(LPCWSTR file_name, LPVOID buffer,
                                      DWORD buffer_length, LPDWORD read_length,
                                      LONGLONG offset,
                                      const DOKAN_FILE_INFO *info) {
  const std::shared_ptr<ContextProbeState> probe = ProbeFromInfo(info);
  if (probe == nullptr) {
    return STATUS_DEVICE_REMOVED;
  }
  const bool is_target = IsMmapCtxTarget(file_name);
  const int phase = probe->read_phase.load(std::memory_order_acquire);
  if (is_target) {
    RecordTargetRead(probe.get(), phase, offset, buffer_length, info);
  }
  const bool is_target_paging = is_target && info->PagingIo != 0;
  const uint64_t first_off =
      probe->first_offset.load(std::memory_order_acquire);
  if (is_target_paging && phase == 1 &&
      CoversOffset(offset, buffer_length, first_off) &&
      !probe->parked_first.exchange(true, std::memory_order_acq_rel)) {
    probe->read1_ctx.store(info->Context, std::memory_order_release);
    probe->read_gate->Enter();
    const NTSTATUS st = probe->orig_ops.ReadFile(
        file_name, buffer, buffer_length, read_length, offset, info);
    SimulateLegacyContextWrite(info, kBogusReadCtx);
    return st;
  }
  const uint64_t second_off =
      probe->second_offset.load(std::memory_order_acquire);
  if (is_target_paging && phase == 2 &&
      CoversOffset(offset, buffer_length, second_off)) {
    const ULONG64 expected = probe->created_ctx.load(std::memory_order_acquire);
    probe->read2_ctx.store(info->Context, std::memory_order_release);
    if (info->Context != expected) {
      probe->read2_bad_ctx.fetch_add(1, std::memory_order_acq_rel);
    }
    probe->read2_count.fetch_add(1, std::memory_order_acq_rel);
  }
  return probe->orig_ops.ReadFile(file_name, buffer, buffer_length, read_length,
                                  offset, info);
}

VOID DOKAN_CALLBACK ProbeCleanup(LPCWSTR file_name,
                                 DOKAN_MUTATION_RESULT *result,
                                 const DOKAN_FILE_INFO *info) {
  const std::shared_ptr<ContextProbeState> probe = ProbeFromInfo(info);
  if (probe == nullptr) {
    return;
  }
  const bool is_target = probe->arm_cleanup.load(std::memory_order_acquire) &&
                         info->ProcessId == probe->self_pid &&
                         IsMmapCtxTarget(file_name);
  if (is_target) {
    probe->cleanup_ctx.store(info->Context, std::memory_order_release);
    probe->cleanup_saw_read_parked.store(probe->read_gate->ActiveCount() == 1,
                                         std::memory_order_release);
  }
  probe->orig_ops.Cleanup(file_name, result, info);
  if (is_target) {
    SimulateLegacyContextWrite(info, 0);
    probe->cleanup_count.fetch_add(1, std::memory_order_acq_rel);
    ::SetEvent(probe->cleanup_event.get());
  }
}

VOID DOKAN_CALLBACK ProbeCloseFile(LPCWSTR file_name,
                                   const DOKAN_FILE_INFO *info) {
  const std::shared_ptr<ContextProbeState> probe = ProbeFromInfo(info);
  if (probe == nullptr) {
    return;
  }
  if (IsMmapCtxTarget(file_name)) {
    const ULONG64 expected = probe->created_ctx.load(std::memory_order_acquire);
    if (expected != 0 &&
        (info->Context != expected || !HasZeroPerRequestCloseFields(*info))) {
      probe->close_bad_count.fetch_add(1, std::memory_order_acq_rel);
    }
  }
  probe->orig_ops.CloseFile(file_name, info);
}

NTSTATUS DOKAN_CALLBACK ProbeGetVolumeInformation(
    LPWSTR vol_name, DWORD vol_name_size, LPDWORD vol_serial,
    LPDWORD max_component, LPDWORD fs_flags, LPWSTR fs_name, DWORD fs_name_size,
    const DOKAN_FILE_INFO *info) {
  const std::shared_ptr<ContextProbeState> probe = ProbeFromInfo(info);
  if (probe == nullptr) {
    return STATUS_DEVICE_REMOVED;
  }
  const NTSTATUS st = probe->orig_ops.GetVolumeInformation(
      vol_name, vol_name_size, vol_serial, max_component, fs_flags, fs_name,
      fs_name_size, info);
  const ULONG64 expected = probe->created_ctx.load(std::memory_order_acquire);
  if (probe->arm_vol.load(std::memory_order_acquire) && expected != 0 &&
      info->Context == expected && info->ProcessId == probe->self_pid) {
    SimulateLegacyContextWrite(info, kBogusVolInfoCtx);
    probe->vol_info_calls.fetch_add(1, std::memory_order_acq_rel);
  }
  return st;
}

NTSTATUS DOKAN_CALLBACK ProbeGetDiskFreeSpace(PULONGLONG free_bytes,
                                              PULONGLONG total_bytes,
                                              PULONGLONG total_free_bytes,
                                              const DOKAN_FILE_INFO *info) {
  const std::shared_ptr<ContextProbeState> probe = ProbeFromInfo(info);
  if (probe == nullptr) {
    return STATUS_DEVICE_REMOVED;
  }
  const NTSTATUS st = probe->orig_ops.GetDiskFreeSpace(free_bytes, total_bytes,
                                                       total_free_bytes, info);
  const ULONG64 expected = probe->created_ctx.load(std::memory_order_acquire);
  if (probe->arm_vol.load(std::memory_order_acquire) && expected != 0 &&
      info->Context == expected && info->ProcessId == probe->self_pid) {
    SimulateLegacyContextWrite(info, kBogusFreeSpaceCtx);
    probe->free_space_calls.fetch_add(1, std::memory_order_acq_rel);
  }
  return st;
}

struct SharedMappedView {
  UniqueHandle mapping;
  fstest::core::UniqueViewOfFile view;
  std::atomic<bool> done{false};
  std::atomic<DWORD> map_err{ERROR_SUCCESS};
  std::atomic<bool> ok{false};
  std::atomic<uint8_t> byte{0};
  std::atomic<NTSTATUS> in_page_status{STATUS_SUCCESS};
};

// Verifies Cleanup runs concurrently with a parked paging ReadFile and that
// post-create writes to DOKAN_FILE_INFO::Context (from GetVolumeInformation,
// GetDiskFreeSpace, Cleanup, and ReadFile) are ignored by dokan3.dll (#1308).
TEST(IssueTrackingSuite,
     ConcurrentCleanupAndPagingReadPreserveImmutableContext) {
  ASSERT_NE(Ntdll().NtQueryVolumeInformationFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  constexpr size_t kFileSize = kMmapCtxFileSize;
  SYSTEM_INFO sys_info{};
  ::GetSystemInfo(&sys_info);
  const size_t granularity =
      (std::max)(static_cast<size_t>(sys_info.dwAllocationGranularity),
                 kMmapCtxChunkSize);

  std::vector<uint8_t> seed(kFileSize);
  for (size_t i = 0; i < kFileSize; ++i) {
    seed[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
  }

  auto fs = ControllableFs::Create(L"ImmutCtxVol");
  auto read_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  fs->TrackGate(read_gate);

  auto probe = std::make_shared<ContextProbeState>();
  probe->self_pid = self_pid;
  probe->read_gate = read_gate;
  probe->cleanup_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                            /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(probe->cleanup_event.valid())
      << FormatWin32Error(::GetLastError());
  fs->SetUserData(probe);

  ScopedMount mount;
  MountConfig cfg;
  cfg.timeout_ms = (std::max)(timeout_ms, DWORD{30000});
  cfg.customize_ops = [probe](DOKAN_OPERATIONS *ops) {
    probe->orig_ops = *ops;
    ops->ReadFile = &ProbeReadFile;
    ops->Cleanup = &ProbeCleanup;
    ops->CloseFile = &ProbeCloseFile;
    ops->GetVolumeInformation = &ProbeGetVolumeInformation;
    ops->GetDiskFreeSpace = &ProbeGetDiskFreeSpace;
  };
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Install hooks and seed after WaitForDispatchReady, which resets kCreate.
  auto captured_ctx = std::make_shared<std::atomic<ULONG64>>(0);
  auto arm_create = std::make_shared<std::atomic<bool>>(false);
  ScopedClearHooks clear_hooks(fs);
  fs->SetHook(
      FsOp::kCreate, [self_pid](const OpContext &ctx, NTSTATUS *status_out) {
        if (ctx.normalized_path == L"\\MMAP_CTX.BIN" &&
            ctx.file_info != nullptr && ctx.file_info->ProcessId != self_pid) {
          *status_out = STATUS_SHARING_VIOLATION;
          return true;
        }
        return false;
      });
  fs->SetHook(FsOp::kPostCreate, [self_pid, arm_create, captured_ctx](
                                     const OpContext &ctx, NTSTATUS *) {
    if (arm_create->load(std::memory_order_acquire) &&
        ctx.normalized_path == L"\\MMAP_CTX.BIN" && ctx.file_info != nullptr &&
        ctx.file_info->ProcessId == self_pid) {
      captured_ctx->store(ctx.file_info->Context, std::memory_order_release);
    }
    return false;
  });
  fs->SeedFile(L"\\mmap_ctx.bin", seed);

  const std::wstring target = mount.Path(L"mmap_ctx.bin");
  arm_create->store(true, std::memory_order_release);
  auto open_res = fstest::core::CreateWin32File(
      target, GENERIC_READ, /*share_mode=*/0, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS);
  arm_create->store(false, std::memory_order_release);
  ASSERT_TRUE(open_res.ok()) << FormatWin32Error(open_res.error);
  auto file = std::make_shared<UniqueHandle>(std::move(*open_res.value));

  const ULONG64 created_ctx = captured_ctx->load(std::memory_order_acquire);
  ASSERT_NE(created_ctx, 0u);
  probe->created_ctx.store(created_ctx, std::memory_order_release);

  // Handle-backed volume queries must not persist Context writes.
  probe->arm_vol.store(true, std::memory_order_release);
  WCHAR vol_name[64]{};
  WCHAR fs_name[64]{};
  DWORD serial = 0;
  DWORD max_comp = 0;
  DWORD fs_flags = 0;
  ASSERT_NE(::GetVolumeInformationByHandleW(
                file->get(), vol_name, ARRAYSIZE(vol_name), &serial, &max_comp,
                &fs_flags, fs_name, ARRAYSIZE(fs_name)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  nt::IoStatusBlock iosb{};
  nt::FileFsSizeInfo fs_size{};
  const NTSTATUS size_st = Ntdll().NtQueryVolumeInformationFile(
      file->get(), &iosb, &fs_size, static_cast<ULONG>(sizeof(fs_size)),
      nt::FsInfoClass::FileFsSizeInformation);
  ASSERT_EQ(size_st, STATUS_SUCCESS) << FormatNtStatus(size_st);
  probe->arm_vol.store(false, std::memory_order_release);
  EXPECT_GE(probe->vol_info_calls.load(std::memory_order_acquire), 1);
  EXPECT_GE(probe->free_space_calls.load(std::memory_order_acquire), 1);

  auto mapped = std::make_shared<SharedMappedView>();
  mapped->mapping.reset(
      ::CreateFileMappingW(file->get(), nullptr, PAGE_READONLY, 0,
                           static_cast<DWORD>(kFileSize), nullptr));
  ASSERT_TRUE(mapped->mapping.valid()) << FormatWin32Error(::GetLastError());

  // Pick an unread window (avoiding head/tail scans issued during open or
  // CreateFileMappingW), and call MapViewOfFile inside the worker after arming
  // phase 1 so any read-ahead blocks the worker instead of bypassing the gate.
  size_t first_offset = 0;
  ASSERT_TRUE(FindColdViewOffset(
      probe->paging_chunk_mask.load(std::memory_order_acquire), granularity,
      &first_offset))
      << FormatReadTrace(*probe);
  probe->first_offset.store(static_cast<uint64_t>(first_offset),
                            std::memory_order_release);

  {
    ScopedWorker faulter(timeout_ms);
    ScopedWorker closer(timeout_ms);
    GateReleaseGuard release_guard(read_gate);

    probe->read_phase.store(1, std::memory_order_release);
    ASSERT_TRUE(faulter.Start([mapped, first_offset, granularity] {
      ::SetLastError(ERROR_SUCCESS);
      mapped->view.reset(::MapViewOfFile(mapped->mapping.get(), FILE_MAP_READ,
                                         0, static_cast<DWORD>(first_offset),
                                         granularity));
      if (!mapped->view) {
        const DWORD err = ::GetLastError();
        mapped->map_err.store(err != ERROR_SUCCESS ? err : ERROR_GEN_FAILURE,
                              std::memory_order_release);
        mapped->done.store(true, std::memory_order_release);
        return;
      }
      uint8_t val = 0;
      NTSTATUS st = STATUS_SUCCESS;
      const auto *base =
          static_cast<const volatile uint8_t *>(mapped->view.get());
      const bool ok = TryReadMappedByte(base, &val, &st);
      mapped->byte.store(val, std::memory_order_release);
      mapped->in_page_status.store(st, std::memory_order_release);
      mapped->ok.store(ok, std::memory_order_release);
      mapped->done.store(true, std::memory_order_release);
    }));
    ASSERT_TRUE(read_gate->WaitForEntries(1, timeout_ms))
        << "faulter_done=" << mapped->done.load(std::memory_order_acquire)
        << " map_err="
        << FormatWin32Error(mapped->map_err.load(std::memory_order_acquire))
        << " ok=" << mapped->ok.load(std::memory_order_acquire) << " status="
        << FormatNtStatus(
               mapped->in_page_status.load(std::memory_order_acquire))
        << " first_offset=" << first_offset << " " << FormatReadTrace(*probe);

    probe->arm_cleanup.store(true, std::memory_order_release);
    ASSERT_TRUE(closer.Start([file] { file->reset(); }));
    ASSERT_TRUE(closer.Join(timeout_ms))
        << "CloseHandle blocked behind parked paging ReadFile";
    ASSERT_EQ(::WaitForSingleObject(probe->cleanup_event.get(), timeout_ms),
              WAIT_OBJECT_0);
    EXPECT_EQ(read_gate->ActiveCount(), 1);
    EXPECT_TRUE(probe->cleanup_saw_read_parked.load(std::memory_order_acquire));

    read_gate->ReleaseAll();
    EXPECT_TRUE(read_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(read_gate->SafetyTimeoutCount(), 0);
    ASSERT_TRUE(faulter.Join(timeout_ms));
  }

  ASSERT_EQ(mapped->map_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_SUCCESS))
      << FormatWin32Error(mapped->map_err.load(std::memory_order_acquire));
  ASSERT_TRUE(mapped->ok.load(std::memory_order_acquire))
      << FormatNtStatus(mapped->in_page_status.load(std::memory_order_acquire));
  EXPECT_EQ(mapped->byte.load(std::memory_order_acquire), seed[first_offset]);
  EXPECT_EQ(probe->read1_ctx.load(std::memory_order_acquire), created_ctx);
  EXPECT_EQ(probe->cleanup_ctx.load(std::memory_order_acquire), created_ctx);
  EXPECT_EQ(probe->cleanup_count.load(std::memory_order_acquire), 1);

  // Map and fault a second unread window disjoint from phase 0 and phase 1.
  const size_t first_chunk = first_offset / kMmapCtxChunkSize;
  const size_t span_chunks = granularity / kMmapCtxChunkSize;
  const uint64_t used_after_first =
      probe->paging_chunk_mask.load(std::memory_order_acquire) |
      ChunkRangeMask(first_chunk, first_chunk + span_chunks);
  size_t second_offset = 0;
  ASSERT_TRUE(FindColdViewOffset(used_after_first, granularity, &second_offset))
      << FormatReadTrace(*probe);
  probe->second_offset.store(static_cast<uint64_t>(second_offset),
                             std::memory_order_release);
  probe->read_phase.store(2, std::memory_order_release);
  fstest::core::UniqueViewOfFile second_view(
      ::MapViewOfFile(mapped->mapping.get(), FILE_MAP_READ, 0,
                      static_cast<DWORD>(second_offset), granularity));
  ASSERT_TRUE(second_view) << FormatWin32Error(::GetLastError());
  uint8_t second_byte = 0;
  NTSTATUS second_status = STATUS_SUCCESS;
  const auto *second_base =
      static_cast<const volatile uint8_t *>(second_view.get());
  ASSERT_TRUE(TryReadMappedByte(second_base, &second_byte, &second_status))
      << FormatNtStatus(second_status);
  EXPECT_EQ(second_byte, seed[second_offset]);
  EXPECT_GE(probe->read2_count.load(std::memory_order_acquire), 1)
      << "second_offset=" << second_offset << " " << FormatReadTrace(*probe);
  EXPECT_EQ(probe->read2_ctx.load(std::memory_order_acquire), created_ctx);
  EXPECT_EQ(probe->read2_bad_ctx.load(std::memory_order_acquire), 0);

  second_view.reset();
  mapped->view.reset();
  mapped->mapping.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_EQ(probe->close_bad_count.load(std::memory_order_acquire), 0);
}

struct DeferredCloseState {
  std::atomic<bool> arm_create{false};
  std::atomic<bool> arm_read{false};
  std::atomic<bool> arm_close{false};
  std::atomic<ULONG64> created_ctx{0};
  std::atomic<ULONG64> created_fcb_id{0};
  std::atomic<bool> parked_read{false};
  std::atomic<ULONG64> read_ctx{0};
  std::atomic<UCHAR> read_nocache{0};
  std::atomic<bool> read_exited{false};
  std::atomic<int> cleanup_count{0};
  std::atomic<int> close_count{0};
  std::atomic<bool> close_saw_read_exited{false};
  std::atomic<BOOL> close_reset_timeout_ok{TRUE};
  std::atomic<DWORD> close_reset_timeout_err{ERROR_SUCCESS};
  std::atomic<bool> close_open_token_invalid{false};
  std::atomic<DWORD> close_open_token_err{ERROR_SUCCESS};
  DOKAN_FILE_INFO close_info{};
  UniqueHandle cleanup_event;
  UniqueHandle close_event;
};

void InstallDeferredCloseHooks(const std::shared_ptr<ControllableFs> &fs,
                               const std::shared_ptr<CallbackGate> &read_gate,
                               const std::shared_ptr<DeferredCloseState> &st,
                               DWORD self_pid) {
  fs->SetHook(
      FsOp::kCreate, [self_pid](const OpContext &ctx, NTSTATUS *status_out) {
        if (ctx.normalized_path == L"\\DEFER_CLOSE.BIN" &&
            ctx.file_info != nullptr && ctx.file_info->ProcessId != self_pid) {
          *status_out = STATUS_SHARING_VIOLATION;
          return true;
        }
        return false;
      });
  fs->SetHook(FsOp::kPostCreate, [st, self_pid](const OpContext &ctx,
                                                NTSTATUS *) {
    if (st->arm_create.load(std::memory_order_acquire) &&
        ctx.normalized_path == L"\\DEFER_CLOSE.BIN" &&
        ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        (ctx.create_options & FILE_NO_INTERMEDIATE_BUFFERING) != 0) {
      st->created_ctx.store(ctx.file_info->Context, std::memory_order_release);
      st->created_fcb_id.store(ctx.file_info->FcbId, std::memory_order_release);
    }
    return false;
  });
  fs->SetHook(FsOp::kRead, [st, read_gate, self_pid](const OpContext &ctx,
                                                     NTSTATUS *status_out) {
    if (!st->arm_read.load(std::memory_order_acquire) ||
        ctx.normalized_path != L"\\DEFER_CLOSE.BIN" ||
        ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
        ctx.file_info->PagingIo != 0 || ctx.file_info->SynchronousIo != 0 ||
        ctx.length != 4096u ||
        st->parked_read.exchange(true, std::memory_order_acq_rel)) {
      return false;
    }
    st->read_ctx.store(ctx.file_info->Context, std::memory_order_release);
    st->read_nocache.store(ctx.file_info->Nocache, std::memory_order_release);
    read_gate->Enter();
    SimulateLegacyContextWrite(ctx.file_info, kBogusReadCtx);
    st->read_exited.store(true, std::memory_order_release);
    *status_out = STATUS_CANCELLED;
    return true;
  });
  fs->SetHook(FsOp::kCleanup, [st, self_pid](const OpContext &ctx, NTSTATUS *) {
    if (st->arm_close.load(std::memory_order_acquire) &&
        ctx.normalized_path == L"\\DEFER_CLOSE.BIN" &&
        ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
      SimulateLegacyContextWrite(ctx.file_info, 0);
      st->cleanup_count.fetch_add(1, std::memory_order_acq_rel);
      ::SetEvent(st->cleanup_event.get());
    }
    return false;
  });
  fs->SetHook(FsOp::kClose, [st](const OpContext &ctx, NTSTATUS *) {
    if (!st->arm_close.load(std::memory_order_acquire) ||
        ctx.normalized_path != L"\\DEFER_CLOSE.BIN" ||
        ctx.file_info == nullptr) {
      return false;
    }
    if (st->close_count.fetch_add(1, std::memory_order_acq_rel) == 0) {
      st->close_saw_read_exited.store(
          st->read_exited.load(std::memory_order_acquire),
          std::memory_order_release);
      st->close_info = *ctx.file_info;
      ::SetLastError(ERROR_SUCCESS);
      const BOOL reset_ok = GetDokanApi().ResetTimeout(1000, ctx.file_info);
      st->close_reset_timeout_err.store(::GetLastError(),
                                        std::memory_order_release);
      st->close_reset_timeout_ok.store(reset_ok, std::memory_order_release);
      ::SetLastError(ERROR_SUCCESS);
      const HANDLE tok = GetDokanApi().OpenRequestorToken(ctx.file_info);
      st->close_open_token_err.store(::GetLastError(),
                                     std::memory_order_release);
      st->close_open_token_invalid.store(tok == INVALID_HANDLE_VALUE,
                                         std::memory_order_release);
      if (tok != INVALID_HANDLE_VALUE && tok != nullptr) {
        ::CloseHandle(tok);
      }
      ::SetEvent(st->close_event.get());
    }
    return false;
  });
}

// Verifies CloseFile is deferred until a canceled in-flight ReadFile returns,
// and receives a fresh DOKAN_FILE_INFO carrying the original Context without
// inheriting ReadFile's Nocache flag or DokanContext.
TEST(IssueTrackingSuite,
     DeferredCloseFileUsesCleanDescriptorAndOriginalContext) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const DWORD self_pid = ::GetCurrentProcessId();

  auto fs = ControllableFs::Create(L"DeferCloseVol");
  auto read_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  fs->TrackGate(read_gate);

  auto st = std::make_shared<DeferredCloseState>();
  st->cleanup_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                         /*bInitialState=*/FALSE, nullptr));
  st->close_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(st->cleanup_event.valid() && st->close_event.valid())
      << FormatWin32Error(::GetLastError());

  ScopedMount mount;
  MountConfig cfg;
  cfg.timeout_ms = (std::max)(timeout_ms, DWORD{30000});
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Install hooks and seed after WaitForDispatchReady, which resets kCreate.
  ScopedClearHooks clear_hooks(fs);
  InstallDeferredCloseHooks(fs, read_gate, st, self_pid);
  fs->SeedFile(L"\\defer_close.bin", std::vector<uint8_t>(4096, 0x3Cu));
  fs->SeedFile(L"\\fence.bin", std::vector<uint8_t>{'f'});

  st->arm_create.store(true, std::memory_order_release);
  auto open_res = fstest::core::CreateWin32File(
      mount.Path(L"defer_close.bin"), GENERIC_READ, /*share_mode=*/0,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING);
  st->arm_create.store(false, std::memory_order_release);
  ASSERT_TRUE(open_res.ok()) << FormatWin32Error(open_res.error);
  auto file = std::make_shared<UniqueHandle>(std::move(*open_res.value));

  const ULONG64 created_ctx = st->created_ctx.load(std::memory_order_acquire);
  const ULONG64 created_fcb_id =
      st->created_fcb_id.load(std::memory_order_acquire);
  ASSERT_NE(created_ctx, 0u);
  ASSERT_NE(created_fcb_id, 0u);

  {
    AsyncRequestGuard read_guard;
    read_guard.handle = file->get();
    read_guard.req = std::make_unique<AsyncRequest>(4096);
    ASSERT_TRUE(read_guard.req->valid());
    ScopedWorker closer(timeout_ms);
    GateReleaseGuard release_guard(read_gate);

    st->arm_read.store(true, std::memory_order_release);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL started =
        ::ReadFile(file->get(), read_guard.req->bytes(), read_guard.req->size(),
                   nullptr, &read_guard.req->ov);
    ASSERT_EQ(started, FALSE);
    ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING))
        << FormatWin32Error(::GetLastError());
    read_guard.req->pending = true;

    ASSERT_TRUE(read_gate->WaitForEntries(1, timeout_ms));
    EXPECT_EQ(st->read_ctx.load(std::memory_order_acquire), created_ctx);
    EXPECT_NE(st->read_nocache.load(std::memory_order_acquire), 0u);

    ASSERT_NE(::CancelIoEx(file->get(), &read_guard.req->ov), FALSE)
        << FormatWin32Error(::GetLastError());
    DWORD read_err = ERROR_SUCCESS;
    ASSERT_TRUE(WaitOverlappedError(file->get(), read_guard.req.get(),
                                    timeout_ms, &read_err));
    ASSERT_EQ(read_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
        << FormatWin32Error(read_err);
    read_guard.handle = INVALID_HANDLE_VALUE;

    st->arm_close.store(true, std::memory_order_release);
    ASSERT_TRUE(closer.Start([file] { file->reset(); }));
    ASSERT_TRUE(closer.Join(timeout_ms));
    ASSERT_EQ(::WaitForSingleObject(st->cleanup_event.get(), timeout_ms),
              WAIT_OBJECT_0);

    // Force a round trip through the kernel event queue after NtClose so the
    // queued IRP_MJ_CLOSE has been pulled before the negative wait.
    auto fence = fstest::core::CreateWin32File(
        mount.Path(L"fence.bin"), FILE_READ_ATTRIBUTES, kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_TRUE(fence.ok()) << FormatWin32Error(fence.error);
    fence.value.reset();

    EXPECT_EQ(::WaitForSingleObject(st->close_event.get(), neg_ms),
              WAIT_TIMEOUT)
        << "CloseFile ran while canceled ReadFile was still parked";
    EXPECT_EQ(st->close_count.load(std::memory_order_acquire), 0);

    read_gate->ReleaseAll();
    EXPECT_TRUE(read_gate->WaitForDrain(timeout_ms));
    EXPECT_EQ(read_gate->SafetyTimeoutCount(), 0);
  }

  ASSERT_EQ(::WaitForSingleObject(st->close_event.get(), timeout_ms),
            WAIT_OBJECT_0);
  EXPECT_EQ(st->cleanup_count.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->close_count.load(std::memory_order_acquire), 1);
  EXPECT_TRUE(st->close_saw_read_exited.load(std::memory_order_acquire));
  EXPECT_EQ(st->close_info.Context, created_ctx);
  EXPECT_EQ(st->close_info.FcbId, created_fcb_id);
  EXPECT_NE(st->close_info.DokanOptions, nullptr);
  EXPECT_EQ(st->close_info.IsDirectory, 0u);
  EXPECT_TRUE(HasZeroPerRequestCloseFields(st->close_info));
  EXPECT_TRUE(st->close_info.ProcessId == self_pid ||
              st->close_info.ProcessId == 4u)
      << "Unexpected CloseFile ProcessId=" << st->close_info.ProcessId;
  EXPECT_EQ(st->close_reset_timeout_ok.load(std::memory_order_acquire), FALSE);
  EXPECT_EQ(st->close_reset_timeout_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  EXPECT_TRUE(st->close_open_token_invalid.load(std::memory_order_acquire));
  EXPECT_EQ(st->close_open_token_err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_INVALID_PARAMETER));

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr UCHAR kRawIrpMjRead = 0x03u;
constexpr UCHAR kRawIrpMjWrite = 0x04u;
constexpr UCHAR kRawIrpMjQueryInformation = 0x05u;
constexpr UCHAR kRawIrpMjSetInformation = 0x06u;
constexpr UCHAR kRawIrpMjFlushBuffers = 0x09u;
constexpr UCHAR kRawIrpMjDirectoryControl = 0x0Cu;
constexpr UCHAR kRawIrpMjQuerySecurity = 0x14u;
constexpr UCHAR kRawIrpMjSetSecurity = 0x15u;
constexpr UCHAR kRawIrpMnQueryDirectory = 0x01u;

constexpr ULONG64 kRawCtxFile = 0x1122334455667788ULL;
constexpr ULONG64 kRawCtxDir = 0x2233445566778899ULL;
constexpr ULONG64 kRawCtxRoot = 0x33445566778899AAULL;
constexpr ULONG64 kRawBogusFileBase = 0xBAD1000000000000ULL;

constexpr uint32_t RawMjBit(UCHAR major) noexcept { return 1u << major; }

struct RawWriteOnceCtxState {
  UniqueHandle disk;
  UniqueHandle file_closed_event;
  UniqueHandle dir_closed_event;
  std::vector<uint8_t> sample_sd;
  std::atomic<bool> stop{false};
  std::atomic<uint32_t> file_ops_mask{0};
  std::atomic<uint32_t> dir_ops_mask{0};
  std::atomic<int> ack_failures{0};
  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
};

bool BuildSampleSelfRelativeSd(std::vector<uint8_t> *out) {
  PSECURITY_DESCRIPTOR raw_sd = nullptr;
  ULONG sd_len = 0;
  if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"O:BAG:BAD:(A;;GA;;;BA)", SDDL_REVISION_1, &raw_sd, &sd_len) ==
      FALSE) {
    return false;
  }
  const auto *bytes = static_cast<const uint8_t *>(raw_sd);
  if (sd_len > 0) {
    out->assign(bytes, bytes + sd_len);
  }
  ::LocalFree(raw_sd);
  return sd_len > 0;
}

ULONG BuildAlignedRawReply(ULONG64 serial, NTSTATUS status, ULONG64 context,
                           const void *payload, ULONG payload_len,
                           std::vector<uint64_t> *out_words) {
  static_assert(alignof(EVENT_INFORMATION) <= alignof(uint64_t));
  const size_t total = (std::max)(sizeof(EVENT_INFORMATION),
                                  offsetof(EVENT_INFORMATION, Buffer) +
                                      static_cast<size_t>(payload_len));
  const size_t words = (total + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  out_words->assign(words, 0u);
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(out_words->data());
  reply->Length = static_cast<ULONG>(total);
  reply->SerialNumber = serial;
  reply->Status = status;
  reply->Context = context;
  reply->BufferLength = payload_len;
  if (payload != nullptr && payload_len > 0) {
    auto *dst = reinterpret_cast<uint8_t *>(out_words->data()) +
                offsetof(EVENT_INFORMATION, Buffer);
    std::memcpy(dst, payload, payload_len);
  }
  return static_cast<ULONG>(total);
}

ULONG BuildRawWriteOnceCreateReply(const uint8_t *frame, size_t frame_bytes,
                                   const EVENT_CONTEXT *ev, DWORD self_pid,
                                   std::vector<uint64_t> *out_words) {
  std::wstring key;
  auto make_failed_create = [&] {
    const ULONG total =
        BuildAlignedRawReply(ev->SerialNumber, STATUS_OBJECT_NAME_NOT_FOUND, 0,
                             nullptr, 0, out_words);
    reinterpret_cast<PEVENT_INFORMATION>(out_words->data())->Flags =
        DOKAN_EVENT_INFO_CREATE_REPLY;
    return total;
  };
  if (!ExtractRawCreateKey(frame, frame_bytes, ev, &key)) {
    return make_failed_create();
  }
  ULONG64 ctx = 0;
  ULONG flags = 0;
  if (key == L"\\") {
    ctx = kRawCtxRoot;
    flags = DOKAN_CREATE_REPLY_DIRECTORY;
  } else if (ev->ProcessId == self_pid && key == L"\\CTX_FILE.BIN") {
    ctx = kRawCtxFile;
  } else if (ev->ProcessId == self_pid && key == L"\\CTX_DIR") {
    ctx = kRawCtxDir;
    flags = DOKAN_CREATE_REPLY_DIRECTORY;
  } else {
    return make_failed_create();
  }
  const ULONG total = BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS,
                                           ctx, nullptr, 0, out_words);
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(out_words->data());
  reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
  reply->Operation.Create.Flags = flags;
  reply->Operation.Create.Information = static_cast<ULONG>(nt::kFileOpened);
  return total;
}

ULONG BuildRawWriteOnceDirReply(const EVENT_CONTEXT *ev,
                                std::vector<uint64_t> *out_words) {
  constexpr wchar_t kLeaf[] = L"a.txt";
  constexpr ULONG kNameBytes = 5u * sizeof(wchar_t);
  constexpr size_t kEntryBytes =
      offsetof(nt::FileNamesInfo, file_name) + kNameBytes;
  if (ev->MinorFunction != kRawIrpMnQueryDirectory ||
      ev->Operation.Directory.FileInformationClass !=
          static_cast<ULONG>(nt::FileInfoClass::FileNamesInformation) ||
      ev->Operation.Directory.BufferLength < kEntryBytes) {
    return BuildAlignedRawReply(ev->SerialNumber, STATUS_NOT_IMPLEMENTED, 0u,
                                nullptr, 0, out_words);
  }
  uint8_t entry[kEntryBytes]{};
  std::memcpy(entry + offsetof(nt::FileNamesInfo, file_name_length),
              &kNameBytes, sizeof(kNameBytes));
  std::memcpy(entry + offsetof(nt::FileNamesInfo, file_name), kLeaf,
              kNameBytes);
  const ULONG total =
      BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS, 0u, entry,
                           static_cast<ULONG>(kEntryBytes), out_words);
  reinterpret_cast<PEVENT_INFORMATION>(out_words->data())
      ->Operation.Directory.Index = 1u;
  return total;
}

ULONG BuildRawWriteOnceOpReply(const EVENT_CONTEXT *ev,
                               const std::vector<uint8_t> &sample_sd,
                               std::vector<uint64_t> *out_words) {
  switch (ev->MajorFunction) {
    case kRawIrpMjWrite: {
      const ULONG len = ev->Operation.Write.BufferLength;
      const ULONG total = BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS,
                                               0u, nullptr, 0, out_words);
      auto *reply = reinterpret_cast<PEVENT_INFORMATION>(out_words->data());
      reply->BufferLength = 0;
      reply->Operation.Write.BytesWritten = len;
      if (ev->Operation.Write.ByteOffset.QuadPart >= 0) {
        reply->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
        reply->Operation.Write.EndOffset.QuadPart =
            ev->Operation.Write.ByteOffset.QuadPart +
            static_cast<LONGLONG>(len);
      }
      return total;
    }
    case kRawIrpMjRead: {
      const ULONG len = (std::min)(ev->Operation.Read.BufferLength, ULONG{64});
      uint8_t data[64];
      std::memset(data, 0x5A, sizeof(data));
      return BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS, 0u, data,
                                  len, out_words);
    }
    case kRawIrpMjQueryInformation: {
      if (ev->Operation.File.FileInformationClass !=
              static_cast<ULONG>(nt::FileInfoClass::FileBasicInformation) ||
          ev->Operation.File.BufferLength < sizeof(nt::FileBasicInfo)) {
        break;
      }
      nt::FileBasicInfo basic{};
      basic.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
      return BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS, 0u, &basic,
                                  static_cast<ULONG>(sizeof(basic)), out_words);
    }
    case kRawIrpMjSetInformation:
      if (ev->Operation.SetFile.FileInformationClass !=
          static_cast<ULONG>(nt::FileInfoClass::FileBasicInformation)) {
        break;
      }
      return BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS, 0u, nullptr,
                                  0, out_words);
    case kRawIrpMjFlushBuffers:
    case kRawIrpMjSetSecurity:
    case kRawIrpMjCleanup:
      return BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS, 0u, nullptr,
                                  0, out_words);
    case kRawIrpMjQuerySecurity: {
      const auto sd_len = static_cast<ULONG>(sample_sd.size());
      if (ev->Operation.Security.BufferLength < sd_len) {
        const ULONG total =
            BuildAlignedRawReply(ev->SerialNumber, STATUS_BUFFER_OVERFLOW, 0u,
                                 nullptr, 0, out_words);
        auto *reply = reinterpret_cast<PEVENT_INFORMATION>(out_words->data());
        reply->BufferLength = 0;
        reply->Operation.Security.LengthNeeded = sd_len;
        return total;
      }
      return BuildAlignedRawReply(ev->SerialNumber, STATUS_SUCCESS, 0u,
                                  sample_sd.data(), sd_len, out_words);
    }
    case kRawIrpMjDirectoryControl:
      return BuildRawWriteOnceDirReply(ev, out_words);
    default:
      break;
  }
  return BuildAlignedRawReply(ev->SerialNumber, STATUS_NOT_IMPLEMENTED, 0u,
                              nullptr, 0, out_words);
}

void RecordRawWriteOnceContext(const EVENT_CONTEXT *ev,
                               RawWriteOnceCtxState *st) {
  const bool is_file = ev->Context == kRawCtxFile;
  const bool is_dir = ev->Context == kRawCtxDir;
  if (!is_file && !is_dir) {
    return;
  }
  if (ev->MajorFunction < 32u) {
    std::atomic<uint32_t> &mask =
        is_file ? st->file_ops_mask : st->dir_ops_mask;
    mask.fetch_or(RawMjBit(ev->MajorFunction), std::memory_order_acq_rel);
  }
  if (ev->MajorFunction == kRawIrpMjClose) {
    ::SetEvent(is_file ? st->file_closed_event.get()
                       : st->dir_closed_event.get());
  }
}

FsctlOutcome SendRawWriteOnceReplyNoPull(HANDLE disk,
                                         std::vector<uint64_t> *reply_words,
                                         ULONG reply_len, DWORD timeout_ms) {
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(reply_words->data());
  reply->Flags |= DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT orphan_out{};
  const bool needs_orphan_buf =
      (reply->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
      nt::NtSuccess(reply->Status);
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply_words->data(),
                          reply_len, needs_orphan_buf ? &orphan_out : nullptr,
                          needs_orphan_buf ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u,
                          timeout_ms);
}

void RunRawWriteOnceCtxPump(const std::shared_ptr<RawWriteOnceCtxState> &st) {
  std::vector<uint64_t> out_buf(EVENT_CONTEXT_MAX_SIZE / sizeof(uint64_t), 0u);
  std::vector<uint64_t> reply_words;
  const auto *raw = reinterpret_cast<const uint8_t *>(out_buf.data());
  EVENT_INFORMATION pull_in{};
  pull_in.Length = static_cast<ULONG>(sizeof(pull_in));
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
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(raw);
    if (ev->MajorFunction == DOKAN_IRP_LOG_MESSAGE ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    ULONG reply_len = 0;
    if (ev->MajorFunction == kRawIrpMjCreate) {
      if (ev->SerialNumber == 0u) {
        continue;
      }
      reply_len = BuildRawWriteOnceCreateReply(
          raw, static_cast<size_t>(pull.information), ev, st->self_pid,
          &reply_words);
    } else {
      RecordRawWriteOnceContext(ev, st.get());
      if (ev->MajorFunction == kRawIrpMjClose || ev->SerialNumber == 0u) {
        continue;
      }
      // Non-create replies must pass Context == 0; the kernel preserves the
      // create-time CCB context rather than overwriting it with 0.
      reply_len = BuildRawWriteOnceOpReply(ev, st->sample_sd, &reply_words);
    }
    const FsctlOutcome ack = SendRawWriteOnceReplyNoPull(
        st->disk.get(), &reply_words, reply_len, st->timeout_ms);
    if (!ack.succeeded_strict() && !st->stop.load(std::memory_order_acquire)) {
      st->ack_failures.fetch_add(1, std::memory_order_acq_rel);
    }
  }
}

void ExerciseRawWriteOnceFileAndDir(const std::wstring &nt_prefix,
                                    std::vector<uint8_t> *sample_sd,
                                    UniqueHandle *file_h, UniqueHandle *dir_h) {
  constexpr ACCESS_MASK kFileAccess =
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
      FILE_WRITE_ATTRIBUTES | READ_CONTROL | WRITE_DAC | SYNCHRONIZE;
  auto file_res = fstest::core::NtCreateFilePath(
      nt_prefix + L"ctx_file.bin", kFileAccess, FILE_ATTRIBUTE_NORMAL,
      kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(file_res.status, STATUS_SUCCESS) << FormatNtStatus(file_res.status);
  ASSERT_TRUE(file_res.value.has_value());
  *file_h = std::move(*file_res.value);

  nt::IoStatusBlock iosb{};
  LARGE_INTEGER zero_off{};
  uint8_t write_buf[16]{};
  std::memset(write_buf, 0xA5, sizeof(write_buf));
  NTSTATUS st =
      Ntdll().NtWriteFile(file_h->get(), nullptr, nullptr, nullptr, &iosb,
                          write_buf, sizeof(write_buf), &zero_off, nullptr);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);

  uint8_t read_buf[16]{};
  st = Ntdll().NtReadFile(file_h->get(), nullptr, nullptr, nullptr, &iosb,
                          read_buf, sizeof(read_buf), &zero_off, nullptr);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);

  auto basic_res = fstest::core::QueryBasicInfo(file_h->get());
  ASSERT_EQ(basic_res.status, STATUS_SUCCESS)
      << FormatNtStatus(basic_res.status);

  nt::FileBasicInfo set_basic{};
  set_basic.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
  auto set_res = fstest::core::SetBasicInfo(file_h->get(), set_basic);
  ASSERT_EQ(set_res.status, STATUS_SUCCESS) << FormatNtStatus(set_res.status);

  st = Ntdll().NtFlushBuffersFile(file_h->get(), &iosb);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);

  std::vector<uint8_t> sd_out(sample_sd->size() + 64u, 0u);
  ULONG sd_needed = 0;
  st = Ntdll().NtQuerySecurityObject(
      file_h->get(), DACL_SECURITY_INFORMATION, sd_out.data(),
      static_cast<ULONG>(sd_out.size()), &sd_needed);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);

  st = Ntdll().NtSetSecurityObject(file_h->get(), DACL_SECURITY_INFORMATION,
                                   sample_sd->data());
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);

  ASSERT_EQ(Ntdll().NtClose(file_h->release()), STATUS_SUCCESS);

  auto dir_res = fstest::core::NtCreateFilePath(
      nt_prefix + L"ctx_dir", FILE_LIST_DIRECTORY | SYNCHRONIZE,
      FILE_ATTRIBUTE_DIRECTORY, kShareAll, nt::kFileOpen,
      nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_EQ(dir_res.status, STATUS_SUCCESS) << FormatNtStatus(dir_res.status);
  ASSERT_TRUE(dir_res.value.has_value());
  *dir_h = std::move(*dir_res.value);

  std::vector<uint64_t> dir_buf(64u, 0u);
  st = Ntdll().NtQueryDirectoryFile(
      dir_h->get(), nullptr, nullptr, nullptr, &iosb, dir_buf.data(),
      static_cast<ULONG>(dir_buf.size() * sizeof(uint64_t)),
      nt::FileInfoClass::FileNamesInformation, /*return_single_entry=*/FALSE,
      nullptr, /*restart_scan=*/TRUE);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);

  ASSERT_EQ(Ntdll().NtClose(dir_h->release()), STATUS_SUCCESS);
}

// Verifies dokan3.sys stores EVENT_INFORMATION::Context once in
// DokanCompleteCreate, preserves it across Context == 0 replies for Write,
// Read, QueryInformation, SetInformation, FlushBuffers, QuerySecurity,
// SetSecurity, QueryDirectory, and Cleanup through IRP_MJ_CLOSE (#1308), and
// rejects a non-zero Context on a non-create reply with
// STATUS_INVALID_PARAMETER (#1461).
TEST(IssueTrackingSuite,
     KernelPreservesCreateContextAndRejectsNonCreateContext) {
  ASSERT_NE(Ntdll().NtReadFile, nullptr);
  ASSERT_NE(Ntdll().NtWriteFile, nullptr);
  ASSERT_NE(Ntdll().NtFlushBuffersFile, nullptr);
  ASSERT_NE(Ntdll().NtQuerySecurityObject, nullptr);
  ASSERT_NE(Ntdll().NtSetSecurityObject, nullptr);
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  ASSERT_NE(Ntdll().NtClose, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto st = std::make_shared<RawWriteOnceCtxState>();
  ASSERT_TRUE(BuildSampleSelfRelativeSd(&st->sample_sd))
      << FormatWin32Error(::GetLastError());
  st->file_closed_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                             /*bInitialState=*/FALSE, nullptr));
  st->dir_closed_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                            /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(st->file_closed_event.valid() && st->dir_closed_event.valid())
      << FormatWin32Error(::GetLastError());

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
  arm_probe.Length = static_cast<ULONG>(sizeof(arm_probe));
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
  st->disk = std::move(*pump_open.value);
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;

  const std::wstring nt_prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  std::vector<uint8_t> sd_copy = st->sample_sd;

  // Declare handles outside stop_guard so an early ASSERT releases the raw
  // session before closing handles that would otherwise wait on a stopped pump.
  UniqueHandle file_h;
  UniqueHandle dir_h;
  {
    ScopedWorker pump(timeout_ms);
    RawSessionStopGuard stop_guard(
        &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop),
        timeout_ms);
    ASSERT_TRUE(pump.Start([st] { RunRawWriteOnceCtxPump(st); }));

    ASSERT_NO_FATAL_FAILURE(
        ExerciseRawWriteOnceFileAndDir(nt_prefix, &sd_copy, &file_h, &dir_h));

    ASSERT_EQ(::WaitForSingleObject(st->file_closed_event.get(), timeout_ms),
              WAIT_OBJECT_0);
    ASSERT_EQ(::WaitForSingleObject(st->dir_closed_event.get(), timeout_ms),
              WAIT_OBJECT_0);

    st->stop.store(true, std::memory_order_release);
    // Confirm a non-zero Context on a non-create reply is rejected outright
    // (this also queues deferred unmount, so issue it right before teardown).
    EVENT_INFORMATION bad_ctx_reply{};
    bad_ctx_reply.Length = static_cast<ULONG>(sizeof(bad_ctx_reply));
    bad_ctx_reply.Flags = DOKAN_EVENT_INFO_NO_PULL;
    bad_ctx_reply.SerialNumber = 0x7FFFFF99ULL;
    bad_ctx_reply.Status = STATUS_SUCCESS;
    bad_ctx_reply.Context = kRawBogusFileBase | kRawIrpMjRead;
    const FsctlOutcome bad_ctx_res = SendFsctlBounded(
        session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, &bad_ctx_reply,
        static_cast<ULONG>(sizeof(bad_ctx_reply)), nullptr, 0, timeout_ms);
    EXPECT_EQ(bad_ctx_res.status, STATUS_INVALID_PARAMETER)
        << FormatNtStatus(bad_ctx_res.status);
    EXPECT_EQ(bad_ctx_res.information, 0u);
    stop_guard.ReleaseNow();
    ASSERT_TRUE(pump.Join(timeout_ms));
  }

  constexpr uint32_t kExpectedFileMask =
      RawMjBit(kRawIrpMjWrite) | RawMjBit(kRawIrpMjRead) |
      RawMjBit(kRawIrpMjQueryInformation) | RawMjBit(kRawIrpMjSetInformation) |
      RawMjBit(kRawIrpMjFlushBuffers) | RawMjBit(kRawIrpMjQuerySecurity) |
      RawMjBit(kRawIrpMjSetSecurity) | RawMjBit(kRawIrpMjCleanup) |
      RawMjBit(kRawIrpMjClose);
  constexpr uint32_t kExpectedDirMask = RawMjBit(kRawIrpMjDirectoryControl) |
                                        RawMjBit(kRawIrpMjCleanup) |
                                        RawMjBit(kRawIrpMjClose);
  const uint32_t got_file_mask =
      st->file_ops_mask.load(std::memory_order_acquire);
  const uint32_t got_dir_mask =
      st->dir_ops_mask.load(std::memory_order_acquire);
  EXPECT_EQ(got_file_mask & kExpectedFileMask, kExpectedFileMask);
  EXPECT_EQ(got_dir_mask & kExpectedDirMask, kExpectedDirMask);
  EXPECT_EQ(st->ack_failures.load(std::memory_order_acquire), 0);

  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

}  // namespace
}  // namespace dokan_driver_test
